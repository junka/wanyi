import AVFoundation
import Speech
import os

let speechLog = Logger(subsystem: "com.wanyi.agent", category: "speech")

/// Debug-build trace to stderr (visible with `devicectl ... launch
/// --console`) and the unified log. Never includes transcripts.
func speechTrace(_ message: @autoclosure () -> String) {
#if DEBUG
    let text = message()
    speechLog.debug("\(text, privacy: .public)")
    FileHandle.standardError.write(Data("[speech] \(text)\n".utf8))
#endif
}

struct RecognitionError {
    let domain: String
    let code: Int
    let message: String

    /// Our own cancellations (segment cycling) and silence.
    var isBenign: Bool {
        (domain == "kAFAssistantErrorDomain" && [216, 1110].contains(code)) ||
            (domain == "kLSRErrorDomain" && code == 301)
    }

    /// On-device recognition needs Siri & Dictation turned on in Settings.
    var needsDictationSetting: Bool { domain == "kLSRErrorDomain" && code == 201 }
}

/// Microphone + speech recognition (on-device when the system allows it), shared by the wake word
/// listener, voice messages and voice calls. Only one stream should run at a time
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
    /// The recognizer failed (benign errors are filtered); the stream keeps
    /// retrying.
    var onError: ((RecognitionError) -> Void)?
    /// Recognition moved from on-device to Apple's servers.
    var onServerFallback: (() -> Void)?
    /// Refuse server recognition: onServerFallback is called instead of
    /// starting a server segment.
    var requireOnDevice = false

    /// Set once on-device recognition is refused (Dictation off); every
    /// stream then uses server recognition for the rest of the run.
    private(set) static var onDeviceRefused = false
    /// Consecutive failed segments, for retry backoff.
    private var failures = 0

    private(set) var isRunning = false
    private let audio = AVAudioEngine()
    private let box = RequestBox()
    private var recognizer: SFSpeechRecognizer?
    private var task: SFSpeechRecognitionTask?
    private var cycle: Task<Void, Never>?
    private var generation = 0
    private var segmentText = ""
    private var voiceProcessing = false
    private var finishing = false
    private var finishContinuation: CheckedContinuation<String, Never>?

    /// `voiceProcessing` enables echo cancellation so speech output does not
    /// feed back into recognition (used by calls).
    /// `recordTo` also writes the microphone audio to that file (AAC).
    func start(voiceProcessing: Bool = false, recordTo: URL? = nil) throws {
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
            speechTrace("input format \(audio.inputNode.outputFormat(forBus: 0)), route \(session.currentRoute.inputs.map(\.portName))")
            if let recordTo {
                box.setFile(try Self.makeRecording(recordTo, format: audio.inputNode.outputFormat(forBus: 0)))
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

    /// Closes the current recording and continues into `next` (nil stops
    /// recording). Returns the closed file and its duration.
    @discardableResult
    func rotateRecording(to next: URL?) -> (url: URL, duration: TimeInterval)? {
        guard isRunning else { return nil }
        let file = next.flatMap { try? Self.makeRecording($0, format: audio.inputNode.outputFormat(forBus: 0)) }
        guard let old = box.swapFile(file) else { return nil }
        let duration = Double(old.length) / old.processingFormat.sampleRate
        return (old.url, duration)
    }

    nonisolated static func makeRecording(_ url: URL, format: AVAudioFormat) throws -> AVAudioFile {
        let settings: [String: Any] = [
            AVFormatIDKey: kAudioFormatMPEG4AAC,
            AVSampleRateKey: format.sampleRate,
            AVNumberOfChannelsKey: format.channelCount,
            AVEncoderBitRateKey: 32000 * Int(format.channelCount),
        ]
        return try AVAudioFile(forWriting: url, settings: settings,
                               commonFormat: format.commonFormat, interleaved: format.isInterleaved)
    }

    func stop() {
        guard isRunning else { return }
        isRunning = false
        if let continuation = finishContinuation {
            finishContinuation = nil
            continuation.resume(returning: segmentText)
        }
        finishing = false
        teardown()
    }

    /// Stops the microphone, closes the recording and waits (up to
    /// `timeout`) for the recognizer's final transcript of the current
    /// segment, then releases everything.
    func finish(timeout: Duration = .seconds(2)) async -> String {
        guard isRunning, !finishing else { return segmentText }
        finishing = true
        cycle?.cancel()
        if audio.isRunning { audio.stop() }
        audio.inputNode.removeTap(onBus: 0)
        box.setFile(nil)
        box.endAudio()
        // No live segment (e.g. between retries): nothing more will arrive.
        if task == nil || task?.state == .completed || task?.state == .canceling {
            let text = segmentText
            stop()
            return text
        }
        return await withCheckedContinuation { continuation in
            finishContinuation = continuation
            Task { [weak self] in
                try? await Task.sleep(for: timeout)
                self?.stop()
            }
        }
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
        if recognizer.supportsOnDeviceRecognition && !Self.onDeviceRefused {
            request.requiresOnDeviceRecognition = true
        } else if requireOnDevice {
            box.set(nil)
            onServerFallback?()
            return
        }
        box.set(request)
        speechTrace("segment \(current) start, onDevice=\(request.requiresOnDeviceRecognition)")
        task = Self.recognize(recognizer, request) { [weak self] text, finished, error in
            self?.handle(text: text, finished: finished, error: error, generation: current)
        }
        cycle?.cancel()
        cycle = Task { [weak self] in
            try? await Task.sleep(for: .seconds(50))
            guard !Task.isCancelled, let self, self.generation == current else { return }
            self.restartSegment()
        }
    }

    private func handle(text: String?, finished: Bool, error: RecognitionError?, generation: Int) {
        speechTrace("segment \(generation) chars=\(text?.count ?? -1) finished=\(finished) error=\(error.map { "\($0.domain) \($0.code)" } ?? "nil")")
        guard generation == self.generation, isRunning else { return }
        if finishing {
            if let text { segmentText = text }
            if finished { stop() }
            return
        }
        if text?.isEmpty == false { failures = 0 }
        if let error {
            if !error.isBenign { failures += 1 }
            if error.needsDictationSetting && !Self.onDeviceRefused {
                Self.onDeviceRefused = true
                failures = 0
                onServerFallback?()
            } else if !error.isBenign {
                onError?(error)
            }
        }
        if let text, text != segmentText {
            segmentText = text
            onTranscript?(text)
        }
        if finished {
            // Silence or a recognizer error ends the segment; back off so a
            // persistent error does not spin.
            let delay = min(5000, 300 << min(failures, 4))
            cycle?.cancel()
            cycle = Task { [weak self] in
                try? await Task.sleep(for: .milliseconds(delay))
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
        box.setFile(nil)
        if audio.isRunning { audio.stop() }
        audio.inputNode.removeTap(onBus: 0)
        if voiceProcessing {
            try? audio.inputNode.setVoiceProcessingEnabled(false)
            voiceProcessing = false
        }
        try? AVAudioSession.sharedInstance().setActive(false, options: .notifyOthersOnDeactivation)
    }

    static let serverFallbackNotice = "系统未开启“听写”，已改用 Apple 服务器识别（在 设置→通用→键盘 打开“启用听写”可改回本机识别）"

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
        handler: @escaping @MainActor (String?, Bool, RecognitionError?) -> Void
    ) -> SFSpeechRecognitionTask {
        recognizer.recognitionTask(with: request) { result, error in
            let text = result?.bestTranscription.formattedString
            let finished = error != nil || (result?.isFinal ?? false)
            let message = error.map { error -> RecognitionError in
                let ns = error as NSError
                return RecognitionError(domain: ns.domain, code: ns.code, message: ns.localizedDescription)
            }
            DispatchQueue.main.async { MainActor.assumeIsolated { handler(text, finished, message) } }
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

    private var buffers = 0
    private var file: AVAudioFile?

    /// nil closes the current file (AVAudioFile finalizes on release).
    func setFile(_ file: AVAudioFile?) {
        _ = swapFile(file)
    }

    /// Installs `file` and hands back the previous one, which the tap no
    /// longer touches; it finalizes when the caller releases it.
    func swapFile(_ file: AVAudioFile?) -> AVAudioFile? {
        lock.lock()
        let old = self.file
        self.file = file
        lock.unlock()
        return old
    }

    /// Ends the current request's audio but keeps it for its final result.
    func endAudio() {
        lock.lock()
        request?.endAudio()
        lock.unlock()
    }

    func append(_ buffer: AVAudioPCMBuffer) {
        lock.lock()
        request?.append(buffer)
        try? file?.write(from: buffer)
        buffers += 1
        let count = buffers
        let attached = request != nil
        lock.unlock()
        if count % 200 == 1 {
            speechTrace("audio buffers=\(count) frames=\(buffer.frameLength) request=\(attached)")
        }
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
