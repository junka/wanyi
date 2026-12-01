// NOT compiled or run here: needs the real Compose runtime, which is only on
// Google Maven (unreachable from this machine's TLS setup). Written against
// the verified AgentSession/AgentEngine API; see android/README.md.
package com.wanyi.agent

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.viewModels
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.Button
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontStyle
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider

class MainActivity : ComponentActivity() {
    private val session: AgentSession by viewModels {
        object : ViewModelProvider.Factory {
            @Suppress("UNCHECKED_CAST")
            override fun <T : ViewModel> create(modelClass: Class<T>): T =
                AgentSession(defaultConfiguration(applicationContext)) as T
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            MaterialTheme {
                Surface(modifier = Modifier.fillMaxSize()) {
                    ChatScreen(session)
                }
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun ChatScreen(session: AgentSession) {
    val messages by session.messages.collectAsStateWithLifecycle()
    val backend by session.backend.collectAsStateWithLifecycle()
    val state by session.state.collectAsStateWithLifecycle()
    val approval by session.pendingApproval.collectAsStateWithLifecycle()
    var draft by remember { mutableStateOf("") }

    Scaffold(
        topBar = {
            TopAppBar(title = {
                Column {
                    Text("Agent")
                    Text(backend, style = MaterialTheme.typography.labelSmall)
                }
            })
        },
    ) { padding ->
        Column(modifier = Modifier.padding(padding).fillMaxSize()) {
            LazyColumn(
                modifier = Modifier.weight(1f).fillMaxWidth().padding(horizontal = 12.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                items(messages, key = { it.id }) { message ->
                    MessageRow(message)
                }
            }

            approval?.let { (name, toolArguments) ->
                Row(
                    modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 4.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text("工具 $name($toolArguments)？", modifier = Modifier.weight(1f))
                    Button(onClick = { session.resolveApproval(true) }) { Text("允许") }
                    Button(onClick = { session.resolveApproval(false) }) { Text("拒绝") }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth().padding(12.dp),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                OutlinedTextField(
                    value = draft,
                    onValueChange = { draft = it },
                    modifier = Modifier.weight(1f),
                    placeholder = { Text("说点什么") },
                    maxLines = 4,
                )
                Button(
                    enabled = draft.isNotBlank() && state == AgentEngine.State.IDLE,
                    onClick = {
                        session.send(draft.trim())
                        draft = ""
                    },
                ) { Text("发送") }
            }
        }
    }
}

@Composable
private fun MessageRow(message: ChatMessage) {
    val style = when (message.role) {
        ChatMessage.Role.ERROR -> MaterialTheme.typography.bodyMedium.copy(
            color = MaterialTheme.colorScheme.error,
        )
        ChatMessage.Role.SYSTEM -> MaterialTheme.typography.bodySmall.copy(
            fontStyle = FontStyle.Italic,
        )
        else -> MaterialTheme.typography.bodyMedium
    }
    Row(modifier = Modifier.fillMaxWidth()) {
        Text(
            text = buildString {
                if (message.fromGlasses) append("👓 ")
                append(message.text)
                if (message.pending) append(" …")
            },
            style = style,
            modifier = Modifier.fillMaxWidth(),
        )
    }
}

/**
 * The settings the app starts with. A real build reads these from
 * SharedPreferences and the Keychain equivalent (EncryptedSharedPreferences);
 * this default selects the offline stub so a fresh install runs without keys.
 */
private fun defaultConfiguration(context: android.content.Context): Configuration =
    Configuration()
        .providerName("离线 Stub")
        .requiresApiKey(false)
        .deviceName(android.os.Build.MODEL)
        .deviceId("android-" + android.provider.Settings.Secure.getString(
            context.contentResolver, android.provider.Settings.Secure.ANDROID_ID))
        .databasePath(context.filesDir.resolve("agent.db").absolutePath)
        .linkEnabled(false)
