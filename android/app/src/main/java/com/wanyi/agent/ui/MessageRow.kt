// NOT compiled or run here: needs the real Compose runtime (Google Maven is
// unreachable from this machine's TLS setup). Written against the verified
// AgentSession/AgentEngine/Composer API; see android/README.md.
package com.wanyi.agent.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontStyle
import androidx.compose.ui.unit.dp
import com.wanyi.agent.ChatMessage

/**
 * One line of the conversation, styled the way ios/App/ChatView.swift's
 * MessageRow is: user text right-aligned, agent text plain, errors red,
 * system notes small and italic, and anything from the glasses prefixed with
 * the glasses glyph.
 */
@Composable
fun MessageRow(message: ChatMessage, modifier: Modifier = Modifier) {
    val bubbleShape = RoundedCornerShape(14.dp)
    when (message.role) {
        ChatMessage.Role.USER -> Row(
            modifier = modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.End,
        ) {
            Text(
                text = withPrefix(message),
                style = MaterialTheme.typography.bodyMedium,
                modifier = Modifier
                    .background(MaterialTheme.colorScheme.primaryContainer, bubbleShape)
                    .padding(horizontal = 12.dp, vertical = 8.dp),
            )
        }

        ChatMessage.Role.AGENT -> Text(
            text = withPrefix(message),
            style = MaterialTheme.typography.bodyMedium,
            modifier = modifier.fillMaxWidth(),
        )

        ChatMessage.Role.ERROR -> Text(
            text = message.text,
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.error,
            modifier = modifier.fillMaxWidth(),
        )

        ChatMessage.Role.SYSTEM -> Text(
            // A task switch carries its own text; other system notes are the
            // message itself.
            text = message.taskSwitch ?: withPrefix(message),
            style = MaterialTheme.typography.bodySmall.copy(fontStyle = FontStyle.Italic),
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = modifier.fillMaxWidth(),
        )
    }
}

private fun withPrefix(message: ChatMessage): String = buildString {
    if (message.fromGlasses) append("👓 ")
    append(message.text)
    if (message.pending) append(" …")
}

/** The pending tool call and its two answers, as a card above the composer. */
@Composable
fun ApprovalCard(
    toolName: String,
    arguments: String,
    onApprove: () -> Unit,
    onDeny: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Column(
        modifier = modifier
            .fillMaxWidth()
            .background(MaterialTheme.colorScheme.surfaceVariant, RoundedCornerShape(12.dp))
            .padding(12.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Text("工具调用", style = MaterialTheme.typography.labelMedium)
        Text("$toolName($arguments)", style = MaterialTheme.typography.bodyMedium)
        Row(
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            androidx.compose.material3.Button(onClick = onApprove) { Text("允许") }
            androidx.compose.material3.OutlinedButton(onClick = onDeny) { Text("拒绝") }
        }
    }
}
