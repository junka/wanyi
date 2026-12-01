// NOT compiled or run here: needs the real Compose runtime (see README).
package com.wanyi.agent.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.unit.dp
import com.wanyi.agent.AppSettings
import com.wanyi.agent.ProviderPreset
import com.wanyi.agent.ProviderProfile

/**
 * Settings, mirroring ios/App/SettingsView.swift's shape: the model provider
 * (preset drop-down, key, model, router model, base URL, vision), then the
 * glasses link. The models dropdown carries the provider notes so a fresh
 * install still explains what each backend expects.
 *
 * <p>Writing settings and rebuilding the agent is the caller's job (see
 * MainActivity): this screen edits a draft and calls onSave when applied.
 */
@Composable
fun SettingsScreen(
    settings: AppSettings,
    onSave: () -> Unit,
    modifier: Modifier = Modifier,
) {
    var providerId by remember { mutableStateOf(settings.providerId) }
    var profile by remember(providerId) { mutableStateOf(settings.profile(providerId)) }
    var providersOpen by remember { mutableStateOf(false) }
    var confirmClipboard by remember { mutableStateOf(settings.confirmClipboard) }
    var memoryTools by remember { mutableStateOf(settings.memoryTools) }
    var showTrace by remember { mutableStateOf(settings.showTrace) }
    var linkEnabled by remember { mutableStateOf(settings.linkEnabled) }
    var linkHost by remember { mutableStateOf(settings.linkHost) }
    var linkCode by remember { mutableStateOf("") }

    val preset = ProviderPreset.find(providerId)

    Column(
        modifier = modifier
            .fillMaxWidth()
            .verticalScroll(rememberScrollState())
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Text("模型", style = MaterialTheme.typography.titleMedium)

        Row(verticalAlignment = Alignment.CenterVertically) {
            Text("厂商", modifier = Modifier.weight(1f))
            TextButton(onClick = { providersOpen = true }) { Text(preset.name) }
            DropdownMenu(expanded = providersOpen, onDismissRequest = { providersOpen = false }) {
                ProviderPreset.all.forEach { candidate ->
                    DropdownMenuItem(
                        text = { Text(candidate.name) },
                        onClick = {
                            providerId = candidate.id
                            profile = settings.profile(candidate.id)
                            providersOpen = false
                        },
                    )
                }
            }
        }

        if (preset.requiresKey) {
            OutlinedTextField(
                value = profile.apiKey,
                onValueChange = { profile = profile.copy(apiKey = it) },
                modifier = Modifier.fillMaxWidth(),
                label = { Text("API Key") },
                placeholder = { Text(preset.keyHint) },
                visualTransformation = PasswordVisualTransformation(),
                singleLine = true,
            )
        }
        OutlinedTextField(
            value = profile.model,
            onValueChange = { profile = profile.copy(model = it) },
            modifier = Modifier.fillMaxWidth(),
            label = { Text("模型") },
            placeholder = { Text(if (preset.model.isEmpty()) "模型名" else preset.model) },
            singleLine = true,
        )
        OutlinedTextField(
            value = profile.routerModel,
            onValueChange = { profile = profile.copy(routerModel = it) },
            modifier = Modifier.fillMaxWidth(),
            label = { Text("路由模型") },
            placeholder = { Text("同上") },
            singleLine = true,
        )
        OutlinedTextField(
            value = profile.baseUrl,
            onValueChange = { profile = profile.copy(baseUrl = it) },
            modifier = Modifier.fillMaxWidth(),
            label = { Text("API 地址") },
            singleLine = true,
        )
        if (preset.useOpenAiApi) {
            SwitchRow("模型支持图片", profile.vision) {
                profile = profile.copy(vision = it)
            }
        }
        Text(preset.note, style = MaterialTheme.typography.bodySmall)

        SwitchRow("复制前确认", confirmClipboard) { confirmClipboard = it }
        SwitchRow("允许记忆工具", memoryTools) { memoryTools = it }
        SwitchRow("显示调用轨迹", showTrace) { showTrace = it }

        Text("AI 眼镜", style = MaterialTheme.typography.titleMedium)
        SwitchRow("连接 AI 眼镜", linkEnabled) { linkEnabled = it }
        if (linkEnabled) {
            OutlinedTextField(
                value = linkHost,
                onValueChange = { linkHost = it },
                modifier = Modifier.fillMaxWidth(),
                label = { Text("地址（留空则用 NsdManager 自动发现）") },
                singleLine = true,
            )
            OutlinedTextField(
                value = linkCode,
                onValueChange = { linkCode = it },
                modifier = Modifier.fillMaxWidth(),
                label = { Text("首次配对码（眼镜显示）") },
                singleLine = true,
            )
        }

        Card(modifier = Modifier.fillMaxWidth()) {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("保存后重启 Agent。", style = MaterialTheme.typography.bodySmall)
                Button(
                    onClick = {
                        settings.providerId = providerId
                        settings.saveProfile(providerId, profile)
                        settings.confirmClipboard = confirmClipboard
                        settings.memoryTools = memoryTools
                        settings.showTrace = showTrace
                        settings.linkEnabled = linkEnabled
                        settings.linkHost = linkHost
                        onSave()
                    },
                    modifier = Modifier.fillMaxWidth(),
                ) { Text("保存并重启") }
            }
        }
    }
}

@Composable
private fun SwitchRow(label: String, checked: Boolean, onChange: (Boolean) -> Unit) {
    Row(verticalAlignment = Alignment.CenterVertically) {
        Text(label, modifier = Modifier.weight(1f))
        Switch(checked = checked, onCheckedChange = onChange)
    }
}
