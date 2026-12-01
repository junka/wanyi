// NOT compiled or run here: needs the real Compose runtime (see README).
package com.wanyi.agent.ui

import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import com.wanyi.agent.TaskRow

/**
 * The task list, mirroring ios/App/TasksView.swift: the active task first,
 * then suspended ones newest first, read-only apart from deletion. Tapping a
 * suspended task sets it as the next message's route; the list itself never
 * edits a task.
 */
@Composable
fun TasksScreen(
    tasks: List<TaskRow>,
    onPick: (TaskRow) -> Unit,
    onErase: (TaskRow) -> Unit,
    modifier: Modifier = Modifier,
) {
    var confirming by remember { mutableStateOf<TaskRow?>(null) }

    LazyColumn(modifier = modifier.fillMaxWidth()) {
        items(tasks, key = { it.taskId }) { task ->
            TaskLine(
                task = task,
                onClick = { if (!task.active) onPick(task) },
                onErase = { confirming = task },
            )
            HorizontalDivider()
        }
    }

    confirming?.let { task ->
        AlertDialog(
            onDismissRequest = { confirming = null },
            title = { Text("删除任务") },
            text = { Text("删除 #${task.taskId} ${task.title} 的记忆和归档？") },
            confirmButton = {
                TextButton(onClick = { onErase(task); confirming = null }) { Text("删除") }
            },
            dismissButton = {
                TextButton(onClick = { confirming = null }) { Text("取消") }
            },
        )
    }
}

@Composable
private fun TaskLine(task: TaskRow, onClick: () -> Unit, onErase: () -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(enabled = !task.active, onClick = onClick)
            .padding(horizontal = 16.dp, vertical = 12.dp),
        horizontalArrangement = Arrangement.spacedBy(8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = "#${task.taskId} ${task.title}",
                style = MaterialTheme.typography.bodyLarge,
            )
            if (task.summary.isNotEmpty()) {
                androidx.compose.material3.Text(
                    task.summary,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 2,
                )
            }
            val status = if (task.active) "进行中" else "已暂停"
            Text(
                "$status · ${task.turnCount} 轮",
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        TextButton(onClick = onErase) { Text("删除") }
    }
}
