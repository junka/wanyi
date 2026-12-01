package com.wanyi.agent.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.Remove
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.wanyi.agent.RunBackdrop
import com.wanyi.agent.WorkoutStore
import com.wanyi.agent.clockText
import com.wanyi.agent.paceText
import com.wanyi.agent.Sport
import com.wanyi.agent.speedText
import com.wanyi.agent.nav.MapApps
import com.wanyi.agent.nav.NavGuidance
import com.wanyi.agent.nav.NavigationWatch

/**
 * Running with the glasses (ios/App/RunSettingsView.swift): start / pause /
 * end, the heart rate strap, and what the run screen shows behind its numbers.
 */
@Composable
fun RunSettingsScreen(
    store: WorkoutStore,
    nav: NavGuidance,
    glassesConnected: Boolean,
    /** Ask for location (and Bluetooth) permission, then run [then]. */
    withPermissions: (then: () -> Unit) -> Unit,
    /** Ask for the microphone and the capture consent, then start following the map app. */
    onStartNavSync: () -> Unit,
    onBack: () -> Unit,
) {
    val ride = store.sport == Sport.RIDE
    val word = store.sport.label
    Scaffold(topBar = { PageTopBar("跑步与骑行", onBack = onBack) }) { padding ->
        Column(Modifier.padding(padding).fillMaxSize().verticalScroll(rememberScrollState()).navigationBarsPadding()) {
            FormSection(
                header = word,
                footer = if (glassesConnected) "每 5 秒把${if (ride) "速度" else "配速"}、距离和心率发给眼镜。也可以对眼镜说“开始跑步”“暂停跑步”“结束跑步”。"
                         else "眼镜未连接：照常记录，连上后眼镜显示运动屏。熄屏时通知栏会显示“正在运动”。",
            ) {
                if (store.phase == WorkoutStore.Phase.IDLE) {
                    PickerRow("运动", store.sport, Sport.entries.map { it to it.label }) { store.changeSport(it) }
                } else {
                    ValueRow("运动", word)
                }
                FormDivider()
                Row(Modifier.fillMaxWidth().padding(vertical = 12.dp)) {
                    Stat(clockText(store.seconds), "用时", Modifier.weight(1f))
                    Stat("%.2f".format(store.meters / 1000), "公里", Modifier.weight(1f))
                    if (ride) Stat(speedText(store.pace), "公里/时", Modifier.weight(1f))
                    else Stat(paceText(store.pace), "配速", Modifier.weight(1f))
                    Stat(if (store.heartRate > 0) "${store.heartRate}" else "--", "心率", Modifier.weight(1f))
                }
                FormDivider()
                when (store.phase) {
                    WorkoutStore.Phase.IDLE -> ButtonRow("开始$word") { withPermissions { store.start() } }
                    WorkoutStore.Phase.RUNNING -> {
                        ButtonRow("暂停") { store.pause() }
                        FormDivider()
                        ButtonRow("结束$word", destructive = true) { store.end() }
                    }
                    WorkoutStore.Phase.PAUSED -> {
                        ButtonRow("继续") { store.resume() }
                        FormDivider()
                        ButtonRow("结束$word", destructive = true) { store.end() }
                    }
                }
                if (store.lastNote.isNotEmpty()) {
                    FormDivider()
                    Text(store.lastNote, style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(horizontal = 16.dp, vertical = 10.dp))
                }
            }

            MapNavigationSection(nav, onStartNavSync)

            FormSection(
                header = "心率",
                footer = "心率带，或打开了心率广播的手环、手表，每秒更新。小米手环、手表：在手环的“设置 › 心率广播”" +
                    "（或运动中的“心率广播”）打开后点“搜索蓝牙心率设备”。眼镜会按数据新旧把心率标成断开。",
            ) {
                ValueRow("当前来源", store.heartRateSource)
                FormDivider()
                ValueRow("心率带", store.strapName?.let { "$it · ${store.strapState}" } ?: "未设置")
                if (store.scanning) {
                    FormDivider()
                    FormRow {
                        CircularProgressIndicator(Modifier.size(18.dp), strokeWidth = 2.dp)
                        Text("正在搜索心率设备…", color = MaterialTheme.colorScheme.onSurfaceVariant)
                    }
                }
                store.found.forEach { (address, name) ->
                    FormDivider()
                    ButtonRow(name) { store.connect(address, name) }
                }
                FormDivider()
                ButtonRow(if (store.scanning) "停止搜索" else "搜索蓝牙心率设备") {
                    if (store.scanning) store.stopScan() else withPermissions { store.scan() }
                }
                if (store.strapName != null) {
                    FormDivider()
                    ButtonRow("忘记心率带", destructive = true) { store.forgetStrap() }
                }
            }

            FormSection(
                header = "眼镜显示",
                footer = "背景是地图时，线路图调暗铺在跑步数据后面；转向提示只显示下一个路口。" +
                    "心率区间按最大心率划分（Z5 为 90% 以上），持续偏高时眼镜会提醒。",
            ) {
                PickerRow("导航时的背景", store.backdrop, RunBackdrop.entries.map { it to it.label }) {
                    store.changeBackdrop(it)
                }
                FormDivider()
                FormRow {
                    Text("最大心率 ${store.maxHeartRate}", modifier = Modifier.weight(1f))
                    IconButton(onClick = { store.changeMaxHeartRate(store.maxHeartRate - 1) },
                        enabled = store.maxHeartRate > 120) { Icon(Icons.Filled.Remove, "减少") }
                    IconButton(onClick = { store.changeMaxHeartRate(store.maxHeartRate + 1) },
                        enabled = store.maxHeartRate < 220) { Icon(Icons.Filled.Add, "增加") }
                }
            }
        }
    }
}

/**
 * Following a map app's guidance: which app is navigating, and the switch
 * for hearing its voice prompts (they become the glasses' turn card).
 */
@Composable
private fun MapNavigationSection(nav: NavGuidance, onStart: () -> Unit) {
    val navigating = NavigationWatch.navigating
    FormSection(
        header = "地图导航",
        footer = "在高德等地图 App 里开始骑行或步行导航，眼镜会显示下一个路口的转向、距离和路名。" +
            "转向信息来自地图 App 的语音播报：本 App 只收听地图 App 的声音，在手机上离线识别，不上传。" +
            "开始时系统会询问是否允许录制，请选“开始”。" +
            (if (nav.modelAvailable) "" else "（语音识别模型缺失，请先运行 android/scripts/fetch_speech.sh。）"),
        footerColor = if (nav.error != null) DestructiveRed else androidx.compose.ui.graphics.Color.Unspecified,
    ) {
        ValueRow("正在导航", navigating?.let { MapApps.label(it) } ?: "没有地图 App 在导航")
        FormDivider()
        if (nav.capturing) {
            ButtonRow("停止同步导航", destructive = true) { nav.stop() }
        } else {
            ButtonRow("同步地图导航到眼镜", enabled = nav.modelAvailable, onClick = onStart)
        }
        nav.error?.let {
            FormDivider()
            Text(it, color = DestructiveRed, style = MaterialTheme.typography.bodySmall,
                modifier = Modifier.padding(horizontal = 16.dp, vertical = 10.dp))
        }
        if (nav.lastPrompt.isNotEmpty()) {
            FormDivider()
            ValueRow("最近播报", nav.lastPrompt)
        }
        nav.current?.let { g ->
            FormDivider()
            val turn = TURN_LABELS[g.turn] ?: g.turn.ifEmpty { "—" }
            val distance = if (g.meters >= 0) "${g.meters} 米 · " else ""
            ValueRow("眼镜显示", "$distance$turn${if (g.street.isNotEmpty()) " · ${g.street}" else ""}")
        }
    }
}

private val TURN_LABELS = mapOf(
    "straight" to "直行", "left" to "左转", "right" to "右转", "slight_left" to "向左前方",
    "slight_right" to "向右前方", "u_turn" to "掉头", "arrive" to "到达",
)

@Composable
private fun Stat(value: String, caption: String, modifier: Modifier) {
    Column(modifier, horizontalAlignment = Alignment.CenterHorizontally, verticalArrangement = Arrangement.spacedBy(2.dp)) {
        Text(value, style = MaterialTheme.typography.titleLarge.copy(fontWeight = FontWeight.Bold))
        Text(caption, style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)
    }
}
