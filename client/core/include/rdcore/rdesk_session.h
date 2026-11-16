#pragma once

#include <ctime>
#include <functional>
#include <string>
#include <vector>

#include "rdcore/rdesk_link.h"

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
    };

    using StageCb = std::function<void(Stage, const std::string& info)>;
    using VideoCb = std::function<void(const std::string& encodedVp8, bool keyFrame)>;

    // ===== 主控端输入 / 剪贴板 / 编码偏好（登录成功后有效）=====
    bool SendMouse(int mask, int x, int y);
    bool SendKeyCtrl(bool down, bool press, int controlKey);
    bool SendKeyChar(bool down, bool press, uint32_t chr);
    bool SendKeyText(const std::string& text);          // seq 文本输入
    bool SendClipboard(const std::string& text);
    /** 登录成功后自动调用：宣布 prefer=VP8（对齐强制补丁语义） */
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

    void OnStage(StageCb cb) { m_stageCb = std::move(cb); }
    void OnVideo(VideoCb cb) { m_videoCb = std::move(cb); }

private:
    void HandleMessage(const std::string& payload);
    void SendLoginRequest();
    void SetStage(Stage st, const std::string& info = {});

    RdeskLink* m_link = nullptr;
    Stage m_stage = Stage::Idle;
    PeerInfo m_peer;
    StageCb m_stageCb;
    VideoCb m_videoCb;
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
