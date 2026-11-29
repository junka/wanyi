import AVFoundation
import Speech

/// Microphone + on-device speech recognition, shared by the wake word
/// listener, dictation and voice calls. Only one stream should run at a time
/// (AgentSession coordinates that). Recognition segments are capped at about a
/// minute, so the stream cycles them; each segment starts with an empty
/// transcript.
@MainActor
final class SpeechStream {
    enum Failure: LocalizedError {
        case denied, unavailable

        var errorDescription: String? {
            switch self {
            case .denied: return "请在系统设置中允许麦克风和语音识别"
            case .unavailable: return "语音识别暂不可用"
            }
        }
    }

    /// The current segment's transcript so far.
    var onTranscript: ((String) -> Void)?
    /// A segment ended with this transcript (not called for empty ones).
    var onSegmentEnd: ((String) -> Void)?

    private(set) var isRunning = false
    private let audio = AVAudioEngine()
    private let box = RequestBox()
    private var recognizer: SFSpeechRecognizer?
    private var task: SFSpeechRecognitionTask?
    private var cycle: Task<Void, Never>?
    private var generation = 0
    private var segmentText = ""
    private var voiceProcessing = false

    /// `voiceProcessing` enables echo cancellation so speech output does not
    /// feed back into recognition (used by calls).
    func start(voiceProcessing: Bool = false) throws {
        guard !isRunning else { return }
        let recognizer = SFSpeechRecognizer(locale: Locale(identifier: "zh-CN")) ?? SFSpeechRecognizer()
        guard let recognizer, recognizer.isAvailable else { throw Failure.unavailable }
        self.recognizer = recognizer
        self.voiceProcessing = voiceProcessing
        do {
            let session = AVAudioSession.sharedInstance()
            if voiceProcessing {
                try session.setCategory(.playAndRecord, mode: .voiceChat,
                                        options: [.defaultToSpeaker, .allowBluetoothHFP])
            } else {
                try session.setCategory(.playAndRecord, mode: .measurement,
                                        options: [.mixWithOthers, .defaultToSpeaker, .allowBluetoothHFP])
            }
            try session.setActive(true)
            if voiceProcessing {
                try audio.inputNode.setVoiceProcessingEnabled(true)
            }
            Self.installTap(on: audio.inputNode, box: box)
            audio.prepare()
            try audio.start()
        } catch {
            teardown()
            throw error
        }
        isRunning = true
        restartSegment(reportEnd: false)
    }

    func stop() {
        guard isRunning else { return }
        isRunning = false
        teardown()
    }

    /// Ends the current segment and starts an empty one. With `reportEnd`
    /// the old transcript goes to onSegmentEnd first.
    func restartSegment(reportEnd: Bool = true) {
        let ended = segmentText
        segmentText = ""
        task?.cancel()
        task = nil
        if reportEnd && !ended.isEmpty { onSegmentEnd?(ended) }
        guard isRunning, let recognizer else { return }
        generation += 1
        let current = generation
        let request = SFSpeechAudioBufferRecognitionRequest()
        request.shouldReportPartialResults = true
        if recognizer.supportsOnDeviceRecognition {
            request.requiresOnDeviceRecognition = true
        }
        box.set(request)
        task = Self.recognize(recognizer, request) { [weak self] text, finished in
            self?.handle(text: text, finished: finished, generation: current)
        }
        cycle?.cancel()
        cycle = Task { [weak self] in
            try? await Task.sleep(for: .seconds(50))
            guard !Task.isCancelled, let self, self.generation == current else { return }
            self.restartSegment()
        }
    }

    private func handle(text: String?, finished: Bool, generation: Int) {
        guard generation == self.generation, isRunning else { return }
        if let text, text != segmentText {
            segmentText = text
            onTranscript?(text)
        }
        if finished {
            // Silence or a recognizer error ends the segment; pause briefly so
            // a persistent error does not spin.
            cycle?.cancel()
            cycle = Task { [weak self] in
                try? await Task.sleep(for: .milliseconds(300))
                guard !Task.isCancelled, let self, self.generation == generation else { return }
                self.restartSegment()
            }
        }
    }

    private func teardown() {
        generation += 1
        cycle?.cancel()
        cycle = nil
        task?.cancel()
        task = nil
        segmentText = ""
        box.set(nil)
        if audio.isRunning { audio.stop() }
        audio.inputNode.removeTap(onBus: 0)
        if voiceProcessing {
            try? audio.inputNode.setVoiceProcessingEnabled(false)
            voiceProcessing = false
        }
        try? AVAudioSession.sharedInstance().setActive(false, options: .notifyOthersOnDeactivation)
    }

    static func authorize() async -> Bool {
        let speech = await withCheckedContinuation { continuation in
            SFSpeechRecognizer.requestAuthorization { continuation.resume(returning: $0 == .authorized) }
        }
        guard speech else { return false }
        return await AVAudioApplication.requestRecordPermission()
    }

    /// Lowercased letters and digits only, so punctuation and spaces in a
    /// transcript do not break a match.
    static func normalize(_ text: String) -> String {
        String(String.UnicodeScalarView(text.lowercased().unicodeScalars.filter {
            CharacterSet.alphanumerics.contains($0)
        }))
    }

    // The tap and the result handler run off the main thread, so they are
    // built outside the main actor.
    private nonisolated static func installTap(on input: AVAudioInputNode, box: RequestBox) {
        input.removeTap(onBus: 0)
        let format = input.outputFormat(forBus: 0)
        input.installTap(onBus: 0, bufferSize: 1024, format: format) { buffer, _ in
            box.append(buffer)
        }
    }

    private nonisolated static func recognize(
        _ recognizer: SFSpeechRecognizer, _ request: SFSpeechAudioBufferRecognitionRequest,
        handler: @escaping @MainActor (String?, Bool) -> Void
    ) -> SFSpeechRecognitionTask {
        recognizer.recognitionTask(with: request) { result, error in
            let text = result?.bestTranscription.formattedString
            let finished = error != nil || (result?.isFinal ?? false)
            DispatchQueue.main.async { MainActor.assumeIsolated { handler(text, finished) } }
        }
    }
}

/// The current recognition request, shared with the audio tap thread.
private final class RequestBox: @unchecked Sendable {
    private let lock = NSLock()
    private var request: SFSpeechAudioBufferRecognitionRequest?

    func set(_ request: SFSpeechAudioBufferRecognitionRequest?) {
        lock.lock()
        self.request?.endAudio()
        self.request = request
        lock.unlock()
    }

    func append(_ buffer: AVAudioPCMBuffer) {
        lock.lock()
        request?.append(buffer)
        lock.unlock()
    }
}

extension String {
    /// Longest prefix within `limit` UTF-8 bytes, cut on a character boundary.
    func prefix(utf8Bytes limit: Int) -> String {
        var bytes = 0
        var end = startIndex
        for index in indices {
            let size = self[index].utf8.count
            if bytes + size > limit { break }
            bytes += size
            end = self.index(after: index)
        }
        return String(self[..<end])
    }
}
