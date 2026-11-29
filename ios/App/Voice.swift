import AVFoundation
import UIKit

/// Push-to-toggle dictation into the composer.
@MainActor
final class VoiceDictation: ObservableObject {
    @Published private(set) var isRecording = false
    @Published private(set) var error: String?

    private let stream = SpeechStream()
    private var committed = ""
    private var onText: ((String) -> Void)?
    private weak var session: AgentSession?

    init() {
        stream.onTranscript = { [weak self] text in
            guard let self else { return }
            self.onText?(self.committed + text)
        }
        stream.onSegmentEnd = { [weak self] text in
            self?.committed += text
        }
    }

    /// `onText` receives everything dictated so far in this recording.
    func start(session: AgentSession, onText: @escaping (String) -> Void) {
        guard !isRecording else { return }
        self.session = session
        self.onText = onText
        committed = ""
        error = nil
        isRecording = true
        session.beginVoice()
        Task {
            guard await SpeechStream.authorize() else {
                self.fail(SpeechStream.Failure.denied.localizedDescription)
                return
            }
            guard self.isRecording else { return }
            do {
                try self.stream.start()
            } catch {
                self.fail(error.localizedDescription)
            }
        }
    }

    func stop() {
        guard isRecording else { return }
        isRecording = false
        stream.stop()
        onText = nil
        session?.endVoice()
    }

    private func fail(_ message: String) {
        error = message
        stop()
    }
}

/// A hands-free conversation: on-device recognition with a silence endpoint
/// sends each utterance to the agent, replies are spoken, and speaking over a
/// reply interrupts it. The agent itself is the usual text backend.
@MainActor
final class VoiceCall: NSObject, ObservableObject {
    enum Phase: Equatable {
        case connecting, listening, thinking, speaking
        case ended(String?)

        var label: String {
            switch self {
            case .connecting: return "连接中…"
            case .listening: return "请说话"
            case .thinking: return "思考中…"
            case .speaking: return "正在回答，说话可打断"
            case .ended(let reason): return reason ?? "通话已结束"
            }
        }
    }

    @Published private(set) var phase: Phase = .connecting
    @Published private(set) var heard = ""
    @Published private(set) var reply = ""
    @Published var muted = false {
        didSet { if muted { cancelSilence(); heard = ""; stream.restartSegment(reportEnd: false) } }
    }

    /// Seconds of no new words that end an utterance.
    private static let endpointSilence: Duration = .milliseconds(1200)
    private static let allowWords = ["允许", "同意", "可以", "确认", "好的"]
    private static let denyWords = ["拒绝", "不要", "不行", "不可以", "取消", "不同意"]

    private let stream = SpeechStream()
    private let synthesizer = AVSpeechSynthesizer()
    private weak var session: AgentSession?
    private var silence: Task<Void, Never>?
    private var pendingEvent: UInt32 = 0
    private var active = false

    override init() {
        super.init()
        synthesizer.delegate = self
        stream.onTranscript = { [weak self] text in self?.transcript(text) }
    }

    func start(session: AgentSession) {
        guard !active else { return }
        active = true
        self.session = session
        session.beginVoice()
        session.onResponse = { [weak self] message in self?.response(message) }
        session.onApprovalRequest = { [weak self] call in self?.approvalRequested(call) }
        UIApplication.shared.isIdleTimerDisabled = true
        phase = .connecting
        Task {
            guard await SpeechStream.authorize() else {
                self.hangUp(reason: SpeechStream.Failure.denied.localizedDescription)
                return
            }
            guard self.active else { return }
            do {
                try self.stream.start(voiceProcessing: true)
                self.phase = .listening
            } catch {
                self.hangUp(reason: "无法启动麦克风：\(error.localizedDescription)")
            }
        }
    }

    func hangUp(reason: String? = nil) {
        guard active else { return }
        active = false
        cancelSilence()
        stream.stop()
        synthesizer.stopSpeaking(at: .immediate)
        if phase == .thinking { session?.cancelTurn() }
        session?.onResponse = nil
        session?.onApprovalRequest = nil
        session?.endVoice()
        UIApplication.shared.isIdleTimerDisabled = false
        phase = .ended(reason)
    }

    // MARK: Listening

    private func transcript(_ text: String) {
        guard active, !muted else { return }
        heard = text
        switch phase {
        case .speaking:
            // Barge-in: real words over the reply stop it.
            guard SpeechStream.normalize(text).count >= 2 else { return }
            synthesizer.stopSpeaking(at: .immediate)
            phase = .listening
            scheduleEndpoint()
        case .listening:
            scheduleEndpoint()
        case .thinking:
            // Only an approval can be answered while the agent works.
            if session?.pendingApproval != nil { scheduleEndpoint() }
        case .connecting, .ended:
            break
        }
    }

    private func scheduleEndpoint() {
        cancelSilence()
        silence = Task { [weak self] in
            try? await Task.sleep(for: Self.endpointSilence)
            guard !Task.isCancelled else { return }
            self?.utteranceEnded()
        }
    }

    private func cancelSilence() {
        silence?.cancel()
        silence = nil
    }

    private func utteranceEnded() {
        let text = heard.trimmingCharacters(in: .whitespacesAndNewlines)
        heard = ""
        stream.restartSegment(reportEnd: false)
        guard active, !text.isEmpty, let session else { return }

        if session.pendingApproval != nil {
            let words = SpeechStream.normalize(text)
            if Self.denyWords.contains(where: words.contains) {
                session.resolveApproval(false)
            } else if Self.allowWords.contains(where: words.contains) {
                session.resolveApproval(true)
            } else {
                speak("请说“允许”或“拒绝”。")
            }
            return
        }
        guard phase == .listening else { return }
        // The core holds a fixed number of UTF-8 bytes per message.
        let message = text.prefix(utf8Bytes: Int(Agent.maxMessageBytes))
        let eventId = session.send(message)
        if eventId != 0 {
            pendingEvent = eventId
            reply = ""
            phase = .thinking
        } else {
            speak("发送失败，请再说一次。")
        }
    }

    // MARK: Agent output

    private func response(_ message: ChatMessage) {
        guard active, message.eventId == pendingEvent else { return }
        reply = message.text
        speak(message.role == .error ? "出错了：\(message.text)" : message.text)
    }

    private func approvalRequested(_ call: AgentToolCall) {
        guard active else { return }
        speak("需要你确认：执行 \(call.name)。请说允许或拒绝。")
    }

    private func speak(_ text: String) {
        let utterance = AVSpeechUtterance(string: text)
        utterance.voice = AVSpeechSynthesisVoice(language: "zh-CN")
        utterance.rate = AVSpeechUtteranceDefaultSpeechRate
        cancelSilence()
        phase = .speaking
        synthesizer.speak(utterance)
    }

    fileprivate func finishedSpeaking() {
        guard active, phase == .speaking, !synthesizer.isSpeaking else { return }
        // Waiting on an approval keeps the turn open; otherwise listen.
        phase = session?.pendingApproval != nil || session?.isBusy == true ? .thinking : .listening
        // Drop anything heard during the reply (echo or partial barge-in).
        heard = ""
        stream.restartSegment(reportEnd: false)
    }
}

extension VoiceCall: AVSpeechSynthesizerDelegate {
    nonisolated func speechSynthesizer(_ synthesizer: AVSpeechSynthesizer,
                                       didFinish utterance: AVSpeechUtterance) {
        DispatchQueue.main.async { MainActor.assumeIsolated { self.finishedSpeaking() } }
    }
}
