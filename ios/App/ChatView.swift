import PhotosUI
import SwiftUI

struct ChatView: View {
    @EnvironmentObject private var session: AgentSession
    @EnvironmentObject private var settings: AgentSettings
    @EnvironmentObject private var wakeListener: WakeWordListener
    @State private var draft = ""
    @State private var important = false
    @State private var searchArchive = false
    @State private var showTasks = false
    @State private var showSettings = false
    @State private var showTrace = false
    @State private var showCall = false
    @State private var showGlasses = false
    /// The next typed message goes to the glasses' agent instead.
    @State private var toGlasses = false
    @State private var attachments: [UIImage] = []
    @State private var photoItems: [PhotosPickerItem] = []
    @State private var showPhotoPicker = false
    @State private var showCamera = false
    @StateObject private var recorder = VoiceRecorder()
    @StateObject private var player = VoicePlayer()
    @AppStorage("composerVoiceMode") private var voiceMode = false
    /// One line of the input box (text + vertical padding). Every control in
    /// the composer row gets this height, so their centers sit on the box's
    /// center line (and on its last line once it grows).
    @ScaledMetric(relativeTo: .body) private var composerRowHeight: CGFloat = 38
    @State private var holding = false
    @State private var cancelArmed = false
    @FocusState private var inputFocused: Bool

    private var draftBytes: Int {
        AgentSession.byteCount(AgentSession.composeText(draft, imageCount: attachments.count))
    }
    private var canAttach: Bool { attachments.count < Int(Agent.maxImages) }
    private var draftTooLong: Bool { draftBytes > Int(Agent.maxMessageBytes) }

    var body: some View {
        NavigationStack {
            VStack(spacing: 0) {
                messageList
                if let call = session.pendingApproval {
                    ApprovalCard(call: call) { session.resolveApproval($0) }
                        .padding(.horizontal)
                        .padding(.bottom, 8)
                        .transition(.move(edge: .bottom).combined(with: .opacity))
                }
                composer
            }
            .overlay { if holding || recorder.state == .recording { recordingHUD } }
            .environmentObject(player)
            .animation(.default, value: session.pendingApproval)
            .navigationTitle("Agent")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar { toolbar }
            .sheet(isPresented: $showTasks) { TasksView() }
            .sheet(isPresented: $showSettings) { SettingsView() }
            .sheet(isPresented: $showTrace) { TraceView() }
            .sheet(isPresented: $showGlasses) {
                NavigationStack { GlassesSettingsView() }
            }
            .fullScreenCover(isPresented: $showCall) { VoiceCallView() }
            .onChange(of: showCall) { _, presenting in
                if presenting {
                    player.stop()
                    Task { _ = await recorder.end(send: false) }
                }
            }
            .onReceive(NotificationCenter.default.publisher(for: .deviceDidShake)) { _ in
                session.handleShake()
            }
        }
    }

    private var messageList: some View {
        ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(alignment: .leading, spacing: 10) {
                    ForEach(session.messages) { MessageRow(message: $0) }
                    if session.isBusy {
                        HStack(spacing: 8) {
                            ProgressView()
                            Text(session.state.label).font(.footnote).foregroundStyle(.secondary)
                            Spacer()
                            if session.state != .awaitingApproval {
                                Button("停止", role: .destructive) { session.cancelTurn() }
                                    .font(.footnote)
                            }
                        }
                        .id("status")
                    }
                }
                .padding()
            }
            .scrollDismissesKeyboard(.interactively)
            .onChange(of: session.messages.count) { _, _ in
                withAnimation { proxy.scrollTo(session.messages.last?.id, anchor: .bottom) }
            }
        }
    }

    private var composer: some View {
        VStack(spacing: 6) {
            // Only after a correction on a task-switch line; routing is
            // otherwise automatic.
            if let task = session.resumeTask {
                routeBanner("下一条消息发到任务 #\(task.taskId) \(task.title)") { session.resumeTask = nil }
            } else if session.route == .newTask {
                routeBanner("下一条消息开启新任务") { session.route = .automatic }
            }
            if !attachments.isEmpty {
                ImageStrip(images: attachments) { attachments.remove(at: $0) }
            }
            HStack(alignment: .bottom, spacing: 8) {
                Menu {
                    Toggle("记为重要事实", isOn: $important)
                    Toggle("检索归档", isOn: $searchArchive)
                    if session.link != nil {
                        Toggle("发给眼镜", systemImage: "eyeglasses", isOn: $toGlasses)
                            .disabled(!session.glassesConnected)
                    }
                    Button("照片", systemImage: "photo.on.rectangle") { showPhotoPicker = true }
                        .disabled(!canAttach || toGlasses)
                    Button("拍照", systemImage: "camera") { showCamera = true }
                        .disabled(!canAttach || toGlasses || !CameraPicker.isAvailable)
                } label: {
                    Image(systemName: important || searchArchive || toGlasses ? "plus.circle.fill" : "plus.circle")
                        .font(.title2)
                        .frame(height: composerRowHeight)
                }
                Button {
                    voiceMode.toggle()
                    inputFocused = !voiceMode
                } label: {
                    Image(systemName: voiceMode ? "keyboard" : "waveform.circle")
                        .font(.title2)
                        .frame(height: composerRowHeight)
                }
                .accessibilityLabel(voiceMode ? "切换到键盘" : "切换到语音")
                if voiceMode {
                    holdToTalk
                } else {
                    TextField("输入消息", text: $draft, axis: .vertical)
                        .lineLimit(1...5)
                        .focused($inputFocused)
                        .padding(.horizontal, 12)
                        .padding(.vertical, 8)
                        .frame(minHeight: composerRowHeight)
                        .background(Color(.secondarySystemBackground), in: RoundedRectangle(cornerRadius: 18))
                        .onSubmit(send)
                }
                if !voiceMode || !attachments.isEmpty {
                    Button(action: send) {
                        Image(systemName: "arrow.up.circle.fill")
                            .font(.title)
                            .frame(height: composerRowHeight)
                    }
                    .disabled(draftBytes == 0 || draftTooLong)
                }
            }
            HStack {
                if let notice = recorder.notice {
                    Label(notice, systemImage: "mic.badge.xmark")
                        .foregroundStyle(.orange)
                        .lineLimit(2)
                }
                if toGlasses { Label("发给眼镜", systemImage: "eyeglasses") }
                if important { Label("重要", systemImage: "star.fill") }
                if searchArchive { Label("检索归档", systemImage: "archivebox") }
                Spacer()
                // The core's Text holds a fixed number of UTF-8 bytes.
                Text("\(draftBytes)/\(Agent.maxMessageBytes) 字节")
                    .foregroundStyle(draftTooLong ? .red : .secondary)
            }
            .font(.caption2)
            .foregroundStyle(.secondary)
        }
        .padding(.horizontal)
        .padding(.vertical, 8)
        .background(.bar)
        .photosPicker(isPresented: $showPhotoPicker, selection: $photoItems,
                      maxSelectionCount: max(1, Int(Agent.maxImages) - attachments.count),
                      matching: .images)
        .onChange(of: photoItems) { _, items in
            guard !items.isEmpty else { return }
            photoItems = []
            Task { await load(items) }
        }
        .fullScreenCover(isPresented: $showCamera) {
            CameraPicker { image in
                if canAttach { attachments.append(ImageAttachment.prepare(image)) }
            }
            .ignoresSafeArea()
        }
    }

    private func load(_ items: [PhotosPickerItem]) async {
        for item in items {
            guard canAttach else { break }
            if let data = try? await item.loadTransferable(type: Data.self),
               let image = UIImage(data: data) {
                attachments.append(ImageAttachment.prepare(image))
            }
        }
    }

    private func routeBanner(_ text: String, clear: @escaping () -> Void) -> some View {
        HStack {
            Image(systemName: "arrow.triangle.branch")
            Text(text).lineLimit(1)
            Spacer()
            Button(action: clear) { Image(systemName: "xmark.circle.fill") }
        }
        .font(.caption)
        .padding(8)
        .background(Color.accentColor.opacity(0.12), in: RoundedRectangle(cornerRadius: 8))
    }

    @ToolbarContentBuilder
    private var toolbar: some ToolbarContent {
        ToolbarItem(placement: .topBarLeading) {
            Button { showTasks = true } label: { Image(systemName: "list.bullet.rectangle") }
        }
        ToolbarItem(placement: .principal) {
            VStack(spacing: 0) {
                Text("Agent").font(.headline)
                Text(session.backend).font(.caption2).foregroundStyle(.secondary)
            }
        }
        ToolbarItemGroup(placement: .topBarTrailing) {
            if let link = session.link {
                Button { showGlasses = true } label: {
                    Image(systemName: "eyeglasses").foregroundStyle(link.state.symbolColor)
                }
                .accessibilityLabel("AI 眼镜：\(link.state.label)")
            }
            Button { showCall = true } label: { Image(systemName: "phone") }
                .accessibilityLabel("语音通话")
            if wakeListener.status == .listening {
                // Visible whenever the microphone is in use.
                Image(systemName: "mic.fill")
                    .foregroundStyle(.red)
                    .accessibilityLabel("正在监听唤醒词")
            }
            if settings.showTrace {
                Button { showTrace = true } label: { Image(systemName: "waveform.path.ecg") }
            }
            Button { showSettings = true } label: { Image(systemName: "gearshape") }
        }
    }

    // MARK: Voice messages

    /// Press and hold to record; slide up to cancel; lift to send.
    private var holdToTalk: some View {
        Text(holding ? (cancelArmed ? "松开 取消" : "松开 发送") : "按住 说话")
            .font(.body.weight(.medium))
            .frame(maxWidth: .infinity, minHeight: composerRowHeight)
            .background(holding ? Color(.systemGray4) : Color(.secondarySystemBackground),
                        in: RoundedRectangle(cornerRadius: 18))
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { value in
                        if !holding {
                            holding = true
                            player.stop()
                            recorder.onAutoFinish = { clip in
                                holding = false
                                if let clip { session.send(voice: clip) }
                            }
                            recorder.begin(session: session)
                        }
                        cancelArmed = value.translation.height < -60
                    }
                    .onEnded { _ in
                        let send = !cancelArmed
                        holding = false
                        cancelArmed = false
                        Task {
                            if let clip = await recorder.end(send: send) {
                                session.send(voice: clip)
                            }
                        }
                    }
            )
            .accessibilityLabel("按住说话")
    }

    private var recordingHUD: some View {
        VStack(spacing: 12) {
            Image(systemName: cancelArmed ? "arrow.uturn.backward" : "mic.fill")
                .font(.system(size: 44))
                .symbolEffect(.variableColor.iterative, isActive: !cancelArmed && recorder.state == .recording)
            Text(recorder.state == .recording ? String(format: "%.0f″", recorder.elapsed) : "准备中…")
                .font(.title3.monospacedDigit())
            Text(cancelArmed ? "松开手指，取消发送" : "手指上滑，取消发送")
                .font(.footnote)
                .padding(.horizontal, 8)
                .padding(.vertical, 4)
                .background(cancelArmed ? Color.red : Color.clear, in: RoundedRectangle(cornerRadius: 4))
            if recorder.elapsed > VoiceRecorder.maxDuration - 10 {
                Text("还可以说 \(Int(VoiceRecorder.maxDuration - recorder.elapsed)) 秒").font(.caption)
            }
        }
        .foregroundStyle(.white)
        .padding(24)
        .frame(minWidth: 170)
        .background(.black.opacity(0.7), in: RoundedRectangle(cornerRadius: 16))
        .allowsHitTesting(false)
    }

    private func send() {
        guard draftBytes > 0, !draftTooLong else { return }
        if toGlasses {
            guard attachments.isEmpty else {
                return  // The link carries text only.
            }
            if session.sendToGlasses(draft) {
                draft = ""
            }
            return
        }
        if session.send(draft, images: attachments, important: important,
                        searchArchive: searchArchive) != 0 {
            draft = ""
            attachments = []
            important = false
            searchArchive = false
        }
    }
}

private struct MessageRow: View {
    let message: ChatMessage

    var body: some View {
        if message.fromGlasses {
            GlassesMessageRow(message: message)
        } else {
            row
        }
    }

    @ViewBuilder
    private var row: some View {
        switch message.role {
        case .system where message.taskSwitch != nil:
            TaskSwitchRow(change: message.taskSwitch!)
        case .system:
            Text(message.text)
                .font(.caption)
                .foregroundStyle(.secondary)
                .frame(maxWidth: .infinity)
        case .user:
            if let clip = message.voice {
                VoiceMessageRow(message: message, clip: clip, outgoing: true)
            } else {
                HStack {
                    Spacer(minLength: 40)
                    bubble(Color.accentColor, foreground: .white)
                }
            }
        case .agent where message.voice != nil:
            VoiceMessageRow(message: message, clip: message.voice!, outgoing: false)
        case .agent, .error:
            HStack {
                bubble(message.role == .error ? Color.red.opacity(0.15) : Color(.secondarySystemBackground),
                       foreground: message.role == .error ? .red : .primary)
                Spacer(minLength: 40)
            }
        }
    }

    private func bubble(_ background: Color, foreground: Color) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            if !message.images.isEmpty {
                ImageStrip(images: message.images, size: 120)
                    .frame(maxWidth: 260)
            }
            Text(message.text).foregroundStyle(foreground).textSelection(.enabled)
            if message.taskId != 0 {
                Text("任务 #\(message.taskId)")
                    .font(.caption2)
                    .foregroundStyle(foreground.opacity(0.7))
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .background(background, in: RoundedRectangle(cornerRadius: 16))
        .opacity(message.pending ? 0.7 : 1)
    }
}

private struct ApprovalCard: View {
    let call: AgentToolCall
    let resolve: (Bool) -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Label("Agent 请求执行工具", systemImage: "hand.raised.fill")
                .font(.subheadline.bold())
            Text(call.name).font(.body.monospaced())
            if !call.arguments.isEmpty {
                Text(call.arguments)
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .lineLimit(4)
            }
            HStack {
                Button("拒绝", role: .destructive) { resolve(false) }
                    .buttonStyle(.bordered)
                Spacer()
                Button("允许") { resolve(true) }
                    .buttonStyle(.borderedProminent)
            }
        }
        .padding()
        .background(.orange.opacity(0.12), in: RoundedRectangle(cornerRadius: 12))
    }
}

/// A voice message, sent (right) or spoken by the agent in a call (left):
/// the whole bubble plays (and replays) the clip; the transcript stays
/// hidden until "转文字" is tapped, as in messaging apps.
private struct VoiceMessageRow: View {
    let message: ChatMessage
    let clip: VoiceClip
    let outgoing: Bool
    @EnvironmentObject private var player: VoicePlayer
    @EnvironmentObject private var session: AgentSession

    var body: some View {
        VStack(alignment: outgoing ? .trailing : .leading, spacing: 6) {
            HStack(alignment: .center, spacing: 8) {
                if outgoing {
                    Spacer(minLength: 40)
                    transcriptButton
                    bubble
                } else {
                    bubble
                    transcriptButton
                    Spacer(minLength: 40)
                }
            }
            if message.showTranscript {
                Text(message.text)
                    .font(.callout)
                    .textSelection(.enabled)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 8)
                    .background(Color(.secondarySystemBackground), in: RoundedRectangle(cornerRadius: 12))
                    .contextMenu {
                        Button("隐藏文字", systemImage: "eye.slash") { session.toggleTranscript(message.id) }
                        Button("复制", systemImage: "doc.on.doc") { UIPasteboard.general.string = message.text }
                    }
                    .padding(outgoing ? .leading : .trailing, 40)
                    .transition(.opacity.combined(with: .move(edge: .top)))
            }
        }
        .animation(.default, value: message.showTranscript)
    }

    @ViewBuilder
    private var transcriptButton: some View {
        if !message.showTranscript {
            Button("转文字") { session.toggleTranscript(message.id) }
                .font(.caption2)
                .buttonStyle(.bordered)
                .controlSize(.mini)
                .accessibilityLabel("显示语音的文字")
        }
    }

    private var bubble: some View {
        let playing = player.playing == clip.url
        let seconds = max(1, Int(clip.duration.rounded()))
        let foreground: Color = outgoing ? .white : .primary
        let icon = Image(systemName: "speaker.wave.3.fill")
            .symbolEffect(.variableColor.iterative, isActive: playing)
        return Button { player.toggle(clip) } label: {
            VStack(alignment: outgoing ? .trailing : .leading, spacing: 4) {
                HStack(spacing: 8) {
                    if outgoing {
                        Spacer(minLength: 0)
                        Text("\(seconds)″").monospacedDigit()
                        icon.scaleEffect(x: -1)
                    } else {
                        icon
                        Text("\(seconds)″").monospacedDigit()
                        Spacer(minLength: 0)
                    }
                }
                // Width grows with the duration.
                .frame(width: 60 + min(140, clip.duration * 4))
                if message.taskId != 0 {
                    Text("任务 #\(message.taskId)")
                        .font(.caption2)
                        .opacity(0.7)
                }
            }
            .foregroundStyle(foreground)
            .padding(.horizontal, 12)
            .padding(.vertical, 10)
            .background(outgoing ? Color.accentColor : Color(.secondarySystemBackground),
                        in: RoundedRectangle(cornerRadius: 16))
            .contentShape(RoundedRectangle(cornerRadius: 16))
            .opacity(message.pending ? 0.7 : 1)
        }
        .buttonStyle(.plain)
        .accessibilityLabel(playing ? "停止播放语音" : "播放语音，\(seconds) 秒")
    }
}

/// "已切换到…" line the router leaves when a message lands in another task.
/// Long press to correct the next message's routing.
private struct TaskSwitchRow: View {
    let change: TaskSwitch
    @EnvironmentObject private var session: AgentSession

    var body: some View {
        let target = session.title(of: change.to)
        Label(change.kind == .new ? "新任务 \(target)" : "回到任务 \(target)",
              systemImage: "arrow.triangle.branch")
            .font(.caption)
            .foregroundStyle(.secondary)
            .padding(.horizontal, 10)
            .padding(.vertical, 4)
            .background(Color(.secondarySystemBackground), in: Capsule())
            .frame(maxWidth: .infinity)
            .contextMenu {
                Button("下一条消息仍发到 \(session.title(of: change.from))",
                       systemImage: "arrow.uturn.backward") {
                    session.overrideNextRoute(to: change.from)
                }
                Button("下一条消息开启新任务", systemImage: "plus.square") {
                    session.overrideNextRoute(to: 0)
                }
            }
            .accessibilityHint("长按可纠正下一条消息归属的任务")
    }
}

/// A line of the glasses' own conversation, mirrored over the link.
private struct GlassesMessageRow: View {
    let message: ChatMessage

    var body: some View {
        let heard = message.role == .user
        HStack(alignment: .top, spacing: 6) {
            Image(systemName: heard ? "ear" : "eyeglasses")
                .font(.caption)
                .foregroundStyle(.secondary)
                .padding(.top, 8)
            VStack(alignment: .leading, spacing: 2) {
                Text(heard ? "眼镜听到" : "眼镜显示")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
                Text(message.text)
                    .textSelection(.enabled)
                    .foregroundStyle(message.role == .error ? .red : .primary)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 8)
                    .background(heard ? Color.teal.opacity(0.15) : Color.indigo.opacity(0.12),
                                in: RoundedRectangle(cornerRadius: 14))
            }
            Spacer(minLength: 40)
        }
    }
}
