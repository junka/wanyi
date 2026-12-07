import SwiftUI

/// Pairing and status of the AI glasses (SoC) link.
struct GlassesSettingsView: View {
    @EnvironmentObject private var session: AgentSession
    @EnvironmentObject private var settings: AgentSettings

    @State private var enabled = false
    @State private var host = ""
    @State private var port = ""
    @State private var code = ""
    @State private var confirmForget = false
    @State private var amapKey = ""
    @State private var googleMapsKey = ""

    private var dirty: Bool {
        enabled != settings.linkEnabled || host != settings.linkHost ||
            (Int(port) ?? 47100) != settings.linkPort
    }

    private var mapsDirty: Bool {
        amapKey != settings.amapKey || googleMapsKey != settings.googleMapsKey
    }

    var body: some View {
        Form {
            Section {
                Toggle("连接 AI 眼镜", isOn: $enabled)
                LabeledContent("地址") {
                    TextField("自动发现", text: $host)
                        .multilineTextAlignment(.trailing)
                        .keyboardType(.URL)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                }
                LabeledContent("端口") {
                    TextField("47100", text: $port)
                        .multilineTextAlignment(.trailing)
                        .keyboardType(.numberPad)
                }
                if dirty {
                    Button("应用") { apply() }
                }
            } footer: {
                Text("地址留空时通过局域网 mDNS（_wanyi._tcp）自动寻找眼镜。首次连接需要允许“本地网络”权限。")
            }

            Section {
                NavigationLink {
                    RunSettingsView(store: session.workout)
                } label: {
                    Label("跑步", systemImage: "figure.run")
                }
            } footer: {
                Text("跑步时眼镜显示配速、心率和距离；心率来自心率带或 Apple Watch。")
            }

            Section {
                SecureField("高德开放平台 Key", text: $amapKey)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                SecureField("Google Maps Directions Key", text: $googleMapsKey)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                if mapsDirty {
                    Button("应用") { applyMaps() }
                }
            } header: {
                Text("地图")
            } footer: {
                Text("让眼镜导航（工具 phone_maps）：在国内用高德（GCJ-02），在国外用 Google Maps（WGS-84），按手机定位自动选择，不会同时使用；只填一个时它到处都用。Key 只存在本机钥匙串。")
            }

            if let link = session.link {
                Section("状态") {
                    LabeledContent("连接", value: link.state.label)
                    if !link.peerName.isEmpty {
                        LabeledContent("眼镜", value: link.peerName)
                    }
                    if !link.host.isEmpty {
                        LabeledContent("地址", value: link.host)
                    }
                    if let battery = session.glassesBattery {
                        LabeledContent("电量", value: "\(battery)%")
                    }
                    if !link.detail.isEmpty && link.state != .connected {
                        Text(link.detail).font(.footnote).foregroundStyle(.secondary)
                    }
                }

                Section {
                    NavigationLink {
                        NotifySettingsView(store: session.notify)
                    } label: {
                        Label("通知转发", systemImage: "bell.badge")
                    }
                } footer: {
                    Text("来电、短信、微信等手机通知在眼镜上怎么提醒，哪些 App 不转发。")
                }

                Section {
                    TextField("眼镜上显示的 6 位配对码", text: $code)
                        .keyboardType(.numberPad)
                    Button("配对") {
                        session.pairGlasses(code: code)
                        code = ""
                    }
                    .disabled(code.count != 6)
                } header: {
                    Text("配对")
                } footer: {
                    Text("配对一次后，之后的连接用保存在本机的密钥自动认证。")
                }

                if link.state == .connected {
                    Section("测试") {
                        Button("让眼镜模拟唤醒词") { session.sendSensorToGlasses(.wakeWord) }
                        Button("让眼镜模拟手势") { session.sendSensorToGlasses(.gesture) }
                    }
                }

                Section {
                    Button("取消与这副眼镜的配对", role: .destructive) { confirmForget = true }
                }
            }
        }
        .navigationTitle("AI 眼镜")
        .navigationBarTitleDisplayMode(.inline)
        .confirmationDialog("取消配对后需要重新输入配对码。", isPresented: $confirmForget,
                            titleVisibility: .visible) {
            Button("取消配对", role: .destructive) { session.forgetGlasses() }
        }
        .onAppear {
            enabled = settings.linkEnabled
            host = settings.linkHost
            port = String(settings.linkPort)
            amapKey = settings.amapKey
            googleMapsKey = settings.googleMapsKey
        }
    }

    private func apply() {
        settings.linkEnabled = enabled
        settings.linkHost = host.trimmingCharacters(in: .whitespacesAndNewlines)
        settings.linkPort = Int(port) ?? 47100
        session.restart()
    }

    private func applyMaps() {
        settings.amapKey = amapKey.trimmingCharacters(in: .whitespacesAndNewlines)
        settings.googleMapsKey = googleMapsKey.trimmingCharacters(in: .whitespacesAndNewlines)
        session.restart()
    }
}

extension LinkState {
    var label: String {
        switch self {
        case .off: return "未开启"
        case .searching: return "正在寻找眼镜"
        case .connecting: return "连接中"
        case .pairingRequired: return "需要配对"
        case .connected: return "已连接"
        case .retrying: return "重新连接中"
        @unknown default: return "未知"
        }
    }

    var symbolColor: Color {
        switch self {
        case .connected: return .green
        case .pairingRequired: return .orange
        case .off: return .secondary
        default: return .yellow
        }
    }
}
