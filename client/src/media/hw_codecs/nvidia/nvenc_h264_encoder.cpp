#include "nvenc_h264_encoder.h"

#include "../../../util/log.h"
#include "../h264_bitstream.h"

#include <api/video/encoded_image.h>
#include <libyuv.h>
#include <modules/video_coding/include/video_error_codes.h>
#include <modules/video_coding/include/video_codec_interface.h>  // CodecSpecificInfo

namespace vm::hw {

static const char* TAG = "codec";

// 在 N 卡适配器上创建 D3D11 设备（NVENC 会话必须挂在 N 卡设备上）
Microsoft::WRL::ComPtr<ID3D11Device> NvencH264Encoder::CreateNvidiaDevice() {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return nullptr;

    static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                               D3D_FEATURE_LEVEL_10_1};
    for (UINT i = 0;; ++i) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc = {};
        adapter->GetDesc1(&desc);
        if (desc.VendorId != 0x10DE) continue;  // 只认 NVIDIA

        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        if (SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &dev,
                                        nullptr, nullptr))) {
            char name[128] = {0};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr,
                                nullptr);
            LOGT(TAG, "[编码] NVENC 使用 N 卡设备: %s", name);
            return dev;
        }
    }
    return nullptr;
}

NvencH264Encoder::~NvencH264Encoder() { Release(); }

// ---------------------------------------------------------------------------
// InitEncode：webrtc 协商成 H264 且工厂探测到 NVENC 后调用
// ---------------------------------------------------------------------------
int NvencH264Encoder::InitEncode(const webrtc::VideoCodec* codec_settings, const Settings&) {
    std::lock_guard<std::mutex> lock(mutex_);
    DestroySession();

    api_ = nv::NvEnc();
    if (!api_) {
        LOGT(TAG, "[编码] NVENC 函数表不可用（探测通过但加载失败?）");
        return WEBRTC_VIDEO_CODEC_ERROR;
    }

    width_  = codec_settings->width;
    height_ = codec_settings->height;
    fps_    = codec_settings->maxFramerate > 0 ? codec_settings->maxFramerate : 30;
    bitrateBps_ = codec_settings->startBitrate > 0
                      ? (uint32_t)codec_settings->startBitrate * 1000
                      : (uint32_t)(width_ * height_ * 0.12);
    if (bitrateBps_ < 300000) bitrateBps_ = 300000;

    if (!CreateSession(width_, height_, fps_, bitrateBps_)) {
        DestroySession();
        return WEBRTC_VIDEO_CODEC_ERROR;
    }

    running_ = true;
    LOGT(TAG, "[编码] NVENC H264 就绪: %dx%d@%dfps %.1fkbps CBR LOW_LATENCY", width_, height_,
         fps_, bitrateBps_ / 1000.0);
    return WEBRTC_VIDEO_CODEC_OK;
}

bool NvencH264Encoder::CreateSession(int w, int h, int fps, uint32_t bps) {
    // 1) N 卡 D3D11 设备 + 立即上下文
    device_ = CreateNvidiaDevice();
    if (!device_) {
        LOGT(TAG, "[编码] 未找到 NVIDIA D3D11 适配器");
        return false;
    }
    device_->GetImmediateContext(&ctx_);

    // 2) 打开编码会话（D3D11 设备类型——整条通路无需 CUDA）
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS os = {};
    os.version        = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    os.device         = device_.Get();
    os.deviceType     = NV_ENC_DEVICE_TYPE_DIRECTX;
    os.apiVersion     = NVENCAPI_VERSION;
    NVENCSTATUS st = api_->fn.nvEncOpenEncodeSessionEx(&os, &encoder_);
    if (st != NV_ENC_SUCCESS) {
        LOGT(TAG, "[编码] nvEncOpenEncodeSessionEx 失败 0x%x", st);
        return false;
    }

    // 3) NV12 输入纹理（DEFAULT 用法，UpdateSubresource 上传）
    D3D11_TEXTURE2D_DESC td   = {};
    td.Width            = w;
    td.Height           = h;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_NV12;
    td.SampleDesc       = {1, 0};
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = 0;  // 仅作编码输入，不需要绑定到管线
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex_))) {
        LOGT(TAG, "[编码] NV12 纹理创建失败");
        return false;
    }

    // 4) 注册纹理为 NVENC 输入资源（一次）
    NV_ENC_REGISTER_RESOURCE rr = {};
    rr.version            = NV_ENC_REGISTER_RESOURCE_VER;
    rr.resourceType       = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    rr.width              = w;
    rr.height             = h;
    rr.pitch              = 0;  // DIRECTX 类型由驱动自取
    rr.subResourceIndex   = 0;
    rr.resourceToRegister = tex_.Get();
    rr.bufferFormat       = NV_ENC_BUFFER_FORMAT_NV12;
    rr.bufferUsage        = NV_ENC_INPUT_IMAGE;
    st = api_->fn.nvEncRegisterResource(encoder_, &rr);
    if (st != NV_ENC_SUCCESS) {
        LOGT(TAG, "[编码] nvEncRegisterResource 失败 0x%x", st);
        return false;
    }
    registered_ = rr.registeredResource;

    // 5) 输出码流缓冲（一个，同步模式下逐帧锁定复用）
    NV_ENC_CREATE_BITSTREAM_BUFFER bb = {};
    bb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = api_->fn.nvEncCreateBitstreamBuffer(encoder_, &bb);
    if (st != NV_ENC_SUCCESS) {
        LOGT(TAG, "[编码] nvEncCreateBitstreamBuffer 失败 0x%x", st);
        return false;
    }
    bstream_ = bb.bitstreamBuffer;

    // 6) 编码器初始化参数（低延迟会议档）
    memset(&cfg_, 0, sizeof(cfg_));
    cfg_.version        = NV_ENC_CONFIG_VER;
    cfg_.profileGUID    = NV_ENC_H264_PROFILE_BASELINE_GUID;  // 与 SDP 42e01f 一致
    cfg_.gopLength      = (uint32_t)(fps * 3);                // 关键帧间隔 ≈3s
    cfg_.frameIntervalP = 1;                                  // IPP，无 B 帧（低延迟）
    cfg_.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    cfg_.rcParams.averageBitRate  = bps;
    cfg_.rcParams.vbvBufferSize   = 0;                        // 驱动默认（≈1s）
    cfg_.encodeCodecConfig.h264Config.repeatSPSPPS = 1;       // 每个 IDR 前重写 SPS/PPS
    cfg_.encodeCodecConfig.h264Config.idrPeriod    = cfg_.gopLength;

    memset(&init_, 0, sizeof(init_));
    init_.version           = NV_ENC_INITIALIZE_PARAMS_VER;
    init_.encodeGUID        = NV_ENC_CODEC_H264_GUID;
    init_.presetGUID        = NV_ENC_PRESET_P4_GUID;          // 速度/质量均衡档
    init_.encodeWidth       = w;
    init_.encodeHeight      = h;
    init_.darWidth          = w;
    init_.darHeight         = h;
    init_.frameRateNum      = fps;
    init_.frameRateDen      = 1;
    init_.enableEncodeAsync = 0;                              // 同步模式（最低实现复杂度）
    init_.enablePTD         = 1;                              // 帧类型决策交给编码器
    init_.maxEncodeWidth    = w;
    init_.maxEncodeHeight   = h;
    init_.tuningInfo        = NV_ENC_TUNING_INFO_LOW_LATENCY; // 低延迟调优（关 lookahead）
    init_.encodeConfig      = &cfg_;

    st = api_->fn.nvEncInitializeEncoder(encoder_, &init_);
    if (st != NV_ENC_SUCCESS) {
        LOGT(TAG, "[编码] nvEncInitializeEncoder 失败 0x%x", st);
        return false;
    }
    return true;
}

void NvencH264Encoder::DestroySession() {
    if (api_ && encoder_) {
        if (bstream_) {
            api_->fn.nvEncDestroyBitstreamBuffer(encoder_, bstream_);
            bstream_ = nullptr;
        }
        if (registered_) {
            api_->fn.nvEncUnregisterResource(encoder_, registered_);
            registered_ = nullptr;
        }
        api_->fn.nvEncDestroyEncoder(encoder_);  // 会话句柄失效
        encoder_ = nullptr;
    }
    tex_.Reset();
    ctx_.Reset();
    device_.Reset();
    running_ = false;
}

int32_t NvencH264Encoder::RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* callback) {
    callback_ = callback;
    return WEBRTC_VIDEO_CODEC_OK;
}

int32_t NvencH264Encoder::Release() {
    std::lock_guard<std::mutex> lock(mutex_);
    DestroySession();
    return WEBRTC_VIDEO_CODEC_OK;
}

// ---------------------------------------------------------------------------
// Encode：I420 → NV12 → D3D11 纹理 → NVENC → EncodedImage
// ---------------------------------------------------------------------------
int32_t NvencH264Encoder::Encode(const webrtc::VideoFrame& frame,
                                 const std::vector<webrtc::VideoFrameType>* frame_types) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_ || !callback_ || !api_) return WEBRTC_VIDEO_CODEC_ERROR;

    lastRtpTs_     = frame.rtp_timestamp();
    lastCaptureUs_ = frame.timestamp_us();

    // 1) I420 → NV12（libyuv SIMD；NVENC 唯一要求的输入格式，与 MF 路径同款转换）
    auto i420 = frame.video_frame_buffer()->ToI420();
    if (!i420) return WEBRTC_VIDEO_CODEC_ERROR;
    const int w = i420->width(), h = i420->height();
    if (w != (int)init_.encodeWidth || h != (int)init_.encodeHeight) {
        // webrtc 自适应降分辨率 → 重建会话
        width_ = w; height_ = h;
        DestroySession();
        if (!CreateSession(w, h, fps_, bitrateBps_)) return WEBRTC_VIDEO_CODEC_ERROR;
    }

    std::vector<uint8_t> nv12((size_t)w * h * 3 / 2);
    uint8_t* y  = nv12.data();
    uint8_t* uv = nv12.data() + (size_t)w * h;
    libyuv::I420ToNV12(i420->DataY(), i420->StrideY(), i420->DataU(), i420->StrideU(),
                       i420->DataV(), i420->StrideV(), y, w, uv, w, w, h);

    // 2) 上传 D3D11 纹理（SysMemPitch=w：NV12 的 Y 行距，UV 平面紧随 Y 平面）
    ctx_->UpdateSubresource(tex_.Get(), 0, nullptr, nv12.data(), w, 0);

    // 3) Map 输入资源（把注册的 D3D11 纹理映射为本帧编码输入）
    NV_ENC_MAP_INPUT_RESOURCE mr = {};
    mr.version           = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mr.registeredResource = registered_;
    NVENCSTATUS st = api_->fn.nvEncMapInputResource(encoder_, &mr);
    if (st != NV_ENC_SUCCESS) return WEBRTC_VIDEO_CODEC_ERROR;

    // 4) 编码（PLI/新消费者 → FORCEIDR 立即出关键帧）
    NV_ENC_PIC_PARAMS pp = {};
    pp.version         = NV_ENC_PIC_PARAMS_VER;
    pp.inputWidth      = w;
    pp.inputHeight     = h;
    pp.inputPitch      = w;
    pp.encodePicFlags  = 0;
    bool forceKey = frame_types && !frame_types->empty() &&
                    frame_types->front() == webrtc::VideoFrameType::kVideoFrameKey;
    if (forceKey) pp.encodePicFlags |= NV_ENC_PIC_FLAG_FORCEIDR;
    pp.frameIdx        = 0;
    pp.inputTimeStamp  = lastRtpTs_;  // 原样带回（LockBitstream 返回 outputTimeStamp）
    pp.inputDuration   = 1;
    pp.inputBuffer     = mr.mappedResource;
    pp.bufferFmt       = mr.mappedBufferFmt;
    pp.outputBitstream = bstream_;
    st = api_->fn.nvEncEncodePicture(encoder_, &pp);
    if (st != NV_ENC_SUCCESS) {
        api_->fn.nvEncUnmapInputResource(encoder_, mr.mappedResource);
        return WEBRTC_VIDEO_CODEC_ERROR;
    }

    // 5) 锁定码流（同步模式下 Encode 完成即可锁）
    NV_ENC_LOCK_BITSTREAM lb = {};
    lb.version         = NV_ENC_LOCK_BITSTREAM_VER;
    lb.outputBitstream = bstream_;
    st = api_->fn.nvEncLockBitstream(encoder_, &lb);
    if (st == NV_ENC_SUCCESS && lb.bitstreamSizeInBytes > 0) {
        bool key = IsKeyFrameAnnexB((const uint8_t*)lb.bitstreamBufferPtr,
                                    lb.bitstreamSizeInBytes);
        auto eb = webrtc::EncodedImageBuffer::Create(lb.bitstreamSizeInBytes);
        memcpy(eb->data(), lb.bitstreamBufferPtr, lb.bitstreamSizeInBytes);

        webrtc::EncodedImage image;
        image.SetEncodedData(eb);
        image.SetRtpTimestamp((uint32_t)lb.outputTimeStamp);
        image.SetFrameType(key ? webrtc::VideoFrameType::kVideoFrameKey
                               : webrtc::VideoFrameType::kVideoFrameDelta);
        image._encodedWidth    = (uint32_t)w;
        image._encodedHeight   = (uint32_t)h;
        image.capture_time_ms_ = lastCaptureUs_ / 1000;
 
        // 必须传 CodecSpecificInfo：RtpVideoSender 按 SDP 的 codec 选打包器（H264），
        // RtpPacketizer::Create 会 std::get<RTPVideoHeaderH264>(variant)；
        // 传 nullptr 时 RtpPayloadParams 只走 GenericToGeneric，variant 里是
        // LegacyGeneric → std::get 类型不匹配 → libc++ 断言 abort（无异常无日志）。
        webrtc::CodecSpecificInfo csi;
        csi.codecType                             = webrtc::kVideoCodecH264;
        csi.codecSpecific.H264.packetization_mode = webrtc::H264PacketizationMode::NonInterleaved;
        csi.codecSpecific.H264.temporal_idx       = webrtc::kNoTemporalIdx;
        csi.codecSpecific.H264.base_layer_sync    = false;
        csi.codecSpecific.H264.idr_frame          = key;
        csi.end_of_picture                        = true;
        callback_->OnEncodedImage(image, &csi);
    }
    api_->fn.nvEncUnlockBitstream(encoder_, bstream_);
    api_->fn.nvEncUnmapInputResource(encoder_, mr.mappedResource);
    return WEBRTC_VIDEO_CODEC_OK;
}

// 热更码率（webrtc 带宽估计 → Reconfigure，无需重建会话）
void NvencH264Encoder::SetRates(const RateControlParameters& parameters) {
    std::lock_guard<std::mutex> lock(mutex_);
    uint32_t bps = parameters.bitrate.get_sum_bps();
    if (bps == 0 || !running_) return;
    if (labs((long)bps - (long)bitrateBps_) < (long)(bitrateBps_ / 10)) return;  // <10% 忽略
    bitrateBps_ = bps;

    cfg_.rcParams.averageBitRate = bps;                 // 直接改配置副本
    NV_ENC_RECONFIGURE_PARAMS rp = {};
    rp.version            = NV_ENC_RECONFIGURE_PARAMS_VER;
    rp.reInitEncodeParams = init_;                      // 回填初始化参数
    rp.reInitEncodeParams.encodeConfig = &cfg_;        // 指向新码率的配置
    if (api_->fn.nvEncReconfigureEncoder(encoder_, &rp) != NV_ENC_SUCCESS) {
        LOGT(TAG, "[编码] NVENC 码率重配置失败（保持原码率）");
    }
}

webrtc::VideoEncoder::EncoderInfo NvencH264Encoder::GetEncoderInfo() const {
    webrtc::VideoEncoder::EncoderInfo info;
    info.implementation_name    = "NVENC-H264";
    info.is_hardware_accelerated = true;
    info.supports_native_handle = false;
    return info;
}

}  // namespace vm::hw
