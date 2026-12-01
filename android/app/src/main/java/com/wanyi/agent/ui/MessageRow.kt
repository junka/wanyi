package com.wanyi.agent.ui

import android.graphics.BitmapFactory
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.CallSplit
import androidx.compose.material.icons.automirrored.outlined.Undo
import androidx.compose.material.icons.filled.Cancel
import androidx.compose.material.icons.filled.PanTool
import androidx.compose.material.icons.outlined.AddBox
import androidx.compose.material.icons.outlined.Hearing
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.wanyi.agent.ChatMessage
import com.wanyi.agent.TaskSwitch
import com.wanyi.agent.VoiceClip

// Colours of the iOS chat (system teal, indigo, orange, green).
private val Teal = Color(0xFF30B0C7)
private val Indigo = Color(0xFF5856D6)
val Orange = Color(0xFFFF9500)
val Green = Color(0xFF34C759)

/**
 * One line of the conversation, as ios/App/ChatView.swift's MessageRow draws
 * it: the user's messages in accent bubbles on the right, the agent's in grey
 * bubbles on the left, errors tinted red, system notes as centred captions,
 * router task switches as a capsule, and the glasses' own lines marked.
 */
@Composable
fun MessageRow(
    message: ChatMessage,
    taskTitle: (Int) -> String,
    onOverrideRoute: (Int) -> Unit,
    playingVoice: String? = null,
    onPlayVoice: (VoiceClip) -> Unit = {},
    onToggleTranscript: (Long) -> Unit = {},
    modifier: Modifier = Modifier,
) {
    if (message.fromGlasses) {
        GlassesMessageRow(message, modifier)
        return
    }
    val voice = message.voice
    if (voice != null && (message.role == ChatMessage.Role.USER || message.role == ChatMessage.Role.AGENT)) {
        VoiceMessageRow(
            message, voice,
            outgoing = message.role == ChatMessage.Role.USER,
            playing = playingVoice == voice.path,
            onPlay = { onPlayVoice(voice) },
            onToggleTranscript = { onToggleTranscript(message.id) },
            modifier = modifier,
        )
        return
    }
    val switch = message.taskSwitch
    when (message.role) {
        ChatMessage.Role.SYSTEM -> if (switch != null) {
            TaskSwitchRow(switch, taskTitle, onOverrideRoute, modifier)
        } else {
            Text(
                message.text,
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = modifier.fillMaxWidth(),
                textAlign = androidx.compose.ui.text.style.TextAlign.Center,
            )
        }

        ChatMessage.Role.USER -> Row(modifier.fillMaxWidth()) {
            Spacer(Modifier.weight(1f).widthIn(min = 40.dp))
            Bubble(message, MaterialTheme.colorScheme.primary, MaterialTheme.colorScheme.onPrimary)
        }

        ChatMessage.Role.AGENT, ChatMessage.Role.ERROR -> Row(modifier.fillMaxWidth()) {
            val error = message.role == ChatMessage.Role.ERROR
            Bubble(
                message,
                if (error) DestructiveRed.copy(alpha = 0.15f) else MaterialTheme.colorScheme.surfaceContainerHigh,
                if (error) DestructiveRed else MaterialTheme.colorScheme.onSurface,
            )
            Spacer(Modifier.weight(1f).widthIn(min = 40.dp))
        }
    }
}

@Composable
private fun Bubble(message: ChatMessage, background: Color, foreground: Color) {
    Column(
        modifier = Modifier
            .widthIn(max = 300.dp)
            .alpha(if (message.pending) 0.7f else 1f)
            .background(background, RoundedCornerShape(16.dp))
            .padding(horizontal = 12.dp, vertical = 8.dp),
        verticalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        if (message.images.isNotEmpty()) {
            ImageStrip(message.images, size = 120.dp)
        }
        SelectionContainer {
            Text(message.text, color = foreground, style = MaterialTheme.typography.bodyLarge)
        }
        if (message.taskId != 0L) {
            Text(
                "任务 #${message.taskId}",
                style = MaterialTheme.typography.labelSmall,
                color = foreground.copy(alpha = 0.7f),
            )
        }
    }
}

/**
 * "新任务 …" / "回到任务 …" the router leaves when a message lands in another
 * task. Long press to correct the next message's routing.
 */
@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun TaskSwitchRow(
    change: TaskSwitch,
    taskTitle: (Int) -> String,
    onOverrideRoute: (Int) -> Unit,
    modifier: Modifier,
) {
    var menu by remember { mutableStateOf(false) }
    val target = taskTitle(change.to)
    Box(modifier.fillMaxWidth(), contentAlignment = Alignment.Center) {
        Row(
            modifier = Modifier
                .clip(CircleShape)
                .background(MaterialTheme.colorScheme.surfaceContainerHigh)
                .combinedClickable(onClick = {}, onLongClick = { menu = true },
                    onLongClickLabel = "纠正下一条消息归属的任务")
                .padding(horizontal = 10.dp, vertical = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Icon(Icons.AutoMirrored.Outlined.CallSplit, contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant, modifier = Modifier.size(14.dp))
            Text(
                if (change.kind == TaskSwitch.Kind.NEW) "新任务 $target" else "回到任务 $target",
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        DropdownMenu(expanded = menu, onDismissRequest = { menu = false }) {
            DropdownMenuItem(
                text = { Text("下一条消息仍发到 ${taskTitle(change.from)}") },
                leadingIcon = { Icon(Icons.AutoMirrored.Outlined.Undo, contentDescription = null) },
                onClick = { onOverrideRoute(change.from); menu = false },
            )
            DropdownMenuItem(
                text = { Text("下一条消息开启新任务") },
                leadingIcon = { Icon(Icons.Outlined.AddBox, contentDescription = null) },
                onClick = { onOverrideRoute(0); menu = false },
            )
        }
    }
}

/** A line of the glasses' own conversation, mirrored over the link. */
@Composable
private fun GlassesMessageRow(message: ChatMessage, modifier: Modifier) {
    val heard = message.role == ChatMessage.Role.USER
    Row(modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
        Icon(
            if (heard) Icons.Outlined.Hearing else EyeglassesIcon,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.padding(top = 22.dp).size(14.dp),
        )
        Column(Modifier.weight(1f, fill = false), verticalArrangement = Arrangement.spacedBy(2.dp)) {
            Text(
                if (heard) "眼镜听到" else "眼镜显示",
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            SelectionContainer {
                Text(
                    message.text,
                    color = if (message.role == ChatMessage.Role.ERROR) DestructiveRed
                            else MaterialTheme.colorScheme.onSurface,
                    style = MaterialTheme.typography.bodyLarge,
                    modifier = Modifier
                        .background(
                            if (heard) Teal.copy(alpha = 0.15f) else Indigo.copy(alpha = 0.12f),
                            RoundedCornerShape(14.dp),
                        )
                        .padding(horizontal = 12.dp, vertical = 8.dp),
                )
            }
        }
        Spacer(Modifier.widthIn(min = 40.dp))
    }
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
            .background(Orange.copy(alpha = 0.12f), RoundedCornerShape(12.dp))
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
            Icon(Icons.Filled.PanTool, contentDescription = null, modifier = Modifier.size(16.dp))
            Text("Agent 请求执行工具", style = MaterialTheme.typography.titleSmall.copy(fontWeight = FontWeight.Bold))
        }
        Text(toolName, fontFamily = FontFamily.Monospace)
        if (arguments.isNotEmpty()) {
            Text(
                arguments,
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 4,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Row(verticalAlignment = Alignment.CenterVertically) {
            OutlinedButton(onClick = onDeny, colors = ButtonDefaults.outlinedButtonColors(contentColor = DestructiveRed)) {
                Text("拒绝")
            }
            Spacer(Modifier.weight(1f))
            Button(onClick = onApprove) { Text("允许") }
        }
    }
}

/** A row of image thumbnails (JPEG bytes), optionally removable. */
@Composable
fun ImageStrip(images: List<ByteArray>, size: Dp = 64.dp, onRemove: ((Int) -> Unit)? = null) {
    Row(
        modifier = Modifier
            .horizontalScroll(rememberScrollState())
            .padding(top = if (onRemove == null) 0.dp else 4.dp),
        horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        images.forEachIndexed { index, jpeg ->
            val bitmap: ImageBitmap? = remember(jpeg) {
                BitmapFactory.decodeByteArray(jpeg, 0, jpeg.size)?.asImageBitmap()
            }
            Box {
                if (bitmap != null) {
                    Image(
                        bitmap, contentDescription = null, contentScale = ContentScale.Crop,
                        modifier = Modifier.size(size).clip(RoundedCornerShape(8.dp)),
                    )
                }
                if (onRemove != null) {
                    Icon(
                        Icons.Filled.Cancel,
                        contentDescription = "移除图片",
                        tint = Color.White,
                        modifier = Modifier
                            .align(Alignment.TopEnd)
                            .offset(x = 4.dp, y = (-4).dp)
                            .size(20.dp)
                            .clip(CircleShape)
                            .background(Color.Black.copy(alpha = 0.6f))
                            .clickable { onRemove(index) },
                    )
                }
            }
        }
    }
}
