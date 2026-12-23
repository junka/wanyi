import Combine
import Foundation
import SwiftUI

/// The router put a message in another task than the previous one.
struct TaskSwitch: Equatable {
    enum Kind { case new, resumed }
    let kind: Kind
    let from: UInt32
    let to: UInt32
}

struct ChatMessage: Identifiable, Equatable {
    enum Role { case user, agent, error, system }

    let id = UUID()
    let role: Role
    let text: String
    var taskId: UInt32 = 0
    var eventId: UInt32 = 0
    var pending = false
    var images: [UIImage] = []
    var voice: VoiceClip?
    /// A system line marking that the router moved the conversation.
    var taskSwitch: TaskSwitch?
    /// Voice messages hide their transcript until asked.
    var showTranscript = false
    /// Heard or shown by the linked glasses rather than this phone's agent.
    var fromGlasses = false
}

/// Owns the core (through the Objective-C++ bridge) and turns its callbacks
/// into SwiftUI state. Every bridge callback arrives on the main queue.
@MainActor
final class AgentSession: NSObject, ObservableObject {
    @Published private(set) var messages: [ChatMessage] = []
    @Published private(set) var state: AgentState = .idle
    @Published private(set) var pendingApproval: AgentToolCall?
    /// Pending approvals beyond the first (concurrent turns).
    private var pendingApprovals: [AgentToolCall] = []
    @Published private(set) var tasks: [AgentTask] = []
    @Published private(set) var traceLines: [String] = []
    @Published private(set) var backend = ""
    @Published private(set) var router = ""
    /// Glasses link (nil while the link is off).
    @Published private(set) var link: LinkStatus?
    @Published private(set) var glassesBattery: Int?
    /// The task the last reply belonged to, to notice the router switching.
    private var currentTaskId: UInt32 = 0
    /// Where the next message goes: the router decides, a new task, or a
    /// suspended task the user picked.
    @Published var route: AgentRoute = .automatic
    @Published var resumeTask: AgentTask?

    private var agent: Agent?
    let settings: AgentSettings
    /// Which phone notifications the glasses show (sent on connect and on change).
    let notify = NotifyStore()
    private var notifySink: AnyCancellable?
    /// A run recorded here and streamed to the glasses' run screen.
    let workout = WorkoutStore()
    let wakeListener = WakeWordListener()
    private var sceneActive = false
    /// Dictation and calls hold the microphone; the wake word yields to them.
    private var voiceUsers = 0
    /// Voice call hooks, called on the main actor after the chat updates.
    var onResponse: ((ChatMessage) -> Void)?
    var onApprovalRequest: ((AgentToolCall) -> Void)?

    init(settings: AgentSettings) {
        self.settings = settings
        super.init()
        restart()
        notifySink = notify.$rules.dropFirst()
            .debounce(for: .milliseconds(400), scheduler: RunLoop.main)
            .sink { [weak self] _ in self?.sendNotifyRules() }
        workout.send = { [weak self] frame in
            guard let self, let agent = self.agent, self.link?.state == .connected else { return false }
            return agent.sendWorkout(frame)
        }
    }

    /// The notification rules to the glasses, if connected.
    func sendNotifyRules() {
        guard let agent, link?.state == .connected, let json = notify.rules.json() else { return }
        _ = agent.sendNotifyRules(json)
    }

    var isBusy: Bool { state != .idle }

    /// Rebuilds the core with the current settings (also after edits).
    func restart() {
        agent?.stop()
        agent = nil
        link = nil
        pendingApprovals.removeAll()
        pendingApproval = nil
        state = .idle

        let config = AgentConfiguration()
        let provider = settings.provider
        let profile = settings.profile
        config.api = provider.api
        config.providerName = provider.name
        config.apiKey = profile.apiKey
        config.requiresAPIKey = provider.requiresKey
        config.model = profile.model
        config.routerModel = profile.routerModel
        config.baseURL = profile.baseURL
        config.supportsVision = profile.vision
        config.linkEnabled = settings.linkEnabled
        config.linkHost = settings.linkHost
        config.linkPort = UInt16(clamping: settings.linkPort)
        config.linkPairCode = settings.launchPairCode
        config.linkStatePath = AgentSettings.linkStateURL?.path
        config.deviceId = settings.deviceId
        config.deviceName = UIDevice.current.name
        config.databasePath = Self.databaseURL()?.path
        config.confirmClipboard = settings.confirmClipboard
        config.memoryTools = settings.memoryTools
        config.amapKey = settings.amapKey
        config.googleMapsKey = settings.googleMapsKey
        config.sensorRules = settings.sensorRules

        let agent = Agent(configuration: config)
        agent.delegate = self
        do {
            try agent.start()
            self.agent = agent
            backend = agent.backendDescription
            router = agent.routerDescription
            append(.init(role: .system, text: "已连接：\(agent.backendDescription)"))
            if let warning = agent.storageWarning {
                append(.init(role: .error, text: warning))
            }
            link = settings.linkEnabled ? agent.linkStatus : nil
            glassesBattery = nil
            if let warning = agent.linkWarning {
                append(.init(role: .error, text: "眼镜连接：\(warning)"))
            }
            refreshTasks()
        } catch {
            append(.init(role: .error, text: "启动失败：\(error.localizedDescription)"))
        }
    }

    /// Returns the event id, or 0 when the message was not queued.
    @discardableResult
    func send(_ text: String, images: [UIImage] = [], important: Bool = false,
              searchArchive: Bool = false) -> UInt32 {
        guard let agent else { return 0 }
        let jpegs = images.compactMap(ImageAttachment.jpeg)
        guard jpegs.count == images.count else {
            append(.init(role: .error, text: "图片无法压缩到允许的大小"))
            return 0
        }
        let text = Self.composeText(text, imageCount: images.count)
        let options = AgentSendOptions()
        options.important = important
        options.searchArchive = searchArchive
        if let task = resumeTask {
            options.route = .resumeTask
            options.taskId = task.taskId
        } else {
            options.route = route
        }
        do {
            let eventId = try agent.send(text, images: jpegs.isEmpty ? nil : jpegs, options: options)
            append(.init(role: .user, text: text, eventId: eventId, pending: true, images: images))
            if !images.isEmpty && !agent.supportsImages {
                append(.init(role: .system, text: "当前模型看不到图片（离线 Stub 或未开启识图的模型）"))
            }
            // A route choice applies to one message; later ones continue it.
            route = .automatic
            resumeTask = nil
            return eventId
        } catch {
            append(.init(role: .error, text: error.localizedDescription))
            return 0
        }
    }

    /// Returns the event id, or 0 when the event was not queued.
    @discardableResult
    func send(sensor: AgentSensor, value: String? = nil) -> UInt32 {
        guard let agent else { return 0 }
        do {
            let label: String
            switch sensor {
            case .wakeWord: label = "唤醒词"
            case .gesture: label = "手势"
            case .threshold: label = "阈值读数"
            @unknown default: label = "传感器"
            }
            let eventId = try agent.send(sensor: sensor, value: value)
            let detail = value.map { "：\($0)" } ?? ""
            append(.init(role: .user, text: "〔\(label)〕\(detail)", eventId: eventId, pending: true))
            return eventId
        } catch {
            append(.init(role: .error, text: error.localizedDescription))
            return 0
        }
    }

    // MARK: Glasses

    var glassesConnected: Bool { link?.state == .connected }

    /// Text for the glasses' own agent, as if spoken to them.
    @discardableResult
    func sendToGlasses(_ text: String) -> Bool {
        guard let agent else { return false }
        guard agent.sendToGlasses(text) else {
            append(.init(role: .error, text: "眼镜未连接，消息没有发出"))
            return false
        }
        return true
    }

    func sendSensorToGlasses(_ sensor: AgentSensor) {
        guard let agent, agent.sendToGlasses(sensor: sensor, value: nil) else {
            append(.init(role: .error, text: "眼镜未连接"))
            return
        }
    }

    func pairGlasses(code: String) {
        agent?.pairGlasses(code: code)
    }

    func forgetGlasses() {
        agent?.forgetGlasses()
    }

    // MARK: Sensor triggers

    func setSceneActive(_ active: Bool) {
        sceneActive = active
        updateTriggers()
    }

    /// Applies edited sensor settings: rules go to the running core, the
    /// wake word listener follows its toggle.
    func sensorSettingsChanged() {
        agent?.update(sensorRules: settings.sensorRules)
        updateTriggers()
    }

    func beginVoice() {
        voiceUsers += 1
        updateTriggers()
    }

    func endVoice() {
        voiceUsers = max(0, voiceUsers - 1)
        updateTriggers()
    }

    func handleShake() {
        guard settings.shakeEnabled else { return }
        send(sensor: .gesture, value: "摇一摇")
    }

    private func updateTriggers() {
        // Shake would otherwise offer "undo typing" while the composer is focused.
        UIApplication.shared.applicationSupportsShakeToEdit = !settings.shakeEnabled
        if voiceUsers > 0 {
            wakeListener.stop(paused: settings.wakeWordEnabled)
        } else if sceneActive && settings.wakeWordEnabled {
            wakeListener.start(phrase: settings.wakePhrase) { [weak self] in
                guard let self else { return }
                self.send(sensor: .wakeWord, value: self.settings.wakePhrase)
            }
        } else {
            wakeListener.stop()
        }
    }

    func resolveApproval(_ approved: Bool) {
        guard !pendingApprovals.isEmpty else {
            pendingApproval = nil
            return
        }
        let call = pendingApprovals.removeFirst()
        pendingApproval = pendingApprovals.first
        agent?.resolveApproval(eventId: call.eventId, approved: approved)
    }

    func cancelTurn() {
        agent?.cancelTurn()
    }

    func refreshTasks() {
        agent?.fetchTasks { [weak self] tasks in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.tasks = tasks
                if self.currentTaskId == 0, let active = tasks.first(where: { $0.active }) {
                    self.currentTaskId = active.taskId
                }
            }
        }
    }

    func erase(_ task: AgentTask) {
        agent?.eraseTask(task.taskId) { [weak self] ok in
            MainActor.assumeIsolated {
                guard let self else { return }
                if !ok {
                    self.append(.init(role: .error, text: "只能在空闲时删除任务"))
                }
                self.refreshTasks()
            }
        }
    }

    /// Adds a voice recording to an existing message (a spoken reply).
    func attachVoice(_ clip: VoiceClip, to id: UUID) {
        guard let index = messages.firstIndex(where: { $0.id == id }) else {
            try? FileManager.default.removeItem(at: clip.url)
            return
        }
        messages[index].voice = clip
    }

    /// The core routes each message implicitly; when a reply lands in a
    /// different task, a system line before the user's message says so.
    private func noteTaskSwitch(to taskId: UInt32, before eventId: UInt32) {
        defer { if taskId != 0 { currentTaskId = taskId } }
        guard taskId != 0, currentTaskId != 0, taskId != currentTaskId else { return }
        let known = tasks.contains { $0.taskId == taskId }
        let note = ChatMessage(role: .system, text: "",
                               taskSwitch: TaskSwitch(kind: known ? .resumed : .new,
                                                      from: currentTaskId, to: taskId))
        if let index = messages.lastIndex(where: { $0.eventId == eventId && $0.role == .user }) {
            messages.insert(note, at: index)
        } else {
            append(note)
        }
    }

    func title(of taskId: UInt32) -> String {
        let title = tasks.first { $0.taskId == taskId }?.title ?? ""
        return title.isEmpty ? "#\(taskId)" : "#\(taskId) \(title)"
    }

    /// Correction: the next message goes to `taskId` (or a new task when 0),
    /// overriding the router once.
    func overrideNextRoute(to taskId: UInt32) {
        if taskId == 0 {
            resumeTask = nil
            route = .newTask
        } else if let task = tasks.first(where: { $0.taskId == taskId }) {
            route = .automatic
            resumeTask = task
        }
    }

    func toggleTranscript(_ id: UUID) {
        guard let index = messages.firstIndex(where: { $0.id == id }) else { return }
        messages[index].showTranscript.toggle()
    }

    func clearConversation() {
        messages.removeAll()
        VoiceClip.removeAll()
    }

    /// Sends a voice message: the agent receives its transcript (the Claude
    /// API takes no audio), the chat shows the playable clip.
    @discardableResult
    func send(voice clip: VoiceClip) -> UInt32 {
        guard let agent else { return 0 }
        let options = AgentSendOptions()
        if let task = resumeTask {
            options.route = .resumeTask
            options.taskId = task.taskId
        } else {
            options.route = route
        }
        // The core holds a fixed number of UTF-8 bytes per message.
        let text = ("[语音] " + clip.transcript).prefix(utf8Bytes: Int(Agent.maxMessageBytes))
        do {
            let eventId = try agent.send(text, options: options)
            append(.init(role: .user, text: clip.transcript, eventId: eventId, pending: true, voice: clip))
            route = .automatic
            resumeTask = nil
            return eventId
        } catch {
            append(.init(role: .error, text: error.localizedDescription))
            return 0
        }
    }

    /// The text the core receives: a tag marks attached images, so the task
    /// memory records that there were some (the images themselves are not
    /// kept beyond the turn).
    static func composeText(_ draft: String, imageCount: Int) -> String {
        let text = draft.trimmingCharacters(in: .whitespacesAndNewlines)
        guard imageCount > 0 else { return text }
        let tag = imageCount == 1 ? "[图片]" : "[图片×\(imageCount)]"
        return text.isEmpty ? tag : "\(tag) \(text)"
    }

    static func byteCount(_ text: String) -> Int {
        text.trimmingCharacters(in: .whitespacesAndNewlines).utf8.count
    }

    private func append(_ message: ChatMessage) {
        messages.append(message)
    }

    private static func databaseURL() -> URL? {
        let fm = FileManager.default
        guard let dir = try? fm.url(for: .applicationSupportDirectory, in: .userDomainMask,
                                    appropriateFor: nil, create: true) else { return nil }
        // Keep task memory out of iCloud/iTunes backups; cloud sync is an
        // explicit, per-task opt-in in the core (docs/cloud-sync.md).
        var url = dir.appendingPathComponent("agent.db")
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        try? url.setResourceValues(values)
        return url
    }
}

extension AgentSession: AgentDelegate {
    nonisolated func agent(_ agent: Agent, didPublish response: AgentResponse) {
        MainActor.assumeIsolated {
            // Approval requests are shown by the approval card instead.
            if response.isApprovalRequest { return }
            // A retry notice is a transient status line: the turn is still
            // running, so the user message stays pending until the real reply.
            if response.isRetryNotice {
                let notice = ChatMessage(role: .system, text: response.text,
                                         taskId: response.taskId, eventId: response.eventId)
                append(notice)
                onResponse?(notice)
                return
            }
            if let index = messages.lastIndex(where: { $0.eventId == response.eventId && $0.role == .user }) {
                messages[index].pending = false
                messages[index].taskId = response.taskId
            }
            noteTaskSwitch(to: response.taskId, before: response.eventId)
            let message = ChatMessage(role: response.isError ? .error : .agent, text: response.text,
                                      taskId: response.taskId, eventId: response.eventId)
            append(message)
            refreshTasks()
            onResponse?(message)
        }
    }

    nonisolated func agent(_ agent: Agent, didChange state: AgentState) {
        MainActor.assumeIsolated {
            self.state = state
            if state != .awaitingApproval {
                pendingApprovals.removeAll()
                pendingApproval = nil
            }
        }
    }

    nonisolated func agent(_ agent: Agent, didRequestApproval call: AgentToolCall) {
        MainActor.assumeIsolated {
            pendingApprovals.append(call)
            pendingApproval = pendingApprovals.first
            onApprovalRequest?(call)
        }
    }

    nonisolated func agent(_ agent: Agent, didChangeLink status: LinkStatus) {
        MainActor.assumeIsolated {
            let was = link?.state
            link = status
            guard was != status.state else { return }
            switch status.state {
            case .connected:
                append(.init(role: .system, text: "已连接眼镜：\(status.peerName)"))
                sendNotifyRules()
            case .pairingRequired where was != nil:
                append(.init(role: .system, text: "眼镜需要配对：\(status.detail)"))
            default:
                if was == .connected {
                    append(.init(role: .system, text: "眼镜已断开：\(status.detail)"))
                    glassesBattery = nil
                }
            }
        }
    }

    nonisolated func agent(_ agent: Agent, didReceive event: GlassesEvent) {
        MainActor.assumeIsolated {
            switch event.kind {
            case .input:
                append(.init(role: .user, text: event.text, eventId: event.eventId, fromGlasses: true))
            case .reply:
                append(.init(role: event.isError ? .error : .agent, text: event.text,
                             taskId: event.taskId, eventId: event.eventId, fromGlasses: true))
            case .status:
                if event.battery >= 0 { glassesBattery = event.battery }
            case .notifyStats:
                notify.merge(statsJSON: event.text)
            case .action:
                // "开始跑步" and the like said to the glasses: the phone records the run.
                if event.actionKind == "workout" {
                    workout.handle(command: event.text)
                    append(.init(role: .system, text: "眼镜：\(Self.workoutLabel(event.text))"))
                }
            @unknown default:
                break
            }
        }
    }

    private static func workoutLabel(_ command: String) -> String {
        switch command {
        case "start": return "开始跑步"
        case "pause": return "暂停跑步"
        case "resume": return "继续跑步"
        case "end": return "结束跑步"
        default: return command
        }
    }

    nonisolated func agent(_ agent: Agent, didTrace line: String) {
        MainActor.assumeIsolated {
            guard settings.showTrace else { return }
            traceLines.append(line)
            if traceLines.count > 200 { traceLines.removeFirst(traceLines.count - 200) }
        }
    }
}

extension AgentState {
    var label: String {
        switch self {
        case .idle: return "空闲"
        case .routing: return "路由任务…"
        case .compressing: return "压缩上下文…"
        case .inferring: return "思考中…"
        case .network: return "请求远端…"
        case .runningTool: return "执行工具…"
        case .awaitingApproval: return "等待确认"
        @unknown default: return "处理中…"
        }
    }
}
