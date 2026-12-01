// NOT compiled or run here: needs the real Compose runtime (see README).
package com.wanyi.agent.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.Button
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import com.wanyi.agent.Composer

/**
 * The message composer: a text field, the byte budget, the send button, and a
 * menu carrying the per-message options iOS exposes in its ➕ menu (record as
 * an important fact, search the archive, send to the glasses instead, attach
 * a photo). Attachment picking itself is left to the caller, which owns the
 * Photo Picker launcher.
 *
 * <p>The byte counter is the core's fixed UTF-8 budget, so the field shows
 * exactly what the native side will accept (Composer.MAX_MESSAGE_BYTES).
 */
@Composable
fun ComposerBar(
    draft: String,
    onDraftChange: (String) -> Unit,
    imageCount: Int,
    onPickImages: () -> Unit,
    important: Boolean,
    onImportantChange: (Boolean) -> Unit,
    searchArchive: Boolean,
    onSearchArchiveChange: (Boolean) -> Unit,
    toGlasses: Boolean,
    onToGlassesChange: (Boolean) -> Unit,
    glassesConnected: Boolean,
    busy: Boolean,
    onSend: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val bytes = Composer.byteCount(draft, imageCount)
    val tooLong = bytes > Composer.MAX_MESSAGE_BYTES
    var menuOpen by remember { mutableStateOf(false) }

    Column(
        modifier = modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 8.dp),
        verticalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        Row(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            IconButton(onClick = { menuOpen = true }) {
                Text("＋", style = MaterialTheme.typography.titleLarge)
            }
            DropdownMenu(expanded = menuOpen, onDismissRequest = { menuOpen = false }) {
                DropdownMenuItem(
                    text = { Text("记为重要事实") },
                    trailingIcon = { Switch(checked = important, onCheckedChange = null) },
                    onClick = { onImportantChange(!important); menuOpen = false },
                )
                DropdownMenuItem(
                    text = { Text("检索归档") },
                    trailingIcon = { Switch(checked = searchArchive, onCheckedChange = null) },
                    onClick = { onSearchArchiveChange(!searchArchive); menuOpen = false },
                )
                if (glassesConnected) {
                    DropdownMenuItem(
                        text = { Text("发给眼镜") },
                        trailingIcon = { Switch(checked = toGlasses, onCheckedChange = null) },
                        onClick = { onToGlassesChange(!toGlasses); menuOpen = false },
                    )
                }
                DropdownMenuItem(
                    text = { Text("图片（$imageCount/${Composer.MAX_IMAGES}）") },
                    enabled = imageCount < Composer.MAX_IMAGES && !toGlasses,
                    onClick = { onPickImages(); menuOpen = false },
                )
            }

            OutlinedTextField(
                value = draft,
                onValueChange = onDraftChange,
                modifier = Modifier.weight(1f),
                placeholder = { Text(if (toGlasses) "发给眼镜" else "说点什么") },
                maxLines = 5,
                isError = tooLong,
            )

            Button(
                enabled = !busy && !tooLong && draft.isNotBlank(),
                onClick = onSend,
            ) { Text("发送") }
        }

        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            if (toGlasses) Hint("发给眼镜")
            if (important) Hint("重要")
            if (searchArchive) Hint("检索归档")
            androidx.compose.foundation.layout.Spacer(Modifier.weight(1f))
            Text(
                "$bytes/${Composer.MAX_MESSAGE_BYTES} 字节",
                style = MaterialTheme.typography.labelSmall,
                color = if (tooLong) MaterialTheme.colorScheme.error
                        else MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun Hint(text: String) {
    Text(
        text,
        style = MaterialTheme.typography.labelSmall,
        color = MaterialTheme.colorScheme.primary,
    )
}
