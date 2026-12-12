package com.linas.client

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import com.linas.client.ui.AppRoot
import com.linas.client.ui.theme.LinasTheme

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            LinasTheme {
                AppRoot()
            }
        }
    }
}
