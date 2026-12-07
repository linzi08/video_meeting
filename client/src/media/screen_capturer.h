// =============================================================================
// 屏幕/窗口共享（webrtc::DesktopCapturer）
//  - 整屏：DXGI Duplication 优先 / GDI 兜底（m140 原生 FallbackDesktopCapturerWrapper）
//  - 窗口：WGC（Windows.Graphics.Capture，Win10 1903+）优先，硬件加速窗口不黑屏；
//          WGC 不可用时回退 GDI 窗口采集器
//  - 默认 5~30fps；输出轨道 is_screencast=true；produce 时 appData={source:'screen'}，
//    mediasoup-demo 浏览器端原生识别为"屏幕共享"磁贴（服务端零改动）
//  - 窗口帧尺寸任意（可能奇数宽高）→ OnCaptureResult 裁到偶数（H264 约束）
// =============================================================================
#pragma once

#include <windows.h>

#include <modules/desktop_capture/desktop_and_cursor_composer.h>
#include <modules/desktop_capture/desktop_capture_options.h>
#include <modules/desktop_capture/desktop_capturer.h>

#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "local_video_source.h"

namespace vm::media {

// 共享目标：整屏（显示器序号）或窗口（HWND）
struct ScreenTarget {
    enum class Kind { Monitor, Window } kind = Kind::Monitor;
    int  monitor = 0;       // Kind::Monitor 时有效（0 = 主屏）
    HWND window  = nullptr; // Kind::Window 时有效
};

// 共享目标信息（UI 选择对话框用；任意线程可调用枚举）
struct ShareTargetInfo {
    ScreenTarget target;
    std::string  title;     // UTF-8
};

class ScreenCapturer : public webrtc::DesktopCapturer::Callback {
public:
    ~ScreenCapturer() override { Stop(); }

    // 采集器崩溃时的降级通知：上层应立即关闭屏幕 producer
    void SetOnBroken(std::function<void()> cb) { onBroken_ = std::move(cb); }

    bool Start(const ScreenTarget& target, int fps, webrtc::scoped_refptr<LocalVideoSource> source);
    bool Start(int monitorIndex, int fps, webrtc::scoped_refptr<LocalVideoSource> source) {
        return Start(ScreenTarget{ScreenTarget::Kind::Monitor, monitorIndex, nullptr}, fps,
                     std::move(source));
    }
    void Stop();
    bool IsRunning() const { return running_.load(); }

    // DesktopCapturer::Callback（采集线程）
    void OnCaptureResult(webrtc::DesktopCapturer::Result result,
                         std::unique_ptr<webrtc::DesktopFrame> frame) override;

private:
    void Run();

    std::unique_ptr<webrtc::DesktopCapturer> capturer_;
    webrtc::scoped_refptr<LocalVideoSource>  source_;
    std::function<void()>                    onBroken_;
    std::thread                              thread_;
    std::atomic<bool>                        running_{false};
    int                                      fps_ = 10;
};

// 枚举可共享目标：显示器 + 各应用窗口（过滤：可见/有标题/非最小化/非本进程/
// 非 cloaked/非工具窗口——防自选会议窗口造成"镜像套娃"）
std::vector<ShareTargetInfo> EnumerateShareTargets();

}  // namespace vm::media
