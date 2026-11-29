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
    @State private var attachments: [UIImage] = []
    @State private var photoItems: [PhotosPickerItem] = []
    @State private var showPhotoPicker = false
    @State private var showCamera = false
    @StateObject private var recorder = VoiceRecorder()
    @StateObject private var player = VoicePlayer()
    @AppStorage("composerVoiceMode") private var voiceMode = false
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
            if let task = session.resumeTask {
                routeBanner("继续任务 #\(task.taskId) \(task.title)") { session.resumeTask = nil }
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
                    Button("照片", systemImage: "photo.on.rectangle") { showPhotoPicker = true }
                        .disabled(!canAttach)
                    Button("拍照", systemImage: "camera") { showCamera = true }
                        .disabled(!canAttach || !CameraPicker.isAvailable)
                    Divider()
                    Button("开启新任务", systemImage: "plus.square") {
                        session.resumeTask = nil
                        session.route = .newTask
                    }
                } label: {
                    Image(systemName: important || searchArchive ? "plus.circle.fill" : "plus.circle")
                        .font(.title2)
                }
                Button {
                    voiceMode.toggle()
                    inputFocused = !voiceMode
                } label: {
                    Image(systemName: voiceMode ? "keyboard" : "waveform.circle")
                        .font(.title2)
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
                        .background(Color(.secondarySystemBackground), in: RoundedRectangle(cornerRadius: 18))
                        .onSubmit(send)
                }
                if !voiceMode || !attachments.isEmpty {
                    Button(action: send) {
                        Image(systemName: "arrow.up.circle.fill").font(.title)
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
            .frame(maxWidth: .infinity, minHeight: 38)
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
        switch message.role {
        case .system:
            Text(message.text)
                .font(.caption)
                .foregroundStyle(.secondary)
                .frame(maxWidth: .infinity)
        case .user:
            HStack {
                Spacer(minLength: 40)
                bubble(Color.accentColor, foreground: .white)
            }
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
            if let clip = message.voice {
                VoiceBubble(clip: clip, foreground: foreground)
            }
            if !message.images.isEmpty {
                ImageStrip(images: message.images, size: 120)
                    .frame(maxWidth: 260)
            }
            Text(message.text)
                // A voice message's transcript reads as a caption under the clip.
                .font(message.voice == nil ? .body : .callout)
                .foregroundStyle(message.voice == nil ? foreground : foreground.opacity(0.85))
                .textSelection(.enabled)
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

/// A playable voice clip; its width grows with the duration, as in
/// messaging apps.
private struct VoiceBubble: View {
    let clip: VoiceClip
    let foreground: Color
    @EnvironmentObject private var player: VoicePlayer

    var body: some View {
        let playing = player.playing == clip.url
        Button { player.toggle(clip) } label: {
            HStack(spacing: 8) {
                Image(systemName: "speaker.wave.3.fill")
                    .symbolEffect(.variableColor.iterative, isActive: playing)
                Text("\(max(1, Int(clip.duration.rounded())))″").monospacedDigit()
                Spacer(minLength: 0)
            }
            .frame(width: 70 + min(130, clip.duration * 4), alignment: .leading)
            .foregroundStyle(foreground)
        }
        .buttonStyle(.plain)
        .accessibilityLabel(playing ? "停止播放语音" : "播放语音，\(Int(clip.duration.rounded())) 秒")
    }
}
