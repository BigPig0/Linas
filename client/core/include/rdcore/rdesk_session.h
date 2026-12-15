#pragma once

#include <ctime>
#include <functional>
#include <string>
#include <vector>

#include "rdcore/rdesk_link.h"
#include "rdcore/rdesk_proto.h"

namespace lrd {

/**
 * 远控会话（Stage B）：在已挂载的中继通道（RdeskLink）上跑官方
 * Message 协议子集——登录（Hash 质询 → LoginRequest）、LoginResponse/
 * PeerInfo、TestDelay 回应、VideoFrame 计数（渲染在 UI 层）。
 *
 * 密码规则（与网页引擎 index.js 逐字节一致）：
 *   _password       = sha256(utf8(密码) ‖ salt)              （手输密码路径）
 *                  = from_base64(rdesk_cred.hash)           （免密凭据路径）
 *   login.password  = sha256(_password ‖ challenge)          （32B 原始字节）
 */
class RdeskSession {
public:
    enum class Stage {
        Idle,          // 未开始
        WaitHash,      // 等待被控端 Hash 质询
        LoggingIn,     // LoginRequest 已发送
        LoggedIn,      // 登录成功（收到 PeerInfo）
        Failed,        // 失败（error/断开）
    };

    struct PeerInfo {
        std::string username;
        std::string hostname;
        std::string platform;
        std::string version;
        /** 被控端编码能力（PeerInfo.encoding，登录响应下发） */
        bool hasEncoding = false;
        bool encH264 = false, encH265 = false, encVp8 = false, encAv1 = false;
        /** 显示器清单与初始当前屏（PeerInfo.displays/current_display，手工线格式解析） */
        std::vector<DisplayInfo> displays;
        int currentDisplay = 0;
    };

    /**
     * 主控端解码能力声明（实现层填：Windows 上探测 ffmpeg hwaccel/hard解码，
     * 兜底 libvpx 软解 VP8；默认仅 VP8 —— 见 client_proto.md §5）。
     * 注：本仓 proto 的 SupportedEncoding 只有 h264/h265/vp8/av1 布尔位，
     * 不区分硬/软，故 §5 优先级在实现上收敛为 H265 > H264 > VP8（兜底）。
     */
    struct DecoderCaps {
        bool h265 = false;
        bool h264 = false;
        bool vp9 = false;
        bool vp8 = true;      // 软解兜底恒可用
        bool av1 = false;     // 不优先（§5 顺序未含 AV1）
    };

    enum class Codec { Auto, VP9, H264, H265, VP8, AV1 };

    /** §5 协商：候选 = 被控端能编 ∩ 本端能解；选优 H265 > H264 > VP8。纯函数便于测试。 */
    static Codec ChooseCodec(const PeerInfo& peer, const DecoderCaps& local);
    static const char* CodecName(Codec c);

    using StageCb = std::function<void(Stage, const std::string& info)>;
    using VideoCb = std::function<void(const std::string& encodedVp8, bool keyFrame)>;

    /**
     * 一个完整的编码帧（从 `VideoFrame.vp8s.frames` 拆出来）。
     * 被控端一条 VideoFrame 里可能打包多帧（`frames` 是重复字段），每帧自带
     * 关键帧标记与 pts；解码端逐帧喂 MediaCodec/ffmpeg，不能把多条拼在一起。
     */
    struct VideoPacket {
        Codec codec = Codec::VP8;
        std::vector<uint8_t> data;
        bool key = false;
        int64_t pts = 0;
        int display = 0;
    };
    using VideoPacketCb = std::function<void(const VideoPacket&)>;

    /** 帧数据回调（UI/解码层注册；未注册时只统计帧数，不解析负载）。 */
    void OnVideoPacket(VideoPacketCb cb) { m_packetCb = std::move(cb); }

    // ===== 显示器 / 剪贴板 / 音频回调（登录后由 Pump 线程触发）=====
    using DisplaysCb = std::function<void(const std::vector<DisplayInfo>&, int current)>;
    using DisplayChangedCb = std::function<void(int display, int width, int height)>;
    using ClipboardCb = std::function<void(const std::string& text)>;
    using AudioFormatCb = std::function<void(uint32_t sampleRate, uint32_t channels)>;
    using AudioFrameCb = std::function<void(const std::string& opusPacket)>;

    /** 登录成功时上报一次显示器清单与当前屏序号。 */
    void OnDisplays(DisplaysCb cb) { m_displaysCb = std::move(cb); }
    /** 被控端发来 Misc.switch_display（切换完成 / 当前屏信息变化）。 */
    void OnDisplayChanged(DisplayChangedCb cb) { m_displayChangedCb = std::move(cb); }
    /** 被控端剪贴板文本变化（已解 zstd、UTF-8）。 */
    void OnClipboard(ClipboardCb cb) { m_clipboardCb = std::move(cb); }
    /** 音频参数（Misc.audio_format）与每个 Opus 包（Message.audio_frame）。 */
    void OnAudioFormat(AudioFormatCb cb) { m_audioFormatCb = std::move(cb); }
    void OnAudioFrame(AudioFrameCb cb) { m_audioFrameCb = std::move(cb); }

    // ===== 主控端输入 / 剪贴板 / 显示器 / 编码偏好（登录成功后有效）=====
    bool SendMouse(int mask, int x, int y);
    bool SendKeyCtrl(bool down, bool press, int controlKey);
    bool SendKeyChar(bool down, bool press, uint32_t chr);
    bool SendKeyText(const std::string& text);          // seq 文本输入
    bool SendClipboard(const std::string& text);
    /** 切换被控端显示器（Misc.switch_display；不改分辨率） */
    bool SendSwitchDisplay(int display);
    /** 开关被控端音频推流（Misc.option.disable_audio = Yes/No） */
    bool SendAudioEnabled(bool enabled);
    /** 开关被控端剪贴板同步（Misc.option.disable_clipboard = Yes/No） */
    bool SendClipboardEnabled(bool enabled);
    /** 登录成功后自动调用：按 §5 能力协商选优并发送 supported_decoding */
    bool SendCodecPreference();

    // 鼠标掩码构造（对齐官方 JS inputMouse）
    static constexpr int MouseDown = 1, MouseUp = 2, MouseWheel = 3, MouseTrackpad = 4;
    static constexpr int BtnLeft = 1, BtnRight = 2, BtnWheel = 4, BtnBack = 8, BtnForward = 16;
    static int MouseMask(int type, int button) { return (type << 3) | button; }

    // 部分官方 ControlKey 值（完整枚举见 message.pb.h hbb_ControlKey）
    enum CtrlKey : int {
        CtrlBackspace = 2, CtrlDelete = 5, CtrlEscape = 8,
        CtrlReturn = 27, CtrlSpace = 30, CtrlTab = 31,
    };


    /**
     * 在已挂载中继的 link 上启动会话。credHashB64 = /api/rdesk/credentials 里
     * 该设备的 hash（base64）；为空时用 typedPassword。
     */
    bool Start(RdeskLink& link, const std::string& peerId,
               const std::string& credHashB64, const std::string& typedPassword,
               const std::string& myId, std::string& err);

    bool Pump(int timeoutMs);     // 中继帧泵 + Message 分派
    void Close();

    Stage stage() const { return m_stage; }
    const PeerInfo& peerInfo() const { return m_peer; }
    /** 登录后协商结果（LoggedIn 前为 Auto） */
    Codec negotiatedCodec() const { return m_negotiated; }
    void SetDecoderCaps(const DecoderCaps& caps) { m_caps = caps; }

    void OnStage(StageCb cb) { m_stageCb = std::move(cb); }
    void OnVideo(VideoCb cb) { m_videoCb = std::move(cb); }

private:
    void HandleMessage(const std::string& payload);
    void SendLoginRequest();
    /** Misc.option 单个开关（disable_audio / disable_clipboard） */
    bool SendOptionBool(bool audio, bool enabled);
    /** Misc.video_received：告诉被控端「这一批帧已收到」，控制发送节奏 */
    bool SendVideoReceived();
    void SetStage(Stage st, const std::string& info = {});

    RdeskLink* m_link = nullptr;
    Stage m_stage = Stage::Idle;
    PeerInfo m_peer;
    DecoderCaps m_caps;                   // 本端解码能力（默认仅 VP8 兜底）
    Codec m_negotiated = Codec::Auto;
    StageCb m_stageCb;
    VideoCb m_videoCb;
    VideoPacketCb m_packetCb;
    DisplaysCb m_displaysCb;
    DisplayChangedCb m_displayChangedCb;
    ClipboardCb m_clipboardCb;
    AudioFormatCb m_audioFormatCb;
    AudioFrameCb m_audioFrameCb;
    int m_videoCount = 0;

    std::string m_peerId;
    std::string m_myId;
    bool m_hasCred = false;
    std::vector<uint8_t> m_credBytes;     // from_base64(cred)
    std::string m_typedPassword;
    std::vector<uint8_t> m_passwordPart;  // _password（见类注释）
    bool m_hasPasswordPart = false;
    std::vector<uint8_t> m_hashChallenge; // 被控端质询 challenge（utf8 字节）
    std::vector<uint8_t> m_loginPasswordBytes;
    std::time_t m_nextPingSec = 0;        // 周期 test_delay
};

} // namespace lrd
