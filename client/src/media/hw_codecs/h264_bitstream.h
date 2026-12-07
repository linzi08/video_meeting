// =============================================================================
// H.264 Annex-B 码流小工具（MF / NVIDIA 编码器共用）
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

namespace vm::hw {

// 在 Annex-B 码流中找第一个 VCL NAL（type 1-5），判断是否 IDR（type 5）。
// 用途：编码输出回填 webrtc EncodedImage 的关键帧标记（RTP 层据此发关键帧事件）。
inline bool IsKeyFrameAnnexB(const uint8_t* p, size_t len) {
    size_t i = 0;
    while (i + 4 < len) {
        if (p[i] == 0 && p[i + 1] == 0 && (p[i + 2] == 1 || (p[i + 2] == 0 && p[i + 3] == 1))) {
            size_t  hdr   = (p[i + 2] == 1) ? 3 : 4;  // 起始码 00 00 01 / 00 00 00 01
            uint8_t ntype = 0;
            if (i + hdr < len) ntype = p[i + hdr] & 0x1F;
            if (ntype >= 1 && ntype <= 5) return ntype == 5;  // 首个 VCL NAL 定性
            i += hdr + 1;
        } else {
            ++i;
        }
    }
    return false;
}

// 返回第一个 VCL NAL（type 1-5）的偏移；找不到返回 len
// （AnnexB 中 SPS/PPS/SEI 等参数集排在 VCL 之前，前缀长度 = 该偏移）
inline size_t AnnexBFirstVclOffset(const uint8_t* p, size_t len) {
    size_t i = 0;
    while (i + 4 < len) {
        if (p[i] == 0 && p[i + 1] == 0 && (p[i + 2] == 1 || (p[i + 2] == 0 && p[i + 3] == 1))) {
            size_t hdr = (p[i + 2] == 1) ? 3 : 4;
            if (i + hdr < len) {
                uint8_t t = p[i + hdr] & 0x1F;
                if (t >= 1 && t <= 5) return i;
            }
            i += hdr;  // 跳过起始码+NAL 头，继续扫下一个起始码
        } else {
            ++i;
        }
    }
    return len;
}

// 头部第一个 NAL 是否为 SPS（type 7）——MF 编码器只在首个 IDR 前带 SPS/PPS，
// 晚入会的解码端拿不到参数集就永远无法建立序列（黑屏），需据此判断是否前插
inline bool AnnexBStartsWithSps(const uint8_t* p, size_t len) {
    size_t i = 0;
    while (i + 4 < len) {
        if (p[i] == 0 && p[i + 1] == 0 && (p[i + 2] == 1 || (p[i + 2] == 0 && p[i + 3] == 1))) {
            size_t hdr = (p[i + 2] == 1) ? 3 : 4;
            if (i + hdr < len) return (p[i + hdr] & 0x1F) == 7;
            return false;
        }
        ++i;
    }
    return false;
}

// 在 AnnexB 码流中定位指定类型的 NAL（如 SPS=7 / PPS=8）
// 找到返回 true：*startOff = 起始码起点，*endOff = 下一个起始码处（或流尾）
inline bool AnnexBFindNal(const uint8_t* p, size_t len, uint8_t want,
                          size_t* startOff, size_t* endOff) {
    size_t i = 0;
    while (i + 4 < len) {
        if (p[i] == 0 && p[i + 1] == 0 && (p[i + 2] == 1 || (p[i + 2] == 0 && p[i + 3] == 1))) {
            size_t hdr = (p[i + 2] == 1) ? 3 : 4;
            if (i + hdr >= len) return false;
            uint8_t t = p[i + hdr] & 0x1F;
            // 扫这个 NAL 的结束位置（下一个起始码或流尾；抗 emulation prevention
            // 保证 NAL 负载内不会出现 00 00 01/00 00 00 起始码序列）
            size_t j    = i + hdr;
            size_t end  = len;
            while (j + 3 < len) {
                if (p[j] == 0 && p[j + 1] == 0 &&
                    (p[j + 2] == 1 || (p[j + 2] == 0 && p[j + 3] == 1))) {
                    end = j;
                    break;
                }
                ++j;
            }
            if (t == want) {
                *startOff = i;
                *endOff   = end;
                return true;
            }
            i += hdr;  // 从 NAL 头后继续扫
        } else {
            ++i;
        }
    }
    return false;
}

}  // namespace vm::hw
