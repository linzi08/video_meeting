#include "camera_capturer.h"

#include "../util/log.h"

#include <api/video/i420_buffer.h>
#include <libyuv.h>

namespace vm::media {

static const char* TAG = "camera";

// VCM 帧回调（采集线程）→ 经济模式降档 → 分发给轨道
void CameraCapturer::OnFrame(const webrtc::VideoFrame& frame) {
    if (!source_) return;

    // —— 经济模式（共享屏幕时）：30→10fps + 分辨率减半 ——
    if (economy_) {
        // 帧率节流：每 3 帧发 1 帧（30fps 摄像头 → 10fps）
        if (++econSeq_ % 3 != 1) return;
    }

    webrtc::VideoFrame out = frame;
    if (economy_) {
        auto buf = frame.video_frame_buffer();
        if (buf && buf->type() == webrtc::VideoFrameBuffer::Type::kI420) {
            int w = buf->width() / 2 & ~1, h = buf->height() / 2 & ~1;
            if (w >= 160 && h >= 120) {
                auto scaled = webrtc::I420Buffer::Create(w, h);
                const auto* src = buf->GetI420();
                libyuv::I420Scale(src->DataY(), src->StrideY(), src->DataU(), src->StrideU(),
                                  src->DataV(), src->StrideV(), buf->width(), buf->height(),
                                  scaled->MutableDataY(), scaled->StrideY(),
                                  scaled->MutableDataU(), scaled->StrideU(),
                                  scaled->MutableDataV(), scaled->StrideV(), w, h,
                                  libyuv::kFilterBox);
                out = webrtc::VideoFrame::Builder()
                          .set_video_frame_buffer(scaled)
                          .set_timestamp_us(frame.timestamp_us())
                          .set_rtp_timestamp(frame.rtp_timestamp())
                          .set_rotation(frame.rotation())
                          .build();
            }
        }
    }

    {
        static int n = 0;
        if (n++ % 90 == 0) {
            auto buf = out.video_frame_buffer();
            LOGT("camera", "[采集] 帧格式=%d 尺寸=%dx%d 经济=%d", (int)buf->type(),
                 buf->width(), buf->height(), (int)economy_);
        }
    }
    source_->Broadcast(out);
}

std::vector<std::string> CameraCapturer::EnumDevices() {
    std::vector<std::string> names;
    // m140：VideoCaptureFactory 直接在 webrtc 命名空间（无 videocapturemodule 前缀）
    std::unique_ptr<webrtc::VideoCaptureModule::DeviceInfo> info(
        webrtc::VideoCaptureFactory::CreateDeviceInfo());
    if (!info) return names;

    uint32_t n = info->NumberOfDevices();
    for (uint32_t i = 0; i < n; ++i) {
        char name[256] = {0}, guid[256] = {0};
        if (info->GetDeviceName(i, name, sizeof(name), guid, sizeof(guid)) == 0) {
            names.push_back(name);
        }
    }
    return names;
}

bool CameraCapturer::Start(int index, webrtc::scoped_refptr<LocalVideoSource> source) {
    Stop();
    source_ = source;

    std::unique_ptr<webrtc::VideoCaptureModule::DeviceInfo> info(
        webrtc::VideoCaptureFactory::CreateDeviceInfo());
    if (!info || (int)info->NumberOfDevices() <= index) {
        LOGT(TAG, "摄像头 %d 不存在（--camera 序号越界）", index);
        return false;
    }

    char name[256] = {0}, guid[256] = {0};
    info->GetDeviceName(index, name, sizeof(name), guid, sizeof(guid));

    // Create(deviceUniqueId)：DirectShow 后端按唯一 id 打开
    module_ = webrtc::VideoCaptureFactory::Create(guid);
    if (!module_) {
        LOGT(TAG, "打开摄像头失败: %s（独占被占? 同机多开请用 --pattern）", name);
        return false;
    }

    module_->RegisterCaptureDataCallback(this);

    // 请求能力：1080p@30（DirectShow 协商最接近的能力；不支持时驱动给最近档位）
    webrtc::VideoCaptureCapability cap;
    cap.width     = 1920;
    cap.height    = 1080;
    cap.maxFPS    = 30;
    cap.videoType = webrtc::VideoType::kI420;
    cap.interlaced = false;
    if (module_->StartCapture(cap) != 0) {
        LOGT(TAG, "启动采集失败: %s", name);
        Stop();
        return false;
    }

    LOGT(TAG, "摄像头采集已启动: %s (请求 1920x1080@30)", name);
    return true;
}

void CameraCapturer::Stop() {
    if (module_) {
        module_->StopCapture();
        module_->DeRegisterCaptureDataCallback();
        module_ = nullptr;
    }
    source_ = nullptr;
}

}  // namespace vm::media
