import SwiftUI

/// Running with the glasses: start / pause / end, heart rate sources, and
/// what the run screen shows behind its numbers.
struct RunSettingsView: View {
    @ObservedObject var store: WorkoutStore
    @EnvironmentObject private var session: AgentSession

    var body: some View {
        Form {
            Section {
                Picker("运动", selection: $store.sport) {
                    ForEach([WorkoutSport.run, .ride], id: \.self) { Text($0.label).tag($0) }
                }
                .pickerStyle(.segmented)
                .disabled(store.phase != .idle)
                HStack {
                    stat(clockText(store.seconds), "用时")
                    stat(String(format: "%.2f", store.meters / 1000), "公里")
                    if store.sport == .ride {
                        stat(speedText(store.pace), "km/h")
                    } else {
                        stat(paceText(store.pace), "配速")
                    }
                    stat(store.heartRate > 0 ? "\(store.heartRate)" : "--", "心率")
                }
                .padding(.vertical, 4)
                switch store.phase {
                case .idle:
                    Button("开始跑步") { store.start() }
                case .running:
                    Button("暂停") { store.pause() }
                    Button("结束跑步", role: .destructive) { store.end() }
                case .paused:
                    Button("继续") { store.resume() }
                    Button("结束跑步", role: .destructive) { store.end() }
                }
                if !store.lastNote.isEmpty {
                    Text(store.lastNote).font(.footnote).foregroundStyle(.secondary)
                }
            } header: {
                Text("跑步")
            } footer: {
                Text(session.link?.state == .connected
                     ? "每 5 秒把配速、距离和心率发给眼镜。也可以对眼镜说“开始跑步”“暂停跑步”“结束跑步”。"
                     : "眼镜未连接：照常记录，连上后眼镜显示跑步屏。")
            }

            Section {
                LabeledContent("当前来源", value: store.heartRateSource)
                LabeledContent("心率带", value: store.strapName.map { "\($0) · \(store.strapState)" } ?? "未设置")
                if store.scanning {
                    HStack { ProgressView(); Text("正在搜索心率设备…").foregroundStyle(.secondary) }
                }
                ForEach(store.found, id: \.identifier) { p in
                    Button(p.name ?? "心率设备") { store.connect(p) }
                }
                Button(store.scanning ? "停止搜索" : "搜索蓝牙心率设备") {
                    store.scanning ? store.stopScan() : store.scan()
                }
                if store.strapName != nil {
                    Button("忘记心率带", role: .destructive) { store.forgetStrap() }
                }
                if store.healthAvailable {
                    if store.healthAuthorized {
                        LabeledContent("健康", value: "已授权")
                    } else {
                        Button("允许读取 Apple Watch 心率（健康）") { store.requestHealth() }
                    }
                }
            } header: {
                Text("心率")
            } footer: {
                Text("心率带（或打开了“心率广播”的手表）每秒更新，优先使用。没有心率带时读取 Apple Watch 写入“健康”的心率；手表同步到手机可能有延迟，眼镜会按数据新旧把心率标成断开。")
            }

            Section {
                Picker("导航时的背景", selection: $store.backdrop) {
                    ForEach([RunBackdrop.map, .nav, .data], id: \.self) { Text($0.label).tag($0) }
                }
                Stepper("最大心率 \(store.maxHeartRate)", value: $store.maxHeartRate, in: 120...220)
                Toggle("结束后保存到“健康”", isOn: $store.saveToHealth)
                    .disabled(!store.healthAvailable)
            } header: {
                Text("眼镜显示")
            } footer: {
                Text("背景是地图时，线路图调暗铺在跑步数据后面；转向提示只显示下一个路口。心率区间按最大心率划分（Z5 为 90% 以上），持续偏高时眼镜会提醒。")
            }
        }
        .navigationTitle("跑步")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { store.refreshHealthStatus() }
    }

    private func stat(_ value: String, _ caption: String) -> some View {
        VStack(spacing: 2) {
            Text(value).font(.title3.monospacedDigit().bold())
            Text(caption).font(.caption).foregroundStyle(.secondary)
        }
        .frame(maxWidth: .infinity)
    }
}
