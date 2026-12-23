package com.wanyi.agent

import android.Manifest
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.widget.Toast
import androidx.compose.material.icons.filled.Mic
import androidx.compose.material.icons.outlined.Phone
import androidx.compose.runtime.DisposableEffect
import androidx.core.content.ContextCompat
import com.wanyi.agent.ui.HoldToTalkButton
import com.wanyi.agent.ui.NotifySettingsScreen
import com.wanyi.agent.ui.RecordingHud
import com.wanyi.agent.ui.RunSettingsScreen
import com.wanyi.agent.ui.VoiceCallScreen
import com.wanyi.agent.voice.VoiceCall
import com.wanyi.agent.voice.VoiceRecorder
import com.wanyi.agent.voice.WakeWordListener
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.ImageDecoder
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.SystemClock
import android.util.Base64
import androidx.activity.ComponentActivity
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.PickVisualMediaRequest
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.viewModels
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.ListAlt
import androidx.compose.material.icons.outlined.MonitorHeart
import androidx.compose.material.icons.outlined.Settings
import androidx.compose.material3.CenterAlignedTopAppBar
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.core.content.FileProvider
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.wanyi.agent.ui.ApprovalCard
import com.wanyi.agent.ui.ComposerBar
import com.wanyi.agent.ui.DestructiveRed
import com.wanyi.agent.ui.EyeglassesIcon
import com.wanyi.agent.ui.GlassesSettingsScreen
import com.wanyi.agent.ui.MessageRow
import com.wanyi.agent.ui.SensorSettingsScreen
import com.wanyi.agent.ui.SettingsScreen
import com.wanyi.agent.ui.TasksScreen
import com.wanyi.agent.ui.TraceScreen
import com.wanyi.agent.ui.label
import com.wanyi.agent.ui.symbolColor
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.ByteArrayOutputStream
import java.io.File
import kotlin.math.max
import kotlin.math.roundToInt
import kotlin.math.sqrt

class MainActivity : ComponentActivity() {
    private val settings: AppSettings by lazy { AppSettings(applicationContext) }

    private val session: AgentSession by viewModels {
        object : ViewModelProvider.Factory {
            @Suppress("UNCHECKED_CAST")
            override fun <T : ViewModel> create(modelClass: Class<T>): T =
                AgentSession(settings.configuration(applicationContext), settings.sensorRules()) as T
        }
    }

    private val services: PhoneServices by viewModels {
        object : ViewModelProvider.Factory {
            @Suppress("UNCHECKED_CAST")
            override fun <T : ViewModel> create(modelClass: Class<T>): T =
                PhoneServices(applicationContext, session, settings) as T
        }
    }

    private val shake by lazy {
        ShakeDetector(getSystemService(Context.SENSOR_SERVICE) as SensorManager) {
            // ios/App/AgentSession.swift handleShake: a gesture sensor event.
            session.sendSensor(AgentEngine.Sensor.GESTURE, "摇一摇")
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        setContent {
            AgentTheme {
                AgentApp(
                    session = session,
                    services = services,
                    settings = settings,
                    restart = {
                        session.restart(settings.configuration(applicationContext), settings.sensorRules())
                        services.applySettings()
                    },
                    onSensorSettingsChanged = {
                        session.updateSensorRules(settings.sensorRules())
                        services.applySettings()
                        updateShake()
                    },
                    onLeaveApp = { moveTaskToBack(true) },
                )
            }
        }
    }

    override fun onResume() {
        super.onResume()
        updateShake()
        // Listen for the wake word only while the app is in front.
        services.setForeground(true)
    }

    override fun onPause() {
        shake.stop()
        services.setForeground(false)
        super.onPause()
    }

    /** Listen for shakes only while the app is in front and the switch is on. */
    private fun updateShake() {
        if (settings.shakeEnabled && lifecycle.currentState.isAtLeast(androidx.lifecycle.Lifecycle.State.RESUMED)) {
            shake.start()
        } else {
            shake.stop()
        }
    }
}

/** iOS system blue as the accent; light or dark with the system, as on iOS. */
@Composable
private fun AgentTheme(content: @Composable () -> Unit) {
    val scheme = if (isSystemInDarkTheme()) {
        darkColorScheme(primary = Color(0xFF0A84FF), onPrimary = Color.White, error = DestructiveRed)
    } else {
        lightColorScheme(primary = Color(0xFF007AFF), onPrimary = Color.White, error = DestructiveRed)
    }
    MaterialTheme(colorScheme = scheme, content = content)
}

/** The pages iOS presents as sheets or pushes, kept as a back stack. */
private enum class Page { CHAT, TASKS, SETTINGS, TRACE, GLASSES, SENSORS, CALL, RUN, NOTIFY }

@Composable
private fun AgentApp(
    session: AgentSession,
    services: PhoneServices,
    settings: AppSettings,
    restart: () -> Unit,
    onSensorSettingsChanged: () -> Unit,
    onLeaveApp: () -> Unit,
) {
    val stack = remember { mutableStateListOf(Page.CHAT) }
    var showTrace by remember { mutableStateOf(settings.showTrace) }
    val permissions = rememberPermissionAsker()
    fun push(page: Page) {
        if (page == Page.CALL) {
            // A call takes the microphone and the speaker.
            services.player.stop()
            services.recorder.end(send = false) {}
        }
        stack.add(page)
    }
    fun pop() { if (stack.size > 1) stack.removeAt(stack.lastIndex) }
    BackHandler(enabled = stack.size > 1) { pop() }
    // A run keeps going in the background; back at the chat leaves the app
    // instead of finishing it (which would end the run).
    BackHandler(enabled = stack.size == 1 && services.workout.phase != WorkoutStore.Phase.IDLE) { onLeaveApp() }
    val approval by session.pendingApproval.collectAsStateWithLifecycle()
    val backend by session.backend.collectAsStateWithLifecycle()
    val navConsent = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        val data = result.data
        if (data != null) services.nav.start(result.resultCode, data) else services.nav.start(result.resultCode, Intent())
    }

    val messages by session.messages.collectAsStateWithLifecycle()
    val tasks by session.tasks.collectAsStateWithLifecycle()
    val link by session.link.collectAsStateWithLifecycle()
    val battery by session.glassesBattery.collectAsStateWithLifecycle()
    val router by session.router.collectAsStateWithLifecycle()
    val trace by session.trace.collectAsStateWithLifecycle()

    // Every page of the stack stays composed, the top one drawn over the rest,
    // so unsaved edits (the chat draft, the settings form) survive a push.
    Box(Modifier.fillMaxSize()) {
        stack.forEach { page ->
            key(page) {
                when (page) {
                    Page.CHAT -> ChatScreen(
                        session = session,
                        services = services,
                        settings = settings,
                        showTrace = showTrace,
                        withMicrophone = { then -> permissions.ask(MICROPHONE, "需要麦克风权限才能语音输入", then) },
                        onOpen = { page ->
                            if (page == Page.CALL) {
                                permissions.ask(MICROPHONE, "需要麦克风权限才能语音通话") { push(page) }
                            } else {
                                push(page)
                            }
                        },
                    )
                    Page.TASKS -> TasksScreen(
                        tasks = tasks,
                        router = router,
                        onRefresh = session::refreshTasks,
                        onErase = { session.eraseTask(it.taskId) },
                        onDone = ::pop,
                    )
                    Page.SETTINGS -> SettingsScreen(
                        settings = settings,
                        router = router,
                        link = link,
                        showTrace = showTrace,
                        onShowTraceChange = { showTrace = it; settings.showTrace = it },
                        onClearConversation = session::clearConversation,
                        onOpenGlasses = { push(Page.GLASSES) },
                        onOpenSensors = { push(Page.SENSORS) },
                        onCancel = ::pop,
                        onSaved = { changed ->
                            if (changed) restart()
                            pop()
                        },
                    )
                    Page.TRACE -> TraceScreen(trace, onDone = ::pop)
                    Page.GLASSES -> GlassesSettingsScreen(
                        settings = settings,
                        link = link,
                        battery = battery,
                        onApply = restart,
                        onPair = session::pairGlasses,
                        onTestSensor = session::sendSensorToGlasses,
                        onForget = session::forgetGlasses,
                        onOpenRun = { push(Page.RUN) },
                        onOpenNotify = { push(Page.NOTIFY) },
                        discovered = services.discovery.found,
                        onBack = ::pop,
                    )
                    Page.SENSORS -> SensorSettingsScreen(
                        settings = settings,
                        messages = messages,
                        onChanged = onSensorSettingsChanged,
                        onTest = session::sendSensor,
                        wakeStatus = services.hub.wake.status.label,
                        wakeListening = services.hub.wake.status == WakeWordListener.Status.Listening,
                        withMicrophone = { then -> permissions.ask(MICROPHONE, "需要麦克风权限才能监听唤醒词", then) },
                        onBack = ::pop,
                    )
                    Page.CALL -> {
                        val context = LocalContext.current
                        val call = remember { VoiceCall(context.applicationContext, services.hub) }
                        DisposableEffect(call) {
                            call.start(session)
                            onDispose { call.release() }
                        }
                        VoiceCallScreen(call, backend, approval, session::resolveApproval, onClose = ::pop)
                    }
                    Page.RUN -> RunSettingsScreen(
                        store = services.workout,
                        nav = services.nav,
                        glassesConnected = link?.state == AgentEngine.LinkState.CONNECTED,
                        withPermissions = { then ->
                            permissions.ask(WorkoutStore.PERMISSIONS, "需要定位权限才能记录距离和配速", then)
                        },
                        onStartNavSync = {
                            // Capturing playback needs RECORD_AUDIO, then the system's capture consent.
                            permissions.ask(NAV_CAPTURE, "需要麦克风权限才能收听地图 App 的语音播报") {
                                navConsent.launch(services.nav.consentIntent())
                            }
                        },
                        onBack = ::pop,
                    )
                    Page.NOTIFY -> NotifySettingsScreen(services.notify, onBack = ::pop)
                }
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun ChatScreen(
    session: AgentSession,
    services: PhoneServices,
    settings: AppSettings,
    showTrace: Boolean,
    withMicrophone: (then: () -> Unit) -> Unit,
    onOpen: (Page) -> Unit,
) {
    val recorder = services.recorder
    val player = services.player
    var voiceMode by remember { mutableStateOf(settings.composerVoiceMode) }
    var holding by remember { mutableStateOf(false) }
    var cancelArmed by remember { mutableStateOf(false) }
    // The time limit ends a recording without a release.
    LaunchedEffect(recorder) {
        recorder.onAutoFinish = { clip ->
            holding = false
            cancelArmed = false
            clip?.let { session.send(it) }
        }
    }
    val messages by session.messages.collectAsStateWithLifecycle()
    val state by session.state.collectAsStateWithLifecycle()
    val approval by session.pendingApproval.collectAsStateWithLifecycle()
    val link by session.link.collectAsStateWithLifecycle()
    val backend by session.backend.collectAsStateWithLifecycle()
    val route by session.route.collectAsStateWithLifecycle()
    val resumeTask by session.resumeTask.collectAsStateWithLifecycle()

    var draft by remember { mutableStateOf("") }
    var important by remember { mutableStateOf(false) }
    var searchArchive by remember { mutableStateOf(false) }
    var toGlasses by remember { mutableStateOf(false) }
    var images by remember { mutableStateOf<List<EncodedImage>>(emptyList()) }

    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val listState = rememberLazyListState()
    LaunchedEffect(messages.size) {
        if (messages.isNotEmpty()) listState.animateScrollToItem(messages.lastIndex)
    }
    // The link carries text only; leave "发给眼镜" when the glasses go away.
    LaunchedEffect(link?.state) {
        if (link?.state != AgentEngine.LinkState.CONNECTED) toGlasses = false
    }

    fun attach(load: () -> List<EncodedImage>) {
        scope.launch {
            val loaded = withContext(Dispatchers.Default) { load() }
            if (loaded.isEmpty()) return@launch
            images = (images + loaded).take(Composer.MAX_IMAGES)
        }
    }

    val photoPicker = rememberLauncherForActivityResult(
        ActivityResultContracts.PickMultipleVisualMedia(Composer.MAX_IMAGES),
    ) { uris ->
        val room = Composer.MAX_IMAGES - images.size
        attach { uris.take(room).mapNotNull { ImageEncoding.encode(context, it) } }
    }
    var cameraFile by remember { mutableStateOf<File?>(null) }
    val camera = rememberLauncherForActivityResult(ActivityResultContracts.TakePicture()) { saved ->
        val file = cameraFile ?: return@rememberLauncherForActivityResult
        cameraFile = null
        attach {
            val image = if (saved) ImageEncoding.encode(context, Uri.fromFile(file)) else null
            file.delete()
            listOfNotNull(image)
        }
    }

    fun send() {
        if (toGlasses) {
            if (images.isNotEmpty()) return  // The link carries text only.
            if (session.sendToGlasses(draft)) draft = ""
            return
        }
        if (session.send(draft, images, important, searchArchive) != 0L) {
            draft = ""
            images = emptyList()
            important = false
            searchArchive = false
        }
    }

    Scaffold(
        // The composer pads itself for the keyboard and navigation bar.
        contentWindowInsets = WindowInsets(0, 0, 0, 0),
        topBar = {
            CenterAlignedTopAppBar(
                navigationIcon = {
                    IconButton(onClick = { onOpen(Page.TASKS) }) {
                        Icon(Icons.AutoMirrored.Outlined.ListAlt, contentDescription = "任务")
                    }
                },
                title = {
                    Column(horizontalAlignment = Alignment.CenterHorizontally) {
                        Text("Agent", style = MaterialTheme.typography.titleMedium.copy(fontWeight = FontWeight.SemiBold))
                        if (backend.isNotEmpty()) {
                            Text(backend, style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant, maxLines = 1)
                        }
                    }
                },
                actions = {
                    if (services.hub.wake.status == WakeWordListener.Status.Listening) {
                        // Visible whenever the microphone is in use.
                        Icon(Icons.Filled.Mic, contentDescription = "正在监听唤醒词", tint = DestructiveRed,
                            modifier = Modifier.padding(horizontal = 4.dp).size(20.dp))
                    }
                    link?.let { status ->
                        IconButton(onClick = { onOpen(Page.GLASSES) }) {
                            Icon(EyeglassesIcon, contentDescription = "AI 眼镜：${status.state.label}",
                                tint = status.state.symbolColor)
                        }
                    }
                    IconButton(onClick = { onOpen(Page.CALL) }) {
                        Icon(Icons.Outlined.Phone, contentDescription = "语音通话")
                    }
                    if (showTrace) {
                        IconButton(onClick = { onOpen(Page.TRACE) }) {
                            Icon(Icons.Outlined.MonitorHeart, contentDescription = "Trace")
                        }
                    }
                    IconButton(onClick = { onOpen(Page.SETTINGS) }) {
                        Icon(Icons.Outlined.Settings, contentDescription = "设置")
                    }
                },
            )
        },
    ) { padding ->
        Box(Modifier.padding(padding).fillMaxSize()) {
        Column(Modifier.fillMaxSize()) {
            LazyColumn(
                state = listState,
                modifier = Modifier.weight(1f).fillMaxWidth(),
                contentPadding = PaddingValues(16.dp),
                verticalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                items(messages, key = { it.id }) { message ->
                    MessageRow(
                        message,
                        taskTitle = session::title,
                        onOverrideRoute = session::overrideNextRoute,
                        playingVoice = player.playing,
                        onPlayVoice = player::toggle,
                        onToggleTranscript = session::toggleTranscript,
                    )
                }
                if (state != AgentEngine.State.IDLE) {
                    item(key = "status") { StatusRow(state, onStop = session::cancelTurn) }
                }
            }

            AnimatedVisibility(
                visible = approval != null,
                enter = slideInVertically { it } + fadeIn(),
                exit = slideOutVertically { it } + fadeOut(),
            ) {
                approval?.let { pending ->
                    ApprovalCard(
                        toolName = pending.toolName,
                        arguments = pending.arguments,
                        onApprove = { session.resolveApproval(true) },
                        onDeny = { session.resolveApproval(false) },
                        modifier = Modifier.padding(start = 16.dp, end = 16.dp, bottom = 8.dp),
                    )
                }
            }

            val banner = resumeTask?.let { "下一条消息发到任务 #${it.taskId} ${it.title}" }
                ?: if (route == AgentEngine.Route.NEW_TASK) "下一条消息开启新任务" else null
            ComposerBar(
                draft = draft,
                onDraftChange = { draft = it },
                images = images.map { it.jpeg },
                onRemoveImage = { index -> images = images.filterIndexed { i, _ -> i != index } },
                onPickPhotos = {
                    photoPicker.launch(PickVisualMediaRequest(ActivityResultContracts.PickVisualMedia.ImageOnly))
                },
                onTakePhoto = {
                    val file = File(context.cacheDir, "camera/${System.currentTimeMillis()}.jpg")
                    file.parentFile?.mkdirs()
                    cameraFile = file
                    val uri = FileProvider.getUriForFile(context, "${context.packageName}.files", file)
                    try {
                        camera.launch(uri)
                    } catch (_: android.content.ActivityNotFoundException) {
                        cameraFile = null
                    }
                },
                important = important,
                onImportantChange = { important = it },
                searchArchive = searchArchive,
                onSearchArchiveChange = { searchArchive = it },
                toGlasses = toGlasses,
                onToGlassesChange = { toGlasses = it },
                linkOn = link != null,
                glassesConnected = link?.state == AgentEngine.LinkState.CONNECTED,
                routeBanner = banner,
                onClearRoute = session::clearRouteOverride,
                onSend = ::send,
                voiceMode = voiceMode,
                onToggleVoiceMode = {
                    val next = !voiceMode
                    val apply = { voiceMode = next; settings.composerVoiceMode = next }
                    if (next) withMicrophone(apply) else apply()
                },
                holdToTalk = { modifier ->
                    HoldToTalkButton(
                        holding = holding,
                        cancelArmed = cancelArmed,
                        onPress = {
                            holding = true
                            player.stop()
                            recorder.begin()
                            if (recorder.state == VoiceRecorder.State.IDLE) holding = false
                        },
                        onCancelArmed = { cancelArmed = it },
                        onRelease = { cancel ->
                            holding = false
                            cancelArmed = false
                            recorder.end(send = !cancel) { clip -> clip?.let { session.send(it) } }
                        },
                        modifier = modifier,
                    )
                },
                voiceNotice = recorder.notice,
            )
        }
        if (holding || recorder.state == VoiceRecorder.State.RECORDING) RecordingHud(recorder, cancelArmed)
        }
    }
}

private val MICROPHONE = arrayOf(Manifest.permission.RECORD_AUDIO)

/** Hearing a map app: the microphone permission, and notifications for the service. */
private val NAV_CAPTURE: Array<String> = buildList {
    add(Manifest.permission.RECORD_AUDIO)
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) add(Manifest.permission.POST_NOTIFICATIONS)
}.toTypedArray()

/** Runs an action once its runtime permissions are granted. */
private class PermissionAsker(private val request: (Array<String>, String, () -> Unit) -> Unit) {
    /** [reason] is shown when the first (required) permission is refused. */
    fun ask(permissions: Array<String>, reason: String, then: () -> Unit) = request(permissions, reason, then)
}

@Composable
private fun rememberPermissionAsker(): PermissionAsker {
    val context = LocalContext.current
    var pending by remember { mutableStateOf<Pair<String, () -> Unit>?>(null) }
    var required by remember { mutableStateOf("") }
    val launcher = rememberLauncherForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) { result ->
        val (reason, then) = pending ?: return@rememberLauncherForActivityResult
        pending = null
        if (result[required] == true || granted(context, required)) then()
        else Toast.makeText(context, reason, Toast.LENGTH_LONG).show()
    }
    return remember(launcher) {
        PermissionAsker { permissions, reason, then ->
            if (permissions.all { granted(context, it) }) {
                then()
            } else {
                required = permissions.first()
                pending = reason to then
                launcher.launch(permissions)
            }
        }
    }
}

private fun granted(context: Context, permission: String) =
    ContextCompat.checkSelfPermission(context, permission) == PackageManager.PERMISSION_GRANTED

/** Progress, what the agent is doing, and 停止 while a turn runs. */
@Composable
private fun StatusRow(state: AgentEngine.State, onStop: () -> Unit) {
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
        CircularProgressIndicator(Modifier.size(18.dp), strokeWidth = 2.dp)
        Text(stateLabel(state), style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant)
        Spacer(Modifier.weight(1f))
        if (state != AgentEngine.State.AWAITING_APPROVAL) {
            TextButton(onClick = onStop) { Text("停止", color = DestructiveRed) }
        }
    }
}

private fun stateLabel(state: AgentEngine.State): String = when (state) {
    AgentEngine.State.IDLE -> "空闲"
    AgentEngine.State.ROUTING -> "路由任务…"
    AgentEngine.State.COMPRESSING -> "压缩上下文…"
    AgentEngine.State.INFERRING -> "思考中…"
    AgentEngine.State.NETWORK -> "请求远端…"
    AgentEngine.State.RUNNING_TOOL -> "执行工具…"
    AgentEngine.State.AWAITING_APPROVAL -> "等待确认"
}

/**
 * Picked or captured images to the JPEG the core takes, as
 * ios/App/ImageAttachment.swift does: the long edge scaled to 1568 px, then
 * JPEG at 0.8, 0.6 or 0.4 until it fits the bridge's per-image limit.
 */
private object ImageEncoding {
    private const val MAX_DIMENSION = 1568

    fun encode(context: Context, uri: Uri): EncodedImage? {
        val bitmap = decode(context, uri) ?: return null
        try {
            for (quality in intArrayOf(80, 60, 40)) {
                val out = ByteArrayOutputStream()
                if (!bitmap.compress(Bitmap.CompressFormat.JPEG, quality, out)) return null
                val jpeg = out.toByteArray()
                val base64 = Base64.encodeToString(jpeg, Base64.NO_WRAP)
                if (base64.length <= Composer.MAX_IMAGE_BYTES) return EncodedImage(jpeg, base64)
            }
            return null
        } finally {
            bitmap.recycle()
        }
    }

    private fun decode(context: Context, uri: Uri): Bitmap? = try {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            // ImageDecoder applies the EXIF orientation, as UIImage does.
            ImageDecoder.decodeBitmap(ImageDecoder.createSource(context.contentResolver, uri)) { decoder, info, _ ->
                val longest = max(info.size.width, info.size.height)
                if (longest > MAX_DIMENSION) {
                    val factor = MAX_DIMENSION.toFloat() / longest
                    decoder.setTargetSize((info.size.width * factor).roundToInt(),
                        (info.size.height * factor).roundToInt())
                }
                decoder.allocator = ImageDecoder.ALLOCATOR_SOFTWARE
            }
        } else {
            decodeLegacy(context, uri)
        }
    } catch (_: Exception) {
        null
    }

    private fun decodeLegacy(context: Context, uri: Uri): Bitmap? {
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        context.contentResolver.openInputStream(uri)?.use { BitmapFactory.decodeStream(it, null, bounds) }
        val longest = max(bounds.outWidth, bounds.outHeight)
        if (longest <= 0) return null
        var sample = 1
        while (longest / (sample * 2) >= MAX_DIMENSION) sample *= 2
        val decoded = context.contentResolver.openInputStream(uri)?.use {
            BitmapFactory.decodeStream(it, null, BitmapFactory.Options().apply { inSampleSize = sample })
        } ?: return null
        val edge = max(decoded.width, decoded.height)
        if (edge <= MAX_DIMENSION) return decoded
        val factor = MAX_DIMENSION.toFloat() / edge
        val scaled = Bitmap.createScaledBitmap(decoded, (decoded.width * factor).roundToInt(),
            (decoded.height * factor).roundToInt(), true)
        if (scaled !== decoded) decoded.recycle()
        return scaled
    }
}

/**
 * Shake to send a gesture event, the counterpart of iOS's deviceDidShake: a
 * jolt past 2.5 g, at most once every 1.5 s.
 */
private class ShakeDetector(
    private val manager: SensorManager,
    private val onShake: () -> Unit,
) : SensorEventListener {
    private var running = false
    private var last = 0L

    fun start() {
        if (running) return
        val sensor = manager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER) ?: return
        running = manager.registerListener(this, sensor, SensorManager.SENSOR_DELAY_UI)
    }

    fun stop() {
        if (!running) return
        manager.unregisterListener(this)
        running = false
    }

    override fun onSensorChanged(event: SensorEvent) {
        val (x, y, z) = Triple(event.values[0], event.values[1], event.values[2])
        val g = sqrt(x * x + y * y + z * z) / SensorManager.GRAVITY_EARTH
        val now = SystemClock.elapsedRealtime()
        if (g > 2.5f && now - last > 1500) {
            last = now
            onShake()
        }
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
}
