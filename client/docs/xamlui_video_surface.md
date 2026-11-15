# xamlui 能力需求：视频画面播放（VideoSurface）

> 提出方：Linas 客户端（`Linas/client/`）
> 日期：2026-11-15　状态：**待实现（Windows 优先）**
> 使用场景：① 媒体模块的视频文件播放；② 远程桌面会话画面（rdcore 解码 VP8 后上屏）

## 1. 需求

xamlui 需要一个**视频画面呈现元素**：调用方（解码器）持续送入视频帧，元素在窗口内
按宽高比呈现，帧率 24–60fps、分辨率 720p–4K。两个使用方：

1. **媒体播放**：ffmpeg/WebCodecs 解码 → 音视频同步 → 呈现；
2. **远控会话**：rdcore 收到 `VideoFrame.vp8s`（或 YUV）→ 解码 → 呈现（低延迟优先）。

非功能需求：
- **低拷贝**：1080p@30 软件路径可接受，4K/高帧率需要纹理直传路径；
- **跨线程 Present**：解码在后台线程，Present 应内部投递/双缓冲，避免撕裂；
- **保持宽高比**（letterbox），支持 Contain/Cover/Stretch 三种填充；
- 与 xamlui 现有渲染层（Skia）同一呈现管线，不引入第二渲染栈。

> 备注：系统托盘**不属于** xamlui（定案：由 linas-host 平台层自实现）；
> 文件对话框后续另行评估（客户端上传需要）。

## 2. API 提案（在 xamlui 仓内定稿）

```cpp
namespace xamlui {

enum class VideoFormat { I420, NV12, BGRA32 };
enum class VideoFillMode { Contain, Cover, Stretch };

struct VideoFrame {
    VideoFormat format = VideoFormat::I420;
    int width = 0, height = 0;
    // 平面指针（I420: Y/U/V 三平面；NV12: Y + UV 交错；BGRA32: 单平面）
    const std::uint8_t* plane0 = nullptr;  const std::uint8_t* plane1 = nullptr;
    const std::uint8_t* plane2 = nullptr;
    int stride0 = 0, stride1 = 0, stride2 = 0;
    std::int64_t ptsMs = 0;                 // 呈现时间戳（毫秒）
};

class VideoSurface : public Element {
public:
    static void registerType();

    /// 呈现一帧（任意线程可调用；内部双缓冲 + UI 线程上屏）
    virtual void present(const VideoFrame& frame);

    void setFillMode(VideoFillMode mode);
    /// 画面纵横比（默认取最后一帧尺寸）
    void setAspectRatio(int w, int h);

    /// 空闲画面（如"正在连接…"提示由调用方叠加元素实现）
    void clear();
};

} // namespace xamlui
```

## 3. 实现路线（Windows 优先）

### 3.1 软件路径（MVP，建议先做）
- 调用方解码出 YUV → CPU 转 BGRA（或 libyuv）→
  `SkImage::MakeRasterCopy`/`SkImages::RasterFromPixmap` → Skia `drawImage`
  到 VideoSurface 的画布；
- 1080p30 单路 CPU 开销可接受（网页端 VP8 1080p 已验证）；
- 优点：零硬件依赖、Linux/Windows 行为一致；缺点：CPU 占用、4K 吃力。

### 3.2 硬件路径（后续）
- Windows：解码直接输出 D3D11 纹理（NV12）→ D3D11/ANGLE interop 到 Skia
  （`SkImage::MakeFromTexture`，D3D11 质地经 DXGI 共享句柄进 Skia 设备）；
- 零拷贝，4K/高帧率路径；实现复杂度集中在 xamlui 渲染层的纹理桥。

### 3.3 线程与缓冲
- `present()` 任意线程 → 元素内双缓冲（front/back swap）→ 请求 UI 线程重绘
  （Dispatcher 现有机制）；
- 丢帧策略：back 未消费时丢弃旧帧（远控低延迟优先），播放器场景可改为阻塞/排队。

## 4. 验收标准（Windows 上实现时）

| 项 | 标准 |
|---|---|
| 基本呈现 | I420 1080p@30 连续播放无花屏、无撕裂 |
| 拉伸 | Contain/Cover/Stretch 三模式 + 窗口缩放实时跟随 |
| 多路 | 两个 VideoSurface 同屏独立播放（远控多会话预留） |
| 性能 | 1080p@30 软件路径 CPU ≤ 1 核；硬件路径 GPU 占用可观测 |
| 集成 | 媒体播放器与远控会话两个调用方均接入 |

## 5. 调用方现状（对接基线）

- **远控**：`rdcore::RdeskSession` 已收到 `Message{video_frame{vp8s}}`（实测
  办公机/家里被控端持续来帧），解码接入后直接 `present()`；
- **媒体播放**：M6；解码选型（ffmpeg wasm→桌面改 ffmpeg/libavcodec）届时定。
