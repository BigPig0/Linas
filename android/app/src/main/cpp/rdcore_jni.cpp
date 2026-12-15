// JNI 桥：Kotlin ⇄ lrd::RdeskLink / lrd::RdeskSession（client/core）。
//
// 线程模型：
//   * connect / pump / close 都在 Kotlin 侧的同一条后台线程（Dispatchers.IO）上调用；
//   * 鼠标键盘等输入从 UI 线程直接调用 Send*，与 pump 通过 Conn::lock 互斥，
//     RdeskLink::SendFrame 内部另有一把发送锁，保证帧字节不会被两条线程截断；
//   * 回调（阶段/视频帧）在调用 pump 的那条线程上触发，JavaVM 已缓存。

#include <jni.h>

#include <android/log.h>

#include <cstdio>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "rdcore/random.h"
#include "rdcore/rdesk_link.h"
#include "rdcore/rdesk_session.h"

namespace {

constexpr const char* kTag = "linasrd-jni";

JavaVM* g_vm = nullptr;

struct Conn {
    lrd::RdeskLink link;
    std::unique_ptr<lrd::RdeskSession> session;
    jobject listener = nullptr;      // 全局引用（Kotlin 回调对象）
    jmethodID onStage = nullptr;     // (int stage, String info)
    jmethodID onVideo = nullptr;     // (byte[] data, boolean key, long pts, int display)
    jmethodID onDisplays = nullptr;  // (String[] labels, int current)
    jmethodID onDisplayChanged = nullptr;  // (int display, int width, int height)
    jmethodID onClipboard = nullptr;       // (byte[] utf8)
    jmethodID onAudioFormat = nullptr;     // (int sampleRate, int channels)
    jmethodID onAudioFrame = nullptr;      // (byte[] opusPacket)
    std::mutex lock;                 // pump 与 Send* 互斥
};

Conn* FromHandle(jlong handle) { return reinterpret_cast<Conn*>(handle); }

JNIEnv* CurrentEnv() {
    if (g_vm == nullptr) return nullptr;
    JNIEnv* env = nullptr;
    const jint rc = g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (rc == JNI_OK) return env;
    if (rc != JNI_EDETACHED) return nullptr;
    JavaVMAttachArgs args{};
    args.version = JNI_VERSION_1_6;
    args.name = const_cast<char*>("linas-rdesk");
    if (g_vm->AttachCurrentThread(&env, &args) != JNI_OK) return nullptr;
    return env;
}

/** 回调里 Kotlin 抛异常无法穿过 JNI，清掉并记日志，避免污染后续调用。 */
void ClearException(JNIEnv* env, const char* where) {
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        __android_log_print(ANDROID_LOG_WARN, kTag, "Kotlin 回调异常已清除（%s）", where);
    }
}

void DeliverStage(Conn* conn, lrd::RdeskSession::Stage stage, const std::string& info) {
    if (conn->listener == nullptr || conn->onStage == nullptr) return;
    JNIEnv* env = CurrentEnv();
    if (env == nullptr) return;
    jstring jinfo = env->NewStringUTF(info.c_str());
    env->CallVoidMethod(conn->listener, conn->onStage, static_cast<jint>(stage), jinfo);
    if (jinfo != nullptr) env->DeleteLocalRef(jinfo);
    ClearException(env, "onStage");
}

void DeliverVideo(Conn* conn, const lrd::RdeskSession::VideoPacket& pkt) {
    if (conn->listener == nullptr || conn->onVideo == nullptr) return;
    if (pkt.data.empty()) return;
    JNIEnv* env = CurrentEnv();
    if (env == nullptr) return;
    jbyteArray data = env->NewByteArray(static_cast<jsize>(pkt.data.size()));
    if (data == nullptr) {
        ClearException(env, "onVideo.NewByteArray");
        return;
    }
    env->SetByteArrayRegion(data, 0, static_cast<jsize>(pkt.data.size()),
                            reinterpret_cast<const jbyte*>(pkt.data.data()));
    env->CallVoidMethod(conn->listener, conn->onVideo, data,
                        static_cast<jboolean>(pkt.key ? 1 : 0),
                        static_cast<jlong>(pkt.pts), static_cast<jint>(pkt.display));
    env->DeleteLocalRef(data);
    ClearException(env, "onVideo");
}

void DeliverBytes(Conn* conn, jmethodID method, const std::string& data, const char* where) {
    if (conn->listener == nullptr || method == nullptr || data.empty()) return;
    JNIEnv* env = CurrentEnv();
    if (env == nullptr) return;
    jbyteArray arr = env->NewByteArray(static_cast<jsize>(data.size()));
    if (arr == nullptr) {
        ClearException(env, where);
        return;
    }
    env->SetByteArrayRegion(arr, 0, static_cast<jsize>(data.size()),
                            reinterpret_cast<const jbyte*>(data.data()));
    env->CallVoidMethod(conn->listener, method, arr);
    env->DeleteLocalRef(arr);
    ClearException(env, where);
}

void DeliverDisplays(Conn* conn, const std::vector<lrd::DisplayInfo>& displays, int current) {
    if (conn->listener == nullptr || conn->onDisplays == nullptr) return;
    JNIEnv* env = CurrentEnv();
    if (env == nullptr) return;
    jclass stringCls = env->FindClass("java/lang/String");
    if (stringCls == nullptr) {
        ClearException(env, "onDisplays.FindClass");
        return;
    }
    jobjectArray arr = env->NewObjectArray(static_cast<jsize>(displays.size()), stringCls, nullptr);
    env->DeleteLocalRef(stringCls);
    if (arr == nullptr) {
        ClearException(env, "onDisplays.NewObjectArray");
        return;
    }
    for (size_t i = 0; i < displays.size(); ++i) {
        const auto& d = displays[i];
        std::string label = d.name.empty() ? ("显示器 " + std::to_string(i + 1)) : d.name;
        if (d.width > 0 && d.height > 0) {
            label += " · " + std::to_string(d.width) + "×" + std::to_string(d.height);
        }
        if (!d.online) label += "（离线）";
        jstring jlabel = env->NewStringUTF(label.c_str());
        if (jlabel != nullptr) {
            env->SetObjectArrayElement(arr, static_cast<jsize>(i), jlabel);
            env->DeleteLocalRef(jlabel);
        }
    }
    env->CallVoidMethod(conn->listener, conn->onDisplays, arr, static_cast<jint>(current));
    env->DeleteLocalRef(arr);
    ClearException(env, "onDisplays");
}

void DeliverDisplayChanged(Conn* conn, int display, int width, int height) {
    if (conn->listener == nullptr || conn->onDisplayChanged == nullptr) return;
    JNIEnv* env = CurrentEnv();
    if (env == nullptr) return;
    env->CallVoidMethod(conn->listener, conn->onDisplayChanged, static_cast<jint>(display),
                        static_cast<jint>(width), static_cast<jint>(height));
    ClearException(env, "onDisplayChanged");
}

void DeliverAudioFormat(Conn* conn, int sampleRate, int channels) {
    if (conn->listener == nullptr || conn->onAudioFormat == nullptr) return;
    JNIEnv* env = CurrentEnv();
    if (env == nullptr) return;
    env->CallVoidMethod(conn->listener, conn->onAudioFormat, static_cast<jint>(sampleRate),
                        static_cast<jint>(channels));
    ClearException(env, "onAudioFormat");
}

std::string ToUtf8(JNIEnv* env, jstring value) {
    if (value == nullptr) return {};
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (chars == nullptr) return {};
    std::string out(chars);
    env->ReleaseStringUTFChars(value, chars);
    return out;
}

/**
 * jstring（UTF-16）→ 标准 UTF-8。
 * GetStringUTFChars 产出 modified UTF-8（emoji 等增补字符会变 CESU-8），
 * 被控端按标准 UTF-8 解析剪贴板会乱码，这里手工转。
 */
std::string ToUtf8Strict(JNIEnv* env, jstring value) {
    if (value == nullptr) return {};
    const jsize len = env->GetStringLength(value);
    if (len <= 0) return {};
    const jchar* chars = env->GetStringChars(value, nullptr);
    if (chars == nullptr) return {};
    std::string out;
    out.reserve(static_cast<size_t>(len) * 3);
    for (jsize i = 0; i < len; ++i) {
        uint32_t cp = chars[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            const uint32_t lo = chars[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    env->ReleaseStringChars(value, chars);
    return out;
}

/** 16 字节随机十六进制（主控端 my_id，官方要求唯一、非空） */
std::string MakeMyId() {
    const std::vector<uint8_t> bytes = lrd::RandomBytes(8);
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0xF]);
        out.push_back(kHex[b & 0xF]);
    }
    return out;
}

jstring MakeString(JNIEnv* env, const std::string& text) {
    return env->NewStringUTF(text.c_str());
}

} // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    g_vm = vm;
    return JNI_VERSION_1_6;
}

JNIEXPORT jlong JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeCreate(JNIEnv* env, jobject, jobject listener) {
    auto* conn = new Conn();
    conn->listener = env->NewGlobalRef(listener);
    jclass cls = env->GetObjectClass(listener);
    conn->onStage = env->GetMethodID(cls, "onStage", "(ILjava/lang/String;)V");
    conn->onVideo = env->GetMethodID(cls, "onVideo", "([BZJI)V");
    conn->onDisplays = env->GetMethodID(cls, "onDisplays", "([Ljava/lang/String;I)V");
    conn->onDisplayChanged = env->GetMethodID(cls, "onDisplayChanged", "(III)V");
    conn->onClipboard = env->GetMethodID(cls, "onClipboard", "([B)V");
    conn->onAudioFormat = env->GetMethodID(cls, "onAudioFormat", "(II)V");
    conn->onAudioFrame = env->GetMethodID(cls, "onAudioFrame", "([B)V");
    env->DeleteLocalRef(cls);
    if (conn->onStage == nullptr || conn->onVideo == nullptr ||
        conn->onDisplays == nullptr || conn->onDisplayChanged == nullptr ||
        conn->onClipboard == nullptr || conn->onAudioFormat == nullptr ||
        conn->onAudioFrame == nullptr) {
        ClearException(env, "nativeCreate.GetMethodID");
        if (conn->listener != nullptr) env->DeleteGlobalRef(conn->listener);
        delete conn;
        return 0;
    }
    return reinterpret_cast<jlong>(conn);
}

/**
 * 连接：信令 WS → RequestRelay → 中继 WS → Start 会话（等被控端登录质询）。
 * 返回 null = 成功；否则是错误文案。[tls] 为真要求原生库带 RDCORE_TLS
 * （Android 构建没带，会明确返回「此构建未启用 wss」）。
 */
JNIEXPORT jstring JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeConnect(JNIEnv* env, jobject, jlong handle,
                                                      jstring host, jint port, jstring prefix,
                                                      jstring peerId, jstring token,
                                                      jstring typedPassword, jstring credB64,
                                                      jint timeoutSec, jboolean tls) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr) return MakeString(env, "会话句柄无效");

    const std::string sHost = ToUtf8(env, host);
    const std::string sPrefix = ToUtf8(env, prefix);
    const std::string sPeer = ToUtf8(env, peerId);
    const std::string sToken = ToUtf8(env, token);
    const std::string sPassword = ToUtf8(env, typedPassword);
    const std::string sCred = ToUtf8(env, credB64);

    std::lock_guard<std::mutex> lk(conn->lock);
    lrd::RdeskRelayResult relay;
    if (!conn->link.ConnectRelay(sHost, static_cast<uint16_t>(port), sPrefix, sPeer, sToken,
                                 timeoutSec, tls == JNI_TRUE, relay)) {
        return MakeString(env, relay.error.empty() ? "连接中继失败" : relay.error);
    }

    conn->session = std::make_unique<lrd::RdeskSession>();
    // Android 侧只承诺 VP8（MediaCodec 软/硬解都覆盖），协商结果恒为 VP8，
    // 避免被控端选出 H264/H265 而本地解码器不可用。
    lrd::RdeskSession::DecoderCaps caps;
    caps.vp8 = true;
    conn->session->SetDecoderCaps(caps);
    conn->session->OnStage([conn](lrd::RdeskSession::Stage stage, const std::string& info) {
        DeliverStage(conn, stage, info);
    });
    conn->session->OnVideoPacket(
        [conn](const lrd::RdeskSession::VideoPacket& pkt) { DeliverVideo(conn, pkt); });
    conn->session->OnDisplays([conn](const std::vector<lrd::DisplayInfo>& displays, int current) {
        DeliverDisplays(conn, displays, current);
    });
    conn->session->OnDisplayChanged([conn](int display, int width, int height) {
        DeliverDisplayChanged(conn, display, width, height);
    });
    conn->session->OnClipboard([conn](const std::string& text) {
        DeliverBytes(conn, conn->onClipboard, text, "onClipboard");
    });
    conn->session->OnAudioFormat([conn](uint32_t rate, uint32_t channels) {
        DeliverAudioFormat(conn, static_cast<int>(rate), static_cast<int>(channels));
    });
    conn->session->OnAudioFrame([conn](const std::string& data) {
        DeliverBytes(conn, conn->onAudioFrame, data, "onAudioFrame");
    });

    std::string err;
    if (!conn->session->Start(conn->link, sPeer, sCred, sPassword, MakeMyId(), err)) {
        conn->session.reset();
        conn->link.Close();
        return MakeString(env, err.empty() ? "启动会话失败" : err);
    }
    return nullptr;
}

JNIEXPORT jboolean JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativePump(JNIEnv*, jobject, jlong handle,
                                                   jint timeoutMs) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr || conn->session == nullptr) return JNI_FALSE;
    {
        std::lock_guard<std::mutex> lk(conn->lock);
        return conn->session->Pump(timeoutMs) ? JNI_TRUE : JNI_FALSE;
    }
}

JNIEXPORT jboolean JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeSendMouse(JNIEnv*, jobject, jlong handle,
                                                        jint mask, jint x, jint y) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr || conn->session == nullptr) return JNI_FALSE;
    std::lock_guard<std::mutex> lk(conn->lock);
    return conn->session->SendMouse(mask, x, y) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeSendKeyCtrl(JNIEnv*, jobject, jlong handle,
                                                          jboolean down, jboolean press,
                                                          jint controlKey) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr || conn->session == nullptr) return JNI_FALSE;
    std::lock_guard<std::mutex> lk(conn->lock);
    return conn->session->SendKeyCtrl(down, press, controlKey) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeSendKeyChar(JNIEnv*, jobject, jlong handle,
                                                          jboolean down, jboolean press,
                                                          jint chr) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr || conn->session == nullptr) return JNI_FALSE;
    std::lock_guard<std::mutex> lk(conn->lock);
    return conn->session->SendKeyChar(down, press, static_cast<uint32_t>(chr)) ? JNI_TRUE
                                                                              : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeSendKeyText(JNIEnv* env, jobject, jlong handle,
                                                          jstring text) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr || conn->session == nullptr) return JNI_FALSE;
    const std::string sText = ToUtf8(env, text);
    std::lock_guard<std::mutex> lk(conn->lock);
    return conn->session->SendKeyText(sText) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeSendClipboard(JNIEnv* env, jobject, jlong handle,
                                                            jstring text) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr || conn->session == nullptr) return JNI_FALSE;
    const std::string sText = ToUtf8Strict(env, text);
    std::lock_guard<std::mutex> lk(conn->lock);
    return conn->session->SendClipboard(sText) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeSwitchDisplay(JNIEnv*, jobject, jlong handle,
                                                            jint display) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr || conn->session == nullptr) return JNI_FALSE;
    std::lock_guard<std::mutex> lk(conn->lock);
    return conn->session->SendSwitchDisplay(display) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeSetAudioEnabled(JNIEnv*, jobject, jlong handle,
                                                              jboolean enabled) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr || conn->session == nullptr) return JNI_FALSE;
    std::lock_guard<std::mutex> lk(conn->lock);
    return conn->session->SendAudioEnabled(enabled == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeSetClipboardEnabled(JNIEnv*, jobject, jlong handle,
                                                                  jboolean enabled) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr || conn->session == nullptr) return JNI_FALSE;
    std::lock_guard<std::mutex> lk(conn->lock);
    return conn->session->SendClipboardEnabled(enabled == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeClose(JNIEnv*, jobject, jlong handle) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr) return;
    std::lock_guard<std::mutex> lk(conn->lock);
    if (conn->session != nullptr) {
        conn->session->Close();
        conn->session.reset();
    }
    conn->link.Close();
}

JNIEXPORT void JNICALL
Java_com_linas_client_rdesk_NativeRdesk_nativeDestroy(JNIEnv* env, jobject, jlong handle) {
    Conn* conn = FromHandle(handle);
    if (conn == nullptr) return;
    conn->link.Close();
    conn->session.reset();
    if (conn->listener != nullptr) env->DeleteGlobalRef(conn->listener);
    delete conn;
}

} // extern "C"
