package com.wanyi.agent.nav

import android.app.Activity
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.service.notification.StatusBarNotification
import android.util.Log
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.core.content.ContextCompat
import com.k2fsa.sherpa.onnx.EndpointConfig
import com.k2fsa.sherpa.onnx.EndpointRule
import com.k2fsa.sherpa.onnx.FeatureConfig
import com.k2fsa.sherpa.onnx.OnlineModelConfig
import com.k2fsa.sherpa.onnx.OnlineRecognizer
import com.k2fsa.sherpa.onnx.OnlineRecognizerConfig
import com.k2fsa.sherpa.onnx.OnlineZipformer2CtcModelConfig
import com.wanyi.agent.MainActivity

private const val TAG = "WanyiNav"

/** Map apps whose spoken guidance can be followed. */
object MapApps {
    val KNOWN = linkedMapOf(
        "com.autonavi.minimap" to "高德地图",
        "com.baidu.BaiduMap" to "百度地图",
        "com.tencent.map" to "腾讯地图",
        "com.google.android.apps.maps" to "Google 地图",
    )

    fun label(pkg: String?): String = pkg?.let { KNOWN[it] ?: it } ?: ""

    /** uids of the installed ones, for the playback capture filter. */
    fun installedUids(context: Context): List<Int> = KNOWN.keys.mapNotNull {
        try {
            context.packageManager.getApplicationInfo(it, 0).uid
        } catch (_: PackageManager.NameNotFoundException) {
            null
        }
    }
}

/**
 * Which map app is navigating, from its ongoing navigation notification
 * (fed by NotificationSource). Map apps' notifications say only that guidance
 * is running (高德: "高德地图持续为您导航", with a navigating flag), not the
 * turns, so the turns come from the voice; this tells when guidance starts and
 * ends and, with several map apps installed, which one is guiding.
 */
object NavigationWatch {
    /** Package of the map app guiding now, or null. */
    var navigating by mutableStateOf<String?>(null)
        private set
    /** Called on the main thread when [navigating] changes. */
    var onChange: ((String?) -> Unit)? = null

    private val handler = Handler(Looper.getMainLooper())
    private val active = mutableSetOf<String>()

    fun posted(sbn: StatusBarNotification) {
        if (!isNavigation(sbn)) return
        handler.post {
            active += sbn.packageName
            if (navigating != sbn.packageName) { navigating = sbn.packageName; onChange?.invoke(navigating) }
        }
    }

    fun removed(sbn: StatusBarNotification) {
        if (!isNavigation(sbn)) return
        handler.post {
            active -= sbn.packageName
            if (navigating == sbn.packageName) { navigating = active.firstOrNull(); onChange?.invoke(navigating) }
        }
    }

    private fun isNavigation(sbn: StatusBarNotification): Boolean {
        val n = sbn.notification ?: return false
        if (sbn.packageName !in MapApps.KNOWN) return false
        return n.category == Notification.CATEGORY_NAVIGATION ||
            n.extras.getBoolean("${sbn.packageName}.navigating", false) ||
            n.channelId == "ROUTE_CHANNEL_ID"
    }
}

/**
 * The map app's guidance as the glasses get it: prompts heard by
 * [NavCaptureService], parsed by [GuidanceParser], merged (a prompt may say
 * only the turn, or only the totals) and sent with [send]. The capture runs
 * on the user's consent (a screen-capture prompt, which Android requires for
 * hearing another app's audio) until they stop it.
 */
class NavGuidance(
    private val context: Context,
    /** turn, meters, street, remainMeters, remainSeconds, source, active → sent. */
    private val send: (Guidance, String, Boolean) -> Boolean,
) {
    var capturing by mutableStateOf(false)
        private set
    var lastPrompt by mutableStateOf("")
        private set
    var current by mutableStateOf<Guidance?>(null)
        private set
    var error by mutableStateOf<String?>(null)
        private set

    val modelAvailable: Boolean
        get() = try { context.assets.open("asr/model.int8.onnx").close(); true } catch (_: Exception) { false }

    init {
        NavCaptureService.listener = { text -> heard(text) }
        NavCaptureService.onState = { running, problem ->
            capturing = running
            error = problem
        }
    }

    /** The consent prompt; start [start] with its result. */
    fun consentIntent(): Intent =
        context.getSystemService(MediaProjectionManager::class.java).createScreenCaptureIntent()

    fun start(resultCode: Int, data: Intent) {
        if (resultCode != Activity.RESULT_OK) { error = "未允许录制地图 App 的声音"; return }
        error = null
        ContextCompat.startForegroundService(context, Intent(context, NavCaptureService::class.java)
            .putExtra(NavCaptureService.EXTRA_CODE, resultCode)
            .putExtra(NavCaptureService.EXTRA_DATA, data))
    }

    fun stop() {
        context.stopService(Intent(context, NavCaptureService::class.java))
        end()
    }

    /** Guidance ended (the map app's navigation notification went away). */
    fun end() {
        if (current != null) send(current ?: Guidance(), source(), false)
        current = null
    }

    private fun heard(text: String) {
        lastPrompt = text
        val parsed = GuidanceParser.parse(text)
        Log.d(TAG, "prompt chars=${text.length} turn=${parsed.turn} m=${parsed.meters}")
        if (parsed.isEmpty) return
        if (parsed.ended) {
            current = parsed
            send(parsed, source(), true)
            end()
            return
        }
        val before = current ?: Guidance()
        // A prompt with a new turn replaces the turn; totals stay until updated.
        val merged = Guidance(
            turn = parsed.turn.ifEmpty { before.turn },
            meters = if (parsed.turn.isNotEmpty() || parsed.meters >= 0) parsed.meters else before.meters,
            street = if (parsed.turn.isNotEmpty()) parsed.street else parsed.street.ifEmpty { before.street },
            remainMeters = if (parsed.remainMeters >= 0) parsed.remainMeters else before.remainMeters,
            remainSeconds = if (parsed.remainSeconds >= 0) parsed.remainSeconds else before.remainSeconds,
        )
        current = merged
        send(merged, source(), true)
    }

    private fun source(): String = when (NavigationWatch.navigating) {
        "com.autonavi.minimap" -> "amap"
        "com.baidu.BaiduMap" -> "baidu"
        "com.tencent.map" -> "tencent"
        null -> "voice"
        else -> NavigationWatch.navigating.orEmpty()
    }
}

/**
 * Hears the map apps' playback (AudioPlaybackCapture, only their uids) and
 * transcribes it on the device (sherpa-onnx, streaming zipformer CTC, model in
 * assets/asr). A media-projection foreground service, as Android requires for
 * capturing another app's audio. Each finished utterance goes to [listener]
 * on the main thread.
 */
class NavCaptureService : Service() {
    private var projection: MediaProjection? = null
    @Volatile private var running = false
    private var worker: Thread? = null
    private val main = Handler(Looper.getMainLooper())

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        startInForeground()
        if (running) return START_NOT_STICKY
        val code = intent?.getIntExtra(EXTRA_CODE, 0) ?: 0
        @Suppress("DEPRECATION")
        val data: Intent? = intent?.getParcelableExtra(EXTRA_DATA)
        if (data == null) { fail("缺少录制授权"); return START_NOT_STICKY }
        val manager = getSystemService(MediaProjectionManager::class.java)
        projection = try { manager.getMediaProjection(code, data) } catch (e: Exception) { null }
        val p = projection ?: run { fail("无法开始录制"); return START_NOT_STICKY }
        p.registerCallback(object : MediaProjection.Callback() {
            override fun onStop() { main.post { stopSelf() } }
        }, main)
        running = true
        worker = Thread({ captureLoop(p) }, "nav-voice").also { it.start() }
        main.post { onState?.invoke(true, null) }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        running = false
        worker?.join(1000)
        worker = null
        projection?.stop()
        projection = null
        onState?.invoke(false, null)
        super.onDestroy()
    }

    @android.annotation.SuppressLint("MissingPermission")  // RECORD_AUDIO is asked before starting
    private fun captureLoop(p: MediaProjection) {
        val uids = MapApps.installedUids(this)
        if (uids.isEmpty()) { fail("没有找到地图 App"); return }
        val recognizer = try {
            OnlineRecognizer(assets, config())
        } catch (e: Throwable) {
            Log.w(TAG, "recognizer", e)
            fail("语音识别模型加载失败")
            return
        }
        val capture = AudioPlaybackCaptureConfiguration.Builder(p).apply {
            uids.forEach { addMatchingUid(it) }
            addMatchingUsage(AudioAttributes.USAGE_MEDIA)
            addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
            addMatchingUsage(AudioAttributes.USAGE_GAME)
        }.build()
        val format = AudioFormat.Builder().setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setSampleRate(RATE).setChannelMask(AudioFormat.CHANNEL_IN_MONO).build()
        val record = try {
            AudioRecord.Builder().setAudioFormat(format).setAudioPlaybackCaptureConfig(capture)
                .setBufferSizeInBytes(RATE * 2).build()
        } catch (e: Exception) {
            Log.w(TAG, "AudioRecord", e)
            recognizer.release()
            fail("无法录制地图 App 的声音")
            return
        }
        val stream = recognizer.createStream("")
        val pcm = ShortArray(RATE / 10)  // 100 ms
        val samples = FloatArray(pcm.size)
        try {
            record.startRecording()
            Log.d(TAG, "capturing uids=$uids")
            while (running) {
                val n = record.read(pcm, 0, pcm.size)
                if (n <= 0) continue
                for (i in 0 until n) samples[i] = pcm[i] / 32768f
                stream.acceptWaveform(if (n == samples.size) samples else samples.copyOf(n), RATE)
                while (recognizer.isReady(stream)) recognizer.decode(stream)
                if (recognizer.isEndpoint(stream)) {
                    val text = recognizer.getResult(stream).text.trim()
                    recognizer.reset(stream)
                    if (text.isNotEmpty()) main.post { listener?.invoke(text) }
                }
            }
        } finally {
            record.stop()
            record.release()
            stream.release()
            recognizer.release()
        }
    }

    private fun config() = OnlineRecognizerConfig(
        featConfig = FeatureConfig(sampleRate = RATE, featureDim = 80),
        modelConfig = OnlineModelConfig(
            zipformer2Ctc = OnlineZipformer2CtcModelConfig(model = "asr/model.int8.onnx"),
            tokens = "asr/tokens.txt",
            numThreads = 2,
            provider = "cpu",
        ),
        // A prompt ends after 0.8 s of quiet; map prompts are short.
        endpointConfig = EndpointConfig(
            rule1 = EndpointRule(false, 2.0f, 0.0f),
            rule2 = EndpointRule(true, 0.8f, 0.0f),
            rule3 = EndpointRule(false, 0.0f, 20.0f),
        ),
        enableEndpoint = true,
    )

    private fun fail(problem: String) {
        running = false
        main.post {
            onState?.invoke(false, problem)
            stopSelf()
        }
    }

    private fun startInForeground() {
        val manager = getSystemService(NotificationManager::class.java)
        manager.createNotificationChannel(NotificationChannel(CHANNEL, "地图导航同步", NotificationManager.IMPORTANCE_LOW))
        val open = PendingIntent.getActivity(this, 0,
            Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP), PendingIntent.FLAG_IMMUTABLE)
        val notification = Notification.Builder(this, CHANNEL)
            .setContentTitle("正在同步地图导航到眼镜")
            .setContentText("只收听地图 App 的语音播报，在本机识别")
            .setSmallIcon(android.R.drawable.ic_menu_directions)
            .setContentIntent(open)
            .setOngoing(true)
            .build()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION)
        } else {
            startForeground(ID, notification)
        }
    }

    companion object {
        const val EXTRA_CODE = "code"
        const val EXTRA_DATA = "data"
        private const val CHANNEL = "nav_voice"
        private const val ID = 2
        private const val RATE = 16000

        /** Finished utterances, on the main thread. */
        var listener: ((String) -> Unit)? = null
        /** Running, and the problem that stopped it (null when none). */
        var onState: ((Boolean, String?) -> Unit)? = null
    }
}
