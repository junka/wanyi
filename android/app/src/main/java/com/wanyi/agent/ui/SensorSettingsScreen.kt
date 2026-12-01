package com.wanyi.agent.ui

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.GraphicEq
import androidx.compose.material.icons.outlined.WavingHand
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import com.wanyi.agent.AgentEngine
import com.wanyi.agent.AppSettings
import com.wanyi.agent.ChatMessage

/**
 * Sensor triggers and the local rules that answer them, as
 * ios/App/SensorSettingsView.swift. Edits apply at once to the running agent
 * (no restart, the conversation is kept).
 */
@Composable
fun SensorSettingsScreen(
    settings: AppSettings,
    messages: List<ChatMessage>,
    /** Settings changed: push the rules and the shake switch to the app. */
    onChanged: () -> Unit,
    /** Sends a test event; returns its event id (0 when refused). */
    onTest: (AgentEngine.Sensor, String) -> Long,
    /** The wake word listener's status line, and whether it is listening. */
    wakeStatus: String,
    wakeListening: Boolean,
    /** Ask for the microphone, then run the action. */
    withMicrophone: (then: () -> Unit) -> Unit,
    onBack: () -> Unit,
) {
    var wakeEnabled by remember { mutableStateOf(settings.wakeWordEnabled) }
    var wakePhrase by remember { mutableStateOf(settings.wakePhrase) }
    var wakeReply by remember { mutableStateOf(settings.wakeReply) }
    var shakeEnabled by remember { mutableStateOf(settings.shakeEnabled) }
    var gestureReply by remember { mutableStateOf(settings.gestureReply) }
    var limit by remember { mutableStateOf(settings.thresholdLimit) }
    var alertAbove by remember { mutableStateOf(settings.alertAbove) }
    var reading by remember { mutableStateOf("") }
    var testEventId by remember { mutableLongStateOf(0L) }

    val limitInvalid = limit.isNotBlank() && AppSettings.parseNumber(limit) == null

    fun test(sensor: AgentEngine.Sensor, value: String) {
        testEventId = onTest(sensor, value)
    }

    Scaffold(topBar = { PageTopBar("传感器", onBack = onBack) }) { padding ->
        Column(
            Modifier.padding(padding).fillMaxSize().verticalScroll(rememberScrollState()).navigationBarsPadding(),
        ) {
            FormSection(
                header = "唤醒词",
                footer = "开启后，应用在前台时用系统语音识别监听唤醒词（需要麦克风权限），切到后台即停止。" +
                    "识别由系统语音服务完成（小米手机为小爱语音引擎），可能经过网络。",
            ) {
                ToggleRow("语音唤醒", wakeEnabled) { on ->
                    val apply = { wakeEnabled = on; settings.wakeWordEnabled = on; onChanged() }
                    if (on) withMicrophone(apply) else apply()
                }
                FormDivider()
                LabeledFieldRow("唤醒词", wakePhrase, { wakePhrase = it; settings.wakePhrase = it; onChanged() },
                    "你好万一")
                FormDivider()
                LabeledFieldRow("回复", wakeReply, { wakeReply = it; settings.wakeReply = it; onChanged() },
                    "我在，请说")
                if (wakeEnabled) {
                    FormDivider()
                    FormRow {
                        Text("状态", modifier = Modifier.weight(1f))
                        Text(wakeStatus, color = if (wakeListening) Green
                             else androidx.compose.material3.MaterialTheme.colorScheme.onSurfaceVariant)
                    }
                }
                FormDivider()
                ButtonRow("模拟唤醒", icon = Icons.Outlined.GraphicEq) {
                    test(AgentEngine.Sensor.WAKE_WORD, wakePhrase)
                }
            }

            FormSection(header = "手势") {
                ToggleRow("摇一摇触发", shakeEnabled) {
                    shakeEnabled = it; settings.shakeEnabled = it; onChanged()
                }
                FormDivider()
                LabeledFieldRow("回复", gestureReply, { gestureReply = it; settings.gestureReply = it; onChanged() },
                    "收到手势")
                FormDivider()
                ButtonRow("模拟手势", icon = Icons.Outlined.WavingHand) {
                    test(AgentEngine.Sensor.GESTURE, "摇一摇")
                }
            }

            FormSection(
                header = "阈值",
                footer = if (limitInvalid) "阈值不是有效数字，当前按“每次都告警”处理。"
                         else "读数满足告警条件时调用 sensor_alert 工具，否则回复“正常”。",
                footerColor = if (limitInvalid) DestructiveRed else androidx.compose.ui.graphics.Color.Unspecified,
            ) {
                LabeledFieldRow("阈值", limit, { limit = it; settings.thresholdLimit = it; onChanged() },
                    "留空则每次都告警", keyboardType = KeyboardType.Decimal, isError = limitInvalid)
                FormDivider()
                PickerRow("告警条件", alertAbove, listOf(true to "高于阈值", false to "低于阈值")) {
                    alertAbove = it; settings.alertAbove = it; onChanged()
                }
                FormDivider()
                FormRow {
                    FormTextField(reading, { reading = it }, "模拟读数", Modifier.weight(1f),
                        keyboardType = KeyboardType.Decimal)
                    TextButton(
                        onClick = { test(AgentEngine.Sensor.THRESHOLD, reading.trim().replace(',', '.')) },
                        enabled = reading.isNotBlank(),
                    ) { Text("发送") }
                }
            }

            if (testEventId != 0L) {
                val reply = messages.lastOrNull { it.eventId == testEventId && it.role != ChatMessage.Role.USER }
                FormSection(header = "最近一次结果") {
                    FormRow {
                        if (reply == null) {
                            CircularProgressIndicator(Modifier.size(20.dp), strokeWidth = 2.dp)
                        } else {
                            Text(reply.text, color = if (reply.role == ChatMessage.Role.ERROR) DestructiveRed
                                                     else androidx.compose.ui.graphics.Color.Unspecified)
                        }
                    }
                }
            }
        }
    }
}
