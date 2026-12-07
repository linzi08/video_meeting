// =============================================================================
// NVIDIA NVENC H.264 硬件编码器（webrtc::VideoEncoder 实现，m140 签名）
//
//【本类只在探测到 NVIDIA GPU + NVENC 驱动可用时才会被创建——见工厂优先级链】
//   编码优先级：NVIDIA NVENC 直连(本类) > MF 硬件 MFT(Intel/AMD) > 内建软编
//
// 数据通路（低延迟）：
//   I420 帧 → libyuv 转 NV12 → UpdateSubresource 上传 N 卡适配器上的 D3D11 纹理
//   → NvEncRegisterResource(DIRECTX) 一次 → 每帧 Map → NVENC(CBR + LOW_LATENCY
//   调优 + GOP≈3s + PLI→FORCEIDR) → LockBitstream → EncodedImage
//
// 会话设备：独立枚举的 NVIDIA 适配器 D3D11 设备（不用进程共享设备——共享设备
// 可能落在 Intel 核显上，NVENC 必须在 N 卡设备上开会话）。
//
// MFT 时序差异说明：NVENC 是同步 API（enableEncodeAsync=0），Encode 内
// EncodePicture→LockBitstream 一次拿帧，无事件循环。
// =============================================================================
#pragma once

#include <api/video/video_frame.h>
#include <api/video_codecs/video_encoder.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <mutex>
#include <string>
#include <vector>

#include "nv_loader.h"

namespace vm::hw {

class NvencH264Encoder : public webrtc::VideoEncoder {
public:
    NvencH264Encoder() = default;
    ~NvencH264Encoder() override;

    // —— webrtc::VideoEncoder（m140 签名，与 MFH264Encoder 完全一致）——
    int     InitEncode(const webrtc::VideoCodec* codec_settings, const Settings& settings) override;
    int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* callback) override;
    int32_t Release() override;
    int32_t Encode(const webrtc::VideoFrame&                             frame,
                   const std::vector<webrtc::VideoFrameType>* frame_types) override;
    void    SetRates(const RateControlParameters& parameters) override;
    webrtc::VideoEncoder::EncoderInfo GetEncoderInfo() const override;

private:
    bool CreateSession(int w, int h, int fps, uint32_t bps);  // 开会话+纹理+注册+码流缓冲
    void DestroySession();
    static Microsoft::WRL::ComPtr<ID3D11Device> CreateNvidiaDevice();  // 枚举 0x10DE 适配器

    const nv::NvEncApi* api_ = nullptr;          // 动态加载的函数表（单例，不拥有）

    void* encoder_ = nullptr;                    // NVENC 会话句柄
    Microsoft::WRL::ComPtr<ID3D11Device>        device_;   // N 卡专用 D3D11 设备
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>     tex_;      // NV12 输入纹理

    NV_ENC_REGISTERED_PTR registered_ = nullptr; // 注册的输入资源句柄
    NV_ENC_OUTPUT_PTR     bstream_   = nullptr;  // 输出码流缓冲

    // 重配置需要回填完整 init 参数（SetRates 热更码率）
    NV_ENC_INITIALIZE_PARAMS init_ = {};
    NV_ENC_CONFIG            cfg_  = {};

    webrtc::EncodedImageCallback* callback_ = nullptr;

    int      width_ = 0, height_ = 0, fps_ = 30;
    uint32_t bitrateBps_ = 1500000;
    uint32_t lastRtpTs_  = 0;
    int64_t lastCaptureUs_ = 0;
    bool     running_    = false;
    std::mutex mutex_;  // Encode 与 SetRates 可能来自不同 webrtc 线程
};

}  // namespace vm::hw
