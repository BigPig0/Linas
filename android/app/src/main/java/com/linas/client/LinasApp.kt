package com.linas.client

import android.app.Application
import coil.ImageLoader
import coil.ImageLoaderFactory
import com.linas.client.backup.PhotoBackup

class LinasApp : Application(), ImageLoaderFactory {
    lateinit var container: AppContainer
        private set

    override fun onCreate() {
        super.onCreate()
        container = AppContainer(this)
        // 开启过照片备份就恢复 MediaStore 观察者与周期任务（未登录时工作项会直接退出）
        PhotoBackup.reconcile(this, container.backup)
    }

    /**
     * 缩略图/海报需要鉴权：复用 REST 客户端里带令牌拦截器的 OkHttp。
     * （媒体接口同时支持 `?ticket=`，但票据默认 30 分钟，长片播放会中途失效；
     * 请求头鉴权没有这个问题，所以图片与播放器统一走头。）
     */
    override fun newImageLoader(): ImageLoader =
        ImageLoader.Builder(this)
            .okHttpClient(container.api.http.okHttp)
            .crossfade(true)
            .build()
}
