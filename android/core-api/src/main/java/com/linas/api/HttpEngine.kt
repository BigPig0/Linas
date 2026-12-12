package com.linas.api

import kotlinx.serialization.decodeFromString
import kotlinx.serialization.json.Json
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody
import java.io.IOException
import java.util.concurrent.TimeUnit

/** 服务端返回非 2xx 时抛出；message 为服务端 `{error}` 文本。 */
class ApiException(val code: Int, message: String) : IOException(message)

/**
 * 薄封装：持有 OkHttp 客户端、服务器地址与 Bearer 令牌。
 * 所有阻塞调用放在 [LinasApi] 的 IO 调度器里执行。
 */
class HttpEngine {
    private val client: OkHttpClient = OkHttpClient.Builder()
        .connectTimeout(10, TimeUnit.SECONDS)
        .readTimeout(60, TimeUnit.SECONDS)
        .writeTimeout(60, TimeUnit.SECONDS)
        .build()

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

    fun execute(request: Request): String {
        client.newCall(request).execute().use { response ->
            val text = response.body?.string().orEmpty()
            if (!response.isSuccessful) {
                throw ApiException(response.code, errorText(text, response.code))
            }
            return text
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
