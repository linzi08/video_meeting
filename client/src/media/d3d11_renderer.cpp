// =============================================================================
// D3D11 低延迟零拷贝渲染器 —— 实现（GUI 版：单交换链组合渲染）
// 数据通路：解码线程 OnFrame → latest-wins 信箱 → 渲染线程上传纹理
//           → 按 UI 投递的 tile 列表逐格绘制（viewport letterbox + atlas 叠加）
// =============================================================================
#include "d3d11_renderer.h"

#include "../util/log.h"
#include "hw_codecs/d3d11_device.h"

#include <api/video/i420_buffer.h>
#include <api/video/nv12_buffer.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <vector>

namespace vm::render {

static const char* TAG = "render";

static int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ---------------------------------------------------------------------------
// 着色器
//   顶点：SV_VertexID 生成全屏三角形（无顶点缓冲）；配合 viewport 技巧可以把
//         "全屏三角形" 落到任意矩形（视频 letterbox / 纯色矩形 / 图标块通用）
//   像素：YUV(BT.601 limited)→RGB；psSolid 纯色；psMask 采样 atlas alpha 上色
// ---------------------------------------------------------------------------
static const char* kVsSrc = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD; };
VSOut VS(uint id : SV_VertexID) {
    // 生成超大三角形覆盖全屏
    float2 uv_raw = float2((id << 1) & 2, id & 2); // (0,0), (2,0), (0,2)
    VSOut o;
    o.pos = float4(uv_raw * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uv_raw; // 关键：缩放到 [0,1]
    return o;
}
)";

static const char* kPsI420Src = R"(
Texture2D<float> texY : register(t0);
Texture2D<float> texU : register(t1);
Texture2D<float> texV : register(t2);
SamplerState samp : register(s0);
struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD; };  // 与 VSOut 完全一致（含 SV_Position），否则 TEXCOORD 寄存器错位、Draw 被拒
float4 PS(PSIn input) : SV_Target {
    float2 uv = input.uv;
    float y = texY.Sample(samp, uv).r;
    float u = texU.Sample(samp, uv).r - 0.5;
    float v = texV.Sample(samp, uv).r - 0.5;
    float r = 1.164383 * (y - 0.0625) + 1.596027 * v;
    float g = 1.164383 * (y - 0.0625) - 0.391762 * u - 0.812968 * v;
    float b = 1.164383 * (y - 0.0625) + 2.017232 * u;
    return float4(r, g, b, 1.0);
}
)";

static const char* kPsNV12Src = R"(
Texture2D<float>  texY  : register(t0);
Texture2D<float2> texUV : register(t1);
SamplerState samp : register(s0);
struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD; };
float4 PS(PSIn input) : SV_Target {
    float2 uv = input.uv;
    float y  = texY.Sample(samp, uv).r;
    float2 q = texUV.Sample(samp, uv) - 0.5;
    float r = 1.164383 * (y - 0.0625) + 1.596027 * q.y;
    float g = 1.164383 * (y - 0.0625) - 0.391762 * q.x - 0.812968 * q.y;
    float b = 1.164383 * (y - 0.0625) + 2.017232 * q.x;
    return float4(r, g, b, 1.0);
}
)";

// 几何自检图案：8x8 棋盘 + 红边。棋盘格若在屏幕上不是正方形，
// 就说明形变来自几何/交换链/DWM，而不是视频纹理采样。
static const char* kPsTestSrc = R"(
struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD; };
float4 PS(PSIn input) : SV_Target {
    float2 uv = input.uv;
    float2 g = floor(uv * 8.0);
    float c = frac((g.x + g.y) * 0.5) * 2.0;
    float3 col = (c > 0.5) ? float3(0.85, 0.85, 0.85) : float3(0.10, 0.10, 0.45);
    if (uv.x < 0.02 || uv.x > 0.98 || uv.y < 0.02 || uv.y > 0.98) col = float3(1.0, 0.0, 0.0);
    return float4(col, 1.0);
}
)";

// 纯色矩形（格子底色/描边/横幅/遮罩）
static const char* kPsSolidSrc = R"(
cbuffer Cb : register(b0) { float4 u_color; float4 u_uvXform; }
struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD; };
float4 PS(PSIn input) : SV_Target { return u_color; }
)";

// atlas alpha（R8）× 颜色：文字/图标/头像
static const char* kPsMaskSrc = R"(
Texture2D<float> tex : register(t0);
SamplerState samp : register(s0);
cbuffer Cb : register(b0) { float4 u_color; float4 u_uvXform; }  // xy=UV 偏移, zw=UV 尺寸
struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD; };
float4 PS(PSIn input) : SV_Target {
    float2 uv = u_uvXform.xy + input.uv * u_uvXform.zw;
    float a = tex.Sample(samp, uv).r;
    return float4(u_color.rgb, u_color.a * a);
}
)";

// ---------------------------------------------------------------------------
// 着色器编译工具
// ---------------------------------------------------------------------------
namespace {

bool CompileShader(const char* src, const char* entry, const char* target,
                   Microsoft::WRL::ComPtr<ID3DBlob>* out) {
    Microsoft::WRL::ComPtr<ID3DBlob> err;
    HRESULT hr = D3DCompile(src, (SIZE_T)strlen(src), nullptr, nullptr, nullptr, entry, target, 0,
                            0, out->ReleaseAndGetAddressOf(), err.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        if (err) LOGT(TAG, "着色器编译失败: %s", (const char*)err->GetBufferPointer());
        return false;
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// 视频流句柄（跨线程使用）
// ---------------------------------------------------------------------------
void VideoStream::OnFrame(const webrtc::VideoFrame& frame) {
    try {
    webrtc::scoped_refptr<webrtc::VideoFrameBuffer> buf = frame.video_frame_buffer();
    if (!buf) return;
    static int frameCount = 0;
    if (frameCount++ % 120 == 0) {
        const char* fmtName = "?";
        switch (buf->type()) {
            case webrtc::VideoFrameBuffer::Type::kI420:   fmtName = "I420"; break;
            case webrtc::VideoFrameBuffer::Type::kNV12:   fmtName = "NV12"; break;
            case webrtc::VideoFrameBuffer::Type::kNative: fmtName = "kNative"; break;
            default: break;
        }
        LOGT(TAG, "[诊断-OnFrame] sink=%s 帧格式=%s(%d) 尺寸=%dx%d",
             stream_->title.c_str(), fmtName, (int)buf->type(), buf->width(), buf->height());
    }
    if (buf->type() == webrtc::VideoFrameBuffer::Type::kNative) {
        buf = buf->ToI420();
        if (!buf) return;
    }
    {
        std::lock_guard<std::mutex> lock(stream_->m);
        stream_->latest      = buf;
        stream_->dirty       = true;
        stream_->lastFrameMs = NowMs();
    }
    RendererManager::Instance().WakeRenderThread();
    } catch (const std::exception& e) {
        LOGT(TAG, "OnFrame 异常: %s", e.what());
    } catch (...) {
        LOGT(TAG, "OnFrame 未知异常");
    }
}

void VideoStream::Close() {
    auto s = stream_;
    RendererManager::Instance().PostToRenderThread([s]() { if (s) s->closed.store(true); });
}

// ---------------------------------------------------------------------------
// RendererManager
// ---------------------------------------------------------------------------
RendererManager& RendererManager::Instance() {
    static RendererManager inst;
    return inst;
}

void RendererManager::Start(bool allowTearing) {
    if (running_.exchange(true)) return;
    allowTearing_     = allowTearing;
    tearingSupported_ = false;
    wakeEvent_        = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    renderThread_     = std::thread([this] { RenderThreadMain(); });
    LOGT(TAG, "渲染器启动 (tearing 模式=%s)", allowTearing ? "请求开启" : "关闭");
}

void RendererManager::Shutdown() {
    if (!running_.exchange(false)) return;
    LOGT(TAG, "Shutdown: 渲染器开始关闭...");
    if (wakeEvent_) SetEvent(wakeEvent_);
    if (renderThread_.joinable()) renderThread_.join();
    if (wakeEvent_) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
    context_.Reset();
    vs_.Reset();
    psI420_.Reset(); psNV12_.Reset(); psTest_.Reset(); psSolid_.Reset(); psMask_.Reset();
    sampler_.Reset(); samplerLinear_.Reset();
    cb_.Reset(); blend_.Reset(); rasterizerState_.Reset();
    LOGT(TAG, "Shutdown: 渲染器已关闭");
}

void RendererManager::PostToRenderThread(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        tasks_.push_back(std::move(task));
    }
    if (wakeEvent_) SetEvent(wakeEvent_);
}

void RendererManager::WakeRenderThread() {
    if (wakeEvent_) SetEvent(wakeEvent_);
}

std::shared_ptr<VideoStream> RendererManager::CreateStream(const std::string& title) {
    LOGT(TAG, "CreateStream: title=%s", title.c_str());
    auto s = std::make_shared<Stream>();
    s->title = title;

    // streams_ 仅渲染线程访问 → 投任务登记并等待完成
    std::promise<bool> done;
    auto  fut  = done.get_future();
    auto  weak = std::weak_ptr<Stream>(s);
    PostToRenderThread([this, weak, &done]() {
        auto s = weak.lock();
        if (!s) {
            done.set_value(false);
            return;
        }
        streams_.push_back(s);
        done.set_value(true);
    });

    bool ok = fut.get();
    return ok ? std::make_shared<VideoStream>(s) : nullptr;
}

bool RendererManager::AttachHost(HWND host) {
    if (!host) return false;
    std::promise<bool> done;
    auto  fut  = done.get_future();
    uiDirty_.store(true);
    PostToRenderThread([this, host, &done]() {
        hostHwnd_ = host;
        done.set_value(EnsureHostSwapchain());
    });
    bool ok = fut.get();
    LOGT(TAG, "AttachHost hwnd=%p %s", (void*)host, ok ? "成功" : "失败");
    return ok;
}

void RendererManager::DetachHost() {
    PostToRenderThread([this]() {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        swapchain_.Reset();
        hostHwnd_  = nullptr;
        tiles_.clear();
        bannerUtf8_.clear();
        LOGT(TAG, "DetachHost: 交换链已释放");
    });
}

void RendererManager::SetTiles(std::vector<TileDraw> tiles) {
    uiDirty_.store(true);
    PostToRenderThread([this, t = std::move(tiles)]() { tiles_ = std::move(t); });
}

void RendererManager::SetBanner(const std::string& utf8) {
    uiDirty_.store(true);
    PostToRenderThread([this, utf8]() { bannerUtf8_ = utf8; });
}

// ---------------------------------------------------------------------------
// 渲染线程主循环：跨线程任务 + 脏流上传 + 整帧组合
// ---------------------------------------------------------------------------
void RendererManager::RenderThreadMain() {
    if (!InitD3D()) {
        LOGT(TAG, "渲染线程: InitD3D 失败，渲染将不可用");
    } else {
        LOGT(TAG, "渲染线程: D3D11 初始化成功 (WARP=%d)", (int)hw::IsWarpDevice());
    }

    while (running_.load()) {
        try {
        // 1) 等"新帧/新任务"事件，最多 50ms（有新帧立即醒 → 低延迟）
        WaitForSingleObject(wakeEvent_, 50);

        // 2) 执行跨线程任务（流登记/销毁/宿主挂载）
        std::deque<std::function<void()>> tasks;
        {
            std::lock_guard<std::mutex> lock(taskMutex_);
            tasks.swap(tasks_);
        }
        for (auto& t : tasks) {
            try {
                t();
            } catch (const std::exception& e) {
                LOGT(TAG, "渲染线程任务异常: %s", e.what());
            } catch (...) {
                LOGT(TAG, "渲染线程任务未知异常");
            }
        }

        // 3) 上传脏流纹理（latest-wins：每流最多上传最新一帧）
        bool uploaded = false;
        for (auto it = streams_.begin(); it != streams_.end();) {
            Stream& s = **it;
            if (s.closed.load()) {
                it = streams_.erase(it);  // Stream 由剩余 shared_ptr（信箱句柄/tile）自然释放
                continue;
            }
            webrtc::scoped_refptr<webrtc::VideoFrameBuffer> buf;
            {
                std::lock_guard<std::mutex> lock(s.m);
                if (s.dirty && s.latest) {
                    buf     = s.latest;
                    s.dirty = false;
                    uploaded = true;
                }
            }
            if (buf) {
                try {
                    UploadStream(s, buf);
                } catch (const std::exception& e) {
                    LOGT(TAG, "UploadStream 异常: %s (title=%s)", e.what(), s.title.c_str());
                } catch (...) {
                    LOGT(TAG, "UploadStream 未知异常 (title=%s)", s.title.c_str());
                }
            }
            ++it;
        }

        // 4) 整帧组合 + Present（节流）
        //    - 有新帧上传 / UI 变更 → 立即重画（间隔 <15ms 的突发去重）
        //    - 纯空闲 → 200ms 一帧（5fps，GPU 零负担；旧版 50ms 空转纯浪费）
        int64_t nowMs  = NowMs();
        bool    due = uploaded || uiDirty_.exchange(false) || (nowMs - lastComposeMs_ >= 200);
        if (swapchain_ && due && nowMs - lastComposeMs_ >= 15) {
            Compose();
            lastComposeMs_ = NowMs();
        }

        } catch (const std::exception& e) {
            LOGT(TAG, "渲染线程主循环异常: %s", e.what());
        } catch (...) {
            LOGT(TAG, "渲染线程主循环未知异常");
        }
    }

    context_->OMSetRenderTargets(0, nullptr, nullptr);
    swapchain_.Reset();
    hostHwnd_ = nullptr;
    streams_.clear();
    atlas_.Shutdown();
}

bool RendererManager::InitD3D() {
    auto device = hw::SharedD3D11Device();
    context_    = hw::SharedD3D11Context();
    if (!device || !context_) {
        LOGT(TAG, "InitD3D 失败: D3D11 设备/上下文为空");
        return false;
    }

    Microsoft::WRL::ComPtr<ID3DBlob> vsb, ps1, ps2, ps3, ps4, ps5;
    if (!CompileShader(kVsSrc, "VS", "vs_5_0", &vsb) ||
        !CompileShader(kPsI420Src, "PS", "ps_5_0", &ps1) ||
        !CompileShader(kPsNV12Src, "PS", "ps_5_0", &ps2) ||
        !CompileShader(kPsTestSrc, "PS", "ps_5_0", &ps3) ||
        !CompileShader(kPsSolidSrc, "PS", "ps_5_0", &ps4) ||
        !CompileShader(kPsMaskSrc, "PS", "ps_5_0", &ps5)) {
        LOGT(TAG, "InitD3D 失败: 着色器编译失败");
        return false;
    }
    device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs_);
    device->CreatePixelShader(ps1->GetBufferPointer(), ps1->GetBufferSize(), nullptr, &psI420_);
    device->CreatePixelShader(ps2->GetBufferPointer(), ps2->GetBufferSize(), nullptr, &psNV12_);
    device->CreatePixelShader(ps3->GetBufferPointer(), ps3->GetBufferSize(), nullptr, &psTest_);
    device->CreatePixelShader(ps4->GetBufferPointer(), ps4->GetBufferSize(), nullptr, &psSolid_);
    device->CreatePixelShader(ps5->GetBufferPointer(), ps5->GetBufferSize(), nullptr, &psMask_);

    const char* tp = std::getenv("VM_TEST_PATTERN");
    testPattern_ = (tp && tp[0] == '1');

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    device->CreateSamplerState(&sd, &sampler_);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    device->CreateSamplerState(&sd, &samplerLinear_);

    // 常量缓冲：{color, uvXform}（psSolid/psMask 共用 b0）
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth      = 32;
    bd.Usage          = D3D11_USAGE_DEFAULT;
    bd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    device->CreateBuffer(&bd, nullptr, cb_.ReleaseAndGetAddressOf());

    // alpha 混合（视频输出 alpha=1，等价不透明；叠加层用真实 alpha）
    D3D11_BLEND_DESC bld = {};
    bld.RenderTarget[0].BlendEnable    = TRUE;
    bld.RenderTarget[0].SrcBlend       = D3D11_BLEND_SRC_ALPHA;
    bld.RenderTarget[0].DestBlend      = D3D11_BLEND_INV_SRC_ALPHA;
    bld.RenderTarget[0].BlendOp        = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].SrcBlendAlpha  = D3D11_BLEND_ONE;
    bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bld.RenderTarget[0].BlendOpAlpha   = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    device->CreateBlendState(&bld, blend_.ReleaseAndGetAddressOf());

    // 光栅化：不剔除（全屏三角形）+ 开剪裁（叠加层限制在 tile 内）
    // （历史遗留：旧版从未创建 rasterizerState_ 导致 InitD3D 恒返回 false——本版修复）
    D3D11_RASTERIZER_DESC rs = {};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.ScissorEnable = TRUE;
    device->CreateRasterizerState(&rs, rasterizerState_.ReleaseAndGetAddressOf());

    // 文字/图标 atlas
    atlas_.Init(device);

    // tearing 支持探测（IDXGIFactory5::FEATURE_PRESENT_ALLOW_TEARING）
    if (allowTearing_) {
        Microsoft::WRL::ComPtr<IDXGIDevice>   dxgiDevice;
        Microsoft::WRL::ComPtr<IDXGIAdapter>  adapter;
        Microsoft::WRL::ComPtr<IDXGIFactory5> factory;
        if (SUCCEEDED(device.As(&dxgiDevice)) && SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
            BOOL allow = FALSE;
            if (SUCCEEDED(factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                       &allow, sizeof(allow)))) {
                tearingSupported_ = !!allow;
            }
        }
        if (!tearingSupported_) LOGT(TAG, "系统不支持 tearing，回退 vsync 呈现");
    }

    return vs_ && psI420_ && psNV12_ && psTest_ && psSolid_ && psMask_ && sampler_ &&
           samplerLinear_ && cb_ && blend_ && rasterizerState_;
}

bool RendererManager::EnsureHostSwapchain() {
    if (!hostHwnd_ || swapchain_) return !!swapchain_;
    RECT rc;
    GetClientRect(hostHwnd_, &rc);
    int w = rc.right - rc.left > 8 ? rc.right - rc.left : 320;
    int h = rc.bottom - rc.top > 8 ? rc.bottom - rc.top : 180;

    // BLT 交换链（BufferCount=1 + DISCARD）：唯一渲染目标恒为 buffer0，
    // Present 走传统 blit 路径。本机 FLIP 模型表现异常（背缓冲索引恒为 0、
    // Present 返回成功但窗口画面不更新），沿用已验证的 blt 呈现。
    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width       = w;
    scd.Height      = h;
    scd.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc  = {1, 0};
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 1;
    scd.SwapEffect  = DXGI_SWAP_EFFECT_DISCARD;
    tearingSupported_ = false;  // ALLOW_TEARING 仅 FLIP 支持，blt 下不可用

    auto device = hw::SharedD3D11Device();
    Microsoft::WRL::ComPtr<IDXGIDevice>   dxgiDevice;
    Microsoft::WRL::ComPtr<IDXGIAdapter>  adapter;
    Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
    if (FAILED(device.As(&dxgiDevice)) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
        return false;

    HRESULT hr = factory->CreateSwapChainForHwnd(device.Get(), hostHwnd_, &scd, nullptr, nullptr,
                                                 &swapchain_);
    if (FAILED(hr)) {
        LOGT(TAG, "宿主交换链创建失败 0x%08lX", hr);
        return false;
    }
    // MaximumFrameLatency=1：在途帧最多 1 个
    Microsoft::WRL::ComPtr<IDXGISwapChain2> sc2;
    if (SUCCEEDED(swapchain_.As(&sc2))) sc2->SetMaximumFrameLatency(1);
    LOGT(TAG, "宿主交换链已创建 %dx%d (BLT)", w, h);
    return true;
}

// ---------------------------------------------------------------------------
// 纹理上传（与旧版逐行一致的 Map/WRITE_DISCARD 路径）
// ---------------------------------------------------------------------------
bool RendererManager::EnsureTextures(Stream& s, bool nv12, int w, int h) {
    if (s.texY && s.texW == w && s.texH == h && s.nv12Mode == nv12) return true;

    auto device = hw::SharedD3D11Device();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width          = w;
    td.Height         = h;
    td.MipLevels      = 1;
    td.ArraySize      = 1;
    td.Format         = DXGI_FORMAT_R8_UNORM;  // Y 平面
    td.SampleDesc     = {1, 0};
    td.Usage          = D3D11_USAGE_DYNAMIC;   // 动态纹理：Map+WRITE_DISCARD 逐帧上传
    td.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    auto makeR8 = [&](int width, int height, Microsoft::WRL::ComPtr<ID3D11Texture2D>* tex,
                      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>* srv) {
        D3D11_TEXTURE2D_DESC d = td;
        d.Width  = width;
        d.Height = height;
        if (FAILED(device->CreateTexture2D(&d, nullptr, tex->ReleaseAndGetAddressOf())))
            return false;
        if (FAILED(device->CreateShaderResourceView(tex->Get(), nullptr,
                                                    srv->ReleaseAndGetAddressOf())))
            return false;
        return true;
    };

    s.texY.Reset(); s.texU.Reset(); s.texV.Reset();
    s.srvY.Reset(); s.srvU.Reset(); s.srvV.Reset();

    if (!makeR8(w, h, &s.texY, &s.srvY)) return false;
    if (nv12) {
        // UV 平面：R8G8（半宽半高）—— NV12 路径只有 Y+UV 两张
        D3D11_TEXTURE2D_DESC d = td;
        d.Width  = w / 2;
        d.Height = h / 2;
        d.Format = DXGI_FORMAT_R8G8_UNORM;
        if (FAILED(device->CreateTexture2D(&d, nullptr, s.texU.ReleaseAndGetAddressOf())))
            return false;
        if (FAILED(device->CreateShaderResourceView(s.texU.Get(), nullptr,
                                                    s.srvU.ReleaseAndGetAddressOf())))
            return false;
        s.texV.Reset(); s.srvV.Reset();
    } else {
        if (!makeR8((w + 1) / 2, (h + 1) / 2, &s.texU, &s.srvU)) return false;
        if (!makeR8((w + 1) / 2, (h + 1) / 2, &s.texV, &s.srvV)) return false;
    }
    s.nv12Mode = nv12;
    s.texW     = w;
    s.texH     = h;
    D3D11_TEXTURE2D_DESC tdCheck;
    s.texY->GetDesc(&tdCheck);
    LOGT(TAG, "[诊断-纹理宽高] texY 实际=%ux%u, 视频帧=%dx%d, nv12=%d",
         tdCheck.Width, tdCheck.Height, w, h, (int)nv12);
    return true;
}

static bool UploadPlaneMap(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex,
                           const uint8_t* src, int srcStride, int widthPx, int heightPx,
                           int bytesPerPixel, const char* planeName) {
    D3D11_MAPPED_SUBRESOURCE mapped;
    // WRITE_DISCARD 丢弃旧内容，动态纹理更新的标准方式
    HRESULT hr = ctx->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) {
        LOGT(TAG, "[上传] %s Map 失败 0x%08lX", planeName, hr);
        return false;
    }
    uint8_t* dst = (uint8_t*)mapped.pData;
    int dstStride = (int)mapped.RowPitch;
    int copyBytesPerRow = widthPx * bytesPerPixel;
    for (int y = 0; y < heightPx; ++y)
        memcpy(dst + y * dstStride, src + y * srcStride, copyBytesPerRow);
    ctx->Unmap(tex, 0);
    return true;
}

void RendererManager::UploadStream(Stream& s,
                                   webrtc::scoped_refptr<webrtc::VideoFrameBuffer> buf) {
    int w = buf->width(), h = buf->height();
    if (w <= 0 || h <= 0) return;
    bool nv12 = (buf->type() == webrtc::VideoFrameBuffer::Type::kNV12);

    if (!EnsureTextures(s, nv12, w, h)) {
        LOGT(TAG, "UploadStream: EnsureTextures 失败 (title=%s w=%d h=%d nv12=%d)",
             s.title.c_str(), w, h, (int)nv12);
        return;
    }

    if (nv12) {
        auto* nv = buf->GetNV12();
        if (!nv) return;
        UploadPlaneMap(context_.Get(), s.texY.Get(), nv->DataY(), nv->StrideY(), w, h, 1, "NV12-Y");
        UploadPlaneMap(context_.Get(), s.texU.Get(), nv->DataUV(), nv->StrideUV(), (w + 1) / 2,
                       (h + 1) / 2, 2, "NV12-UV");
    } else {
        auto i420 = buf->ToI420();
        if (!i420) return;
        UploadPlaneMap(context_.Get(), s.texY.Get(), i420->DataY(), i420->StrideY(), w, h, 1, "I420-Y");
        UploadPlaneMap(context_.Get(), s.texU.Get(), i420->DataU(), i420->StrideU(), (w + 1) / 2,
                       (h + 1) / 2, 1, "I420-U");
        UploadPlaneMap(context_.Get(), s.texV.Get(), i420->DataV(), i420->StrideV(), (w + 1) / 2,
                       (h + 1) / 2, 1, "I420-V");

        // 上传后把 GPU 纹理 Y 平面读回写盘（--debug-render；分离"上传错"vs"光栅错"）
        if (debugDump_.load()) {
            static int texDumpN = 0;
            if (texDumpN++ < 3) {
                D3D11_TEXTURE2D_DESC td2;
                s.texY->GetDesc(&td2);
                td2.Usage          = D3D11_USAGE_STAGING;
                td2.BindFlags      = 0;
                td2.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                Microsoft::WRL::ComPtr<ID3D11Texture2D> stg;
                if (SUCCEEDED(hw::SharedD3D11Device()->CreateTexture2D(&td2, nullptr, &stg))) {
                    context_->CopyResource(stg.Get(), s.texY.Get());
                    D3D11_MAPPED_SUBRESOURCE mp;
                    if (SUCCEEDED(context_->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &mp))) {
                        FILE* f = fopen("gpu_texY.pgm", "wb");
                        if (f) {
                            char hdr2[64];
                            std::snprintf(hdr2, sizeof(hdr2), "P5\n%u %u\n255\n", td2.Width,
                                          td2.Height);
                            fwrite(hdr2, 1, std::strlen(hdr2), f);
                            for (UINT yy = 0; yy < td2.Height; ++yy)
                                fwrite((const uint8_t*)mp.pData + (size_t)yy * mp.RowPitch, 1,
                                       td2.Width, f);
                            fclose(f);
                            LOGT(TAG, "[探针] texY 已 dump → gpu_texY.pgm (%ux%u)", td2.Width,
                                 td2.Height);
                        }
                        context_->Unmap(stg.Get(), 0);
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 组合绘制基元
// ---------------------------------------------------------------------------
void RendererManager::SetCb(const float color[4], float u0, float v0, float du, float dv) {
    float data[8] = {color[0], color[1], color[2], color[3], u0, v0, du, dv};
    context_->UpdateSubresource(cb_.Get(), 0, nullptr, data, 0, 0);
}

void RendererManager::DrawRect(const RECT& r, const float color[4]) {
    if (r.right <= r.left || r.bottom <= r.top) return;
    D3D11_VIEWPORT vp = {(FLOAT)r.left, (FLOAT)r.top,
                         (FLOAT)(r.right - r.left), (FLOAT)(r.bottom - r.top), 0.f, 1.f};
    context_->RSSetViewports(1, &vp);
    SetCb(color, 0, 0, 1, 1);
    context_->PSSetShader(psSolid_.Get(), nullptr, 0);
    context_->Draw(3, 0);
}

void RendererManager::DrawGlyph(const RECT& r, int glyphId, const float color[4]) {
    const auto& g = atlas_.Get(glyphId);
    if (g.w <= 0 || r.right <= r.left || r.bottom <= r.top) return;
    // 新条目必须先上传 atlas 再绘制（GPU 按序执行，否则本帧采到旧纹理）
    if (atlas_.Dirty()) atlas_.Flush(context_);
    D3D11_VIEWPORT vp = {(FLOAT)r.left, (FLOAT)r.top,
                         (FLOAT)(r.right - r.left), (FLOAT)(r.bottom - r.top), 0.f, 1.f};
    context_->RSSetViewports(1, &vp);
    SetCb(color, g.u0, g.v0, g.u1 - g.u0, g.v1 - g.v0);
    ID3D11ShaderResourceView* srv = atlas_.Srv();
    context_->PSSetShader(psMask_.Get(), nullptr, 0);
    context_->PSSetShaderResources(0, 1, &srv);
    context_->PSSetSamplers(0, 1, samplerLinear_.GetAddressOf());
    context_->Draw(3, 0);
}

// 标签自适应截断（… 结尾；按 atlas 实测宽度收敛）
bool RendererManager::FitLabel(const std::string& utf8, int pxH, int maxW, int* outId) {
    std::string text = utf8;
    for (int i = 0; i < 24; ++i) {
        int id = atlas_.InternText(text, pxH);
        const auto& g = atlas_.Get(id);
        if (g.w <= maxW || text.empty()) {
            *outId = id;
            return true;
        }
        // 截掉最后一个码点（UTF-8 续字节 10xxxxxx）
        size_t len = text.size();
        while (len > 1 && (text[len - 1] & 0xC0) == 0x80) --len;
        if (len <= 1) break;
        text = text.substr(0, len - 1) + "…";
    }
    *outId = atlas_.InternText("", pxH);
    return false;
}

// ---------------------------------------------------------------------------
// 整帧组合
// ---------------------------------------------------------------------------
static UINT HostDpi(HWND hwnd) {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef UINT (WINAPI* PFN_GetDpiForWindow)(HWND);
        auto pGet = (PFN_GetDpiForWindow)GetProcAddress(u32, "GetDpiForWindow");
        if (pGet) return pGet(hwnd);
    }
    return 96;
}

static void ColorFromHex(float* out, uint32_t rgb, float a = 1.0f) {
    out[0] = ((rgb >> 16) & 0xFF) / 255.0f;
    out[1] = ((rgb >> 8) & 0xFF) / 255.0f;
    out[2] = (rgb & 0xFF) / 255.0f;
    out[3] = a;
}

// 头像底色（按名字哈希从固定色板取）
static uint32_t AvatarColor(const std::string& name) {
    static const uint32_t kPalette[] = {0x2E6BE6, 0x36B37E, 0xE8863C, 0x8E6BE6, 0x2EB3C4};
    uint32_t h = 5381;
    for (char c : name) h = h * 33 + (uint8_t)c;
    return kPalette[h % 5];
}

// 取名字首个字符（UTF-8 → 单码点 UTF-8，用于头像首字）
static std::string FirstCharUtf8(const std::string& utf8) {
    if (utf8.empty()) return "?";
    size_t len = 1;
    while (len < utf8.size() && (utf8[len] & 0xC0) == 0x80) ++len;
    return utf8.substr(0, len);
}

void RendererManager::Compose() {
    RECT crc;
    GetClientRect(hostHwnd_, &crc);
    int cw = crc.right - crc.left, ch = crc.bottom - crc.top;
    if (cw <= 0 || ch <= 0) return;

    // [自愈] 尺寸不一致 → ResizeBuffers（WM_SIZE 后下帧生效；先释放背缓冲引用）
    Microsoft::WRL::ComPtr<ID3D11Texture2D> back;
    if (FAILED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&back)))) return;
    D3D11_TEXTURE2D_DESC backDesc;
    back->GetDesc(&backDesc);
    if ((UINT)cw != backDesc.Width || (UINT)ch != backDesc.Height) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        back.Reset();
        swapchain_->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(hw::SharedD3D11Device()->CreateRenderTargetView(
            back.Get(), nullptr, rtv.ReleaseAndGetAddressOf())))
        return;

    context_->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    context_->OMSetBlendState(blend_.Get(), nullptr, 0xFFFFFFFF);
    context_->RSSetState(rasterizerState_.Get());
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_.Get(), nullptr, 0);
    context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());

    UINT dpi = HostDpi(hostHwnd_);
    auto S   = [&](int dip) { return MulDiv(dip, (int)dpi, 96); };

    float bg[4], tileBg[4], borderCol[4], speakCol[4], textCol[4], dimCol[4];
    ColorFromHex(bg,       0x16171B);
    ColorFromHex(tileBg,   0x1E1F24);
    ColorFromHex(borderCol, 0x34363E);
    ColorFromHex(speakCol, 0x36B37E);
    ColorFromHex(textCol,  0xE6E7EA);
    ColorFromHex(dimCol,   0x000000, 0.55f);

    context_->ClearRenderTargetView(rtv.Get(), bg);

    int64_t now = NowMs();

    for (const TileDraw& t : tiles_) {
        const RECT& rc = t.rect;
        if (rc.right <= rc.left || rc.bottom <= rc.top) continue;
        int tw = rc.right - rc.left, th = rc.bottom - rc.top;
        D3D11_RECT scissor = rc;
        context_->RSSetScissorRects(1, &scissor);

        // 格子底
        DrawRect(rc, tileBg);

        // 视频画面（letterbox 等比缩放）
        Stream* s = t.stream.get();
        bool hasVideo = s && !t.videoOff && s->texY;
        if (hasVideo) {
            float scale = std::min((float)tw / s->texW, (float)th / s->texH);
            int   vw = (int)(s->texW * scale), vh = (int)(s->texH * scale);
            D3D11_VIEWPORT vp = {(FLOAT)(rc.left + (tw - vw) / 2),
                                 (FLOAT)(rc.top + (th - vh) / 2),
                                 (FLOAT)vw, (FLOAT)vh, 0.f, 1.f};
            context_->RSSetViewports(1, &vp);
            context_->PSSetShader(testPattern_ ? psTest_.Get()
                                               : (s->nv12Mode ? psNV12_ : psI420_).Get(),
                                  nullptr, 0);
            if (s->nv12Mode) {
                ID3D11ShaderResourceView* srvs[2] = {s->srvY.Get(), s->srvU.Get()};
                context_->PSSetShaderResources(0, 2, srvs);
            } else {
                ID3D11ShaderResourceView* srvs[3] = {s->srvY.Get(), s->srvU.Get(), s->srvV.Get()};
                context_->PSSetShaderResources(0, 3, srvs);
            }
            context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
            context_->Draw(3, 0);
        }

        // 发言高亮描边（2DIP）
        if (t.speaking) {
            int b = std::max(2, S(2));
            RECT e = rc;
            DrawRect(RECT{e.left, e.top, e.right, e.top + b}, speakCol);
            DrawRect(RECT{e.left, e.bottom - b, e.right, e.bottom}, speakCol);
            DrawRect(RECT{e.left, e.top, e.left + b, e.bottom}, speakCol);
            DrawRect(RECT{e.right - b, e.top, e.right, e.bottom}, speakCol);
        }

        // 帧超时/暂停 → 遮罩（摄像头开着但没画面）
        bool waiting  = hasVideo && s->lastFrameMs == 0;
        bool stale    = hasVideo && s->lastFrameMs != 0 && (now - s->lastFrameMs > 3000);
        if (waiting || stale || (t.paused && hasVideo)) {
            DrawRect(rc, dimCol);
            int   pxH = S(14);
            int   id  = atlas_.InternText(waiting ? "等待画面…" : "画面已暂停", pxH);
            const auto& g = atlas_.Get(id);
            RECT tr{rc.left + (tw - g.w) / 2, rc.top + (th - g.h) / 2,
                    rc.left + (tw - g.w) / 2 + g.w, rc.top + (th - g.h) / 2 + g.h};
            DrawGlyph(tr, id, textCol);
        }

        // 摄像头已关 / 纯占位 → 头像（色底圆 + 首字）
        if (!hasVideo) {
            int   av    = S(56);
            int   avId  = atlas_.InternCircle(av);
            float avCol[4];
            ColorFromHex(avCol, AvatarColor(t.label));
            RECT ar{rc.left + (tw - av) / 2, rc.top + (th - av) / 2,
                    rc.left + (tw - av) / 2 + av, rc.top + (th - av) / 2 + av};
            DrawGlyph(ar, avId, avCol);
            int   chId = atlas_.InternText(FirstCharUtf8(t.label.empty() ? " " : t.label), S(22));
            const auto& cg = atlas_.Get(chId);
            RECT cr{ar.left + (av - cg.w) / 2, ar.top + (av - cg.h) / 2,
                    ar.left + (av - cg.w) / 2 + cg.w, ar.top + (av - cg.h) / 2 + cg.h};
            DrawGlyph(cr, chId, textCol);
        }

        // 共享徽标（主区左上角）
        if (t.shareBadge) {
            int   pxH = S(12);
            int   id  = atlas_.InternText("您正在共享屏幕", pxH);
            const auto& g = atlas_.Get(id);
            int pillH = g.h + S(10), pillW = g.w + S(14);
            RECT pill{rc.left + S(10), rc.top + S(10), rc.left + S(10) + pillW,
                      rc.top + S(10) + pillH};
            float blue[4];
            ColorFromHex(blue, 0x2E6BE6, 0.9f);
            DrawRect(pill, blue);
            RECT tr{pill.left + S(7), pill.top + S(5), pill.left + S(7) + g.w,
                    pill.top + S(5) + g.h};
            DrawGlyph(tr, id, textCol);
        }

        // 底部名字条
        if (!t.label.empty()) {
            int   pxH = S(13);
            int   id  = -1;
            FitLabel(t.label, pxH, tw - S(70), &id);
            const auto& g = atlas_.Get(id);
            int pillH = g.h + S(8);
            RECT pill{rc.left + S(8), rc.bottom - pillH - S(8), rc.left + S(8) + g.w + S(12),
                      rc.bottom - S(8)};
            float pillCol[4];
            ColorFromHex(pillCol, 0x000000, 0.45f);
            DrawRect(pill, pillCol);
            RECT tr{pill.left + S(6), pill.top + S(4), pill.left + S(6) + g.w,
                    pill.top + S(4) + g.h};
            DrawGlyph(tr, id, textCol);
        }

        // 静音徽标（右上角）
        if (t.muted) {
            int   px = S(18);
            int   id = atlas_.InternIcon(0xE74F, px, false);  // MDL2 Mute（自带斜线麦克风）
            const auto& g = atlas_.Get(id);
            float red[4];
            ColorFromHex(red, 0xE5484D);
            DrawGlyph(RECT{rc.right - g.w - S(8), rc.top + S(8), rc.right - S(8),
                           rc.top + S(8) + g.h},
                      id, red);
        }
    }

    // 顶部横幅（重连提示等）
    if (!bannerUtf8_.empty()) {
        int   pxH = S(13);
        int   id  = atlas_.InternText(bannerUtf8_, pxH);
        const auto& g = atlas_.Get(id);
        RECT bar{0, 0, cw, g.h + S(16)};
        float red[4];
        ColorFromHex(red, 0xE5484D, 0.92f);
        DrawRect(bar, red);
        DrawGlyph(RECT{(cw - g.w) / 2, (bar.bottom - g.h) / 2, (cw - g.w) / 2 + g.w,
                       (bar.bottom - g.h) / 2 + g.h},
                  id, textCol);
    }

    // BLT 交换链：Present 前释放背缓冲引用
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    rtv.Reset();
    back.Reset();

    HRESULT phr = swapchain_->Present(1, 0);
    static int presentLogN = 0;
    if (FAILED(phr) && presentLogN++ < 20) {
        LOGT(TAG, "[诊断-Present] 失败 0x%08lX", phr);
    }

    // 背缓冲读回（--debug-render：前 5 帧）
    if (debugDump_.load()) {
        static int dumpCount = 0;
        if (dumpCount < 5) {
            dumpCount++;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> back2;
            if (SUCCEEDED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&back2)))) {
                D3D11_TEXTURE2D_DESC bd;
                back2->GetDesc(&bd);
                bd.BindFlags      = 0;
                bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                bd.Usage          = D3D11_USAGE_STAGING;
                Microsoft::WRL::ComPtr<ID3D11Texture2D> stg;
                if (SUCCEEDED(hw::SharedD3D11Device()->CreateTexture2D(&bd, nullptr, &stg))) {
                    context_->CopyResource(stg.Get(), back2.Get());
                    D3D11_MAPPED_SUBRESOURCE mp;
                    if (SUCCEEDED(context_->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &mp))) {
                        FILE* f = fopen("backbuffer.pgm", "wb");
                        if (f) {
                            char hdr[64];
                            std::snprintf(hdr, sizeof(hdr), "P5\n%u %u\n255\n", bd.Width,
                                          bd.Height);
                            fwrite(hdr, 1, std::strlen(hdr), f);
                            for (UINT y = 0; y < bd.Height; ++y) {
                                const uint8_t* row =
                                    (const uint8_t*)mp.pData + (size_t)y * mp.RowPitch;
                                for (UINT x = 0; x < bd.Width; ++x) {
                                    uint32_t B = row[x * 4], G = row[x * 4 + 1], R = row[x * 4 + 2];
                                    uint8_t grey = (uint8_t)((R * 299 + G * 587 + B * 114) / 1000);
                                    fwrite(&grey, 1, 1, f);
                                }
                            }
                            fclose(f);
                            LOGT(TAG, "[诊断] 已 dump backbuffer => backbuffer.pgm (%ux%u)",
                                 bd.Width, bd.Height);
                        }
                        context_->Unmap(stg.Get(), 0);
                    }
                }
            }
        }
    }
}

}  // namespace vm::render
