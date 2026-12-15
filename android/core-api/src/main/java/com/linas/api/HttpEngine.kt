package com.linas.api

import kotlinx.serialization.decodeFromString
import kotlinx.serialization.json.Json
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody
import java.io.IOException
import java.util.concurrent.TimeUnit

/** 服务端返回非 2xx 时抛出；message 为服务端 `{error}` 文本，[body] 是原始响应体。 */
class ApiException(val code: Int, message: String, val body: String = "") : IOException(message)

/** 完整响应体：业务偶尔要读响应头（如 `/api/media` 的 `X-Total-Count`）。 */
class HttpResult(val body: String, val headers: okhttp3.Headers)

/**
 * 薄封装：持有 OkHttp 客户端、服务器地址与 Bearer 令牌。
 * 所有阻塞调用放在 [LinasApi] 的 IO 调度器里执行。
 */
class HttpEngine {
    /** 自签证书信任（TOFU）；`pinned` 由 [trustedCertificate] 驱动，握手时实时读取。 */
    private val certTrust = CertTrust()

    /**
     * 令牌拦截器读的是当前 [token]，因此这个客户端可以直接交给 Coil（缩略图）
     * 与 ExoPlayer（播放/转码）复用，不必把长期令牌拼进 URL。
     */
    private val client: OkHttpClient = OkHttpClient.Builder()
        .addInterceptor { chain ->
            val request = chain.request()
            val current = token
            val authorized = if (current.isNotEmpty() && request.header("Authorization") == null) {
                request.newBuilder().header("Authorization", "Bearer $current").build()
            } else {
                request
            }
            chain.proceed(authorized)
        }
        .connectTimeout(10, TimeUnit.SECONDS)
        .readTimeout(60, TimeUnit.SECONDS)
        .writeTimeout(60, TimeUnit.SECONDS)
        // 只作用于 WebSocket：定期 ping 既保活 NAT，也能及时发现半开连接
        .pingInterval(20, TimeUnit.SECONDS)
        .sslSocketFactory(certTrust.sslSocketFactory(), certTrust.trustManager)
        .hostnameVerifier(
            certTrust.hostnameVerifier(OkHttpClient.Builder().build().hostnameVerifier)
        )
        .build()

    /**
     * 信任的自签证书指纹（[CertTrust.fingerprint] 格式）；null = 只信任系统 CA。
     * 运行时可改：信任后无需重建客户端（Coil / ExoPlayer 复用同一个）。
     */
    var trustedCertificate: String?
        get() = certTrust.pinned
        set(value) {
            certTrust.pinned = value?.takeIf { it.isNotBlank() }
        }

    /** 共享客户端（已带鉴权拦截器）。 */
    val okHttp: OkHttpClient get() = client

    /** 形如 http://192.168.1.10:8080，末尾不带斜杠语义。 */
    @Volatile
    var baseUrl: String = ""

    @Volatile
    var token: String = ""

    fun buildRequest(path: String, method: String = "GET", body: RequestBody? = null): Request {
        val builder = Request.Builder().url(baseUrl.trimEnd('/') + path).method(method, body)
        if (token.isNotEmpty()) builder.header("Authorization", "Bearer $token")
        return builder.build()
    }

    fun execute(request: Request): String = executeWithHeaders(request).body

    fun executeWithHeaders(request: Request): HttpResult {
        client.newCall(request).execute().use { response ->
            val text = response.body?.string().orEmpty()
            if (!response.isSuccessful) {
                throw ApiException(response.code, errorText(text, response.code), text)
            }
            return HttpResult(text, response.headers)
        }
    }

    fun executeIgnoringFailure(request: Request) {
        runCatching { client.newCall(request).execute().close() }
    }

    private fun errorText(body: String, code: Int): String {
        val parsed = runCatching { ERROR_JSON.decodeFromString<ApiError>(body).error }.getOrNull()
        return if (!parsed.isNullOrBlank()) parsed else "HTTP $code"
    }

    private companion object {
        val ERROR_JSON = Json { ignoreUnknownKeys = true }
    }
}

internal val JSON_MEDIA = "application/json; charset=utf-8".toMediaType()
