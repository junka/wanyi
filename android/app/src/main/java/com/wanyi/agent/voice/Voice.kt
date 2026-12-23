package com.wanyi.agent.voice

import android.content.Context
import android.media.AudioAttributes
import android.media.MediaMetadataRetriever
import android.media.MediaPlayer
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.speech.tts.TextToSpeech
import android.speech.tts.UtteranceProgressListener
import android.util.Log
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import com.wanyi.agent.AgentSession
import com.wanyi.agent.ChatMessage
import com.wanyi.agent.VoiceClip
import java.io.File
import java.util.Locale
import java.util.UUID

/** Where clips live: the cache (the conversation itself is not persisted). */
object VoiceFiles {
    fun directory(context: Context): File = File(context.cacheDir, "voice").also { it.mkdirs() }
    fun newFile(context: Context): File = File(directory(context), "${UUID.randomUUID()}.wav")
    fun removeAll(context: Context) { File(context.cacheDir, "voice").deleteRecursively() }

    fun durationMs(file: File): Long = try {
        MediaMetadataRetriever().run {
            setDataSource(file.absolutePath)
            val ms = extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION)?.toLongOrNull() ?: 0L
            release()
            ms
        }
    } catch (_: Exception) {
        0L
    }
}

/** Plays voice clips, one at a time. */
class VoicePlayer {
    /** The path playing now, or null. */
    var playing by mutableStateOf<String?>(null)
        private set
    private var player: MediaPlayer? = null

    fun toggle(clip: VoiceClip) {
        val file = File(clip.path)
        val active = player?.isPlaying == true
        Log.d(SPEECH_TAG, "play tap ${file.name} exists=${file.exists()} size=${file.length()} " +
            "playing=${playing == clip.path} active=$active")
        // A second tap stops the clip; any other tap (re)starts it, even when a
        // finished player left its state behind.
        if (playing == clip.path && active) { stop(); return }
        stop()
        if (!file.exists() || file.length() <= 44) return
        try {
            player = MediaPlayer().apply {
                setAudioAttributes(AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH).build())
                setDataSource(clip.path)
                setOnCompletionListener { stop() }
                prepare()
                start()
            }
            playing = clip.path
        } catch (e: Exception) {
            Log.w(SPEECH_TAG, "play failed", e)
            stop()
        }
    }

    fun stop() {
        player?.release()
        player = null
        playing = null
    }
}

/**
 * Text to speech: speaks aloud, or renders to a WAV file for the chat. Two
 * engines, like iOS's synthesizer and renderer, so rendering a reply never
 * queues behind (or interrupts) speaking it.
 */
class Speaker(context: Context) {
    private val handler = Handler(Looper.getMainLooper())
    private var ready = false
    private var failed = false
    private val pending = mutableListOf<() -> Unit>()
    private val callbacks = mutableMapOf<String, (Boolean) -> Unit>()

    private val tts: TextToSpeech = TextToSpeech(context.applicationContext) { status ->
        handler.post {
            ready = status == TextToSpeech.SUCCESS
            failed = !ready
            if (ready) tts.language = Locale.SIMPLIFIED_CHINESE
            pending.forEach { it() }
            pending.clear()
        }
    }.apply {
        setOnUtteranceProgressListener(object : UtteranceProgressListener() {
            override fun onStart(utteranceId: String?) = Unit
            override fun onDone(utteranceId: String?) = finished(utteranceId, true)
            @Deprecated("Deprecated in Java")
            override fun onError(utteranceId: String?) = finished(utteranceId, false)
            override fun onStop(utteranceId: String?, interrupted: Boolean) = finished(utteranceId, false)
        })
    }

    private fun finished(id: String?, ok: Boolean) {
        handler.post { id?.let { callbacks.remove(it) }?.invoke(ok) }
    }

    private fun whenReady(work: () -> Unit) {
        when {
            ready -> work()
            failed -> Unit
            else -> pending += work
        }
    }

    /** Speaks [text]; [done] runs when it finished or was stopped. */
    fun speak(text: String, done: (Boolean) -> Unit) {
        whenReady {
            val id = UUID.randomUUID().toString()
            callbacks[id] = done
            if (tts.speak(text, TextToSpeech.QUEUE_FLUSH, Bundle(), id) != TextToSpeech.SUCCESS) {
                callbacks.remove(id)
                done(false)
            }
        }
        if (failed) done(false)
    }

    /** Renders [text] to [file]; [done] gets the duration, or null on failure. */
    fun render(text: String, file: File, done: (Long?) -> Unit) {
        whenReady {
            val id = UUID.randomUUID().toString()
            callbacks[id] = { ok ->
                val ms = if (ok) VoiceFiles.durationMs(file) else 0L
                done(if (ms > 0) ms else null)
            }
            if (tts.synthesizeToFile(text, Bundle(), file, id) != TextToSpeech.SUCCESS) {
                callbacks.remove(id)
                done(null)
            }
        }
        if (failed) done(null)
    }

    fun stop() {
        if (ready) tts.stop()
    }

    val isSpeaking: Boolean get() = ready && tts.isSpeaking

    fun shutdown() {
        tts.shutdown()
        callbacks.clear()
    }
}

/**
 * Hold-to-talk voice messages (ios/App/Voice.swift's VoiceRecorder): records
 * while the recognizer transcribes, so the transcript is ready when the
 * finger lifts. Segments the recognizer ends on a pause are kept.
 */
class VoiceRecorder(private val context: Context, private val hub: VoiceHub) {
    enum class State { IDLE, RECORDING, FINISHING }

    var state by mutableStateOf(State.IDLE)
        private set
    var elapsed by mutableFloatStateOf(0f)
        private set
    /** Last outcome to show briefly ("too short", permission…). */
    var notice by mutableStateOf<String?>(null)

    /** Called when the time limit ends a recording without a release. */
    var onAutoFinish: ((VoiceClip?) -> Unit)? = null

    private val stream = SpeechStream(context)
    private val handler = Handler(Looper.getMainLooper())
    private var committed = ""
    private var file: File? = null
    private var started = 0L

    init {
        stream.onSegmentEnd = { committed += it }
        stream.onError = { notice = "识别出错：$it" }
    }

    fun begin() {
        if (state != State.IDLE) return
        notice = null
        committed = ""
        elapsed = 0f
        hub.beginVoice()
        val target = VoiceFiles.newFile(context)
        if (!stream.start(recordTo = target)) {
            notice = "系统没有可用的语音识别服务"
            hub.endVoice()
            return
        }
        file = target
        started = SystemClock.elapsedRealtime()
        state = State.RECORDING
        tick()
    }

    private fun tick() {
        if (state != State.RECORDING) return
        elapsed = (SystemClock.elapsedRealtime() - started) / 1000f
        if (elapsed >= MAX_SECONDS) {
            end(send = true) { onAutoFinish?.invoke(it) }
            return
        }
        handler.postDelayed(::tick, 100)
    }

    /**
     * Ends the recording; [done] gets the clip to send, or null when
     * cancelled, too short or nothing was understood (the audio is deleted).
     */
    fun end(send: Boolean, done: (VoiceClip?) -> Unit) {
        if (state != State.RECORDING) { done(null); return }
        state = State.FINISHING
        handler.removeCallbacksAndMessages(null)
        val durationMs = SystemClock.elapsedRealtime() - started
        if (!send || durationMs < MIN_SECONDS * 1000) {
            stream.stop()
            if (send) notice = "说话时间太短"
            discard()
            done(null)
            return
        }
        stream.finish { tail ->
            val transcript = (committed + tail).trim()
            val audio = file
            file = null
            reset()
            if (transcript.isEmpty() || audio == null) {
                notice = "没听清，请再说一次"
                audio?.delete()
                done(null)
                return@finish
            }
            done(VoiceClip(audio.absolutePath, minOf(durationMs, (MAX_SECONDS * 1000).toLong()), transcript))
        }
    }

    private fun discard() {
        file?.delete()
        file = null
        reset()
    }

    private fun reset() {
        handler.removeCallbacksAndMessages(null)
        stream.stop()
        if (state != State.IDLE) {
            state = State.IDLE
            hub.endVoice()
        }
    }

    companion object {
        const val MAX_SECONDS = 60f
        const val MIN_SECONDS = 0.8f
    }
}

/**
 * A hands-free conversation with the agent (ios/App/Voice.swift's
 * VoiceCall): each utterance the recognizer ends goes to the agent, replies
 * are spoken, and both sides land in the chat as voice messages.
 *
 * Half duplex: the system recognizer has no echo cancellation, so the
 * microphone pauses while a reply plays; [interrupt] cuts a reply short.
 */
class VoiceCall(private val context: Context, private val hub: VoiceHub) {
    sealed class Phase(val label: String) {
        object Connecting : Phase("连接中…")
        object Listening : Phase("请说话")
        object Thinking : Phase("思考中…")
        object Speaking : Phase("正在回答，点“打断”可插话")
        class Ended(reason: String?) : Phase(reason ?: "通话已结束")
    }

    var phase by mutableStateOf<Phase>(Phase.Connecting)
        private set
    var heard by mutableStateOf("")
        private set
    var reply by mutableStateOf("")
        private set
    var muted by mutableStateOf(false)
        private set

    private val stream = SpeechStream(context)
    private val speaker = Speaker(context)
    /** Renders replies to files for the chat; never plays. */
    private val renderer = Speaker(context)
    private var session: AgentSession? = null
    private var recording: File? = null
    private var recordingSince = 0L
    private var pendingEvent = 0L
    private var active = false

    init {
        stream.onTranscript = { if (active && !muted) heard = it }
        stream.onSegmentEnd = { utteranceEnded(it) }
    }

    fun start(session: AgentSession) {
        if (active) return
        active = true
        this.session = session
        hub.beginVoice()
        session.onResponse = { response(it) }
        session.onApprovalRequest = { call -> if (active) speak("需要你确认：执行 ${call.toolName}。请说允许或拒绝。") }
        phase = Phase.Connecting
        if (!listen()) {
            hangUp("系统没有可用的语音识别服务")
            return
        }
        phase = Phase.Listening
    }

    fun hangUp(reason: String? = null) {
        if (!active) return
        active = false
        stream.stop()
        recording?.delete()
        recording = null
        speaker.stop()
        if (phase == Phase.Thinking) session?.cancelTurn()
        session?.onResponse = null
        session?.onApprovalRequest = null
        hub.endVoice()
        phase = Phase.Ended(reason)
    }

    fun release() {
        hangUp()
        speaker.shutdown()
        renderer.shutdown()
    }

    fun toggleMute() {
        muted = !muted
        heard = ""
        if (muted) {
            stream.stop()
            recording?.delete()
            recording = null
        } else if (phase == Phase.Listening || phase == Phase.Thinking) {
            listen()
        }
    }

    /** Stops the reply being spoken and listens again. */
    fun interrupt() {
        if (phase != Phase.Speaking) return
        speaker.stop()
        finishedSpeaking()
    }

    private fun listen(): Boolean {
        if (muted) return true
        val file = VoiceFiles.newFile(context)
        if (!stream.isRunning) {
            if (!stream.start(recordTo = file)) return false
        } else {
            stream.rotateRecording(file)?.first?.delete()
        }
        recording = file
        recordingSince = SystemClock.elapsedRealtime()
        return true
    }

    /** Closes the current recording as a clip and keeps recording. */
    private fun takeRecording(): Pair<File, Long>? {
        val next = VoiceFiles.newFile(context)
        val since = recordingSince
        val taken = stream.rotateRecording(next) ?: return null
        recording = next
        recordingSince = SystemClock.elapsedRealtime()
        // Engines that report no audio leave an empty file: use the wall clock.
        val ms = if (taken.second > 0) taken.second else SystemClock.elapsedRealtime() - since
        return taken.first to ms
    }

    private fun utteranceEnded(text: String) {
        heard = ""
        val taken = takeRecording()
        val session = session
        if (!active || muted || session == null || text.isBlank() || taken == null) {
            taken?.first?.delete()
            return
        }
        if (session.hasPendingApproval) {
            val words = SpeechStream.normalize(text)
            when {
                DENY.any { words.contains(it) } -> session.resolveApproval(false)
                ALLOW.any { words.contains(it) } -> session.resolveApproval(true)
                else -> speak("请说“允许”或“拒绝”。")
            }
            taken.first.delete()
            return
        }
        if (phase != Phase.Listening) {
            taken.first.delete()
            return
        }
        // Recorded in the chat as a voice message; the agent gets the text.
        val eventId = session.send(VoiceClip(taken.first.absolutePath, taken.second, text.trim()))
        if (eventId != 0L) {
            pendingEvent = eventId
            reply = ""
            phase = Phase.Thinking
        } else {
            speak("发送失败，请再说一次。")
        }
    }

    private fun response(message: ChatMessage) {
        if (!active || message.eventId != pendingEvent) return
        reply = message.text
        speak(if (message.role == ChatMessage.Role.ERROR) "出错了：${message.text}" else message.text)
        if (message.role == ChatMessage.Role.AGENT) record(message)
    }

    /** Renders the reply to a file and attaches it to the chat message. */
    private fun record(message: ChatMessage) {
        val file = VoiceFiles.newFile(context)
        renderer.render(message.text, file) { ms ->
            if (ms == null || session?.attachVoice(VoiceClip(file.absolutePath, ms, message.text), message.id) != true) {
                file.delete()
            }
        }
    }

    private fun speak(text: String) {
        // Half duplex: no microphone while the reply plays.
        stream.stop()
        recording?.delete()
        recording = null
        phase = Phase.Speaking
        speaker.speak(text) { if (phase == Phase.Speaking) finishedSpeaking() }
    }

    private fun finishedSpeaking() {
        if (!active) return
        // Waiting on an approval keeps the turn open; otherwise listen.
        val s = session
        phase = if (s?.hasPendingApproval == true || s?.isBusy == true) Phase.Thinking else Phase.Listening
        heard = ""
        if (!listen()) hangUp("无法重新打开麦克风")
    }

    companion object {
        private val ALLOW = listOf("允许", "同意", "可以", "确认", "好的")
        private val DENY = listOf("拒绝", "不要", "不行", "不可以", "取消", "不同意")
    }
}

/** Listens for a spoken wake phrase while the app is in the foreground. */
class WakeWordListener(context: Context) {
    sealed class Status(val label: String) {
        object Off : Status("未开启")
        object Listening : Status("监听中")
        object Paused : Status("语音输入或通话中，已暂停")
        class Unavailable(reason: String) : Status(reason)
    }

    var status by mutableStateOf<Status>(Status.Off)
        private set

    private val stream = SpeechStream(context)
    private var phrase = ""
    private var onDetect: (() -> Unit)? = null
    private var lastFired = 0L

    init {
        stream.onTranscript = { heard(it) }
        stream.onSegmentEnd = { heard(it) }
        stream.onError = { if (it == "没有麦克风权限") status = Status.Unavailable(it) }
    }

    fun start(phrase: String, onDetect: () -> Unit) {
        val normalized = SpeechStream.normalize(phrase)
        this.onDetect = onDetect
        if (normalized.isEmpty()) {
            stop()
            status = Status.Unavailable("唤醒词为空")
            return
        }
        val changed = normalized != this.phrase
        this.phrase = normalized
        if (stream.isRunning) {
            if (changed) stream.restartSegment()
            return
        }
        status = if (stream.start()) Status.Listening else Status.Unavailable("系统没有可用的语音识别服务")
    }

    /** Releases the microphone; [paused] records that a voice feature holds it. */
    fun stop(paused: Boolean = false) {
        stream.stop()
        status = if (paused) Status.Paused else Status.Off
    }

    private fun heard(text: String) {
        if (!SpeechStream.normalize(text).contains(phrase)) return
        val now = SystemClock.elapsedRealtime()
        if (now - lastFired < 2000) return
        lastFired = now
        onDetect?.invoke()
        // Start over so the same words do not match again.
        stream.restartSegment()
    }
}

/**
 * The microphone has one user at a time: dictation and calls take it from
 * the wake word listener, which resumes when they end and the app is in
 * front (ios/App/AgentSession.swift's voiceUsers / updateTriggers).
 */
class VoiceHub(context: Context) {
    val wake = WakeWordListener(context)
    var voiceUsers by mutableIntStateOf(0)
        private set

    private var foreground = false
    private var wakeEnabled = false
    private var wakePhrase = ""
    private var onWake: (() -> Unit)? = null

    fun configure(enabled: Boolean, phrase: String, onWake: () -> Unit) {
        wakeEnabled = enabled
        wakePhrase = phrase
        this.onWake = onWake
        update()
    }

    fun setForeground(value: Boolean) {
        foreground = value
        update()
    }

    fun beginVoice() {
        voiceUsers++
        update()
    }

    fun endVoice() {
        voiceUsers = maxOf(0, voiceUsers - 1)
        update()
    }

    private fun update() {
        when {
            voiceUsers > 0 -> wake.stop(paused = wakeEnabled)
            foreground && wakeEnabled -> wake.start(wakePhrase) { onWake?.invoke() }
            else -> wake.stop()
        }
    }
}
