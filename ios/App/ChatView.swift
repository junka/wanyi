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
    @StateObject private var dictation = VoiceDictation()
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
            .animation(.default, value: session.pendingApproval)
            .navigationTitle("Agent")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar { toolbar }
            .sheet(isPresented: $showTasks) { TasksView() }
            .sheet(isPresented: $showSettings) { SettingsView() }
            .sheet(isPresented: $showTrace) { TraceView() }
            .fullScreenCover(isPresented: $showCall) { VoiceCallView() }
            .onChange(of: showCall) { _, presenting in
                if presenting { dictation.stop() }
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
                TextField("输入消息", text: $draft, axis: .vertical)
                    .lineLimit(1...5)
                    .focused($inputFocused)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 8)
                    .background(Color(.secondarySystemBackground), in: RoundedRectangle(cornerRadius: 18))
                    .onSubmit(send)
                Button(action: toggleDictation) {
                    Image(systemName: dictation.isRecording ? "stop.circle.fill" : "mic.circle")
                        .font(.title)
                        .foregroundStyle(dictation.isRecording ? .red : .accentColor)
                        .symbolEffect(.pulse, isActive: dictation.isRecording)
                }
                .accessibilityLabel(dictation.isRecording ? "停止语音输入" : "语音输入")
                Button(action: send) {
                    Image(systemName: "arrow.up.circle.fill").font(.title)
                }
                .disabled(draftBytes == 0 || draftTooLong)
            }
            HStack {
                if let error = dictation.error {
                    Label(error, systemImage: "mic.slash").foregroundStyle(.red)
                } else if dictation.isRecording {
                    Label("正在听…再点一次结束", systemImage: "waveform").foregroundStyle(.red)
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

    private func toggleDictation() {
        if dictation.isRecording {
            dictation.stop()
            return
        }
        // Dictated text is appended to whatever was already typed.
        let base = draft.trimmingCharacters(in: .whitespacesAndNewlines)
        dictation.start(session: session) { text in
            draft = base.isEmpty ? text : base + " " + text
        }
    }

    private func send() {
        guard draftBytes > 0, !draftTooLong else { return }
        dictation.stop()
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
