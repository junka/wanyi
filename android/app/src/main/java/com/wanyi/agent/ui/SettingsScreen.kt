package com.wanyi.agent.ui

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Sensors
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import com.wanyi.agent.AppSettings
import com.wanyi.agent.LinkStatus
import com.wanyi.agent.ProviderPreset
import com.wanyi.agent.ProviderProfile

/**
 * Settings of ios/App/SettingsView.swift: the model provider (one profile per
 * provider), the glasses entry, tools and memory, sensors, debugging.
 * 取消 drops the edits; 保存 writes them and asks for a restart when the
 * agent's configuration changed. Show Trace and clearing the conversation
 * apply at once, as on iOS.
 */
@Composable
fun SettingsScreen(
    settings: AppSettings,
    router: String,
    link: LinkStatus?,
    showTrace: Boolean,
    onShowTraceChange: (Boolean) -> Unit,
    onClearConversation: () -> Unit,
    onOpenGlasses: () -> Unit,
    onOpenSensors: () -> Unit,
    onCancel: () -> Unit,
    /** Saved; restart the agent when [restart] is true. */
    onSaved: (restart: Boolean) -> Unit,
) {
    var providerId by remember { mutableStateOf(settings.providerId) }
    val drafts = remember { mutableStateMapOf<String, ProviderProfile>() }
    var confirmClipboard by remember { mutableStateOf(settings.confirmClipboard) }
    var memoryTools by remember { mutableStateOf(settings.memoryTools) }

    val preset = ProviderPreset.find(providerId)
    val draft = drafts[providerId] ?: settings.profile(providerId)
    fun edit(change: (ProviderProfile) -> ProviderProfile) {
        drafts[providerId] = change(draft)
    }

    fun save() {
        var changed = providerId != settings.providerId ||
            confirmClipboard != settings.confirmClipboard || memoryTools != settings.memoryTools
        drafts.forEach { (id, profile) ->
            val clean = ProviderProfile(
                apiKey = profile.apiKey.trim(),
                model = profile.model.trim(),
                routerModel = profile.routerModel.trim(),
                baseUrl = profile.baseUrl.trim(),
                vision = profile.vision,
            )
            if (clean != settings.profile(id)) {
                settings.saveProfile(id, clean)
                changed = changed || id == providerId
            }
        }
        settings.providerId = providerId
        settings.confirmClipboard = confirmClipboard
        settings.memoryTools = memoryTools
        // The core reads its configuration at start; rebuild it on change.
        onSaved(changed)
    }

    Scaffold(topBar = {
        PageTopBar(
            "设置",
            leadingText = "取消", onLeading = onCancel,
            actions = {
                TextButton(onClick = ::save) {
                    Text("保存", fontWeight = FontWeight.SemiBold)
                }
            },
        )
    }) { padding ->
        Column(
            Modifier
                .padding(padding)
                .fillMaxSize()
                .verticalScroll(rememberScrollState())
                .navigationBarsPadding(),
        ) {
            FormSection(
                header = "模型",
                footer = "${preset.note} Key 保存在本机的应用私有存储里，每个厂商各存一份。" +
                    "没配 Key 时用离线 Stub 后端（输入 “tool:文字” 可测试工具调用）。" +
                    "路由模型判断每条消息归哪个任务，建议用便宜的小模型。当前任务归属：$router。",
            ) {
                PickerRow("厂商", providerId, ProviderPreset.all.map { it.id to it.name }) { providerId = it }
                FormDivider()
                FieldRow(draft.apiKey, { v -> edit { it.copy(apiKey = v) } }, preset.keyHint.ifEmpty { "API Key" },
                    secure = true)
                FormDivider()
                LabeledFieldRow("模型", draft.model, { v -> edit { it.copy(model = v) } },
                    preset.model.ifEmpty { "模型名" })
                FormDivider()
                LabeledFieldRow("路由模型", draft.routerModel, { v -> edit { it.copy(routerModel = v) } }, "同上")
                FormDivider()
                FieldRow(draft.baseUrl, { v -> edit { it.copy(baseUrl = v) } }, "API 地址",
                    keyboardType = KeyboardType.Uri)
                if (preset.useOpenAiApi) {
                    FormDivider()
                    ToggleRow("模型支持图片", draft.vision) { v -> edit { it.copy(vision = v) } }
                }
                if (preset.baseUrl.isNotEmpty() && draft.baseUrl != preset.baseUrl) {
                    FormDivider()
                    ButtonRow("恢复默认地址") { edit { it.copy(baseUrl = preset.baseUrl) } }
                }
            }

            FormSection(
                header = "设备连接",
                footer = "眼镜在本机局域网内与手机配对，眼镜上的任务路由和大模型请求由手机代为完成。",
            ) {
                NavigationRow("AI 眼镜", icon = EyeglassesIcon, value = link?.state?.label ?: "未开启",
                    onClick = onOpenGlasses)
            }

            FormSection(header = "工具与记忆", footer = "可用工具：current_time、device_info、copy_to_clipboard。") {
                ToggleRow("复制到剪贴板前询问", confirmClipboard) { confirmClipboard = it }
                FormDivider()
                ToggleRow("允许模型记住事实", memoryTools) { memoryTools = it }
            }

            FormSection(header = "传感器", footer = "传感器事件由本机规则引擎直接回应，不调用模型。") {
                NavigationRow("唤醒词、手势与阈值", icon = Icons.Outlined.Sensors, onClick = onOpenSensors)
            }

            FormSection(header = "调试") {
                ToggleRow("显示 Trace", showTrace, onChange = onShowTraceChange)
                FormDivider()
                ButtonRow("清空对话记录", destructive = true, onClick = onClearConversation)
            }
        }
    }
}
