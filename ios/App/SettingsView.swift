import SwiftUI

struct SettingsView: View {
    @EnvironmentObject private var session: AgentSession
    @EnvironmentObject private var settings: AgentSettings
    @Environment(\.dismiss) private var dismiss

    @State private var apiKey = ""
    @State private var model = ""
    @State private var baseURL = ""
    @State private var confirmClipboard = true
    @State private var memoryTools = true

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    SecureField("sk-ant-…", text: $apiKey)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                    TextField("模型", text: $model)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                    TextField("API 地址", text: $baseURL)
                        .keyboardType(.URL)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                } header: {
                    Text("Claude")
                } footer: {
                    Text("API Key 仅保存在本机钥匙串。留空则使用离线 Stub 后端（输入 “tool:文字” 可测试工具调用）。任务归属：\(session.router)。")
                }

                Section {
                    Toggle("复制到剪贴板前询问", isOn: $confirmClipboard)
                    Toggle("允许模型记住事实", isOn: $memoryTools)
                } header: {
                    Text("工具与记忆")
                } footer: {
                    Text("可用工具：current_time、device_info、copy_to_clipboard。")
                }

                Section {
                    NavigationLink {
                        SensorSettingsView()
                    } label: {
                        Label("唤醒词、手势与阈值", systemImage: "sensor")
                    }
                } header: {
                    Text("传感器")
                } footer: {
                    Text("传感器事件由本机规则引擎直接回应，不调用模型。")
                }

                Section("调试") {
                    Toggle("显示 Trace", isOn: $settings.showTrace)
                    Button("清空对话记录", role: .destructive) { session.clearConversation() }
                }
            }
            .navigationTitle("设置")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("取消") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("保存") { save() }
                }
            }
            .onAppear {
                apiKey = settings.apiKey
                model = settings.model
                baseURL = settings.baseURL
                confirmClipboard = settings.confirmClipboard
                memoryTools = settings.memoryTools
            }
        }
    }

    private func save() {
        let changed = apiKey != settings.apiKey || model != settings.model ||
            baseURL != settings.baseURL || confirmClipboard != settings.confirmClipboard ||
            memoryTools != settings.memoryTools
        settings.apiKey = apiKey.trimmingCharacters(in: .whitespacesAndNewlines)
        settings.model = model.trimmingCharacters(in: .whitespacesAndNewlines)
        settings.baseURL = baseURL.trimmingCharacters(in: .whitespacesAndNewlines)
        settings.confirmClipboard = confirmClipboard
        settings.memoryTools = memoryTools
        // The core reads its configuration at start; rebuild it on change.
        if changed { session.restart() }
        dismiss()
    }
}

struct TraceView: View {
    @EnvironmentObject private var session: AgentSession
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            List(Array(session.traceLines.enumerated().reversed()), id: \.offset) { _, line in
                Text(line).font(.caption.monospaced())
            }
            .navigationTitle("Trace")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) { Button("完成") { dismiss() } }
            }
        }
    }
}
