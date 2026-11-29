import Foundation
import Security

/// User settings. The API key lives in the Keychain (this device only);
/// everything else in UserDefaults.
@MainActor
final class AgentSettings: ObservableObject {
    private let defaults = UserDefaults.standard

    @Published var apiKey: String { didSet { Keychain.set(apiKey, for: Self.keyAccount) } }
    @Published var model: String { didSet { defaults.set(model, forKey: "model") } }
    @Published var baseURL: String { didSet { defaults.set(baseURL, forKey: "baseURL") } }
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

    private static let keyAccount = "anthropic-api-key"

    init() {
        apiKey = Keychain.get(Self.keyAccount) ?? ""
        model = defaults.string(forKey: "model") ?? "claude-opus-5-5"
        baseURL = defaults.string(forKey: "baseURL") ?? "https://api.anthropic.com"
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
