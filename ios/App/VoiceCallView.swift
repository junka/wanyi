import SwiftUI

struct VoiceCallView: View {
    @EnvironmentObject private var session: AgentSession
    @Environment(\.dismiss) private var dismiss
    @Environment(\.scenePhase) private var scenePhase
    @StateObject private var call = VoiceCall()

    var body: some View {
        VStack(spacing: 24) {
            HStack {
                Text(session.backend).font(.caption).foregroundStyle(.secondary)
                Spacer()
            }
            Spacer()
            indicator
            Text(call.phase.label).font(.title3.bold())
            VStack(spacing: 12) {
                if !call.heard.isEmpty {
                    Text(call.heard)
                        .font(.body)
                        .foregroundStyle(.secondary)
                }
                if !call.reply.isEmpty {
                    Text(call.reply)
                        .font(.title3)
                        .multilineTextAlignment(.center)
                }
            }
            .frame(maxWidth: .infinity, minHeight: 120, alignment: .top)
            .animation(.default, value: call.heard)

            if let pending = session.pendingApproval {
                VStack(spacing: 8) {
                    Text("请求执行 \(pending.name)，可以说“允许”或“拒绝”").font(.callout)
                    HStack {
                        Button("拒绝", role: .destructive) { session.resolveApproval(false) }
                            .buttonStyle(.bordered)
                        Button("允许") { session.resolveApproval(true) }
                            .buttonStyle(.borderedProminent)
                    }
                }
                .padding()
                .background(.orange.opacity(0.12), in: RoundedRectangle(cornerRadius: 12))
            }
            Spacer()
            controls
        }
        .padding()
        .onAppear { call.start(session: session) }
        .onDisappear { call.hangUp() }
        .onChange(of: scenePhase) { _, phase in
            // Without a background audio mode iOS suspends the app anyway.
            if phase == .background { call.hangUp(reason: "应用进入后台，通话已结束") }
        }
    }

    private var indicator: some View {
        let symbol: String
        let color: Color
        switch call.phase {
        case .connecting: symbol = "phone.connection"; color = .secondary
        case .listening: symbol = call.muted ? "mic.slash.fill" : "waveform"; color = .accentColor
        case .thinking: symbol = "ellipsis"; color = .orange
        case .speaking: symbol = "speaker.wave.2.fill"; color = .green
        case .ended: symbol = "phone.down.fill"; color = .red
        }
        return Image(systemName: symbol)
            .font(.system(size: 56))
            .foregroundStyle(color)
            .frame(width: 140, height: 140)
            .background(color.opacity(0.12), in: Circle())
            .symbolEffect(.variableColor.iterative, isActive: call.phase == .listening && !call.muted)
            .contentTransition(.symbolEffect(.replace))
            .accessibilityLabel(call.phase.label)
    }

    private var controls: some View {
        HStack(spacing: 48) {
            if case .ended = call.phase {
                Button {
                    dismiss()
                } label: {
                    roundButton("xmark", color: .gray)
                }
                .accessibilityLabel("关闭")
            } else {
                Button {
                    call.muted.toggle()
                } label: {
                    roundButton(call.muted ? "mic.slash.fill" : "mic.fill",
                                color: call.muted ? .orange : .gray)
                }
                .accessibilityLabel(call.muted ? "取消静音" : "静音")
                Button {
                    call.hangUp()
                    dismiss()
                } label: {
                    roundButton("phone.down.fill", color: .red)
                }
                .accessibilityLabel("挂断")
            }
        }
        .padding(.bottom, 24)
    }

    private func roundButton(_ symbol: String, color: Color) -> some View {
        Image(systemName: symbol)
            .font(.title)
            .foregroundStyle(.white)
            .frame(width: 72, height: 72)
            .background(color, in: Circle())
    }
}
