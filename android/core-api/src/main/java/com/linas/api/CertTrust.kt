package com.linas.api

import java.net.URL
import java.security.KeyStore
import java.security.MessageDigest
import java.security.cert.CertificateException
import java.security.cert.X509Certificate
import javax.net.ssl.HostnameVerifier
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLSocket
import javax.net.ssl.SSLSocketFactory
import javax.net.ssl.TrustManager
import javax.net.ssl.TrustManagerFactory
import javax.net.ssl.X509TrustManager

/**
 * 自签证书信任（TOFU：第一次确认后按指纹固定）。
 *
 * 校验规则：先按系统信任链走一遍（公共 CA 与用户安装的 CA 都照常通过）；
 * 只有系统链拒绝时，才接受「证书链里有指纹 == [pinned] 的证书」。
 * [pinned] 在运行时可变，所以信任新证书后不需要重建 OkHttpClient
 * （Coil 缩略图、ExoPlayer 播放复用的是同一个客户端）。
 */
class CertTrust {
    /** 信任的证书指纹（[fingerprint] 的格式，大小写不敏感）；null = 只信任系统 CA。 */
    @Volatile
    var pinned: String? = null

    private val systemTrust: X509TrustManager = defaultTrustManager()

    val trustManager: X509TrustManager = object : X509TrustManager {
        override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?) {
            systemTrust.checkClientTrusted(chain, authType)
        }

        override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?) {
            try {
                systemTrust.checkServerTrusted(chain, authType)
            } catch (e: CertificateException) {
                val pin = pinned
                val match = pin != null && chain.orEmpty().any {
                    fingerprint(it).equals(pin, ignoreCase = true)
                }
                if (!match) throw e
            }
        }

        override fun getAcceptedIssuers(): Array<X509Certificate> = systemTrust.acceptedIssuers
    }

    private val socketFactory: SSLSocketFactory by lazy {
        SSLContext.getInstance("TLS").apply {
            init(null, arrayOf<TrustManager>(trustManager), null)
        }.socketFactory
    }

    fun sslSocketFactory(): SSLSocketFactory = socketFactory

    /**
     * 指纹匹配时直接放行（自签证书的域名/IP 往往和证书不一致）；
     * 其余情况仍用 OkHttp 默认的域名校验。
     */
    fun hostnameVerifier(fallback: HostnameVerifier): HostnameVerifier =
        HostnameVerifier { hostname, session ->
            val pin = pinned
            val match = pin != null && runCatching {
                session.peerCertificates.any {
                    it is X509Certificate && fingerprint(it).equals(pin, ignoreCase = true)
                }
            }.getOrDefault(false)
            match || fallback.verify(hostname, session)
        }

    companion object {
        /** 证书指纹：DER 编码的 SHA-256，大写十六进制、冒号分隔（与浏览器一致）。 */
        fun fingerprint(cert: X509Certificate): String {
            val digest = MessageDigest.getInstance("SHA-256").digest(cert.encoded)
            return digest.joinToString(":") { String.format("%02X", it.toInt() and 0xFF) }
        }

        /** `host:port`（不带协议），用于把信任的证书绑定到具体服务器。 */
        fun hostOf(baseUrl: String): String {
            val url = runCatching { URL(baseUrl) }.getOrNull() ?: return ""
            val port = if (url.port > 0) url.port else if (url.protocol == "https") 443 else 80
            return "${url.host}:$port"
        }

        /**
         * 连一次服务器取出叶子证书指纹（只用于「确认信任」对话框，不做任何校验）。
         * 地址不是 https、连不上或超时都返回 null。
         */
        fun fetchFingerprint(baseUrl: String): String? {
            val url = runCatching { URL(baseUrl) }.getOrNull() ?: return null
            if (url.protocol != "https") return null
            val port = if (url.port > 0) url.port else 443
            val context = SSLContext.getInstance("TLS").apply {
                init(null, arrayOf<TrustManager>(PermissiveTrustManager), null)
            }
            return runCatching {
                (context.socketFactory.createSocket(url.host, port) as SSLSocket).use { socket ->
                    socket.soTimeout = 8000
                    socket.startHandshake()
                    val cert = socket.session.peerCertificates.firstOrNull()
                    (cert as? X509Certificate)?.let { fingerprint(it) }
                }
            }.getOrNull()
        }

        private fun defaultTrustManager(): X509TrustManager {
            val factory = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm())
            factory.init(null as KeyStore?)
            return factory.trustManagers.filterIsInstance<X509TrustManager>().first()
        }

        /** 只为读取证书，不参与真实校验。 */
        private object PermissiveTrustManager : X509TrustManager {
            override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?) = Unit

            override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?) = Unit

            override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
        }
    }
}
