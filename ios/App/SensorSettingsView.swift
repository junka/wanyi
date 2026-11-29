import SwiftUI

/// Sensor triggers and the local rules that answer them. Edits apply at
/// once to the running agent (no restart, the conversation is kept).
struct SensorSettingsView: View {
    @EnvironmentObject private var session: AgentSession
    @EnvironmentObject private var settings: AgentSettings
    @EnvironmentObject private var wakeListener: WakeWordListener

    @State private var reading = ""
    @State private var testEventId: UInt32 = 0

    private var limitInvalid: Bool {
        !settings.thresholdLimit.trimmingCharacters(in: .whitespaces).isEmpty &&
            AgentSettings.parseNumber(settings.thresholdLimit) == nil
    }

    var body: some View {
        Form {
            Section {
                Toggle("语音唤醒", isOn: $settings.wakeWordEnabled)
                LabeledContent("唤醒词") {
                    TextField("你好万一", text: $settings.wakePhrase)
                        .multilineTextAlignment(.trailing)
                }
                LabeledContent("回复") {
                    TextField("我在，请说", text: $settings.wakeReply)
                        .multilineTextAlignment(.trailing)
                }
                if settings.wakeWordEnabled {
                    LabeledContent("状态", value: wakeListener.status.label)
                        .foregroundStyle(wakeListener.status == .listening ? .green : .secondary)
                }
                Button("模拟唤醒", systemImage: "waveform") {
                    test(.wakeWord, value: settings.wakePhrase)
                }
            } header: {
                Text("唤醒词")
            } footer: {
                Text("开启后，应用在前台时用本机语音识别监听唤醒词（需要麦克风与语音识别权限），切到后台即停止。")
            }

            Section {
                Toggle("摇一摇触发", isOn: $settings.shakeEnabled)
                LabeledContent("回复") {
                    TextField("收到手势", text: $settings.gestureReply)
                        .multilineTextAlignment(.trailing)
                }
                Button("模拟手势", systemImage: "hand.wave") { test(.gesture, value: "摇一摇") }
            } header: {
                Text("手势")
            }

            Section {
                LabeledContent("阈值") {
                    TextField("留空则每次都告警", text: $settings.thresholdLimit)
                        .keyboardType(.numbersAndPunctuation)
                        .multilineTextAlignment(.trailing)
                        .foregroundStyle(limitInvalid ? .red : .primary)
                }
                Picker("告警条件", selection: $settings.alertAbove) {
                    Text("高于阈值").tag(true)
                    Text("低于阈值").tag(false)
                }
                HStack {
                    TextField("模拟读数", text: $reading)
                        .keyboardType(.numbersAndPunctuation)
                    Button("发送") {
                        let value = reading.trimmingCharacters(in: .whitespaces)
                            .replacingOccurrences(of: ",", with: ".")
                        test(.threshold, value: value)
                    }
                    .disabled(reading.trimmingCharacters(in: .whitespaces).isEmpty)
                }
            } header: {
                Text("阈值")
            } footer: {
                Text(limitInvalid ? "阈值不是有效数字，当前按“每次都告警”处理。"
                    : "读数满足告警条件时调用 sensor_alert 工具，否则回复“正常”。")
            }

            if testEventId != 0 {
                Section("最近一次结果") {
                    if let reply = testReply {
                        Text(reply.text).foregroundStyle(reply.role == .error ? .red : .primary)
                    } else {
                        ProgressView()
                    }
                }
            }
        }
        .navigationTitle("传感器")
        .navigationBarTitleDisplayMode(.inline)
        .onChange(of: settings.sensorSignature) { _, _ in session.sensorSettingsChanged() }
    }

    private var testReply: ChatMessage? {
        session.messages.last { $0.eventId == testEventId && $0.role != .user }
    }

    private func test(_ sensor: AgentSensor, value: String) {
        testEventId = session.send(sensor: sensor, value: value.isEmpty ? nil : value)
    }
}
