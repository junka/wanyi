package com.wanyi.agent.ui

import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.VolumeUp
import androidx.compose.material.icons.automirrored.outlined.Undo
import androidx.compose.material.icons.filled.CallEnd
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Mic
import androidx.compose.material.icons.filled.MicOff
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.GraphicEq
import androidx.compose.material.icons.outlined.MoreHoriz
import androidx.compose.material.icons.outlined.PhoneInTalk
import androidx.compose.material.icons.outlined.VisibilityOff
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.scale
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.wanyi.agent.ChatMessage
import com.wanyi.agent.VoiceClip
import com.wanyi.agent.voice.VoiceCall
import com.wanyi.agent.voice.VoiceRecorder

/**
 * Press and hold to record; slide up to cancel; lift to send (ChatView's
 * holdToTalk). Reports the gesture; the caller drives the recorder.
 */
@Composable
fun HoldToTalkButton(
    holding: Boolean,
    cancelArmed: Boolean,
    onPress: () -> Unit,
    onCancelArmed: (Boolean) -> Unit,
    onRelease: (cancel: Boolean) -> Unit,
    modifier: Modifier = Modifier,
) {
    val cancelDistance = with(LocalDensity.current) { 60.dp.toPx() }
    Box(
        modifier = modifier
            .heightIn(min = 40.dp)
            .background(
                if (holding) MaterialTheme.colorScheme.surfaceContainerHighest.copy(alpha = 0.6f)
                    .compositeOverDark()
                else MaterialTheme.colorScheme.surfaceContainerHighest,
                RoundedCornerShape(18.dp),
            )
            .pointerInput(Unit) {
                awaitEachGesture {
                    val down = awaitFirstDown()
                    onPress()
                    var armed = false
                    while (true) {
                        val event = awaitPointerEvent()
                        val change = event.changes.firstOrNull { it.id == down.id } ?: break
                        val up = change.position.y - down.position.y < -cancelDistance
                        if (up != armed) { armed = up; onCancelArmed(up) }
                        change.consume()
                        if (!change.pressed) break
                    }
                    onRelease(armed)
                }
            },
        contentAlignment = Alignment.Center,
    ) {
        Text(
            when {
                !holding -> "按住 说话"
                cancelArmed -> "松开 取消"
                else -> "松开 发送"
            },
            style = MaterialTheme.typography.bodyLarge.copy(fontWeight = FontWeight.Medium),
        )
    }
}

private fun Color.compositeOverDark(): Color = copy(alpha = 1f).let {
    Color(it.red * 0.85f, it.green * 0.85f, it.blue * 0.85f)
}

/** The black HUD over the chat while recording (ChatView's recordingHUD). */
@Composable
fun RecordingHud(recorder: VoiceRecorder, cancelArmed: Boolean) {
    Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
        Column(
            Modifier
                .widthIn(min = 170.dp)
                .background(Color.Black.copy(alpha = 0.7f), RoundedCornerShape(16.dp))
                .padding(24.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            val recording = recorder.state == VoiceRecorder.State.RECORDING
            Icon(
                if (cancelArmed) Icons.AutoMirrored.Outlined.Undo else Icons.Filled.Mic,
                contentDescription = null, tint = Color.White,
                modifier = Modifier.size(44.dp).pulsing(!cancelArmed && recording),
            )
            Text(if (recording) "%.0f″".format(recorder.elapsed) else "准备中…", color = Color.White,
                style = MaterialTheme.typography.titleLarge)
            Text(
                if (cancelArmed) "松开手指，取消发送" else "手指上滑，取消发送",
                color = Color.White,
                style = MaterialTheme.typography.bodySmall,
                modifier = Modifier
                    .background(if (cancelArmed) DestructiveRed else Color.Transparent, RoundedCornerShape(4.dp))
                    .padding(horizontal = 8.dp, vertical = 4.dp),
            )
            if (recorder.elapsed > VoiceRecorder.MAX_SECONDS - 10) {
                Text("还可以说 ${(VoiceRecorder.MAX_SECONDS - recorder.elapsed).toInt()} 秒", color = Color.White,
                    style = MaterialTheme.typography.labelMedium)
            }
        }
    }
}

/** A gentle pulse, standing in for SF Symbols' variable-colour effect. */
@Composable
private fun Modifier.pulsing(active: Boolean): Modifier {
    if (!active) return this
    val transition = rememberInfiniteTransition(label = "pulse")
    val alpha by transition.animateFloat(0.4f, 1f, infiniteRepeatable(tween(600), RepeatMode.Reverse), label = "a")
    return this.alpha(alpha)
}

/**
 * A voice message, sent (right) or spoken by the agent in a call (left): the
 * bubble plays and replays the clip; the transcript stays hidden until 转文字
 * is tapped, as in messaging apps (ChatView's VoiceMessageRow).
 */
@OptIn(ExperimentalFoundationApi::class)
@Composable
fun VoiceMessageRow(
    message: ChatMessage,
    clip: VoiceClip,
    outgoing: Boolean,
    playing: Boolean,
    onPlay: () -> Unit,
    onToggleTranscript: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Column(modifier.fillMaxWidth(), horizontalAlignment = if (outgoing) Alignment.End else Alignment.Start,
        verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            if (outgoing) {
                TranscriptButton(message, onToggleTranscript)
                VoiceBubble(message, clip, outgoing = true, playing = playing, onPlay = onPlay)
            } else {
                VoiceBubble(message, clip, outgoing = false, playing = playing, onPlay = onPlay)
                TranscriptButton(message, onToggleTranscript)
            }
        }
        if (message.showTranscript) {
            var menu by remember { mutableStateOf(false) }
            val clipboard = LocalClipboardManager.current
            Box(Modifier.padding(start = if (outgoing) 40.dp else 0.dp, end = if (outgoing) 0.dp else 40.dp)) {
                Text(
                    message.text,
                    style = MaterialTheme.typography.bodyMedium,
                    modifier = Modifier
                        .background(MaterialTheme.colorScheme.surfaceContainerHigh, RoundedCornerShape(12.dp))
                        .combinedClickable(onClick = {}, onLongClick = { menu = true })
                        .padding(horizontal = 12.dp, vertical = 8.dp),
                )
                DropdownMenu(expanded = menu, onDismissRequest = { menu = false }) {
                    DropdownMenuItem(text = { Text("隐藏文字") },
                        leadingIcon = { Icon(Icons.Outlined.VisibilityOff, null) },
                        onClick = { onToggleTranscript(); menu = false })
                    DropdownMenuItem(text = { Text("复制") },
                        leadingIcon = { Icon(Icons.Outlined.ContentCopy, null) },
                        onClick = { clipboard.setText(AnnotatedString(message.text)); menu = false })
                }
            }
        }
    }
}

@Composable
private fun TranscriptButton(message: ChatMessage, onToggle: () -> Unit) {
    if (message.showTranscript) return
    OutlinedButton(
        onClick = onToggle,
        contentPadding = androidx.compose.foundation.layout.PaddingValues(horizontal = 8.dp, vertical = 0.dp),
        modifier = Modifier.heightIn(min = 26.dp),
    ) { Text("转文字", fontSize = 11.sp) }
}

@Composable
private fun VoiceBubble(message: ChatMessage, clip: VoiceClip, outgoing: Boolean, playing: Boolean, onPlay: () -> Unit) {
    val foreground = if (outgoing) MaterialTheme.colorScheme.onPrimary else MaterialTheme.colorScheme.onSurface
    val background = if (outgoing) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.surfaceContainerHigh
    // Width grows with the duration.
    val width = (60 + minOf(140f, clip.durationMs / 1000f * 4)).dp
    Column(
        Modifier
            .alpha(if (message.pending) 0.7f else 1f)
            .background(background, RoundedCornerShape(16.dp))
            .clickable(onClickLabel = if (playing) "停止播放语音" else "播放语音，${clip.seconds} 秒", onClick = onPlay)
            .padding(horizontal = 12.dp, vertical = 10.dp),
        horizontalAlignment = if (outgoing) Alignment.End else Alignment.Start,
        verticalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        Row(Modifier.width(width), verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            val icon: @Composable () -> Unit = {
                Icon(Icons.AutoMirrored.Filled.VolumeUp, null, tint = foreground,
                    modifier = Modifier.size(20.dp).scale(scaleX = if (outgoing) -1f else 1f, scaleY = 1f)
                        .pulsing(playing))
            }
            if (outgoing) {
                Spacer(Modifier.weight(1f))
                Text("${clip.seconds}″", color = foreground)
                icon()
            } else {
                icon()
                Text("${clip.seconds}″", color = foreground)
                Spacer(Modifier.weight(1f))
            }
        }
        if (message.taskId != 0L) {
            Text("任务 #${message.taskId}", style = MaterialTheme.typography.labelSmall,
                color = foreground.copy(alpha = 0.7f))
        }
    }
}

/**
 * A hands-free call with the agent (ios/App/VoiceCallView.swift): the state
 * in a big circle, what was heard and the reply, the approval answer, and
 * mute / hang up. Speaking pauses the microphone on Android, so 打断 stops
 * a reply.
 */
@Composable
fun VoiceCallScreen(
    call: VoiceCall,
    backend: String,
    approval: com.wanyi.agent.PendingApproval?,
    onResolveApproval: (Boolean) -> Unit,
    onClose: () -> Unit,
) {
    Surface(Modifier.fillMaxSize()) {
        Column(
            Modifier.fillMaxSize().systemBarsPadding().padding(16.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(24.dp),
        ) {
            Text(backend, style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant, modifier = Modifier.fillMaxWidth())
            Spacer(Modifier.weight(1f))
            CallIndicator(call)
            Text(call.phase.label, style = MaterialTheme.typography.titleLarge.copy(fontWeight = FontWeight.Bold))
            Column(Modifier.fillMaxWidth().heightIn(min = 120.dp), horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(12.dp)) {
                if (call.heard.isNotEmpty()) {
                    Text(call.heard, color = MaterialTheme.colorScheme.onSurfaceVariant, textAlign = TextAlign.Center)
                }
                if (call.reply.isNotEmpty()) {
                    Text(call.reply, style = MaterialTheme.typography.titleMedium, textAlign = TextAlign.Center,
                        maxLines = 8)
                }
            }
            if (approval != null) {
                Column(
                    Modifier.background(Orange.copy(alpha = 0.12f), RoundedCornerShape(12.dp)).padding(16.dp),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Text("请求执行 ${approval.toolName}，可以说“允许”或“拒绝”", style = MaterialTheme.typography.bodyMedium)
                    Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                        OutlinedButton(onClick = { onResolveApproval(false) },
                            colors = ButtonDefaults.outlinedButtonColors(contentColor = DestructiveRed)) { Text("拒绝") }
                        Button(onClick = { onResolveApproval(true) }) { Text("允许") }
                    }
                }
            }
            Spacer(Modifier.weight(1f))
            Row(horizontalArrangement = Arrangement.spacedBy(48.dp), modifier = Modifier.padding(bottom = 24.dp)) {
                if (call.phase is VoiceCall.Phase.Ended) {
                    RoundButton(Icons.Filled.Close, Color.Gray, "关闭", onClose)
                } else {
                    RoundButton(if (call.muted) Icons.Filled.MicOff else Icons.Filled.Mic,
                        if (call.muted) Orange else Color.Gray, if (call.muted) "取消静音" else "静音") { call.toggleMute() }
                    if (call.phase == VoiceCall.Phase.Speaking) {
                        RoundButton(Icons.Outlined.GraphicEq, Color(0xFF007AFF), "打断") { call.interrupt() }
                    }
                    RoundButton(Icons.Filled.CallEnd, DestructiveRed, "挂断") { call.hangUp(); onClose() }
                }
            }
        }
    }
}

@Composable
private fun CallIndicator(call: VoiceCall) {
    val (icon, color) = when (call.phase) {
        VoiceCall.Phase.Connecting -> Icons.Outlined.PhoneInTalk to MaterialTheme.colorScheme.onSurfaceVariant
        VoiceCall.Phase.Listening -> (if (call.muted) Icons.Filled.MicOff else Icons.Outlined.GraphicEq) to
            MaterialTheme.colorScheme.primary
        VoiceCall.Phase.Thinking -> Icons.Outlined.MoreHoriz to Orange
        VoiceCall.Phase.Speaking -> Icons.AutoMirrored.Filled.VolumeUp to Green
        is VoiceCall.Phase.Ended -> Icons.Filled.CallEnd to DestructiveRed
    }
    Box(Modifier.size(140.dp).background(color.copy(alpha = 0.12f), CircleShape), contentAlignment = Alignment.Center) {
        Icon(icon, contentDescription = call.phase.label, tint = color,
            modifier = Modifier.size(56.dp).pulsing(call.phase == VoiceCall.Phase.Listening && !call.muted))
    }
}

@Composable
private fun RoundButton(icon: ImageVector, color: Color, label: String, onClick: () -> Unit) {
    Column(horizontalAlignment = Alignment.CenterHorizontally, verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Box(
            Modifier.size(72.dp).background(color, CircleShape).clickable(onClickLabel = label, onClick = onClick),
            contentAlignment = Alignment.Center,
        ) { Icon(icon, contentDescription = label, tint = Color.White, modifier = Modifier.size(32.dp)) }
        Text(label, style = MaterialTheme.typography.labelSmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
    }
}
