import SwiftUI

struct TasksView: View {
    @EnvironmentObject private var session: AgentSession
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            List {
                if session.tasks.isEmpty {
                    ContentUnavailableView("还没有任务", systemImage: "tray",
                                           description: Text("发送一条消息后，Agent 会创建任务。"))
                }
                ForEach(session.tasks, id: \.taskId) { task in
                    Button {
                        if !task.active {
                            session.route = .automatic
                            session.resumeTask = task
                        }
                        dismiss()
                    } label: {
                        TaskRow(task: task)
                    }
                    .foregroundStyle(.primary)
                    .swipeActions {
                        Button("删除", role: .destructive) { session.erase(task) }
                    }
                }
            }
            .navigationTitle("任务")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .topBarLeading) {
                    Button("新任务") {
                        session.resumeTask = nil
                        session.route = .newTask
                        dismiss()
                    }
                }
                ToolbarItem(placement: .topBarTrailing) {
                    Button("完成") { dismiss() }
                }
            }
            .refreshable { session.refreshTasks() }
            .onAppear { session.refreshTasks() }
        }
    }
}

private struct TaskRow: View {
    let task: AgentTask

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack {
                Text("#\(task.taskId)").font(.caption.monospacedDigit()).foregroundStyle(.secondary)
                Text(task.title.isEmpty ? "（无标题）" : task.title).font(.headline).lineLimit(1)
                Spacer()
                if task.active {
                    Text("进行中")
                        .font(.caption2.bold())
                        .padding(.horizontal, 6).padding(.vertical, 2)
                        .background(.green.opacity(0.2), in: Capsule())
                }
            }
            if !task.summary.isEmpty {
                Text(task.summary).font(.subheadline).foregroundStyle(.secondary).lineLimit(2)
            }
            Text("\(task.turnCount) 轮 · \(task.updatedAt.formatted(.relative(presentation: .named)))")
                .font(.caption2)
                .foregroundStyle(.secondary)
        }
        .padding(.vertical, 2)
    }
}
