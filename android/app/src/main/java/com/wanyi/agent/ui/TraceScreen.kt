package com.wanyi.agent.ui

import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp

/** The core's trace lines, newest first (ios/App/SettingsView.swift's TraceView). */
@Composable
fun TraceScreen(lines: List<String>, onDone: () -> Unit) {
    Scaffold(topBar = {
        PageTopBar("Trace", actions = { TextButton(onClick = onDone) { Text("完成") } })
    }) { padding ->
        LazyColumn(Modifier.padding(padding).fillMaxSize().navigationBarsPadding()) {
            itemsIndexed(lines.asReversed()) { index, line ->
                Text(line, style = MaterialTheme.typography.labelSmall, fontFamily = FontFamily.Monospace,
                    modifier = Modifier.padding(horizontal = 16.dp, vertical = 6.dp))
                if (index != lines.lastIndex) FormDivider()
            }
        }
    }
}
