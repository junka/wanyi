package com.wanyi.agent.ui

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.DirectionsRun
import androidx.compose.material.icons.outlined.NotificationsActive
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import com.wanyi.agent.AgentEngine
import com.wanyi.agent.AppSettings
import com.wanyi.agent.LinkStatus

val AgentEngine.LinkState.label: String
    get() = when (this) {
        AgentEngine.LinkState.OFF -> "未开启"
        AgentEngine.LinkState.SEARCHING -> "正在寻找眼镜"
        AgentEngine.LinkState.CONNECTING -> "连接中"
        AgentEngine.LinkState.PAIRING_REQUIRED -> "需要配对"
        AgentEngine.LinkState.CONNECTED -> "已连接"
        AgentEngine.LinkState.RETRYING -> "重新连接中"
    }

/** The colour of the glasses icon in the chat toolbar. */
val AgentEngine.LinkState.symbolColor: Color
    get() = when (this) {
        AgentEngine.LinkState.CONNECTED -> Green
        AgentEngine.LinkState.PAIRING_REQUIRED -> Orange
        AgentEngine.LinkState.OFF -> Color.Gray
        else -> Color(0xFFFFCC00)
    }

/**
 * Pairing and status of the AI glasses link, as ios/App/GlassesSettingsView.swift.
 * The address, port and on/off switch apply with a restart of the agent;
 * pairing, test events and forgetting go to the running one.
 */
@Composable
fun GlassesSettingsScreen(
    settings: AppSettings,
    link: LinkStatus?,
    battery: Int?,
    onApply: () -> Unit,
    onPair: (String) -> Unit,
    onTestSensor: (AgentEngine.Sensor) -> Unit,
    onForget: () -> Unit,
    onOpenRun: () -> Unit,
    onOpenNotify: () -> Unit,
    /** The glasses found on the network ("name · host:port"), if any. */
    discovered: String?,
    onBack: () -> Unit,
) {
    var enabled by remember { mutableStateOf(settings.linkEnabled) }
    var host by remember { mutableStateOf(settings.linkHost) }
    var port by remember { mutableStateOf(settings.linkPort.toString()) }
    var code by remember { mutableStateOf("") }
    var confirmForget by remember { mutableStateOf(false) }

    val dirty = enabled != settings.linkEnabled || host != settings.linkHost ||
        (port.toIntOrNull() ?: 47100) != settings.linkPort

    Scaffold(topBar = { PageTopBar("AI 眼镜", onBack = onBack) }) { padding ->
        Column(
            Modifier.padding(padding).fillMaxSize().verticalScroll(rememberScrollState()).navigationBarsPadding(),
        ) {
            FormSection(
                footer = "地址留空时通过局域网 mDNS（_wanyi._tcp）自动寻找眼镜，眼镜和手机需在同一局域网。" +
                    (discovered?.let { "已找到：$it。" } ?: ""),
            ) {
                ToggleRow("连接 AI 眼镜", enabled) { enabled = it }
                FormDivider()
                LabeledFieldRow("地址", host, { host = it }, "自动发现", keyboardType = KeyboardType.Uri)
                FormDivider()
                LabeledFieldRow("端口", port, { v -> port = v.filter(Char::isDigit) }, "47100",
                    keyboardType = KeyboardType.Number)
                if (dirty) {
                    FormDivider()
                    ButtonRow("应用") {
                        settings.linkEnabled = enabled
                        settings.linkHost = host.trim()
                        settings.linkPort = port.toIntOrNull() ?: 47100
                        onApply()
                    }
                }
            }

            FormSection(footer = "跑步、骑行时眼镜显示配速或速度、心率、距离，以及地图 App 的导航转向；心率来自蓝牙心率带或手环的心率广播。") {
                NavigationRow("跑步与骑行", icon = Icons.AutoMirrored.Outlined.DirectionsRun, onClick = onOpenRun)
            }

            if (link != null) {
                FormSection(header = "状态") {
                    ValueRow("连接", link.state.label)
                    if (link.peerName.isNotEmpty()) { FormDivider(); ValueRow("眼镜", link.peerName) }
                    if (link.host.isNotEmpty()) { FormDivider(); ValueRow("地址", link.host) }
                    if (battery != null) { FormDivider(); ValueRow("电量", "$battery%") }
                    if (link.detail.isNotEmpty() && link.state != AgentEngine.LinkState.CONNECTED) {
                        FormDivider()
                        Text(link.detail, style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.padding(horizontal = 16.dp, vertical = 10.dp))
                    }
                }

                FormSection(footer = "来电、短信、微信等手机通知在眼镜上怎么提醒，哪些 App 不转发。") {
                    NavigationRow("通知转发", icon = Icons.Outlined.NotificationsActive, onClick = onOpenNotify)
                }

                FormSection(header = "配对", footer = "配对一次后，之后的连接用保存在本机的密钥自动认证。") {
                    FieldRow(code, { v -> code = v.filter(Char::isDigit).take(6) }, "眼镜上显示的 6 位配对码",
                        keyboardType = KeyboardType.NumberPassword)
                    FormDivider()
                    ButtonRow("配对", enabled = code.length == 6) {
                        onPair(code)
                        code = ""
                    }
                }

                if (link.state == AgentEngine.LinkState.CONNECTED) {
                    FormSection(header = "测试") {
                        ButtonRow("让眼镜模拟唤醒词") { onTestSensor(AgentEngine.Sensor.WAKE_WORD) }
                        FormDivider()
                        ButtonRow("让眼镜模拟手势") { onTestSensor(AgentEngine.Sensor.GESTURE) }
                    }
                }

                FormSection {
                    ButtonRow("取消与这副眼镜的配对", destructive = true) { confirmForget = true }
                }
            }
        }
    }

    if (confirmForget) {
        AlertDialog(
            onDismissRequest = { confirmForget = false },
            text = { Text("取消配对后需要重新输入配对码。") },
            confirmButton = {
                TextButton(onClick = { onForget(); confirmForget = false }) {
                    Text("取消配对", color = DestructiveRed)
                }
            },
            dismissButton = { TextButton(onClick = { confirmForget = false }) { Text("返回") } },
        )
    }
}
