package com.linas.client.ui.home

import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.List
import androidx.compose.material.icons.filled.Person
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.painterResource
import com.linas.client.R
import com.linas.client.ui.account.AccountScreen
import com.linas.client.ui.downloads.DownloadsScreen
import com.linas.client.ui.files.FilesScreen
import com.linas.client.ui.media.MediaScreen
import com.linas.client.ui.videos.VideosScreen

private val TAB_TITLES = listOf("文件", "相册", "影视", "下载", "我的")

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun HomeScreen(
    username: String,
    role: String,
    server: String,
    onLogout: () -> Unit,
) {
    var tab by rememberSaveable { mutableIntStateOf(0) }

    Scaffold(
        topBar = {
            TopAppBar(
                title = { Text(TAB_TITLES.getOrElse(tab) { "Linas" }) },
                actions = {
                    TextButton(onClick = onLogout) { Text("退出") }
                },
            )
        },
        bottomBar = {
            NavigationBar {
                NavigationBarItem(
                    selected = tab == 0,
                    onClick = { tab = 0 },
                    icon = { Icon(Icons.Filled.List, contentDescription = null) },
                    label = { Text("文件") },
                )
                NavigationBarItem(
                    selected = tab == 1,
                    onClick = { tab = 1 },
                    icon = {
                        Icon(
                            painterResource(R.drawable.ic_photo),
                            contentDescription = null,
                        )
                    },
                    label = { Text("相册") },
                )
                NavigationBarItem(
                    selected = tab == 2,
                    onClick = { tab = 2 },
                    icon = {
                        Icon(
                            painterResource(R.drawable.ic_movie),
                            contentDescription = null,
                        )
                    },
                    label = { Text("影视") },
                )
                NavigationBarItem(
                    selected = tab == 3,
                    onClick = { tab = 3 },
                    icon = {
                        Icon(
                            painterResource(R.drawable.ic_download),
                            contentDescription = null,
                        )
                    },
                    label = { Text("下载") },
                )
                NavigationBarItem(
                    selected = tab == 4,
                    onClick = { tab = 4 },
                    icon = { Icon(Icons.Filled.Person, contentDescription = null) },
                    label = { Text("我的") },
                )
            }
        },
    ) { padding ->
        Box(Modifier.fillMaxSize().padding(padding)) {
            when (tab) {
                0 -> FilesScreen()
                1 -> MediaScreen()
                2 -> VideosScreen()
                3 -> DownloadsScreen()
                else -> AccountScreen(username = username, role = role, server = server)
            }
        }
    }
}
