package com.linas.client.ui.account

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp

@Composable
fun AccountScreen(username: String, role: String, server: String) {
    Column(Modifier.fillMaxSize().padding(24.dp)) {
        Text(
            username.ifEmpty { "未登录" },
            style = MaterialTheme.typography.headlineSmall,
        )
        Spacer(Modifier.height(8.dp))
        LabeledValue("角色", role.ifEmpty { "-" })
        LabeledValue("服务器", server)
    }
}

@Composable
private fun LabeledValue(label: String, value: String) {
    Spacer(Modifier.height(4.dp))
    Text(label, style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.outline)
    Text(value, style = MaterialTheme.typography.bodyMedium)
}
