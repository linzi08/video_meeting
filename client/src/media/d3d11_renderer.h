// =============================================================================
// D3D11 低延迟零拷贝渲染器（GUI 版：单交换链组合渲染，设计文档 docs/design_ui.md 5）
//
// 数据通路（零拷贝通路与旧版一致）：
//   webrtc 解码线程 OnFrame → latest-wins 信箱（无锁指针交换 + 丢旧帧，
//   不排队、不积压 → 渲染延迟恒定 ≤1 帧）
//     → 渲染线程（独占 D3D11 设备；唯一的会议页子窗口一个 BLT 交换链）
//        ① Map 动态纹理逐平面 memcpy（全链路唯一一次拷贝：GPU 上传）
//        ② 按 UI 投递的 tile 列表逐格绘制：viewport letterbox 等比缩放 +
//           YUV→RGB 着色器 + 文字/图标 atlas 叠加（占位头像/名字/徽标/横幅）
//        ③ Present（vsync；整帧一次）
//
// 输入格式：I420（三张 R8 纹理）与 NV12（Y=R8 + UV=R8G8，MF 硬解直出格式）。
// 窗口管理：渲染宿主 HWND 由 UI 线程创建后 AttachHost 挂入；流不再持有窗口。
// =============================================================================
#pragma once

#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <api/video/video_frame.h>
#include <api/video/video_sink_interface.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../ui/text_atlas.h"

namespace vm::render {

// 每路流的内部状态（渲染线程持有纹理；跨线程仅信箱字段可碰）
struct Stream {
    // —— 纹理：渲染线程专属（首帧到达时懒创建）——
    Microsoft::WRL::ComPtr<ID3D11Texture2D>          texY, texU, texV;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srvY, srvU, srvV;
    bool nv12Mode = false;  // true: Y+UV 两张；false: Y/U/V 三张
    int  texW = 0, texH = 0;  // 最近一帧分辨率（letterbox 计算）

    // —— 跨线程信箱：解码线程写，渲染线程读（latest-wins）——
    std::mutex m;
    webrtc::scoped_refptr<webrtc::VideoFrameBuffer> latest;
    bool    dirty       = false;
    int64_t lastFrameMs = 0;  // 最近一帧时刻（帧超时 → "画面已暂停"遮罩）

    std::string       title;   // 日志标识（本地/peer 名 + kind）
    std::atomic<bool> closed{false};
};

// 渲染 tile：UI 线程计算好的一格（矩形为 renderHost 客户区物理像素坐标）
struct TileDraw {
    RECT rect;
    std::shared_ptr<Stream> stream;   // 可空 = 纯占位格
    bool    videoOff  = false;        // 摄像头已关 → 头像占位
    bool    paused    = false;        // 信令层暂停标记 → "画面已暂停"遮罩
    bool    muted     = false;        // 右上角静音徽标
    bool    speaking  = false;        // 发言中 → 高亮描边
    bool    shareBadge = false;       // 主区左上角"您正在共享屏幕"徽标
    std::string label;                // 底部名字条（UTF-8）
};

// 对外句柄：实现 webrtc::VideoSinkInterface，AddSink 到 Consumer/本地轨道
class VideoStream : public webrtc::VideoSinkInterface<webrtc::VideoFrame> {
public:
    explicit VideoStream(std::shared_ptr<Stream> s) : stream_(std::move(s)) {}
    ~VideoStream() override { Close(); }

    // 解码线程调用：投递信箱（只做指针交换，绝不阻塞解码线程）
    void OnFrame(const webrtc::VideoFrame& frame) override;

    // 请求销毁流（幂等，线程安全；实际清理在渲染线程执行）
    void Close();

    // 内部 Stream 句柄（UI 组装 TileSpec / TileDraw 用；生命周期由 shared_ptr 管理）
    std::shared_ptr<Stream> Inner() const { return stream_; }

private:
    std::shared_ptr<Stream> stream_;
};

class RendererManager {
public:
    static RendererManager& Instance();

    // 启动渲染线程 + 初始化 D3（main 里调用一次）
    void Start(bool allowTearing);
    void SetDebugDump(bool on) { debugDump_ = on; }  // --debug-render：背缓冲前5帧写盘
    void Shutdown();

    // —— 会议页渲染宿主（UI 线程创建的子窗口）——
    // AttachHost 阻塞至交换链建好（返回 false = 创建失败）；Detach 异步
    bool AttachHost(HWND host);
    void DetachHost();

    // 创建一路视频流（阻塞至登记完成；纹理在首帧到达时懒创建）
    std::shared_ptr<VideoStream> CreateStream(const std::string& title);

    // UI 线程 → 渲染线程：整帧替换 tile 列表（下次 Compose 生效）
    void SetTiles(std::vector<TileDraw> tiles);
    // 顶部横幅（重连提示等；空串 = 清除）
    void SetBanner(const std::string& utf8);

    // 解码线程投帧后唤醒渲染线程（VideoStream::OnFrame 调用）
    void WakeRenderThread();
    // 跨线程投递渲染线程任务（流登记/销毁/宿主挂载必须在渲染线程）
    void PostToRenderThread(std::function<void()>);

private:
    void RenderThreadMain();
    bool InitD3D();                                 // 设备/着色器/采样器/混合
    bool EnsureHostSwapchain();                     // 宿主交换链（一次）
    bool EnsureTextures(Stream& s, bool nv12, int w, int h);
    void UploadStream(Stream& s,
                      webrtc::scoped_refptr<webrtc::VideoFrameBuffer> buf);  // 上传脏帧
    void Compose();                                 // 整帧组合 + Present
    // —— 组合绘制基元（viewport 技巧：全屏三角形落到目标矩形）——
    void DrawRect(const RECT& r, const float color[4]);
    void DrawGlyph(const RECT& r, int glyphId, const float color[4]);
    void SetCb(const float color[4], float u0, float v0, float du, float dv);
    bool FitLabel(const std::string& utf8, int pxH, int maxW, int* outId);

    std::thread      renderThread_;
    std::atomic<bool> running_{false};
    HANDLE wakeEvent_ = nullptr;  // 新帧/新任务唤醒渲染线程

    // 渲染线程任务队列（流登记/销毁/宿主挂载必须在渲染线程）
    std::mutex taskMutex_;
    std::deque<std::function<void()>> tasks_;

    // —— 宿主与 tile（渲染线程专属）——
    HWND hostHwnd_ = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapchain_;
    std::vector<TileDraw> tiles_;
    std::string bannerUtf8_;
    int64_t lastComposeMs_ = 0;       // 节流：组合/Present 的最小间隔与空闲降频
    std::atomic<bool> uiDirty_{false};  // tiles/banner 变更 → 立即重画

    // —— D3D11 资源（渲染线程专属；设备来自 hw::SharedD3D11Device）——
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader>  vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>   psI420_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>   psNV12_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>   psTest_;   // 测试图案：只输出 uv 渐变+棋盘
    Microsoft::WRL::ComPtr<ID3D11PixelShader>   psSolid_;  // 纯色矩形（格子底/描边/横幅）
    Microsoft::WRL::ComPtr<ID3D11PixelShader>   psMask_;   // atlas alpha × 颜色（文字/图标）
    Microsoft::WRL::ComPtr<ID3D11SamplerState>  sampler_;       // POINT（视频）
    Microsoft::WRL::ComPtr<ID3D11SamplerState>  samplerLinear_; // LINEAR（atlas）
    Microsoft::WRL::ComPtr<ID3D11Buffer>        cb_;            // {color, uvXform}
    Microsoft::WRL::ComPtr<ID3D11BlendState>    blend_;         // SrcAlpha 混合
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizerState_; // CULL_NONE + 剪裁
    bool allowTearing_      = false;  // --allow-tearing 请求
    std::atomic<bool> debugDump_{false}; // 背缓冲 dump 开关（默认关）
    bool tearingSupported_  = false;  // 系统是否实际支持

    bool testPattern_       = false;  // VM_TEST_PATTERN=1：忽略视频纹理，只验证几何/交换链

    std::vector<std::shared_ptr<Stream>> streams_;  // 仅渲染线程访问
    ui::TextAtlas atlas_;                           // 文字/图标 atlas（渲染线程专属）
};

}  // namespace vm::render
