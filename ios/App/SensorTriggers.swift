import UIKit

extension Notification.Name {
    static let deviceDidShake = Notification.Name("WanyiDeviceDidShake")
}

extension UIWindow {
    // Shake reaches the key window when no responder handles it.
    open override func motionEnded(_ motion: UIEvent.EventSubtype, with event: UIEvent?) {
        if motion == .motionShake {
            NotificationCenter.default.post(name: .deviceDidShake, object: nil)
        }
        super.motionEnded(motion, with: event)
    }
}

/// Listens for a spoken wake phrase while the app is in the foreground.
@MainActor
final class WakeWordListener: ObservableObject {
    enum Status: Equatable {
        case off, requesting, listening, paused
        case unavailable(String)

        var label: String {
            switch self {
            case .off: return "未开启"
            case .requesting: return "请求权限…"
            case .listening: return "监听中"
            case .paused: return "语音输入或通话中，已暂停"
            case .unavailable(let reason): return reason
            }
        }
    }

    @Published private(set) var status: Status = .off

    private let stream = SpeechStream()
    private var phrase = ""
    private var onDetect: (() -> Void)?
    private var wanted = false
    private var lastFired = Date.distantPast

    private static let needsOnDevice = "唤醒词只用本机识别，请在 设置→通用→键盘 打开“启用听写”"

    init() {
        stream.onTranscript = { [weak self] text in self?.heard(text) }
        // Listening all the time must not stream audio to a server.
        stream.requireOnDevice = true
        stream.onServerFallback = { [weak self] in
            self?.stop()
            self?.status = .unavailable(Self.needsOnDevice)
        }
    }

    func start(phrase: String, onDetect: @escaping () -> Void) {
        let normalized = SpeechStream.normalize(phrase)
        self.onDetect = onDetect
        guard !normalized.isEmpty else {
            stop()
            status = .unavailable("唤醒词为空")
            return
        }
        let changed = normalized != self.phrase
        self.phrase = normalized
        if wanted && (status == .listening || status == .requesting) {
            if changed && status == .listening { stream.restartSegment(reportEnd: false) }
            return
        }
        if SpeechStream.onDeviceRefused {
            status = .unavailable(Self.needsOnDevice)
            return
        }
        wanted = true
        status = .requesting
        Task {
            let granted = await SpeechStream.authorize()
            guard self.wanted, self.status == .requesting else { return }
            guard granted else {
                self.status = .unavailable(SpeechStream.Failure.denied.localizedDescription)
                return
            }
            do {
                try self.stream.start()
                self.status = .listening
            } catch {
                self.status = .unavailable("无法启动麦克风：\(error.localizedDescription)")
            }
        }
    }

    /// Releases the microphone. `paused` records that another voice feature
    /// holds it, for the settings page.
    func stop(paused: Bool = false) {
        wanted = false
        stream.stop()
        status = paused ? .paused : .off
    }

    private func heard(_ text: String) {
        guard SpeechStream.normalize(text).contains(phrase),
              Date().timeIntervalSince(lastFired) > 2 else { return }
        lastFired = Date()
        onDetect?()
        // Start over so the same words do not match again.
        stream.restartSegment(reportEnd: false)
    }
}
