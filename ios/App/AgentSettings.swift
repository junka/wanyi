import Foundation
import Security
import UIKit

/// A model provider the settings offer. Every one except Claude speaks the
/// OpenAI-compatible Chat Completions API; base URLs include the version path.
struct ProviderPreset: Identifiable, Hashable {
    let id: String
    let name: String
    let api: ModelAPI
    let baseURL: String
    let model: String
    let routerModel: String
    let vision: Bool
    let requiresKey: Bool
    let keyHint: String
    let note: String

    static let all: [ProviderPreset] = [
        .init(id: "claude", name: "Claude", api: .anthropic, baseURL: "https://api.anthropic.com",
              model: "claude-opus-5-5", routerModel: "claude-haiku-5-5", vision: true,
              requiresKey: true, keyHint: "sk-ant-…", note: "Anthropic 官方 API。"),
        .init(id: "openai", name: "OpenAI", api: .openAICompatible, baseURL: "https://api.openai.com/v1",
              model: "gpt-5-mini", routerModel: "gpt-5-nano", vision: true,
              requiresKey: true, keyHint: "sk-…", note: "OpenAI Chat Completions。"),
        .init(id: "deepseek", name: "DeepSeek", api: .openAICompatible,
              baseURL: "https://api.deepseek.com/v1", model: "deepseek-chat",
              routerModel: "deepseek-chat", vision: false, requiresKey: true, keyHint: "sk-…",
              note: "DeepSeek 开放平台。"),
        .init(id: "qwen", name: "通义千问", api: .openAICompatible,
              baseURL: "https://dashscope.aliyuncs.com/compatible-mode/v1", model: "qwen-plus",
              routerModel: "qwen-plus", vision: false, requiresKey: true, keyHint: "sk-…",
              note: "阿里云百炼（DashScope 兼容模式）。识图可改用 qwen-vl-plus 并打开“支持图片”。"),
        .init(id: "kimi", name: "Kimi", api: .openAICompatible, baseURL: "https://api.moonshot.cn/v1",
              model: "moonshot-v1-8k", routerModel: "moonshot-v1-8k", vision: false,
              requiresKey: true, keyHint: "sk-…", note: "Moonshot AI 开放平台。"),
        .init(id: "glm", name: "智谱 GLM", api: .openAICompatible,
              baseURL: "https://open.bigmodel.cn/api/paas/v4", model: "glm-4-flash",
              routerModel: "glm-4-flash", vision: false, requiresKey: true, keyHint: "API Key",
              note: "智谱开放平台。"),
        .init(id: "custom", name: "自定义", api: .openAICompatible, baseURL: "",
              model: "", routerModel: "", vision: false, requiresKey: false, keyHint: "可留空",
              note: "任意 OpenAI 兼容服务，例如局域网内的 Ollama：http://192.168.1.10:11434/v1。"),
    ]

    static func find(_ id: String) -> ProviderPreset { all.first { $0.id == id } ?? all[0] }
}

/// What the user set for one provider (defaults come from its preset).
struct ProviderProfile: Equatable {
    var apiKey: String
    var model: String
    var routerModel: String
    var baseURL: String
    var vision: Bool
}

/// User settings. API keys live in the Keychain (this device only, one per
/// provider); everything else in UserDefaults. Launch arguments override
/// UserDefaults (e.g. `-linkEnabled YES -linkHost 192.168.1.5`), which the
/// device self-test uses.
@MainActor
final class AgentSettings: ObservableObject {
    private let defaults = UserDefaults.standard

    @Published var providerId: String { didSet { defaults.set(providerId, forKey: "providerId") } }
    @Published private(set) var profiles: [String: ProviderProfile] = [:]
    @Published var confirmClipboard: Bool { didSet { defaults.set(confirmClipboard, forKey: "confirmClipboard") } }
    @Published var memoryTools: Bool { didSet { defaults.set(memoryTools, forKey: "memoryTools") } }
    @Published var showTrace: Bool { didSet { defaults.set(showTrace, forKey: "showTrace") } }

    // Sensors: real triggers (speech wake word, shake) and the local rules
    // that answer them. Applied immediately, without restarting the core.
    @Published var wakeWordEnabled: Bool { didSet { defaults.set(wakeWordEnabled, forKey: "wakeWordEnabled") } }
    @Published var wakePhrase: String { didSet { defaults.set(wakePhrase, forKey: "wakePhrase") } }
    @Published var wakeReply: String { didSet { defaults.set(wakeReply, forKey: "wakeReply") } }
    @Published var shakeEnabled: Bool { didSet { defaults.set(shakeEnabled, forKey: "shakeEnabled") } }
    @Published var gestureReply: String { didSet { defaults.set(gestureReply, forKey: "gestureReply") } }
    /// Empty alerts on every reading.
    @Published var thresholdLimit: String { didSet { defaults.set(thresholdLimit, forKey: "thresholdLimit") } }
    @Published var alertAbove: Bool { didSet { defaults.set(alertAbove, forKey: "alertAbove") } }

    // Glasses (SoC) link.
    @Published var linkEnabled: Bool { didSet { defaults.set(linkEnabled, forKey: "linkEnabled") } }
    /// Empty finds the glasses by mDNS.
    @Published var linkHost: String { didSet { defaults.set(linkHost, forKey: "linkHost") } }
    @Published var linkPort: Int { didSet { defaults.set(linkPort, forKey: "linkPort") } }
    /// Stable id this phone presents to the glasses.
    let deviceId: String

    // Maps keys for the phone_maps tool (docs/phone-tools.md §2b). Either may
    // be empty: AMap serves mainland China, Google Maps everywhere else, and a
    // single configured SDK is used wherever the wearer is.
    @Published var amapKey: String { didSet { Keychain.set(amapKey, for: "amap-key") } }
    @Published var googleMapsKey: String { didSet { Keychain.set(googleMapsKey, for: "google-maps-key") } }

    /// Before per-provider keys, the Claude key had this account.
    private static let legacyKeyAccount = "anthropic-api-key"

    init() {
        providerId = defaults.string(forKey: "providerId") ?? "claude"
        confirmClipboard = defaults.object(forKey: "confirmClipboard") as? Bool ?? true
        memoryTools = defaults.object(forKey: "memoryTools") as? Bool ?? true
        showTrace = defaults.bool(forKey: "showTrace")
        wakeWordEnabled = defaults.bool(forKey: "wakeWordEnabled")
        wakePhrase = defaults.string(forKey: "wakePhrase") ?? "你好万一"
        wakeReply = defaults.string(forKey: "wakeReply") ?? "我在，请说"
        shakeEnabled = defaults.object(forKey: "shakeEnabled") as? Bool ?? true
        gestureReply = defaults.string(forKey: "gestureReply") ?? "收到手势"
        thresholdLimit = defaults.string(forKey: "thresholdLimit") ?? ""
        alertAbove = defaults.object(forKey: "alertAbove") as? Bool ?? true
        linkEnabled = defaults.bool(forKey: "linkEnabled")
        linkHost = defaults.string(forKey: "linkHost") ?? ""
        linkPort = defaults.object(forKey: "linkPort") as? Int ?? 47100
        amapKey = Keychain.get("amap-key") ?? ""
        googleMapsKey = Keychain.get("google-maps-key") ?? ""
        if let id = defaults.string(forKey: "deviceId"), !id.isEmpty {
            deviceId = id
        } else {
            deviceId = "phone-" + UUID().uuidString.prefix(12).lowercased()
            defaults.set(deviceId, forKey: "deviceId")
        }
        for preset in ProviderPreset.all {
            profiles[preset.id] = loadProfile(preset)
        }
    }

    var provider: ProviderPreset { ProviderPreset.find(providerId) }
    var profile: ProviderProfile { profiles[providerId] ?? loadProfile(provider) }

    private func loadProfile(_ preset: ProviderPreset) -> ProviderProfile {
        let key = "provider.\(preset.id)."
        var apiKey = Keychain.get("api-key.\(preset.id)") ?? ""
        if apiKey.isEmpty && preset.id == "claude" {
            apiKey = Keychain.get(Self.legacyKeyAccount) ?? ""
        }
        // The single-provider settings stored Claude's model and URL here.
        let legacyModel = preset.id == "claude" ? defaults.string(forKey: "model") : nil
        let legacyURL = preset.id == "claude" ? defaults.string(forKey: "baseURL") : nil
        return ProviderProfile(
            apiKey: apiKey,
            model: defaults.string(forKey: key + "model") ?? legacyModel ?? preset.model,
            routerModel: defaults.string(forKey: key + "routerModel") ?? preset.routerModel,
            baseURL: defaults.string(forKey: key + "baseURL") ?? legacyURL ?? preset.baseURL,
            vision: defaults.object(forKey: key + "vision") as? Bool ?? preset.vision)
    }

    func setProfile(_ profile: ProviderProfile, for id: String) {
        let key = "provider.\(id)."
        Keychain.set(profile.apiKey, for: "api-key.\(id)")
        if id == "claude" { Keychain.set("", for: Self.legacyKeyAccount) }
        defaults.set(profile.model, forKey: key + "model")
        defaults.set(profile.routerModel, forKey: key + "routerModel")
        defaults.set(profile.baseURL, forKey: key + "baseURL")
        defaults.set(profile.vision, forKey: key + "vision")
        profiles[id] = profile
    }

    /// Whether the current provider can answer (key set, or a keyless local server).
    var hasModel: Bool {
        !profile.apiKey.isEmpty || (!provider.requiresKey && !profile.baseURL.isEmpty)
    }

    /// One-time pairing code from the launch arguments (device self-test).
    var launchPairCode: String { defaults.string(forKey: "linkPairCode") ?? "" }

    static var linkStateURL: URL? {
        guard let dir = try? FileManager.default.url(for: .applicationSupportDirectory,
                                                     in: .userDomainMask, appropriateFor: nil,
                                                     create: true) else { return nil }
        var url = dir.appendingPathComponent("glasses-pairings")
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        try? url.setResourceValues(values)
        return url
    }

    static func parseNumber(_ text: String) -> Double? {
        let normalized = text.trimmingCharacters(in: .whitespaces).replacingOccurrences(of: ",", with: ".")
        guard let value = Double(normalized), value.isFinite else { return nil }
        return value
    }

    var sensorRules: SensorRules {
        let rules = SensorRules()
        rules.wakeReply = wakeReply
        rules.gestureReply = gestureReply
        rules.thresholdLimit = Self.parseNumber(thresholdLimit) ?? .nan
        rules.alertAbove = alertAbove
        return rules
    }

    /// Changes whenever any sensor setting changes.
    var sensorSignature: [String] {
        [String(wakeWordEnabled), wakePhrase, wakeReply, String(shakeEnabled), gestureReply,
         thresholdLimit, String(alertAbove)]
    }
}

enum Keychain {
    private static let service = Bundle.main.bundleIdentifier ?? "agent"

    static func get(_ account: String) -> String? {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
            kSecReturnData as String: true,
            kSecMatchLimit as String: kSecMatchLimitOne,
        ]
        var item: CFTypeRef?
        guard SecItemCopyMatching(query as CFDictionary, &item) == errSecSuccess,
              let data = item as? Data else { return nil }
        return String(data: data, encoding: .utf8)
    }

    static func set(_ value: String, for account: String) {
        let base: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
        ]
        SecItemDelete(base as CFDictionary)
        guard !value.isEmpty else { return }
        var add = base
        add[kSecValueData as String] = Data(value.utf8)
        add[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
        SecItemAdd(add as CFDictionary, nil)
    }
}
