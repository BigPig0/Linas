package com.linas.client

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.ui.platform.LocalContext
import com.linas.client.ui.AppRoot
import com.linas.client.ui.theme.AppTheme
import com.linas.client.ui.theme.LinasTheme

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            val context = LocalContext.current
            AppTheme.load(context)
            LinasTheme(darkTheme = AppTheme.darkTheme()) {
                AppRoot()
            }
        }
    }
}
