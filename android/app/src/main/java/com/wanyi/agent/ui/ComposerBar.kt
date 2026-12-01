package com.wanyi.agent.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.union
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.CallSplit
import androidx.compose.material.icons.filled.AddCircle
import androidx.compose.material.icons.filled.ArrowCircleUp
import androidx.compose.material.icons.filled.Cancel
import androidx.compose.material.icons.filled.Check
import androidx.compose.material.icons.filled.Star
import androidx.compose.material.icons.outlined.AddCircleOutline
import androidx.compose.material.icons.outlined.Archive
import androidx.compose.material.icons.outlined.GraphicEq
import androidx.compose.material.icons.outlined.Keyboard
import androidx.compose.material.icons.outlined.MicOff
import androidx.compose.material.icons.outlined.PhotoCamera
import androidx.compose.material.icons.outlined.PhotoLibrary
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.wanyi.agent.Composer

/** One line of the input box; every control in the row gets this height. */
private val RowHeight = 40.dp

/**
 * The message composer of ios/App/ChatView.swift: an optional route banner,
 * the attached images, then ⊕ (per-message options and attachments), the
 * rounded input box and the send arrow, with the active options and the byte
 * budget underneath. Picking images is the caller's job (it owns the
 * launchers); this only reports the taps.
 */
@Composable
fun ComposerBar(
    draft: String,
    onDraftChange: (String) -> Unit,
    images: List<ByteArray>,
    onRemoveImage: (Int) -> Unit,
    onPickPhotos: () -> Unit,
    onTakePhoto: () -> Unit,
    important: Boolean,
    onImportantChange: (Boolean) -> Unit,
    searchArchive: Boolean,
    onSearchArchiveChange: (Boolean) -> Unit,
    toGlasses: Boolean,
    onToGlassesChange: (Boolean) -> Unit,
    /** The glasses link is on (connected or not): offer "发给眼镜". */
    linkOn: Boolean,
    glassesConnected: Boolean,
    routeBanner: String?,
    onClearRoute: () -> Unit,
    onSend: () -> Unit,
    /** Hold-to-talk instead of the text box. */
    voiceMode: Boolean = false,
    onToggleVoiceMode: () -> Unit = {},
    /** The hold-to-talk control, given the space the text box would take. */
    holdToTalk: @Composable (Modifier) -> Unit = {},
    /** The recorder's last outcome ("说话时间太短", permission…). */
    voiceNotice: String? = null,
    modifier: Modifier = Modifier,
) {
    val bytes = Composer.byteCount(draft, images.size)
    val tooLong = bytes > Composer.MAX_MESSAGE_BYTES
    val canAttach = images.size < Composer.MAX_IMAGES
    var menuOpen by remember { mutableStateOf(false) }

    Column(
        modifier = modifier
            .fillMaxWidth()
            .background(MaterialTheme.colorScheme.surfaceContainer)
            // Above the keyboard when it is up, else above the navigation bar.
            .windowInsetsPadding(WindowInsets.ime.union(WindowInsets.navigationBars))
            .padding(horizontal = 16.dp, vertical = 8.dp),
        verticalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        if (routeBanner != null) RouteBanner(routeBanner, onClearRoute)
        if (images.isNotEmpty()) ImageStrip(images, onRemove = onRemoveImage)

        Row(verticalAlignment = Alignment.Bottom, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Box {
                IconButton(onClick = { menuOpen = true }, modifier = Modifier.size(RowHeight)) {
                    Icon(
                        if (important || searchArchive || toGlasses) Icons.Filled.AddCircle
                        else Icons.Outlined.AddCircleOutline,
                        contentDescription = "选项",
                        tint = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.size(28.dp),
                    )
                }
                DropdownMenu(expanded = menuOpen, onDismissRequest = { menuOpen = false }) {
                    ToggleItem("记为重要事实", important) { onImportantChange(!important) }
                    ToggleItem("检索归档", searchArchive) { onSearchArchiveChange(!searchArchive) }
                    if (linkOn) {
                        ToggleItem("发给眼镜", toGlasses, icon = EyeglassesIcon, enabled = glassesConnected) {
                            onToGlassesChange(!toGlasses)
                        }
                    }
                    HorizontalDivider()
                    DropdownMenuItem(
                        text = { Text("照片") },
                        leadingIcon = { Icon(Icons.Outlined.PhotoLibrary, contentDescription = null) },
                        enabled = canAttach && !toGlasses,
                        onClick = { menuOpen = false; onPickPhotos() },
                    )
                    DropdownMenuItem(
                        text = { Text("拍照") },
                        leadingIcon = { Icon(Icons.Outlined.PhotoCamera, contentDescription = null) },
                        enabled = canAttach && !toGlasses,
                        onClick = { menuOpen = false; onTakePhoto() },
                    )
                }
            }

            IconButton(onClick = onToggleVoiceMode, modifier = Modifier.size(RowHeight)) {
                Icon(
                    if (voiceMode) Icons.Outlined.Keyboard else Icons.Outlined.GraphicEq,
                    contentDescription = if (voiceMode) "切换到键盘" else "切换到语音",
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(28.dp),
                )
            }

            if (voiceMode) holdToTalk(Modifier.weight(1f)) else BasicTextField(
                value = draft,
                onValueChange = onDraftChange,
                maxLines = 5,
                textStyle = MaterialTheme.typography.bodyLarge.copy(color = MaterialTheme.colorScheme.onSurface),
                cursorBrush = SolidColor(MaterialTheme.colorScheme.primary),
                modifier = Modifier.weight(1f),
                decorationBox = { inner ->
                    Box(
                        Modifier
                            .fillMaxWidth()
                            .heightIn(min = RowHeight)
                            .background(MaterialTheme.colorScheme.surfaceContainerHighest, RoundedCornerShape(18.dp))
                            .padding(horizontal = 12.dp, vertical = 8.dp),
                        contentAlignment = Alignment.CenterStart,
                    ) {
                        if (draft.isEmpty()) {
                            Text("输入消息", color = MaterialTheme.colorScheme.onSurfaceVariant.copy(alpha = 0.6f),
                                style = MaterialTheme.typography.bodyLarge)
                        }
                        inner()
                    }
                },
            )

            val canSend = bytes > 0 && !tooLong
            if (!voiceMode || images.isNotEmpty()) {
                IconButton(onClick = onSend, enabled = canSend, modifier = Modifier.size(RowHeight)) {
                    Icon(
                        Icons.Filled.ArrowCircleUp,
                        contentDescription = "发送",
                        tint = if (canSend) MaterialTheme.colorScheme.primary
                               else MaterialTheme.colorScheme.onSurfaceVariant.copy(alpha = 0.4f),
                        modifier = Modifier.size(34.dp),
                    )
                }
            }
        }

        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            if (voiceNotice != null) {
                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(3.dp),
                    modifier = Modifier.weight(1f, fill = false)) {
                    Icon(Icons.Outlined.MicOff, null, tint = Orange, modifier = Modifier.size(12.dp))
                    Text(voiceNotice, style = MaterialTheme.typography.labelSmall, color = Orange, maxLines = 2)
                }
            }
            if (toGlasses) Hint("发给眼镜", EyeglassesIcon)
            if (important) Hint("重要", Icons.Filled.Star)
            if (searchArchive) Hint("检索归档", Icons.Outlined.Archive)
            Spacer(Modifier.weight(1f))
            // The core's Text holds a fixed number of UTF-8 bytes.
            Text(
                "$bytes/${Composer.MAX_MESSAGE_BYTES} 字节",
                style = MaterialTheme.typography.labelSmall,
                color = if (tooLong) DestructiveRed else MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun ToggleItem(
    label: String,
    checked: Boolean,
    icon: ImageVector? = null,
    enabled: Boolean = true,
    onToggle: () -> Unit,
) {
    DropdownMenuItem(
        text = { Text(label) },
        leadingIcon = icon?.let { { Icon(it, contentDescription = null) } },
        trailingIcon = { if (checked) Icon(Icons.Filled.Check, contentDescription = "已开启") },
        enabled = enabled,
        onClick = onToggle,
    )
}

@Composable
private fun Hint(text: String, icon: ImageVector) {
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(3.dp)) {
        Icon(icon, contentDescription = null, tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(12.dp))
        Text(text, style = MaterialTheme.typography.labelSmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
    }
}

/** "下一条消息发到…" after a routing correction, with ⓧ to drop it. */
@Composable
private fun RouteBanner(text: String, onClear: () -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .background(MaterialTheme.colorScheme.primary.copy(alpha = 0.12f), RoundedCornerShape(8.dp))
            .padding(start = 8.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        Icon(Icons.AutoMirrored.Outlined.CallSplit, contentDescription = null, modifier = Modifier.size(14.dp))
        Text(text, style = MaterialTheme.typography.labelMedium, maxLines = 1, overflow = TextOverflow.Ellipsis,
            modifier = Modifier.weight(1f))
        IconButton(onClick = onClear, modifier = Modifier.size(32.dp)) {
            Icon(Icons.Filled.Cancel, contentDescription = "取消", modifier = Modifier.size(18.dp))
        }
    }
}
