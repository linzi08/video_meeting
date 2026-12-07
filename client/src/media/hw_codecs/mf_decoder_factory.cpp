#include "mf_decoder_factory.h"

#include "../../util/log.h"
#include "mf_encoder_factory.h"  // H264SdpFormat
#include "mf_video_decoder.h"
#include "nvidia/nvdec_h264_decoder.h"  // NVIDIA NVDEC 直连（优先级 1）

namespace vm::hw {

static const char* TAG = "codec";

std::vector<webrtc::SdpVideoFormat> MFBuiltinDecoderFactory::GetSupportedFormats() const {
    // H264（NVDEC 直连 → MF 硬解 → 微软软解 MFT 三级兜底）+ 内建 VP8/VP9
    // 注：微软软解 MFT 在所有 Windows 上都存在，因此 H264 解码格式无条件提供
    std::vector<webrtc::SdpVideoFormat> formats;
    formats.push_back(H264SdpFormat());
    for (auto& f : builtin_->GetSupportedFormats()) formats.push_back(f);

    // ===== 解码优先级链（显式打日志）=====
    std::string nvDesc;
    if (nv::NvDecAvailable(&nvDesc)) {
        LOGT(TAG, "[解码] %s → 优先级: NVDEC直连 > MF硬件MFT > 微软软解MFT > 内建软解兜底",
             nvDesc.c_str());
    } else {
        LOGT(TAG, "[解码] 优先级: MF硬件MFT > 微软软解MFT > 内建软解兜底（NVDEC 不可用）");
    }
    return formats;
}

std::unique_ptr<webrtc::VideoDecoder> MFBuiltinDecoderFactory::Create(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format) {
    if (format.name == "H264") {
        bool hasNvDec = nv::NvDecAvailable();
        LOGT(TAG, "[解码] H264 解码器选择: NVDEC可用=%d", (int)hasNvDec);
        if (hasNvDec) {
            LOGT(TAG, "[解码] 创建 NVDEC 硬件 H264 解码器 (直连 SDK)");
            return std::make_unique<NvdecH264Decoder>();
        }
        
        LOGT(TAG, "[解码] 创建 MF H264 解码器 (硬件→微软软解两级)");
        return std::make_unique<MFH264Decoder>();
    }
    // VP8/VP9 内建软解
    return builtin_->Create(env, format);
}

}  // namespace vm::hw
