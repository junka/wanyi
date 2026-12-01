// Compiled by android/scripts/check_kotlin.sh with a standalone kotlinc (2.0.20),
// against a minimal ViewModel/StateFlow/Handler stub in place of AndroidX. The
// Java boundary this builds on is compiled by javac and checked by
// android/scripts/check_jni.sh. A real Gradle build is still needed to confirm
// the AndroidX signatures. See android/README.md.
package com.wanyi.agent

import android.os.Handler
import android.os.Looper
import androidx.lifecycle.ViewModel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update

/** One row in the chat, mirroring ios/App/AgentSession.swift's ChatMessage. */
data class ChatMessage(
    val id: Long = NEXT_ID++,
    val role: Role,
    val text: String,
    val taskId: Long = 0,
    val eventId: Long = 0,
    var pending: Boolean = false,
    val fromGlasses: Boolean = false,
    val taskSwitch: String? = null,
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
 * the pending approval and the glasses link.
 *
 * <p>Callbacks already arrive on the main looper (AgentEngine.Forwarder posts
 * them), so every mutation below is safe to publish directly.
 */
class AgentSession(
    private val settings: Configuration,
    private val sensorRules: SensorRules = SensorRules(),
) : ViewModel(), AgentEngine.Listener {

    private val _messages = MutableStateFlow<List<ChatMessage>>(emptyList())
    val messages: StateFlow<List<ChatMessage>> = _messages.asStateFlow()

    private val _state = MutableStateFlow(AgentEngine.State.IDLE)
    val state: StateFlow<AgentEngine.State> = _state.asStateFlow()

    private val _tasks = MutableStateFlow<List<TaskRow>>(emptyList())
    val tasks: StateFlow<List<TaskRow>> = _tasks.asStateFlow()

    private val _link = MutableStateFlow<LinkStatus?>(null)
    val link: StateFlow<LinkStatus?> = _link.asStateFlow()

    private val _pendingApproval = MutableStateFlow<Pair<String, String>?>(null)
    val pendingApproval: StateFlow<Pair<String, String>?> = _pendingApproval.asStateFlow()

    private val _backend = MutableStateFlow("")
    val backend: StateFlow<String> = _backend.asStateFlow()

    private val _trace = MutableStateFlow<List<String>>(emptyList())
    val trace: StateFlow<List<String>> = _trace.asStateFlow()

    /** The task the next message goes to; 0 means the router decides. */
    var resumeTaskId: Int = 0

    private val handler = Handler(Looper.getMainLooper())
    private val engine: AgentEngine?

    init {
        val created = AgentEngine.create(settings, sensorRules)
        engine = created
        created?.apply {
            setMainThreadPoster { work -> handler.post(work) }
            setListener(this@AgentSession)
            // The notification listener is a separate OS component; hand it
            // the engine so it can forward while the app is in the background.
            NotificationSource.connect(this)
        }
        startEngine()
    }

    private fun startEngine() {
        val current = engine ?: run {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = "无法创建 Agent"))
            return
        }
        if (!current.start()) {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = "启动失败：${current.storageWarning()}"))
            return
        }
        _backend.value = current.backendDescription()
        append(ChatMessage(role = ChatMessage.Role.SYSTEM, text = "已连接：${current.backendDescription()}"))
        current.storageWarning().takeIf { it.isNotEmpty() }?.let {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = it))
        }
        current.linkWarning().takeIf { it.isNotEmpty() }?.let {
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = "眼镜连接：$it"))
        }
        current.fetchTasks()
    }

    /** Sends a message; @return its event id, or 0 when it was refused. */
    fun send(text: String, images: List<Pair<String, String>> = emptyList(),
             important: Boolean = false, searchArchive: Boolean = false): Long {
        val current = engine ?: return 0
        val errors = arrayOfNulls<AgentEngine.SendError>(1)
        val route = if (resumeTaskId != 0) AgentEngine.Route.RESUME_TASK else AgentEngine.Route.AUTOMATIC
        // The JNI layer takes each image as {mediaType, base64}.
        val payload = images.map { (mediaType, base64) -> arrayOf(mediaType, base64) }
        val id = current.send(text, payload, route, resumeTaskId, important, false,
            searchArchive, errors)
        if (id == 0L) {
            val reason = errors[0] ?: AgentEngine.SendError.NONE
            append(ChatMessage(role = ChatMessage.Role.ERROR, text = sendErrorText(reason, text)))
            return 0
        }
        append(ChatMessage(role = ChatMessage.Role.USER, text = text, eventId = id, pending = true))
        resumeTaskId = 0
        return id
    }

    fun sendSensor(sensor: AgentEngine.Sensor, value: String = "") {
        val current = engine ?: return
        val errors = arrayOfNulls<AgentEngine.SendError>(1)
        val id = current.sendSensor(sensor, value, errors)
        val label = when (sensor) {
            AgentEngine.Sensor.WAKE_WORD -> "〔唤醒词〕"
            AgentEngine.Sensor.GESTURE -> "〔手势〕"
            AgentEngine.Sensor.THRESHOLD -> "〔阈值读数〕"
        }
        val detail = if (value.isEmpty()) "" else "：$value"
        if (id != 0L) append(ChatMessage(role = ChatMessage.Role.USER, text = label + detail, eventId = id, pending = true))
    }

    fun resolveApproval(approved: Boolean) {
        _pendingApproval.value = null
        engine?.resolveApproval(approved)
    }

    fun cancelTurn() = engine?.cancelTurn()

    fun refreshTasks() = engine?.fetchTasks()

    fun eraseTask(taskId: Int) = engine?.eraseTask(taskId)

    fun sendToGlasses(text: String): Boolean = engine?.sendToGlasses(text) == true

    fun pairGlasses(code: String) = engine?.pairGlasses(code)

    fun forgetGlasses() = engine?.forgetGlasses()

    fun setGlassesTarget(host: String, port: Int) = engine?.setGlassesTarget(host, port)

    fun updateSensorRules(rules: SensorRules) = engine?.updateSensorRules(rules)

    fun setPhoneSensors(provider: PhoneSensorsProvider) = engine?.setPhoneSensors(provider)

    fun setPhoneLookup(provider: PhoneLookupProvider) = engine?.setPhoneLookup(provider)

    override fun onCleared() {
        // The listener must stop using the engine before the handle is freed.
        NotificationSource.connect(null)
        engine?.close()
        super.onCleared()
    }

    // --- AgentEngine.Listener: already on the main thread ---

    override fun onResponse(eventId: Int, taskId: Long, isError: Boolean,
                            isApprovalRequest: Boolean, text: String) {
        if (isApprovalRequest) return
        _messages.update { list ->
            val index = list.indexOfLast { it.eventId == eventId.toLong() && it.role == ChatMessage.Role.USER }
            if (index >= 0) list.toMutableList().also { it[index] = it[index].copy(pending = false) } else list
        }
        append(ChatMessage(role = if (isError) ChatMessage.Role.ERROR else ChatMessage.Role.AGENT, text =
            text, taskId = taskId, eventId = eventId.toLong()))
        refreshTasks()
    }

    override fun onState(state: Int) {
        _state.value = AgentEngine.State.values().getOrElse(state) { AgentEngine.State.IDLE }
        if (_state.value != AgentEngine.State.AWAITING_APPROVAL) _pendingApproval.value = null
    }

    override fun onApproval(toolName: String, arguments: String) {
        _pendingApproval.value = toolName to arguments
    }

    override fun onTrace(line: String) {
        _trace.update { (it + line).takeLast(200) }
    }

    override fun onLink(state: Int, peerName: String, host: String, detail: String) {
        val before = _link.value
        val mapped = AgentEngine.LinkState.values().getOrElse(state) { AgentEngine.LinkState.OFF }
        _link.value = LinkStatus(mapped, peerName, host, detail)
        if (mapped == AgentEngine.LinkState.CONNECTED && before?.state != mapped) {
            append(ChatMessage(role = ChatMessage.Role.SYSTEM, text = "已连接眼镜：$peerName"))
        }
    }

    override fun onGlasses(kind: Int, text: String, isError: Boolean, battery: Int, actionKind: String) {
        when (kind) {
            0 -> append(ChatMessage(role = ChatMessage.Role.USER, text = text, fromGlasses = true))   // input
            1 -> append(ChatMessage(role = if (isError) ChatMessage.Role.ERROR else ChatMessage.Role.AGENT, text =
                text, fromGlasses = true))                                               // reply
            2 -> Unit                                                                    // status
            3 -> Unit                                                                    // notify stats
            4 -> if (actionKind == "workout") append(ChatMessage(role = ChatMessage.Role.SYSTEM, text = "眼镜：$text"))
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

    private fun append(message: ChatMessage) {
        _messages.update { it + message }
    }

    private fun sendErrorText(error: AgentEngine.SendError, text: String): String = when (error) {
        AgentEngine.SendError.NOT_RUNNING -> "Agent 尚未启动"
        AgentEngine.SendError.EMPTY_TEXT -> "消息为空"
        AgentEngine.SendError.TEXT_TOO_LONG -> "消息过长（${text.toByteArray().size} 字节）"
        AgentEngine.SendError.QUEUE_FULL -> "事件队列已满，请稍后再试"
        AgentEngine.SendError.BAD_IMAGE -> "只支持 JPEG 或 PNG 图片，或图片过大"
        AgentEngine.SendError.TOO_MANY_IMAGES -> "最多 4 张图片"
        AgentEngine.SendError.NONE -> "发送失败"
    }
}
