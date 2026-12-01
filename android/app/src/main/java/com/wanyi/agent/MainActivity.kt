// NOT compiled or run here: needs the real Compose runtime (Google Maven is
// unreachable from this machine's TLS setup). Written against the verified
// AgentSession/AgentEngine/AppSettings/Composer API; see android/README.md.
package com.wanyi.agent

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.result.PickVisualMediaRequest
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.viewModels
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.wanyi.agent.ui.ApprovalCard
import com.wanyi.agent.ui.ComposerBar
import com.wanyi.agent.ui.MessageRow
import com.wanyi.agent.ui.SettingsScreen
import com.wanyi.agent.ui.TasksScreen

class MainActivity : ComponentActivity() {
    private val settings: AppSettings by lazy { AppSettings(applicationContext) }

    private val session: AgentSession by viewModels {
        object : ViewModelProvider.Factory {
            @Suppress("UNCHECKED_CAST")
            override fun <T : ViewModel> create(modelClass: Class<T>): T =
                AgentSession(settings.configuration(applicationContext)) as T
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            MaterialTheme {
                Surface(modifier = Modifier.fillMaxSize()) {
                    AppScaffold(
                        session = session,
                        onRestart = { recreate() },
                    )
                }
            }
        }
    }

}

private enum class Tab { CHAT, TASKS, SETTINGS }

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun AppScaffold(session: AgentSession, onRestart: () -> Unit) {
    var tab by remember { mutableStateOf(Tab.CHAT) }

    Scaffold(
        topBar = {
            TopAppBar(title = {
                Column {
                    Text("Agent")
                    Text(
                        session.backend.collectAsStateWithLifecycle().value,
                        style = MaterialTheme.typography.labelSmall,
                    )
                }
            })
        },
        bottomBar = {
            NavigationBar {
                NavigationBarItem(
                    selected = tab == Tab.CHAT,
                    onClick = { tab = Tab.CHAT },
                    icon = { Text("💬") },
                    label = { Text("对话") },
                )
                NavigationBarItem(
                    selected = tab == Tab.TASKS,
                    onClick = { tab = Tab.TASKS; session.refreshTasks() },
                    icon = { Text("📋") },
                    label = { Text("任务") },
                )
                NavigationBarItem(
                    selected = tab == Tab.SETTINGS,
                    onClick = { tab = Tab.SETTINGS },
                    icon = { Text("⚙️") },
                    label = { Text("设置") },
                )
            }
        },
    ) { padding ->
        Box(Modifier.padding(padding)) {
            when (tab) {
                Tab.CHAT -> ChatPane(session)
                Tab.TASKS -> {
                    val tasks by session.tasks.collectAsStateWithLifecycle()
                    TasksScreen(
                        tasks = tasks,
                        onPick = { session.resumeTaskId = it.taskId },
                        onErase = { session.eraseTask(it.taskId) },
                    )
                }
                Tab.SETTINGS -> SettingsScaffold(session, onRestart)
            }
        }
    }
}

@Composable
private fun ChatPane(session: AgentSession) {
    val messages by session.messages.collectAsStateWithLifecycle()
    val state by session.state.collectAsStateWithLifecycle()
    val approval by session.pendingApproval.collectAsStateWithLifecycle()
    val link by session.link.collectAsStateWithLifecycle()

    var draft by remember { mutableStateOf("") }
    var important by remember { mutableStateOf(false) }
    var searchArchive by remember { mutableStateOf(false) }
    var toGlasses by remember { mutableStateOf(false) }
    var images by remember { mutableStateOf<List<Pair<String, String>>>(emptyList()) }

    val listState = rememberLazyListState()
    LaunchedEffect(messages.size) {
        if (messages.isNotEmpty()) listState.animateScrollToItem(messages.lastIndex)
    }

    // Photo Picker: returns content URIs; the caller encodes each to base64.
    val picker = rememberLauncherForActivityResult(
        ActivityResultContracts.PickMultipleVisualMedia(Composer.MAX_IMAGES),
    ) { uris ->
        uris.take(Composer.MAX_IMAGES).forEach { uri ->
            ImageEncoding.encode(uri)?.let { images = images + it }
        }
    }

    Column(Modifier.fillMaxSize().imePadding()) {
        LazyColumn(
            state = listState,
            modifier = Modifier.weight(1f).fillMaxWidth().padding(horizontal = 12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            items(messages, key = { it.id }) { message ->
                MessageRow(message)
            }
            if (state != AgentEngine.State.IDLE) {
                item {
                    Row(
                        modifier = Modifier.fillMaxWidth().padding(vertical = 4.dp),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        CircularProgressIndicator(Modifier.padding(2.dp))
                        Text(stateLabel(state), style = MaterialTheme.typography.bodySmall)
                        androidx.compose.foundation.layout.Spacer(Modifier.weight(1f))
                        if (state != AgentEngine.State.AWAITING_APPROVAL) {
                            TextButton(onClick = { session.cancelTurn() }) { Text("停止") }
                        }
                    }
                }
            }
        }

        approval?.let { (name, arguments) ->
            ApprovalCard(
                toolName = name,
                arguments = arguments,
                onApprove = { session.resolveApproval(true) },
                onDeny = { session.resolveApproval(false) },
                modifier = Modifier.padding(horizontal = 12.dp, vertical = 4.dp),
            )
        }

        ComposerBar(
            draft = draft,
            onDraftChange = { draft = it },
            imageCount = images.size,
            onPickImages = {
                picker.launch(
                    PickVisualMediaRequest(ActivityResultContracts.PickVisualMedia.ImageOnly),
                )
            },
            important = important,
            onImportantChange = { important = it },
            searchArchive = searchArchive,
            onSearchArchiveChange = { searchArchive = it },
            toGlasses = toGlasses,
            onToGlassesChange = { toGlasses = it },
            glassesConnected = link?.state == AgentEngine.LinkState.CONNECTED,
            busy = state != AgentEngine.State.IDLE,
            onSend = {
                val ok = if (toGlasses) {
                    images.isEmpty() && session.sendToGlasses(draft)
                } else {
                    session.send(draft, images, important, searchArchive) != 0L
                }
                if (ok) {
                    draft = ""
                    images = emptyList()
                    important = false
                    searchArchive = false
                }
            },
        )
    }
}

@Composable
private fun SettingsScaffold(session: AgentSession, onRestart: () -> Unit) {
    // LocalContext.current is a @Composable read, so it has to happen here and
    // not inside the remember lambda.
    val context = androidx.compose.ui.platform.LocalContext.current
    val settings = remember(context) { AppSettings(context) }
    SettingsScreen(settings = settings, onSave = {
        session.updateSensorRules(SensorRules())
        onRestart()
    })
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
 * Encodes a picked image to the {mediaType, base64} pair the native side
 * takes. Not written yet: it needs the image scaler (1568 px long edge, as
 * iOS does) and belongs with the other platform services.
 */
private object ImageEncoding {
    fun encode(uri: android.net.Uri): Pair<String, String>? = null
}
