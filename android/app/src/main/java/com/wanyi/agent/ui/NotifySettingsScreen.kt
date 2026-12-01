package com.wanyi.agent.ui

import android.app.TimePickerDialog
import android.content.Intent
import android.provider.Settings
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.Remove
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import com.wanyi.agent.NotifyLevel
import com.wanyi.agent.NotifyRules
import com.wanyi.agent.NotifyStore

/**
 * Settings › AI 眼镜 › 通知转发 (ios/App/NotifySettings.swift). The rules are
 * the same JSON the glasses filter with; on Android the phone app reads the
 * notifications itself (notification access) and forwards them over Wi-Fi.
 */
@Composable
fun NotifySettingsScreen(store: NotifyStore, onBack: () -> Unit) {
    val context = LocalContext.current
    val rules = store.rules
    var newApp by remember { mutableStateOf("") }
    var importantText by remember { mutableStateOf(rules.important.joinToString("，")) }
    var ignoreText by remember { mutableStateOf(rules.ignore.joinToString("，")) }
    var access by remember { mutableStateOf(store.listenerEnabled()) }

    // Re-read the access switch when coming back from the system page.
    val lifecycle = LocalLifecycleOwner.current.lifecycle
    DisposableEffect(lifecycle) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_RESUME) access = store.listenerEnabled()
        }
        lifecycle.addObserver(observer)
        onDispose {
            lifecycle.removeObserver(observer)
            store.update { it.copy(important = words(importantText), ignore = words(ignoreText)) }
        }
    }

    Scaffold(topBar = { PageTopBar("通知转发", onBack = onBack) }) { padding ->
        Column(Modifier.padding(padding).fillMaxSize().verticalScroll(rememberScrollState()).navigationBarsPadding()) {
            FormSection(
                footer = "本 App 读取手机通知，经 Wi-Fi 链路转发给眼镜；需要在系统设置里给“Agent 通知转发”开启通知使用权。" +
                    "这里的规则会同步到眼镜，在眼镜上过滤。",
            ) {
                ToggleRow("把手机通知转发到眼镜", rules.enabled) { v -> store.update { it.copy(enabled = v) } }
                FormDivider()
                NavigationRow("通知使用权", value = if (access) "已开启" else "未开启") {
                    context.startActivity(Intent(Settings.ACTION_NOTIFICATION_LISTENER_SETTINGS))
                }
            }

            if (rules.enabled) {
                FormSection(header = "按类别") {
                    NotifyRules.CATEGORY_ORDER.forEachIndexed { index, (id, label) ->
                        if (index > 0) FormDivider()
                        val levels = if (id == "incoming_call") NotifyLevel.entries
                                     else NotifyLevel.entries.filter { it != NotifyLevel.RING }
                        PickerRow(label, rules.categories[id] ?: NotifyRules.DEFAULT_CATEGORIES[id] ?: NotifyLevel.SHOW,
                            levels.map { it to it.label }) { level ->
                            store.update { it.copy(categories = it.categories + (id to level)) }
                        }
                    }
                }

                val appLevels: List<Pair<NotifyLevel?, String>> = listOf<Pair<NotifyLevel?, String>>(null to "按类别") +
                    NotifyLevel.entries.filter { it != NotifyLevel.RING }.map { it to it.label }
                val seen = store.stats.map { it.id }.toSet()
                FormSection(
                    header = "按 App",
                    footer = "推送很多又不重要的 App 可以设为“关闭”或“只计数”。App 的设置优先于类别；" +
                        "微信、QQ 的语音和视频通话仍按来电提醒。最多 32 个 App。",
                ) {
                    if (store.stats.isEmpty() && rules.apps.isEmpty()) {
                        Text("眼镜收到通知后，这里会按次数列出推送过的 App。",
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.padding(horizontal = 16.dp, vertical = 12.dp))
                        FormDivider()
                    }
                    store.stats.forEach { stat ->
                        PickerRow("${stat.label}\n收到 ${stat.count} 条 · 显示 ${stat.shown} · 过滤 ${stat.filtered}",
                            store.level(stat.id), appLevels) { store.setLevel(it, stat.id) }
                        FormDivider()
                    }
                    rules.apps.keys.filter { it !in seen }.sorted().forEach { id ->
                        PickerRow(id, store.level(id), appLevels) { store.setLevel(it, id) }
                        FormDivider()
                    }
                    FormRow {
                        FormTextField(newApp, { newApp = it }, "包名，如 com.taobao.taobao", Modifier.weight(1f))
                        TextButton(onClick = {
                            store.setLevel(NotifyLevel.OFF, newApp.trim())
                            newApp = ""
                        }, enabled = newApp.isNotBlank()) { Text("关闭") }
                    }
                }

                FormSection(
                    header = "关键词",
                    footer = "含重要词的通知会振动并朗读（如验证码、取件码）；含忽略词的通知直接丢弃（如短信广告的“退订”）。" +
                        "来电不受忽略词影响。用逗号分隔，离开本页时保存。",
                ) {
                    FieldRow(importantText, { importantText = it }, "重要词，用逗号分隔")
                    FormDivider()
                    FieldRow(ignoreText, { ignoreText = it }, "忽略词，用逗号分隔")
                }

                FormSection(header = "免打扰") {
                    ToggleRow("免打扰时段", rules.quietEnabled) { v -> store.update { it.copy(quietEnabled = v) } }
                    if (rules.quietEnabled) {
                        FormDivider()
                        TimeRow("开始", rules.quietFrom) { t -> store.update { it.copy(quietFrom = t) } }
                        FormDivider()
                        TimeRow("结束", rules.quietTo) { t -> store.update { it.copy(quietTo = t) } }
                        FormDivider()
                        ToggleRow("来电仍然提醒", rules.quietCalls) { v -> store.update { it.copy(quietCalls = v) } }
                    }
                }

                FormSection(
                    header = "其他",
                    footer = "超过条数的通知只计数，不显示，避免群消息刷屏。",
                ) {
                    FormRow {
                        Text("同一 App 每分钟最多显示", modifier = Modifier.weight(1f))
                        Text(if (rules.burstMax == 0) "不限" else "${rules.burstMax} 条",
                            color = MaterialTheme.colorScheme.onSurfaceVariant)
                        IconButton(onClick = { store.update { it.copy(burstMax = it.burstMax - 1) } },
                            enabled = rules.burstMax > 0) { Icon(Icons.Filled.Remove, "减少") }
                        IconButton(onClick = { store.update { it.copy(burstMax = it.burstMax + 1) } },
                            enabled = rules.burstMax < 10) { Icon(Icons.Filled.Add, "增加") }
                    }
                    FormDivider()
                    ToggleRow("微信、QQ 通话按来电提醒", rules.imCalls) { v -> store.update { it.copy(imCalls = v) } }
                    FormDivider()
                    ToggleRow("摘下眼镜时不显示", rules.onlyWhenWorn) { v -> store.update { it.copy(onlyWhenWorn = v) } }
                }
            }
        }
    }
}

@Composable
private fun TimeRow(label: String, value: String, onChange: (String) -> Unit) {
    val context = LocalContext.current
    FormRow(onClick = {
        val parts = value.split(':').mapNotNull { it.toIntOrNull() }
        TimePickerDialog(context, { _, hour, minute -> onChange("%02d:%02d".format(hour, minute)) },
            parts.getOrElse(0) { 0 }, parts.getOrElse(1) { 0 }, true).show()
    }) {
        Text(label, modifier = Modifier.weight(1f))
        Text(value, color = MaterialTheme.colorScheme.primary)
    }
}

/** Up to 12 words split on commas, 、 and spaces. */
private fun words(text: String): List<String> =
    text.split(',', '，', '、', ' ').map { it.trim() }.filter { it.isNotEmpty() }.take(12)
