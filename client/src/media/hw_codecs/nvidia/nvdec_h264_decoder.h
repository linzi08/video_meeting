// =============================================================================
// NVIDIA NVDEC H.264 硬件解码器（webrtc::VideoDecoder 实现，m140 签名）
//
//【本类只在探测到 NVIDIA GPU + cuvid/nvcuda 可用时创建——见工厂优先级链】
//   解码优先级：NVIDIA NVDEC 直连(本类) > MF 硬件→微软软解 MFT > 内建软解
//
// 数据通路（零延迟显示）：
//   AnnexB 码流 → cuvid parser（ulMaxDisplayDelay=0：解出即显示，不重排缓冲）
//   → 回调内 cuvidMapVideoFrame（CUDA 设备内存）→ cuMemcpyDtoH（一次总线拷贝）
//   → NV12Buffer → 渲染器 NV12 纹理直通路径（零 CPU 转换）
//
// 线程模型：parser 回调与 cuvidParseVideoData 同线程（webrtc 解码线程）；
//   每帧 push/pop CUDA context，不绑定任何线程假设。
// =============================================================================
#pragma once

#include <api/video/video_frame.h>
#include <api/video_codecs/video_decoder.h>

#include <mutex>
#include <string>
#include <vector>

#include "nv_loader.h"

namespace vm::hw {

class NvdecH264Decoder : public webrtc::VideoDecoder {
public:
    NvdecH264Decoder() = default;
    ~NvdecH264Decoder() override;

    bool    Configure(const Settings& settings) override;
    int32_t Decode(const webrtc::EncodedImage& input_image, bool missing_frames,
                   int64_t render_time_ms) override;
    int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* callback) override;
    int32_t Release() override;
    const char* ImplementationName() const override { return "NVDEC-H264"; }

private:
    // cuvid parser 三个回调（静态跳板 → 成员函数）
    static int CUDAAPI SeqProc(void* ud, CUVIDEOFORMAT* fmt);
    static int CUDAAPI DecProc(void* ud, CUVIDPICPARAMS* pic);
    static int CUDAAPI DispProc(void* ud, CUVIDPARSERDISPINFO* disp);

    int  OnVideoSequence(const CUVIDEOFORMAT* fmt);       // 建/重建解码器
    int  OnPictureDecode(CUVIDPICPARAMS* pic);            // 送解码
    int  OnPictureDisplay(const CUVIDPARSERDISPINFO* d);  // 取帧 → NV12Buffer → 回调

    bool CreateDecoderFor(const CUVIDEOFORMAT* fmt);

    const nv::CuvidApi*   api_ = nullptr;   // nvcuvid 函数表（单例，不拥有）
    const nv::CudaDrvApi* drv_ = nullptr;   // nvcuda 函数表（单例，不拥有）

    CUcontext      cudaCtx_  = nullptr;     // 自建 CUDA 上下文（设备 0）
    CUvideoctxlock ctxLock_  = nullptr;     // cuvid 上下文锁（官方样例要求传给解码器）
    CUvideoparser  parser_   = nullptr;
    CUvideodecoder decoder_  = nullptr;

    webrtc::DecodedImageCallback* callback_ = nullptr;

    int  width_ = 0, height_ = 0;   // 输出尺寸（display_area，1080p 为 1920x1080）
    int  codedHeight_ = 0;          // 解码表面高度（16 对齐，1080p 为 1088，UV 平面起点用）
    bool running_ = false;
    std::mutex mutex_;
    int         decFrames_ = 0;  // 已输出帧计数（探针）
};

}  // namespace vm::hw
