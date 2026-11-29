import SwiftUI

struct SettingsView: View {
    @EnvironmentObject private var session: AgentSession
    @EnvironmentObject private var settings: AgentSettings
    @Environment(\.dismiss) private var dismiss

    @State private var providerId = "claude"
    @State private var drafts: [String: ProviderProfile] = [:]
    @State private var confirmClipboard = true
    @State private var memoryTools = true

    private var preset: ProviderPreset { ProviderPreset.find(providerId) }
    private var draft: Binding<ProviderProfile> {
        Binding(get: { drafts[providerId] ?? settings.profiles[providerId]! },
                set: { drafts[providerId] = $0 })
    }

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    Picker("厂商", selection: $providerId) {
                        ForEach(ProviderPreset.all) { Text($0.name).tag($0.id) }
                    }
                    SecureField(preset.keyHint, text: draft.apiKey)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                    LabeledContent("模型") {
                        TextField(preset.model.isEmpty ? "模型名" : preset.model, text: draft.model)
                            .multilineTextAlignment(.trailing)
                    }
                    LabeledContent("路由模型") {
                        TextField("同上", text: draft.routerModel)
                            .multilineTextAlignment(.trailing)
                    }
                    TextField("API 地址", text: draft.baseURL)
                        .keyboardType(.URL)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                    if preset.api == .openAICompatible {
                        Toggle("模型支持图片", isOn: draft.vision)
                    }
                    if !preset.baseURL.isEmpty && draft.wrappedValue.baseURL != preset.baseURL {
                        Button("恢复默认地址") { draft.wrappedValue.baseURL = preset.baseURL }
                    }
                } header: {
                    Text("模型")
                } footer: {
                    Text("\(preset.note) Key 仅保存在本机钥匙串，每个厂商各存一份。没配 Key 时用离线 Stub 后端（输入 “tool:文字” 可测试工具调用）。路由模型判断每条消息归哪个任务，建议用便宜的小模型。当前任务归属：\(session.router)。")
                }
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()

                Section {
                    NavigationLink {
                        GlassesSettingsView()
                    } label: {
                        HStack {
                            Label("AI 眼镜", systemImage: "eyeglasses")
                            Spacer()
                            Text(session.link?.state.label ?? "未开启")
                                .foregroundStyle(.secondary)
                        }
                    }
                } header: {
                    Text("设备连接")
                } footer: {
                    Text("眼镜在本机局域网内与手机配对，眼镜上的任务路由和大模型请求由手机代为完成。")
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
                providerId = settings.providerId
                drafts = settings.profiles
                confirmClipboard = settings.confirmClipboard
                memoryTools = settings.memoryTools
            }
        }
    }

    private func save() {
        var changed = providerId != settings.providerId ||
            confirmClipboard != settings.confirmClipboard || memoryTools != settings.memoryTools
        for (id, profile) in drafts {
            let clean = ProviderProfile(
                apiKey: profile.apiKey.trimmingCharacters(in: .whitespacesAndNewlines),
                model: profile.model.trimmingCharacters(in: .whitespacesAndNewlines),
                routerModel: profile.routerModel.trimmingCharacters(in: .whitespacesAndNewlines),
                baseURL: profile.baseURL.trimmingCharacters(in: .whitespacesAndNewlines),
                vision: profile.vision)
            if clean != settings.profiles[id] {
                settings.setProfile(clean, for: id)
                changed = changed || id == providerId
            }
        }
        settings.providerId = providerId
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
