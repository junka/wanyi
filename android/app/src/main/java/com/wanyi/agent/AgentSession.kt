// Compiled by android/scripts/check_kotlin.sh with a standalone kotlinc (2.0.20),
// against a minimal ViewModel/StateFlow/Handler stub in place of AndroidX, and
// by the Gradle build. The Java boundary this builds on is checked by
// android/scripts/check_jni.sh. See android/README.md.
package com.wanyi.agent

import android.os.Handler
import android.os.Looper
import androidx.lifecycle.ViewModel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update

/** One tool call waiting for the user's yes or no. */
data class PendingApproval(val eventId: Int, val toolName: String, val arguments: String)

/** The router put a message in another task than the previous one. */
data class TaskSwitch(val kind: Kind, val from: Int, val to: Int) {
    enum class Kind { NEW, RESUMED }
}

/**
 * A picked or captured image, ready for the core: the JPEG bytes for the chat
 * thumbnail and their base64 for the JNI call.
 */
class EncodedImage(val jpeg: ByteArray, val base64: String) {
    val mediaType: String get() = "image/jpeg"
}

/**
 * A recorded voice message (or a spoken reply): the audio file plus what it
 * said. Files live in the cache (the conversation itself is not persisted).
 */
data class VoiceClip(val path: String, val durationMs: Long, val transcript: String) {
    val seconds: Int get() = maxOf(1, ((durationMs + 500) / 1000).toInt())
}

/** One row in the chat, mirroring ios/App/AgentSession.swift's ChatMessage. */
data class ChatMessage(
    val id: Long = NEXT_ID++,
    val role: Role,
    val text: String,
    val taskId: Long = 0,
    val eventId: Long = 0,
    val pending: Boolean = false,
    /** JPEG bytes of the images sent with a user message. */
    val images: List<ByteArray> = emptyList(),
    /** A system line marking that the router moved the conversation. */
    val taskSwitch: TaskSwitch? = null,
    /** Heard or shown by the linked glasses rather than this phone's agent. */
    val fromGlasses: Boolean = false,
    /** A voice message, or a reply spoken in a call. */
    val voice: VoiceClip? = null,
    /** Voice messages hide their transcript until asked. */
    val showTranscript: Boolean = false,
) {
    enum class Role { USER, AGENT, ERROR, SYSTEM }

    companion object {
        private var NEXT_ID = 1L
    }
}

data class TaskRow(
    val taskId: Int,
    val title: String,
    val summary: String,
    val active: Boolean,
    val turnCount: Int,
    /** Milliseconds since the epoch. */
    val updatedAt: Long,
)

data class LinkStatus(
    val state: AgentEngine.LinkState,
    val peerName: String,
    val host: String,
    val detail: String,
)

/**
 * Owns one [AgentEngine] and turns its callbacks into UI state. The Android
 * counterpart of ios/App/AgentSession.swift: messages, current state, tasks,
 * routing corrections, the pending approval and the glasses link.
 *
 * <p>Callbacks already arrive on the main looper (AgentEngine.Forwarder posts
 * them), so every mutation below is safe to publish directly.
 */
class AgentSession(
    configuration: Configuration,
    sensorRules: SensorRules = SensorRules(),
) : ViewModel(), AgentEngine.Listener {

    private val _messages = MutableStateFlow<List<ChatMessage>>(emptyList())
    val messages: StateFlow<List<ChatMessage>> = _messages.asStateFlow()

    private val _state = MutableStateFlow(AgentEngine.State.IDLE)
    val state: StateFlow<AgentEngine.State> = _state.asStateFlow()

    private val _tasks = MutableStateFlow<List<TaskRow>>(emptyList())
    val tasks: StateFlow<List<TaskRow>> = _tasks.asStateFlow()

    /** Null while the glasses link is off. */
    private val _link = MutableStateFlow<LinkStatus?>(null)
    val link: StateFlow<LinkStatus?> = _link.asStateFlow()

    private val _glassesBattery = MutableStateFlow<Int?>(null)
    val glassesBattery: StateFlow<Int?> = _glassesBattery.asStateFlow()

    private val _pendingApproval = MutableStateFlow<PendingApproval?>(null)
    val pendingApproval: StateFlow<PendingApproval?> = _pendingApproval.asStateFlow()
    private val pendingApprovals = ArrayDeque<PendingApproval>()

    private val _backend = MutableStateFlow("")
    val backend: StateFlow<String> = _backend.asStateFlow()

    /** How messages are routed to tasks (the router model or a heuristic). */
    private val _router = MutableStateFlow("")
    val router: StateFlow<String> = _router.asStateFlow()

    private val _trace = MutableStateFlow<List<String>>(emptyList())
    val trace: StateFlow<List<String>> = _trace.asStateFlow()

    /** Where the next message goes when no task is picked: router or new task. */
    private val _route = MutableStateFlow(AgentEngine.Route.AUTOMATIC)
    val route: StateFlow<AgentEngine.Route> = _route.asStateFlow()

    /** The task the next message goes to, overriding the router once. */
    private val _resumeTask = MutableStateFlow<TaskRow?>(null)
    val resumeTask: StateFlow<TaskRow?> = _resumeTask.asStateFlow()

    /** The task the last reply belonged to, to notice the router switching. */
    private var currentTaskId = 0

    /** Voice call hooks, called after the chat updates. */
    var onResponse: ((ChatMessage) -> Unit)? = null
    var onApprovalRequest: ((PendingApproval) -> Unit)? = null

    /** Deletes voice files when the conversation is cleared. */
    var onClearVoice: (() -> Unit)? = null

    /** The glasses connected: send them the notification rules. */
    var onGlassesConnected: (() -> Unit)? = null
    /** Per-app notification counts the glasses reported (JSON). */
    var onNotifyStats: ((String) -> Unit)? = null
    /** "start" / "pause" / "resume" / "end" said to the glasses. */
    var onWorkoutCommand: ((String) -> Unit)? = null

    private val handler = Handler(Looper.getMainLooper())
    private var engine: AgentEngine? = null

    init {
        restart(configuration, sensorRules)
    }

    val glassesConnected: Boolean
        get() = _link.value?.state == AgentEngine.LinkState.CONNECTED

    /** Rebuilds the core with new settings; the conversation stays. */
    fun restart(configuration: Configuration, sensorRules: SensorRules) {
        engine?.let {
            NotificationSource.connect(null)
            it.close()
        }
        engine = null
        _link.value = null
        _glassesBattery.value = null
        pendingApprovals.clear()
        _pendingApproval.value = null
        _state.value = AgentEngine.State.IDLE

        val created = AgentEngine.create(configuration, sensorRules)
        if (created == null) {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = "无法创建 Agent"))
            return
        }
        created.setMainThreadPoster { work -> handler.post(work) }
        created.setListener(this)
        if (!created.start()) {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = "启动失败：${created.storageWarning()}"))
            created.close()
            return
        }
        engine = created
        // The notification listener is a separate OS component; hand it the
        // engine so it can forward while the app is in the background.
        NotificationSource.connect(created)
        _backend.value = created.backendDescription()
        _router.value = created.routerDescription()
        append(ChatMessage(role = ChatMessage.Role.SYSTEM, text = "已连接：${created.backendDescription()}"))
        created.storageWarning().takeIf { it.isNotEmpty() }?.let {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = it))
        }
        if (created.linkState() != AgentEngine.LinkState.OFF) {
            _link.value = LinkStatus(created.linkState(), "", "", "")
        }
        created.linkWarning().takeIf { it.isNotEmpty() }?.let {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = "眼镜连接：$it"))
        }
        created.fetchTasks()
    }

    /** Sends a message; @return its event id, or 0 when it was refused. */
    fun send(draft: String, images: List<EncodedImage> = emptyList(),
             important: Boolean = false, searchArchive: Boolean = false): Long {
        val current = engine ?: return 0
        val text = Composer.composeText(draft, images.size)
        val errors = arrayOfNulls<AgentEngine.SendError>(1)
        val resume = _resumeTask.value
        val route = if (resume != null) AgentEngine.Route.RESUME_TASK else _route.value
        // The JNI layer takes each image as {mediaType, base64}.
        val payload = images.map { arrayOf(it.mediaType, it.base64) }
        val id = current.send(text, payload, route, resume?.taskId ?: 0, important, false,
            searchArchive, errors)
        if (id == 0L) {
            val reason = errors[0] ?: AgentEngine.SendError.NONE
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = sendErrorText(reason, text)))
            return 0
        }
        append(ChatMessage(role = ChatMessage.Role.USER, text = text, eventId = id, pending = true,
            images = images.map { it.jpeg }))
        if (images.isNotEmpty() && !current.supportsImages()) {
            append(ChatMessage(role = ChatMessage.Role.SYSTEM,
                text = "当前模型看不到图片（离线 Stub 或未开启识图的模型）"))
        }
        // A route choice applies to one message; later ones continue it.
        _route.value = AgentEngine.Route.AUTOMATIC
        _resumeTask.value = null
        return id
    }

    /**
     * Sends a voice message: the agent receives its transcript (model APIs
     * take no audio), the chat shows the playable clip.
     * @return its event id, or 0 when it was refused.
     */
    fun send(voice: VoiceClip): Long {
        val current = engine ?: return 0
        val text = Composer.voiceText(voice.transcript)
        val errors = arrayOfNulls<AgentEngine.SendError>(1)
        val resume = _resumeTask.value
        val route = if (resume != null) AgentEngine.Route.RESUME_TASK else _route.value
        val id = current.send(text, emptyList(), route, resume?.taskId ?: 0, false, false, false, errors)
        if (id == 0L) {
            val reason = errors[0] ?: AgentEngine.SendError.NONE
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = sendErrorText(reason, text)))
            return 0
        }
        append(ChatMessage(role = ChatMessage.Role.USER, text = voice.transcript, eventId = id,
            pending = true, voice = voice))
        _route.value = AgentEngine.Route.AUTOMATIC
        _resumeTask.value = null
        return id
    }

    /** Attaches a spoken reply's audio to its message; false when it is gone. */
    fun attachVoice(clip: VoiceClip, messageId: Long): Boolean {
        var found = false
        _messages.update { list ->
            list.map { if (it.id == messageId) { found = true; it.copy(voice = clip) } else it }
        }
        return found
    }

    fun toggleTranscript(messageId: Long) {
        _messages.update { list ->
            list.map { if (it.id == messageId) it.copy(showTranscript = !it.showTranscript) else it }
        }
    }

    val isBusy: Boolean get() = _state.value != AgentEngine.State.IDLE

    val hasPendingApproval: Boolean get() = _pendingApproval.value != null

    /** @return the event id, or 0 when the event was not queued. */
    fun sendSensor(sensor: AgentEngine.Sensor, value: String = ""): Long {
        val current = engine ?: return 0
        val errors = arrayOfNulls<AgentEngine.SendError>(1)
        val id = current.sendSensor(sensor, value, errors)
        if (id == 0L) {
            val reason = errors[0] ?: AgentEngine.SendError.NONE
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = sendErrorText(reason, value)))
            return 0
        }
        val label = when (sensor) {
            AgentEngine.Sensor.WAKE_WORD -> "唤醒词"
            AgentEngine.Sensor.GESTURE -> "手势"
            AgentEngine.Sensor.THRESHOLD -> "阈值读数"
        }
        val detail = if (value.isEmpty()) "" else "：$value"
        append(ChatMessage(role = ChatMessage.Role.USER, text = "〔$label〕$detail", eventId = id, pending = true))
        return id
    }

    fun resolveApproval(approved: Boolean) {
        val pending = pendingApprovals.removeFirstOrNull()
        _pendingApproval.value = pendingApprovals.firstOrNull()
        if (pending != null) engine?.resolveApprovalForEvent(pending.eventId, approved)
    }

    fun cancelTurn() {
        engine?.cancelTurn()
    }

    fun refreshTasks() {
        engine?.fetchTasks()
    }

    fun eraseTask(taskId: Int) {
        engine?.eraseTask(taskId)
    }

    fun clearConversation() {
        _messages.value = emptyList()
        onClearVoice?.invoke()
    }

    /** "#3 标题", or "#3" for an untitled or unknown task. */
    fun title(taskId: Int): String {
        val title = _tasks.value.firstOrNull { it.taskId == taskId }?.title.orEmpty()
        return if (title.isEmpty()) "#$taskId" else "#$taskId $title"
    }

    /**
     * Correction: the next message goes to [taskId] (or a new task when 0),
     * overriding the router once.
     */
    fun overrideNextRoute(taskId: Int) {
        if (taskId == 0) {
            _resumeTask.value = null
            _route.value = AgentEngine.Route.NEW_TASK
        } else {
            _tasks.value.firstOrNull { it.taskId == taskId }?.let {
                _route.value = AgentEngine.Route.AUTOMATIC
                _resumeTask.value = it
            }
        }
    }

    fun clearRouteOverride() {
        _route.value = AgentEngine.Route.AUTOMATIC
        _resumeTask.value = null
    }

    /** Text for the glasses' own agent, as if spoken to them. */
    fun sendToGlasses(text: String): Boolean {
        val current = engine ?: return false
        if (!current.sendToGlasses(text)) {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = "眼镜未连接，消息没有发出"))
            return false
        }
        return true
    }

    fun sendSensorToGlasses(sensor: AgentEngine.Sensor) {
        if (engine?.sendSensorToGlasses(sensor, "") != true) {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = "眼镜未连接"))
        }
    }

    fun sendNotifyRules(json: String): Boolean = engine?.sendNotifyRules(json) == true

    /**
     * One workout frame for the glasses (state: start 0, run 1, pause 2,
     * end 3; sport: run 0, ride 1).
     */
    fun sendWorkout(state: Int, seconds: Int, meters: Double, pace: Int, averagePace: Int,
                    heartRate: Int, heartRateAge: Int, maxHeartRate: Int, backdrop: Int, sport: Int): Boolean =
        engine?.sendWorkout(state, seconds, meters, pace, averagePace, heartRate, heartRateAge,
            maxHeartRate, backdrop, sport) == true

    /**
     * Turn-by-turn guidance from a map app for the glasses' navigation card
     * (nav_guide); [active] false clears it. -1 for unknown numbers.
     */
    fun sendNavGuide(turn: String, meters: Int, street: String, dest: String, remainMeters: Int,
                     remainSeconds: Int, source: String, active: Boolean): Boolean =
        engine?.sendNavGuide(turn, meters, street, dest, remainMeters, remainSeconds, source, active) == true

    fun pairGlasses(code: String) {
        engine?.pairGlasses(code)
    }

    fun forgetGlasses() {
        engine?.forgetGlasses()
    }

    fun setGlassesTarget(host: String, port: Int) {
        engine?.setGlassesTarget(host, port)
    }

    fun updateSensorRules(rules: SensorRules) {
        engine?.updateSensorRules(rules)
    }

    fun setPhoneSensors(provider: PhoneSensorsProvider) {
        engine?.setPhoneSensors(provider)
    }

    fun setPhoneLookup(provider: PhoneLookupProvider) {
        engine?.setPhoneLookup(provider)
    }

    fun setPhoneApps(provider: PhoneAppsProvider) {
        engine?.setPhoneApps(provider)
    }

    override fun onCleared() {
        // The listener must stop using the engine before the handle is freed.
        NotificationSource.connect(null)
        engine?.close()
        engine = null
        super.onCleared()
    }

    // --- AgentEngine.Listener: already on the main thread ---

    override fun onResponse(eventId: Int, taskId: Long, isError: Boolean,
                            isApprovalRequest: Boolean, text: String, isRetryNotice: Boolean) {
        // Approval requests are shown by the approval card instead.
        if (isApprovalRequest) return
        // A retry notice is a transient status line: the turn is still running,
        // so the user message stays pending until the real reply.
        if (isRetryNotice) {
            val notice = ChatMessage(role = ChatMessage.Role.SYSTEM, text = text,
                taskId = taskId, eventId = eventId.toLong())
            append(notice)
            onResponse?.invoke(notice)
            return
        }
        _messages.update { list ->
            val index = list.indexOfLast { it.eventId == eventId.toLong() && it.role == ChatMessage.Role.USER }
            if (index >= 0) {
                list.toMutableList().also { it[index] = it[index].copy(pending = false, taskId = taskId) }
            } else {
                list
            }
        }
        noteTaskSwitch(taskId.toInt(), eventId.toLong())
        val message = ChatMessage(role = if (isError) ChatMessage.Role.ERROR else ChatMessage.Role.AGENT,
            text = text, taskId = taskId, eventId = eventId.toLong())
        append(message)
        refreshTasks()
        onResponse?.invoke(message)
    }

    override fun onState(state: Int) {
        _state.value = AgentEngine.State.values().getOrElse(state) { AgentEngine.State.IDLE }
        if (_state.value != AgentEngine.State.AWAITING_APPROVAL) {
            pendingApprovals.clear()
            _pendingApproval.value = null
        }
    }

    override fun onApproval(eventId: Int, toolName: String, arguments: String) {
        val pending = PendingApproval(eventId, toolName, arguments)
        pendingApprovals.addLast(pending)
        _pendingApproval.value = pendingApprovals.firstOrNull()
        onApprovalRequest?.invoke(pending)
    }

    override fun onTrace(line: String) {
        _trace.update { (it + line).takeLast(200) }
    }

    override fun onLink(state: Int, peerName: String, host: String, detail: String) {
        val was = _link.value?.state
        val mapped = AgentEngine.LinkState.values().getOrElse(state) { AgentEngine.LinkState.OFF }
        _link.value = LinkStatus(mapped, peerName, host, detail)
        if (was == mapped) return
        when {
            mapped == AgentEngine.LinkState.CONNECTED -> {
                append(ChatMessage(role = ChatMessage.Role.SYSTEM, text = "已连接眼镜：$peerName"))
                onGlassesConnected?.invoke()
            }
            mapped == AgentEngine.LinkState.PAIRING_REQUIRED && was != null ->
                append(ChatMessage(role = ChatMessage.Role.SYSTEM, text = "眼镜需要配对：$detail"))
            was == AgentEngine.LinkState.CONNECTED -> {
                append(ChatMessage(role = ChatMessage.Role.SYSTEM, text = "眼镜已断开：$detail"))
                _glassesBattery.value = null
            }
        }
    }

    override fun onGlasses(kind: Int, text: String, isError: Boolean, battery: Int, actionKind: String) {
        when (kind) {
            0 -> append(ChatMessage(role = ChatMessage.Role.USER, text = text, fromGlasses = true))
            1 -> append(ChatMessage(role = if (isError) ChatMessage.Role.ERROR else ChatMessage.Role.AGENT,
                text = text, fromGlasses = true))
            2 -> if (battery >= 0) _glassesBattery.value = battery
            3 -> onNotifyStats?.invoke(text)
            4 -> if (actionKind == "workout") {
                // "开始跑步" and the like said to the glasses: the phone records the run.
                onWorkoutCommand?.invoke(text)
                append(ChatMessage(role = ChatMessage.Role.SYSTEM, text = "眼镜：${workoutLabel(text)}"))
            }
            else -> Unit
        }
    }

    override fun onTasks(taskIds: IntArray, titles: Array<String>, summaries: Array<String>,
                         actives: BooleanArray, turnCounts: IntArray, updatedAt: LongArray) {
        _tasks.value = taskIds.indices.map { i ->
            TaskRow(taskIds[i], titles.getOrElse(i) { "" }, summaries.getOrElse(i) { "" },
                actives.getOrElse(i) { false }, turnCounts.getOrElse(i) { 0 },
                updatedAt.getOrElse(i) { 0L })
        }
    }

    override fun onErased(ok: Boolean) {
        if (!ok) append(ChatMessage(role = ChatMessage.Role.ERROR, text = "只能在空闲时删除任务"))
        refreshTasks()
    }

    /**
     * The core routes each message implicitly; when a reply lands in a
     * different task, a system line before the user's message says so.
     */
    private fun noteTaskSwitch(taskId: Int, eventId: Long) {
        val previous = currentTaskId
        if (taskId != 0) currentTaskId = taskId
        if (taskId == 0 || previous == 0 || taskId == previous) return
        val known = _tasks.value.any { it.taskId == taskId }
        val note = ChatMessage(role = ChatMessage.Role.SYSTEM, text = "",
            taskSwitch = TaskSwitch(if (known) TaskSwitch.Kind.RESUMED else TaskSwitch.Kind.NEW,
                previous, taskId))
        _messages.update { list ->
            val index = list.indexOfLast { it.eventId == eventId && it.role == ChatMessage.Role.USER }
            if (index >= 0) list.toMutableList().also { it.add(index, note) } else list + note
        }
    }

    private fun append(message: ChatMessage) {
        _messages.update { it + message }
    }

    private fun workoutLabel(command: String): String = when (command) {
        "start" -> "开始跑步"
        "pause" -> "暂停跑步"
        "resume" -> "继续跑步"
        "end" -> "结束跑步"
        else -> command
    }

    private fun sendErrorText(error: AgentEngine.SendError, text: String): String = when (error) {
        AgentEngine.SendError.NOT_RUNNING -> "Agent 尚未启动"
        AgentEngine.SendError.EMPTY_TEXT -> "消息为空"
        AgentEngine.SendError.TEXT_TOO_LONG -> "消息过长（${text.toByteArray().size} 字节）"
        AgentEngine.SendError.QUEUE_FULL -> "事件队列已满，请稍后再试"
        AgentEngine.SendError.BAD_IMAGE -> "只支持 JPEG 或 PNG 图片，或图片过大"
        AgentEngine.SendError.TOO_MANY_IMAGES -> "最多 ${Composer.MAX_IMAGES} 张图片"
        AgentEngine.SendError.NONE -> "发送失败"
    }
}
