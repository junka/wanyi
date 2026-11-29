import Combine
import Foundation
import SwiftUI

/// How a phone notification shows on the glasses (docs/phone-notify.md).
enum NotifyLevel: String, CaseIterable, Codable, Identifiable {
    case off, quiet, show, alert, ring
    var id: String { rawValue }
    var label: String {
        switch self {
        case .off: return "关闭"
        case .quiet: return "只计数"
        case .show: return "显示"
        case .alert: return "显示并振动"
        case .ring: return "来电式提醒"
        }
    }
}

/// The filter rules the glasses apply to ANCS notifications. Same JSON as
/// platform/link/notify_filter.hpp (write_notify_rules / read_notify_rules).
struct NotifyRules: Codable, Equatable {
    struct Quiet: Codable, Equatable {
        var enabled = false
        var from = "23:00"
        var to = "07:00"
        var calls = true
    }
    struct Burst: Codable, Equatable {
        var max = 3
        var window_s = 60
    }

    var enabled = true
    var categories: [String: NotifyLevel] = NotifyRules.defaultCategories
    var apps: [String: NotifyLevel] = [:]
    var important = ["紧急", "验证码", "取件码"]
    var ignore = ["退订", "【广告】"]
    var quiet = Quiet()
    var burst = Burst()
    var im_calls = true
    var only_when_worn = true

    /// ANCS categories, in the order the settings list them.
    static let categoryOrder: [(id: String, label: String)] = [
        ("incoming_call", "来电"), ("missed_call", "未接来电"), ("voicemail", "语音留言"),
        ("social", "消息（短信、微信等）"), ("schedule", "日程、提醒、闹钟"), ("email", "邮件"),
        ("business_finance", "金融、支付"), ("health_fitness", "健康运动"), ("location", "位置"),
        ("news", "新闻"), ("entertainment", "娱乐"), ("other", "其他"),
    ]
    static let defaultCategories: [String: NotifyLevel] = [
        "other": .show, "incoming_call": .ring, "missed_call": .show, "voicemail": .show,
        "social": .show, "schedule": .alert, "email": .quiet, "news": .off,
        "health_fitness": .quiet, "business_finance": .show, "location": .quiet, "entertainment": .off,
    ]

    func json() -> String? {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        guard let data = try? encoder.encode(self) else { return nil }
        return String(data: data, encoding: .utf8)
    }
}

/// One app's counts, as the glasses reported them.
struct NotifyAppStat: Codable, Identifiable, Equatable {
    var id: String
    var name: String
    var count: Int
    var shown: Int
    var filtered: Int
    var label: String { name.isEmpty ? id : name }
}

/// The rules (saved on the phone, sent to the glasses on every connect and
/// change) and the latest per-app counts from the glasses.
@MainActor
final class NotifyStore: ObservableObject {
    @Published var rules: NotifyRules { didSet { save() } }
    @Published private(set) var stats: [NotifyAppStat] = []

    private let defaults = UserDefaults.standard
    private static let rulesKey = "notifyRules"
    private static let statsKey = "notifyStats"

    init() {
        if let data = defaults.data(forKey: Self.rulesKey),
           let saved = try? JSONDecoder().decode(NotifyRules.self, from: data) {
            rules = saved
        } else {
            rules = NotifyRules()
        }
        if let data = defaults.data(forKey: Self.statsKey),
           let saved = try? JSONDecoder().decode([NotifyAppStat].self, from: data) {
            stats = saved
        }
    }

    private func save() {
        if let data = try? JSONEncoder().encode(rules) { defaults.set(data, forKey: Self.rulesKey) }
    }

    /// The glasses' counts since they started; apps they no longer report
    /// keep their last numbers, so a restart of the glasses keeps the list.
    func merge(statsJSON: String) {
        guard let data = statsJSON.data(using: .utf8),
              let rows = try? JSONDecoder().decode([NotifyAppStat].self, from: data) else { return }
        var byId = Dictionary(uniqueKeysWithValues: stats.map { ($0.id, $0) })
        for row in rows { byId[row.id] = row }
        stats = byId.values.sorted { $0.count > $1.count }
        if let data = try? JSONEncoder().encode(stats) { defaults.set(data, forKey: Self.statsKey) }
    }

    func level(forApp id: String) -> NotifyLevel? { rules.apps[id] }
    func setLevel(_ level: NotifyLevel?, forApp id: String) { rules.apps[id] = level }
}

/// Settings › AI 眼镜 › 通知转发.
struct NotifySettingsView: View {
    @ObservedObject var store: NotifyStore
    @State private var newAppId = ""
    @State private var importantText = ""
    @State private var ignoreText = ""

    var body: some View {
        Form {
            Section {
                Toggle("把手机通知转发到眼镜", isOn: $store.rules.enabled)
            } footer: {
                Text("通知由 iPhone 通过蓝牙 ANCS 直接推给眼镜，本 App 读不到其他 App 的通知。眼镜第一次连接蓝牙时，iOS 会询问是否允许它接收通知；之后可在 设置 › 蓝牙 › 眼镜 › 共享系统通知 中修改。这里的规则会同步到眼镜，在眼镜上过滤。")
            }

            if store.rules.enabled {
                Section("按类别") {
                    ForEach(NotifyRules.categoryOrder, id: \.id) { item in
                        Picker(item.label, selection: categoryBinding(item.id)) {
                            ForEach(levels(for: item.id)) { Text($0.label).tag($0) }
                        }
                    }
                }

                Section {
                    if store.stats.isEmpty && store.rules.apps.isEmpty {
                        Text("眼镜收到通知后，这里会按次数列出推送过的 App。")
                            .foregroundStyle(.secondary)
                    }
                    ForEach(store.stats) { stat in
                        Picker(selection: appBinding(stat.id)) {
                            Text("按类别").tag(NotifyLevel?.none)
                            ForEach(NotifyLevel.allCases.filter { $0 != .ring }) {
                                Text($0.label).tag(NotifyLevel?.some($0))
                            }
                        } label: {
                            VStack(alignment: .leading) {
                                Text(stat.label)
                                Text("收到 \(stat.count) 条 · 显示 \(stat.shown) · 过滤 \(stat.filtered)")
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                        }
                    }
                    ForEach(manualApps, id: \.self) { id in
                        Picker(id, selection: appBinding(id)) {
                            Text("按类别").tag(NotifyLevel?.none)
                            ForEach(NotifyLevel.allCases.filter { $0 != .ring }) {
                                Text($0.label).tag(NotifyLevel?.some($0))
                            }
                        }
                    }
                    HStack {
                        TextField("App ID，如 com.taobao.taobao4iphone", text: $newAppId)
                            .textInputAutocapitalization(.never)
                            .autocorrectionDisabled()
                        Button("关闭") {
                            let id = newAppId.trimmingCharacters(in: .whitespaces)
                            guard !id.isEmpty else { return }
                            store.setLevel(.off, forApp: id)
                            newAppId = ""
                        }
                        .disabled(newAppId.trimmingCharacters(in: .whitespaces).isEmpty)
                    }
                } header: {
                    Text("按 App")
                } footer: {
                    Text("推送很多又不重要的 App 可以设为“关闭”或“只计数”。App 的设置优先于类别；微信、QQ 的语音和视频通话仍按来电提醒。最多 32 个 App。")
                }

                Section {
                    TextField("重要词，用逗号分隔", text: $importantText)
                        .onSubmit { store.rules.important = Self.words(importantText) }
                    TextField("忽略词，用逗号分隔", text: $ignoreText)
                        .onSubmit { store.rules.ignore = Self.words(ignoreText) }
                } header: {
                    Text("关键词")
                } footer: {
                    Text("含重要词的通知会振动并朗读（如验证码、取件码）；含忽略词的通知直接丢弃（如短信广告的“退订”）。来电不受忽略词影响。")
                }

                Section {
                    Toggle("免打扰时段", isOn: $store.rules.quiet.enabled)
                    if store.rules.quiet.enabled {
                        DatePicker("开始", selection: timeBinding(\.from), displayedComponents: .hourAndMinute)
                        DatePicker("结束", selection: timeBinding(\.to), displayedComponents: .hourAndMinute)
                        Toggle("来电仍然提醒", isOn: $store.rules.quiet.calls)
                    }
                } header: {
                    Text("免打扰")
                }

                Section {
                    Stepper(value: $store.rules.burst.max, in: 0...10) {
                        LabeledContent("同一 App 每分钟最多显示",
                                       value: store.rules.burst.max == 0 ? "不限" : "\(store.rules.burst.max) 条")
                    }
                    Toggle("微信、QQ 通话按来电提醒", isOn: $store.rules.im_calls)
                    Toggle("摘下眼镜时不显示", isOn: $store.rules.only_when_worn)
                } header: {
                    Text("其他")
                } footer: {
                    Text("超过条数的通知只计数，不显示，避免群消息刷屏。系统闹钟不经过 ANCS，眼镜收不到。")
                }
            }
        }
        .navigationTitle("通知转发")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear {
            importantText = store.rules.important.joined(separator: "，")
            ignoreText = store.rules.ignore.joined(separator: "，")
        }
        .onDisappear {
            store.rules.important = Self.words(importantText)
            store.rules.ignore = Self.words(ignoreText)
        }
    }

    /// Apps with a rule that the glasses have not reported yet.
    private var manualApps: [String] {
        let seen = Set(store.stats.map(\.id))
        return store.rules.apps.keys.filter { !seen.contains($0) }.sorted()
    }

    private func levels(for category: String) -> [NotifyLevel] {
        category == "incoming_call" ? NotifyLevel.allCases : NotifyLevel.allCases.filter { $0 != .ring }
    }

    private func categoryBinding(_ id: String) -> Binding<NotifyLevel> {
        Binding(get: { store.rules.categories[id] ?? NotifyRules.defaultCategories[id] ?? .show },
                set: { store.rules.categories[id] = $0 })
    }

    private func appBinding(_ id: String) -> Binding<NotifyLevel?> {
        Binding(get: { store.level(forApp: id) }, set: { store.setLevel($0, forApp: id) })
    }

    private func timeBinding(_ key: WritableKeyPath<NotifyRules.Quiet, String>) -> Binding<Date> {
        Binding(get: {
            let parts = store.rules.quiet[keyPath: key].split(separator: ":").compactMap { Int($0) }
            var c = DateComponents()
            c.hour = parts.first ?? 0
            c.minute = parts.count > 1 ? parts[1] : 0
            return Calendar.current.date(from: c) ?? Date()
        }, set: { date in
            let c = Calendar.current.dateComponents([.hour, .minute], from: date)
            store.rules.quiet[keyPath: key] = String(format: "%02d:%02d", c.hour ?? 0, c.minute ?? 0)
        })
    }

    static func words(_ text: String) -> [String] {
        text.split(whereSeparator: { ",，、 ".contains($0) })
            .map { String($0).trimmingCharacters(in: .whitespaces) }
            .filter { !$0.isEmpty }
            .prefix(12)
            .map { $0 }
    }
}
