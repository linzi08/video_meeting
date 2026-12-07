#include "nvdec_h264_decoder.h"

#include "../../../util/log.h"

#include <api/video/nv12_buffer.h>
#include <modules/video_coding/include/video_error_codes.h>

#include <algorithm>

namespace vm::hw {

static const char* TAG = "codec";

// ---------------------------------------------------------------------------
// cuvid parser 静态回调跳板 → 成员函数（pUserData = this）
// ---------------------------------------------------------------------------
int CUDAAPI NvdecH264Decoder::SeqProc(void* ud, CUVIDEOFORMAT* fmt) {
    return static_cast<NvdecH264Decoder*>(ud)->OnVideoSequence(fmt);
}
int CUDAAPI NvdecH264Decoder::DecProc(void* ud, CUVIDPICPARAMS* pic) {
    return static_cast<NvdecH264Decoder*>(ud)->OnPictureDecode(pic);
}
int CUDAAPI NvdecH264Decoder::DispProc(void* ud, CUVIDPARSERDISPINFO* disp) {
    return static_cast<NvdecH264Decoder*>(ud)->OnPictureDisplay(disp);
}

NvdecH264Decoder::~NvdecH264Decoder() { Release(); }

// ---------------------------------------------------------------------------
// Configure：加载函数表 → CUDA 上下文 → parser（零延迟显示）
// ---------------------------------------------------------------------------
bool NvdecH264Decoder::Configure(const Settings&) {
    std::lock_guard<std::mutex> lock(mutex_);
    Release();

    api_ = nv::Cuvid();
    drv_ = nv::Cuda();
    if (!api_ || !drv_) {
        LOGT(TAG, "[解码] NVDEC 函数表不可用（探测通过但加载失败?）");
        return false;
    }

    // CUDA：init + 设备0 + 自建上下文（Release 时销毁）
    if (drv_->init(0) != CUDA_SUCCESS) {
        LOGT(TAG, "[解码] cuInit 失败");
        return false;
    }
    int count = 0;
    drv_->deviceGetCount(&count);
    if (count <= 0) {
        LOGT(TAG, "[解码] 无 CUDA 设备");
        return false;
    }
    CUdevice dev = 0;
    drv_->deviceGet(&dev, 0);
    if (drv_->ctxCreate(&cudaCtx_, 0, dev) != CUDA_SUCCESS) {
        LOGT(TAG, "[解码] cuCtxCreate 失败");
        return false;
    }
    // cuvid 上下文锁：官方 NvDecoder 样例创建解码器时必传（null 会创建失败）
    if (api_->ctxLockCreate &&
        api_->ctxLockCreate(&ctxLock_, cudaCtx_) != CUDA_SUCCESS) {
        LOGT(TAG, "[解码] cuvidCtxLockCreate 失败");
        Release();
        return false;
    }

    // parser：H264 + 零显示延迟（ulMaxDisplayDelay=0 → 解出即回调，不攒重排）
    CUVIDPARSERPARAMS pp = {};
    pp.CodecType              = cudaVideoCodec_H264;
    pp.ulMaxNumDecodeSurfaces = 4;       // 序列回调返回同值（保持一致）
    pp.ulClockRate            = 1000000; // 时间戳单位 1µs（默认 10MHz 换算省一步）
    pp.ulMaxDisplayDelay      = 0;       // 【低延迟关键】0=无延迟显示
    pp.pUserData              = this;
    pp.pfnSequenceCallback    = &NvdecH264Decoder::SeqProc;
    pp.pfnDecodePicture       = &NvdecH264Decoder::DecProc;
    pp.pfnDisplayPicture      = &NvdecH264Decoder::DispProc;
    // cuvid 解析器/解码器内部资源绑定"当前 CUDA 上下文"——创建前必须 push
    if (drv_->ctxPush(cudaCtx_) != CUDA_SUCCESS) {
        LOGT(TAG, "[解码] createParser 前 ctxPush 失败");
        Release();
        return false;
    }
    CUresult pr = api_->createParser(&parser_, &pp);
    drv_->ctxPop(nullptr);
    if (pr != CUDA_SUCCESS) {
        LOGT(TAG, "[解码] cuvidCreateVideoParser 失败 0x%x", pr);
        Release();
        return false;
    }

    running_ = true;
    LOGT(TAG, "[解码] NVDEC 就绪 (cuvid parser, 显示延迟=0)");
    return true;
}

// ---------------------------------------------------------------------------
// 序列回调：SPS 变化（首帧/切分辨率）→ 建/重建解码器
// 返回值：解码表面数（>1 会覆盖 parser 的 dpb 提示）
// ---------------------------------------------------------------------------
int NvdecH264Decoder::OnVideoSequence(const CUVIDEOFORMAT* fmt) {
    {
        static int seqN = 0;
        if (seqN++ < 3)
            LOGT(TAG, "[探针-序列] 回调触发 coded=%lux%lu minSurf=%lu",
                 fmt ? (unsigned long)fmt->coded_width : 0,
                 fmt ? (unsigned long)fmt->coded_height : 0,
                 fmt ? (unsigned long)fmt->min_num_decode_surfaces : 0);
    }
    if (!fmt || !running_) return 0;
    if (!CreateDecoderFor(fmt)) return 0;
    // 表面数取驱动建议值：固定 4 在多参考帧流(max_num_ref_frames>4)上会导致
    // cuvidDecodePicture 失败 → 一帧都解不出（远端黑屏）
    return std::max((int)fmt->min_num_decode_surfaces, 4);
}

bool NvdecH264Decoder::CreateDecoderFor(const CUVIDEOFORMAT* fmt) {
    // 输出尺寸取显示区域：1080p 的 coded_height=1088（16 对齐），直接输出会多出 8 行
    const uint32_t dispW = fmt->display_area.right > fmt->display_area.left
                               ? fmt->display_area.right - fmt->display_area.left : 0;
    const uint32_t dispH = fmt->display_area.bottom > fmt->display_area.top
                               ? fmt->display_area.bottom - fmt->display_area.top : 0;
    const uint32_t outW = dispW ? dispW : fmt->coded_width;
    const uint32_t outH = dispH ? dispH : fmt->coded_height;
 
    // 必须比较输出尺寸：比 coded 会因 1088≠1080 每帧重建解码器
    if (decoder_ && (int)outW == width_ && (int)outH == height_) {
        return true;
    }
    if (decoder_) {
        api_->destroyDecoder(decoder_);
        decoder_ = nullptr;
    }

    CUVIDDECODECREATEINFO di = {};
    di.ulWidth             = fmt->coded_width;
    di.ulHeight            = fmt->coded_height;
    di.ulNumDecodeSurfaces = std::max((int)fmt->min_num_decode_surfaces, 4);
    di.CodecType           = cudaVideoCodec_H264;
    di.ChromaFormat        = cudaVideoChromaFormat_420;
    di.ulCreationFlags     = 0;
    di.bitDepthMinus8      = 0;  // 8bit
    di.ulIntraDecodeOnly   = 0;
    di.ulMaxWidth          = fmt->coded_width;  // 分辨率变化时由序列回调重建
    di.ulMaxHeight         = fmt->coded_height;
    di.display_area.left   = fmt->display_area.left;
    di.display_area.top    = fmt->display_area.top;
    di.display_area.right  = fmt->display_area.right;
    di.display_area.bottom = fmt->display_area.bottom;
    di.OutputFormat        = cudaVideoSurfaceFormat_NV12;  // 渲染器 NV12 直通路径
    di.DeinterlaceMode     = cudaVideoDeinterlaceMode_Adaptive;
    di.ulTargetWidth       = fmt->coded_width;
    di.ulTargetHeight      = fmt->coded_height;
    di.ulNumOutputSurfaces = 2;  // 同时 map 的输出表面数
    di.vidLock             = ctxLock_;  // 官方样例必传（null 在部分驱动上创建失败）

    CUresult cr = api_->createDecoder(&decoder_, &di);
    if (cr != CUDA_SUCCESS) {
        decoder_ = nullptr;
        LOGT(TAG, "[解码] cuvidCreateDecoder 失败 0x%x (%lux%lu)", cr, fmt->coded_width,
             fmt->coded_height);
        return false;
    }
    width_       = (int)outW;
    height_      = (int)outH;
    codedHeight_ = (int)fmt->coded_height;   // 表面高度（UV 平面起点与整块长度用）
    LOGT(TAG, "[解码] NVDEC 解码器已创建 输出 %dx%d (表面 %lux%lu)", width_, height_,
         fmt->coded_width, fmt->coded_height);
    return true;
}

int NvdecH264Decoder::OnPictureDecode(CUVIDPICPARAMS* pic) {
    if (!decoder_ || !running_) return 0;
    return api_->decodePicture(decoder_, pic) == CUDA_SUCCESS ? 1 : 0;
}

// ---------------------------------------------------------------------------
// 显示回调（零延迟：解出即到这）：Map → DtoH → NV12Buffer → webrtc
// 调用线程 = 调 cuvidParseVideoData 的线程（webrtc 解码线程，上下文已 push）
// ---------------------------------------------------------------------------
int NvdecH264Decoder::OnPictureDisplay(const CUVIDPARSERDISPINFO* d) {
    if (!decoder_ || !callback_ || !running_ || width_ <= 0 || height_ <= 0) return 1;

    CUVIDPROCPARAMS vpp = {};
    vpp.progressive_frame = d->progressive_frame;
    vpp.top_field_first   = d->top_field_first;
    vpp.unpaired_field    = 0;  // 会议流均为整帧

    unsigned long long devPtr = 0;
    unsigned int       pitch  = 0;
    if (api_->mapFrame64(decoder_, d->picture_index, &devPtr, &pitch, &vpp) != CUDA_SUCCESS) {
        return 1;  // 单帧失败不影响后续
    }

    // 一次总线拷贝整块 NV12（Y: pitch*h 行，UV 紧随其后 pitch*(h/2) 行）
    const int    w           = width_, h = height_;
    // 表面按 coded 高度分配（1080p=1088）：UV 起点与整块长度必须按表面高度算，
    // 用输出高度会错位 8 行 → 画面下半部偏色/花屏
    const int    surfH       = codedHeight_ > 0 ? codedHeight_ : h;
    const size_t planeBytes  = (size_t)pitch * (surfH + surfH / 2);
    std::vector<uint8_t> raw(planeBytes);
    bool copied = drv_->memcpyDtoH(raw.data(), (CUdeviceptr)devPtr, planeBytes) == CUDA_SUCCESS;
    api_->unmapFrame64(decoder_, devPtr);
    if (!copied) return 1;

    // 紧凑化到 webrtc NV12Buffer（pitch → 紧凑行距；后续渲染零 CPU 转换直上 GPU）
    auto nv12 = webrtc::NV12Buffer::Create(w, h);
    for (int r = 0; r < h; ++r)
        memcpy(nv12->MutableDataY() + (size_t)r * nv12->StrideY(),
               raw.data() + (size_t)r * pitch, (size_t)w);
    const uint8_t* uvSrc = raw.data() + (size_t)pitch * surfH;  // UV 平面紧随 Y 平面
    for (int r = 0; r < h / 2; ++r)
        memcpy(nv12->MutableDataUV() + (size_t)r * nv12->StrideUV(),
               uvSrc + (size_t)r * pitch, (size_t)w);

    auto frame = webrtc::VideoFrame::Builder()
                     .set_video_frame_buffer(nv12)
                     .set_rtp_timestamp((uint32_t)((int64_t)d->timestamp * 90 / 1000))  // µs → 90kHz
                     .set_timestamp_us((int64_t)d->timestamp)  // ulClockRate=1MHz → 直接是 µs
                     .build();
    ++decFrames_;
    callback_->Decoded(frame);
    return 1;
}

// ---------------------------------------------------------------------------
// Decode：喂 AnnexB 码流（回调同步在本线程触发）
// ---------------------------------------------------------------------------
int32_t NvdecH264Decoder::Decode(const webrtc::EncodedImage& input_image, bool, int64_t) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_ || !parser_ || !cudaCtx_) return WEBRTC_VIDEO_CODEC_ERROR;

    const uint8_t* data = input_image.data();
    const size_t   size = input_image.size();
    if (!data || size == 0) return WEBRTC_VIDEO_CODEC_ERROR;

    // 【探针】前 5 个到达解码器的包 + 输出帧计数（定位 RTP→解码→sink 断点）
    {
        static int inN = 0;
        if (inN++ < 5)
            LOGT(TAG, "[探针-解码] 收到码流包 #%d size=%zu rtp=%u", inN, size,
                 input_image.RtpTimestamp());
        static int outN = 0;
        if (outN != decFrames_) {
            outN = decFrames_;
            if (outN % 30 == 1) LOGT(TAG, "[探针-解码] 已输出帧数=%d", outN);
        }
    }

    CUVIDSOURCEDATAPACKET pkt = {};
    pkt.flags        = CUVID_PKT_ENDOFPICTURE | CUVID_PKT_TIMESTAMP;
    pkt.payload_size = (unsigned long)size;
    pkt.payload      = data;
    // parser 的 ulClockRate=1MHz（时间戳按 µs 解释），而 RTP 是 90kHz：
    // 必须换算，否则解码帧时间戳被缩小约 11 倍（渲染节奏/帧龄统计异常）
    pkt.timestamp    = (CUvideotimestamp)((int64_t)input_image.RtpTimestamp() * 1000 / 90);

    // 上下文每帧 push/pop（不绑线程假设；开销为纳秒级）
    if (drv_->ctxPush(cudaCtx_) != CUDA_SUCCESS) return WEBRTC_VIDEO_CODEC_ERROR;
    CUresult r = api_->parseData(parser_, &pkt);
    if (r != CUDA_SUCCESS)
        LOGT(TAG, "[探针-解码] parseData 失败 0x%x (size=%zu)", r, size);
    if (size > 50000) {
        static int idrN = 0;
        if (idrN++ < 4) LOGT(TAG, "[探针-解码] IDR 大包 #%d size=%zu", idrN, size);
    }
    drv_->ctxPop(nullptr);
    if (r != CUDA_SUCCESS) return WEBRTC_VIDEO_CODEC_ERROR;
    return WEBRTC_VIDEO_CODEC_OK;
}

int32_t NvdecH264Decoder::RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* callback) {
    callback_ = callback;
    return WEBRTC_VIDEO_CODEC_OK;
}

int32_t NvdecH264Decoder::Release() {
    // 注意：本函数可能被 Configure/析构在持锁状态调用，这里不再加锁
    running_ = false;
    if (api_) {
        if (parser_) {
            api_->destroyParser(parser_);  // 先停 parser（不再触发回调）
            parser_ = nullptr;
        }
        if (decoder_) {
            api_->destroyDecoder(decoder_);
            decoder_ = nullptr;
        }
    }
    if (api_ && ctxLock_) {
        api_->ctxLockDestroy(ctxLock_);
        ctxLock_ = nullptr;
    }
    if (drv_ && cudaCtx_) {
        drv_->ctxDestroy(cudaCtx_);
        cudaCtx_ = nullptr;
    }
    width_ = height_ = 0;
    return WEBRTC_VIDEO_CODEC_OK;
}

}  // namespace vm::hw
