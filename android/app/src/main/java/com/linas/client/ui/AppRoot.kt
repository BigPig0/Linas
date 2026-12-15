package com.linas.client.ui

import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.client.ui.home.HomeScreen
import com.linas.client.ui.login.LoginScreen

@Composable
fun AppRoot() {
    val viewModel: AppViewModel = viewModel(factory = AppViewModel.Factory)
    val state by viewModel.state.collectAsStateWithLifecycle()

    when {
        state.loading -> Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
            CircularProgressIndicator()
        }
        !state.loggedIn -> LoginScreen(
            state = state,
            onLogin = viewModel::login,
            onVerify2fa = viewModel::verify2fa,
            onCancel2fa = viewModel::cancel2fa,
            onInspectCert = viewModel::inspectCertificate,
            onTrustCert = viewModel::trustCertificate,
            onDismissCert = viewModel::dismissCertificate,
        )
        else -> HomeScreen(
            username = state.username,
            role = state.role,
            server = state.server,
            onLogout = viewModel::logout,
        )
    }
}
