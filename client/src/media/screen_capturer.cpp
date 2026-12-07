#include "screen_capturer.h"

#include "../util/log.h"

#include <api/video/i420_buffer.h>
#include <modules/desktop_capture/desktop_capture_types.h>
#include <dwmapi.h>
#include <libyuv.h>

#include <chrono>

#ifndef EXCEPTION_EXECUTE_HANDLER
#include <excpt.h>
#endif

namespace vm::media {

// SEH 包装：部分虚拟显示驱动（MuMu 等）上 GDI/DXGI 采集器内部会访问违规。
// __try 中不能有需要展开的 C++ 对象，故独立成无对象函数。
// 返回 true = 采集器崩溃（调用方应停止屏幕共享并降级）。
static bool g_captureCrashed = false;
static void SafeCaptureFrame(webrtc::DesktopCapturer* capturer) {
    __try {
        capturer->CaptureFrame();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_captureCrashed = true;
    }
}

static const char* TAG = "screen";

bool ScreenCapturer::Start(const ScreenTarget& target, int fps,
                           webrtc::scoped_refptr<LocalVideoSource> source) {
    Stop();
    if (fps < 5) fps = 5;
    if (fps > 30) fps = 30;
    fps_    = fps;
    source_ = source;

    if (target.kind == ScreenTarget::Kind::Window) {
        // —— 窗口采集 ——
        // 后端现状：webrtc.lib 编译时未开 rtc_enable_win_wgc（args.gn 无此参数），
        // WGC 采集器代码未编入 → 当前走 CroppingWindowCapturer（DXGI 整屏采集 +
        // 按窗口矩形裁剪；目标窗口被遮挡时会采入遮挡内容，GDI 兜底）。
        // 升级路径：重建 webrtc.lib 加 rtc_enable_win_wgc=true 后，下方 #if 分支
        // 自动启用 WGC（硬件加速、无遮挡串扰），本文件无需再改。
        // 已知雷区：DesktopAndCursorComposer 的 MouseCursorMonitorWin::Capture() 空指针崩溃
        // → 保持裸采集器，不合成光标（远端看不到鼠标指针，可后续再修）
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        options.set_allow_directx_capturer(true);  // → CroppingWindowCapturer（DXGI 裁剪）
#if defined(RTC_ENABLE_WIN_WGC)
        options.set_allow_wgc_window_capturer(true);
#endif
        capturer_ = webrtc::DesktopCapturer::CreateWindowCapturer(options);
        const char* backend = "DXGI裁剪";
        if (!capturer_) {
            LOGT(TAG, "窗口采集器创建失败 → 回退 GDI");
            capturer_ = webrtc::DesktopCapturer::CreateWindowCapturer(
                webrtc::DesktopCaptureOptions::CreateDefault());
            backend = "GDI";
        }
        if (!capturer_) {
            LOGT(TAG, "创建窗口采集器失败（DXGI裁剪/GDI 均不可用）");
            return false;
        }
        HWND hwnd = target.window;
        if (!IsWindow(hwnd)) {
            LOGT(TAG, "目标窗口已失效 hwnd=%p", (void*)hwnd);
            return false;
        }
        if (!capturer_->SelectSource((webrtc::DesktopCapturer::SourceId)(uintptr_t)hwnd)) {
            LOGT(TAG, "SelectSource 失败 hwnd=%p", (void*)hwnd);
            return false;
        }
        capturer_->Start(this);
        running_ = true;
        thread_  = std::thread([this] { Run(); });
        LOGT(TAG, "窗口共享已启动 (%s, hwnd=%p, %dfps)", backend, (void*)hwnd, fps_);
        return true;
    }

    // —— 整屏采集：DXGI Duplication 优先（m140 原生包装 DXGI 失败自动切 GDI）——
    // 历史：MuMu 虚拟显示适配器时代 DXGI/GDI 双崩 → 曾强制 GDI；虚拟显示卸载后
    // GDI 仍首帧内部 AV（探针 0 帧）→ 回到 DXGI 主路径，GDI 由包装器兜底。
    auto options = webrtc::DesktopCaptureOptions::CreateDefault();
    options.set_allow_directx_capturer(true);
    capturer_ = webrtc::DesktopCapturer::CreateScreenCapturer(options);
    if (!capturer_) {
        LOGT(TAG, "创建屏幕采集器失败");
        return false;
    }

    // 选显示器（0 = 主屏；多显示器按序号）。m140：GetSourceList 返回 bool
    webrtc::DesktopCapturer::SourceList sources;
    if (capturer_->GetSourceList(&sources) && !sources.empty()) {
        size_t idx = (size_t)target.monitor < sources.size() ? (size_t)target.monitor : 0;
        capturer_->SelectSource(sources[idx].id);
    }

    // ★ 注册回调：不调 Start(this)，采集器 callback_ 恒为 null，
    //   首帧 callback_->OnCaptureResult 即空指针虚调用（读地址 0）——
    //   此前 GDI/DXGI"双后端同崩"的真因，与虚拟显示驱动无关
    capturer_->Start(this);

    running_ = true;
    thread_  = std::thread([this] { Run(); });
    LOGT(TAG, "屏幕共享已启动 (monitor=%d, %dfps)", target.monitor, fps_);
    return true;
}

void ScreenCapturer::Stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    capturer_.reset();
    source_ = nullptr;
}

void ScreenCapturer::Run() {
    auto next = std::chrono::steady_clock::now();
    while (running_.load()) {
        // 固定帧率节拍（对齐系统时钟）
        next += std::chrono::milliseconds(1000 / fps_);
        std::this_thread::sleep_until(next);

        // CaptureFrame 同步回调 OnCaptureResult（同线程）；SEH 兜底虚拟驱动崩溃
        g_captureCrashed = false;
        SafeCaptureFrame(capturer_.get());
        if (g_captureCrashed) {
            LOGT(TAG, "!!! 采集器内部访问违规（虚拟显示驱动不兼容）→ 停止屏幕共享降级，进程存活");
            running_ = false;
            if (onBroken_) onBroken_();  // 上层立即关闭屏幕 producer（MFT 状态归零）
            break;
        }
    }
}

void ScreenCapturer::OnCaptureResult(webrtc::DesktopCapturer::Result result,
                                     std::unique_ptr<webrtc::DesktopFrame> frame) {
    {
        static int logN = 0;
        if (logN++ < 8) {
            // capturer_id 是 FourCC：'DXGI'=DirectX 后端，'GDI '=GDI 后端
            const char* backend = "未知";
            if (frame && frame->capturer_id() == webrtc::DesktopCapturerId::CreateFourCC('D', 'X', 'G', 'I')) backend = "DXGI";
            else if (frame && frame->capturer_id() == webrtc::DesktopCapturerId::CreateFourCC('G', 'D', 'I', ' ')) backend = "GDI";
            LOGT(TAG, "[探针-屏幕] result=%d frame=%s data=%s size=%dx%d stride=%d 后端=%s",
                 (int)result, frame ? "有" : "无",
                 (frame && frame->data()) ? "有" : "无",
                 frame ? frame->size().width() : -1, frame ? frame->size().height() : -1,
                 frame ? frame->stride() : -1, backend);
        }
    }
    if (result != webrtc::DesktopCapturer::Result::SUCCESS || !frame || !source_) return;
    if (!frame->data()) return;  // DXGI 偶发 success-but-null，防御

    int w = frame->size().width(), h = frame->size().height();
    if (w <= 0 || h <= 0 || !frame->data()) return;
    // H264 编码器约束偶数宽高：窗口共享的帧尺寸任意，裁到偶数（丢右/下 1px）
    w &= ~1;
    h &= ~1;

    // DesktopFrame 是 BGRA 内存；libyuv 的 "ARGB" 即小端 BGRA 字节序，直接转 I420
    auto buf = webrtc::I420Buffer::Create(w, h);
    libyuv::ARGBToI420(frame->data(), frame->stride(), buf->MutableDataY(), buf->StrideY(),
                       buf->MutableDataU(), buf->StrideU(), buf->MutableDataV(), buf->StrideV(),
                       w, h);
    {
        static int okN = 0;
        if (okN++ < 5) LOGT(TAG, "[探针-屏幕] I420 转换完成 #%d (%dx%d)", okN, w, h);
    }

    auto vf = webrtc::VideoFrame::Builder()
                  .set_video_frame_buffer(buf)
                  .set_timestamp_us(std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count())
                  .build();
    source_->Broadcast(vf);
}

// =============================================================================
// 共享目标枚举（UI 选择对话框；GDI 枚举器即可，与采集后端无关）
// =============================================================================
std::vector<ShareTargetInfo> EnumerateShareTargets() {
    std::vector<ShareTargetInfo> out;
    DWORD selfPid = GetCurrentProcessId();

    // —— 显示器 ——
    {
        auto capturer = webrtc::DesktopCapturer::CreateScreenCapturer(
            webrtc::DesktopCaptureOptions::CreateDefault());
        webrtc::DesktopCapturer::SourceList list;
        if (capturer && capturer->GetSourceList(&list)) {
            for (auto& s : list) {
                ShareTargetInfo info;
                info.target.kind    = ScreenTarget::Kind::Monitor;
                info.target.monitor = (int)s.id;
                info.title          = "[屏幕] " +
                             (s.title.empty() ? ("显示器 " + std::to_string(s.id)) : s.title);
                out.push_back(std::move(info));
            }
        }
    }

    // —— 应用窗口（过滤无效目标，防自选会议窗口造成"镜像套娃"）——
    {
        auto capturer = webrtc::DesktopCapturer::CreateWindowCapturer(
            webrtc::DesktopCaptureOptions::CreateDefault());
        webrtc::DesktopCapturer::SourceList list;
        if (capturer && capturer->GetSourceList(&list)) {
            for (auto& s : list) {
                HWND hwnd = (HWND)(uintptr_t)s.id;
                if (!IsWindow(hwnd) || IsIconic(hwnd)) continue;
                LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                if (exStyle & WS_EX_TOOLWINDOW) continue;
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (pid == selfPid) continue;  // 本进程窗口（会议窗口）不列出
                // UWP 隐藏挂起窗口（cloak）
                BOOL cloaked = FALSE;
                if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                                    sizeof(cloaked))) &&
                    cloaked)
                    continue;
                // 系统占位窗口
                wchar_t cls[64] = L"";
                GetClassNameW(hwnd, cls, 64);
                if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") ||
                    !wcscmp(cls, L"Windows.UI.Core.CoreWindow"))
                    continue;
                std::string title = s.title;
                if (title.empty()) continue;

                ShareTargetInfo info;
                info.target.kind   = ScreenTarget::Kind::Window;
                info.target.window = hwnd;
                info.title         = "[窗口] " + title;
                out.push_back(std::move(info));
            }
        }
    }
    return out;
}

}  // namespace vm::media
