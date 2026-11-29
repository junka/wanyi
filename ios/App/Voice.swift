import AVFoundation
import UIKit

/// A recorded voice message: the audio file plus what it said.
struct VoiceClip: Equatable {
    let url: URL
    let duration: TimeInterval
    let transcript: String

    /// Where clips live: Caches (the conversation itself is not persisted).
    static var directory: URL {
        let dir = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("voice", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir
    }

    static func removeAll() {
        try? FileManager.default.removeItem(at: directory)
    }

    static func newURL() -> URL {
        directory.appendingPathComponent(UUID().uuidString + ".m4a")
    }
}

/// Hold-to-talk voice messages: records the microphone to a file and
/// transcribes it live, so the transcript is ready when the finger lifts.
@MainActor
final class VoiceRecorder: ObservableObject {
    enum State { case idle, preparing, recording, finishing }

    static let maxDuration: TimeInterval = 60
    static let minDuration: TimeInterval = 0.8

    @Published private(set) var state: State = .idle
    @Published private(set) var elapsed: TimeInterval = 0
    /// Last outcome to show briefly ("too short", permission, fallback…).
    @Published var notice: String?

    private let stream = SpeechStream()
    private var committed = ""
    private var url: URL?
    private var started = Date()
    private var ticker: Task<Void, Never>?
    private weak var session: AgentSession?
    /// Called when the time limit ends a recording without a release.
    var onAutoFinish: ((VoiceClip?) -> Void)?

    init() {
        stream.onSegmentEnd = { [weak self] text in self?.committed += text }
        stream.onServerFallback = { [weak self] in self?.notice = SpeechStream.serverFallbackNotice }
        stream.onError = { [weak self] error in self?.notice = "识别出错：\(error.message)" }
    }

    func begin(session: AgentSession) {
        guard state == .idle else { return }
        self.session = session
        state = .preparing
        notice = nil
        committed = ""
        elapsed = 0
        session.beginVoice()
        UIImpactFeedbackGenerator(style: .medium).impactOccurred()
        Task {
            guard await SpeechStream.authorize() else {
                self.notice = SpeechStream.Failure.denied.localizedDescription
                self.reset()
                return
            }
            // Released while the permission prompt was up.
            guard self.state == .preparing else { return }
            let url = VoiceClip.newURL()
            do {
                try self.stream.start(recordTo: url)
            } catch {
                self.notice = "无法录音：\(error.localizedDescription)"
                self.reset()
                return
            }
            self.url = url
            self.started = Date()
            self.state = .recording
            self.ticker = Task { [weak self] in
                while !Task.isCancelled {
                    try? await Task.sleep(for: .milliseconds(100))
                    guard let self, self.state == .recording else { return }
                    self.elapsed = Date().timeIntervalSince(self.started)
                    if self.elapsed >= Self.maxDuration {
                        let clip = await self.end(send: true)
                        self.onAutoFinish?(clip)
                        return
                    }
                }
            }
        }
    }

    /// Ends the recording. Returns the clip to send, or nil when cancelled,
    /// too short or nothing was understood (the audio is then deleted).
    func end(send: Bool) async -> VoiceClip? {
        switch state {
        case .idle, .finishing:
            return nil
        case .preparing:
            reset()
            return nil
        case .recording:
            break
        }
        state = .finishing
        ticker?.cancel()
        let duration = Date().timeIntervalSince(started)
        guard send, duration >= Self.minDuration else {
            stream.stop()
            if send { notice = "说话时间太短" }
            discard()
            return nil
        }
        let tail = await stream.finish()
        let transcript = (committed + tail).trimmingCharacters(in: .whitespacesAndNewlines)
        guard let url else { reset(); return nil }
        guard !transcript.isEmpty else {
            notice = "没听清，请再说一次"
            discard()
            return nil
        }
        self.url = nil
        reset()
        return VoiceClip(url: url, duration: min(duration, Self.maxDuration), transcript: transcript)
    }

    private func discard() {
        if let url { try? FileManager.default.removeItem(at: url) }
        url = nil
        reset()
    }

    private func reset() {
        ticker?.cancel()
        ticker = nil
        stream.stop()
        if state != .idle {
            state = .idle
            session?.endVoice()
        }
    }
}

/// Plays voice clips, one at a time.
@MainActor
final class VoicePlayer: NSObject, ObservableObject, AVAudioPlayerDelegate {
    @Published private(set) var playing: URL?
    private var player: AVAudioPlayer?

    func toggle(_ clip: VoiceClip) {
        if playing == clip.url {
            stop()
            return
        }
        stop()
        do {
            try AVAudioSession.sharedInstance().setCategory(.playback, mode: .spokenAudio)
            try AVAudioSession.sharedInstance().setActive(true)
            let player = try AVAudioPlayer(contentsOf: clip.url)
            player.delegate = self
            player.play()
            self.player = player
            playing = clip.url
        } catch {
            playing = nil
        }
    }

    func stop() {
        player?.stop()
        player = nil
        playing = nil
    }

    nonisolated func audioPlayerDidFinishPlaying(_ player: AVAudioPlayer, successfully flag: Bool) {
        DispatchQueue.main.async {
            MainActor.assumeIsolated {
                self.player = nil
                self.playing = nil
                try? AVAudioSession.sharedInstance().setActive(false, options: .notifyOthersOnDeactivation)
            }
        }
    }
}

/// A hands-free conversation: on-device recognition with a silence endpoint
/// sends each utterance to the agent, replies are spoken, and speaking over a
/// reply interrupts it. The agent itself is the usual text backend.
///
/// Both sides land in the chat as voice messages: each utterance's own audio,
/// and each reply rendered to a file by a second synthesizer.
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
    /// Renders replies to files for the chat; never plays.
    private let renderer = AVSpeechSynthesizer()
    /// The file the microphone is being recorded into.
    private var recording: URL?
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
                let url = VoiceClip.newURL()
                speechTrace("call starting")
                try self.stream.start(voiceProcessing: true, recordTo: url)
                self.recording = url
                self.phase = .listening
            } catch {
                speechTrace("call start failed: \(error)")
                self.hangUp(reason: "无法启动麦克风：\(error.localizedDescription)")
            }
        }
    }

    func hangUp(reason: String? = nil) {
        guard active else { return }
        active = false
        cancelSilence()
        stream.stop()
        discardRecording()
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

    // MARK: Recording

    /// Starts a new recording file, dropping what was recorded so far.
    private func restartRecording() {
        let next = VoiceClip.newURL()
        if let old = stream.rotateRecording(to: next) {
            try? FileManager.default.removeItem(at: old.url)
        }
        recording = next
    }

    /// Closes the current recording as a clip and keeps recording.
    private func takeRecording() -> (url: URL, duration: TimeInterval)? {
        let next = VoiceClip.newURL()
        let taken = stream.rotateRecording(to: next)
        recording = next
        return taken
    }

    private func discardRecording() {
        if let recording { try? FileManager.default.removeItem(at: recording) }
        recording = nil
    }

    private func utteranceEnded() {
        let text = heard.trimmingCharacters(in: .whitespacesAndNewlines)
        heard = ""
        stream.restartSegment(reportEnd: false)
        // The audio since listening (or the reply) began holds this utterance.
        let taken = takeRecording()
        speechTrace("call utterance chars=\(text.count) clip=\(taken.map { String(format: "%.1fs", $0.duration) } ?? "nil") phase=\(phase) approval=\(session?.pendingApproval != nil)")
        guard active, !text.isEmpty, let session, let taken else {
            if let taken { try? FileManager.default.removeItem(at: taken.url) }
            return
        }

        if session.pendingApproval != nil {
            let words = SpeechStream.normalize(text)
            if Self.denyWords.contains(where: words.contains) {
                session.resolveApproval(false)
            } else if Self.allowWords.contains(where: words.contains) {
                session.resolveApproval(true)
            } else {
                speak("请说“允许”或“拒绝”。")
            }
            try? FileManager.default.removeItem(at: taken.url)
            return
        }
        guard phase == .listening else {
            try? FileManager.default.removeItem(at: taken.url)
            return
        }
        // Recorded in the chat as a voice message; the agent gets the text.
        let clip = VoiceClip(url: taken.url, duration: taken.duration, transcript: text)
        let eventId = session.send(voice: clip)
        speechTrace("call sent event=\(eventId) messages=\(session.messages.count)")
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
        speechTrace("call response event=\(message.eventId) pending=\(pendingEvent) role=\(message.role)")
        guard active, message.eventId == pendingEvent else { return }
        reply = message.text
        speak(message.role == .error ? "出错了：\(message.text)" : message.text)
        if message.role == .agent {
            record(message)
        }
    }

    /// Renders the reply to a file and attaches it to the chat message.
    private func record(_ message: ChatMessage) {
        let url = VoiceClip.newURL()
        let id = message.id
        let text = message.text
        Self.render(Self.utterance(text), with: renderer, to: url) { [weak self] duration in
            speechTrace("call reply rendered duration=\(duration ?? -1)")
            guard let duration, duration > 0 else {
                try? FileManager.default.removeItem(at: url)
                return
            }
            self?.session?.attachVoice(VoiceClip(url: url, duration: duration, transcript: text), to: id)
        }
    }

    private static func utterance(_ text: String) -> AVSpeechUtterance {
        let utterance = AVSpeechUtterance(string: text)
        utterance.voice = AVSpeechSynthesisVoice(language: "zh-CN")
        utterance.rate = AVSpeechUtteranceDefaultSpeechRate
        return utterance
    }

    /// Buffers arrive off the main thread; a zero-length buffer ends the
    /// utterance. `done` gets the duration on the main actor (nil on failure).
    private nonisolated static func render(_ utterance: AVSpeechUtterance, with synthesizer: AVSpeechSynthesizer,
                                           to url: URL, done: @escaping @MainActor (TimeInterval?) -> Void) {
        var file: AVAudioFile?
        var frames: AVAudioFramePosition = 0
        var sampleRate = 0.0
        var failed = false
        synthesizer.write(utterance) { buffer in
            guard let pcm = buffer as? AVAudioPCMBuffer else { return }
            if pcm.frameLength == 0 {
                file = nil  // finalizes the file
                let duration: TimeInterval? = failed || sampleRate == 0 ? nil : Double(frames) / sampleRate
                DispatchQueue.main.async { MainActor.assumeIsolated { done(duration) } }
                return
            }
            if file == nil && !failed {
                do {
                    file = try SpeechStream.makeRecording(url, format: pcm.format)
                    sampleRate = pcm.format.sampleRate
                } catch {
                    failed = true
                }
            }
            do {
                try file?.write(from: pcm)
                frames += AVAudioFramePosition(pcm.frameLength)
            } catch {
                failed = true
            }
        }
    }

    private func approvalRequested(_ call: AgentToolCall) {
        guard active else { return }
        speak("需要你确认：执行 \(call.name)。请说允许或拒绝。")
    }

    private func speak(_ text: String) {
        cancelSilence()
        // A barge-in recording starts with the reply, not the wait before it.
        if phase != .speaking { restartRecording() }
        phase = .speaking
        synthesizer.speak(Self.utterance(text))
    }

    fileprivate func finishedSpeaking() {
        guard active, phase == .speaking, !synthesizer.isSpeaking else { return }
        // Waiting on an approval keeps the turn open; otherwise listen.
        phase = session?.pendingApproval != nil || session?.isBusy == true ? .thinking : .listening
        // Drop anything heard during the reply (echo or partial barge-in).
        heard = ""
        stream.restartSegment(reportEnd: false)
        restartRecording()
    }
}

extension VoiceCall: AVSpeechSynthesizerDelegate {
    nonisolated func speechSynthesizer(_ synthesizer: AVSpeechSynthesizer,
                                       didFinish utterance: AVSpeechUtterance) {
        DispatchQueue.main.async { MainActor.assumeIsolated { self.finishedSpeaking() } }
    }
}
