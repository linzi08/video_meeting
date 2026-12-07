// =============================================================================
// NVIDIA 动态加载层（NVENC / NVDEC / CUDA driver）
//
// 【为什么不链接 third_party/nvidia/lib 下的 .lib】
//   链接导入库 = exe 启动时硬依赖 NvEncodeAPI64.dll / nvcuvid.dll /
//   nvcuda.dll → 在 Intel/AMD 机器上 client.exe 直接无法启动，三厂兜底
//   架构被破坏。改为运行时 LoadLibrary 探测：N 卡机器走 NVENC/NVDEC，
//   非 N 卡优雅降级（MF → 软编），任何机器都能启动。性能无差别。
//
// 线程模型：单例 + std::call_once，首次调用加载（含失败结果缓存）。
// =============================================================================
#pragma once

#include <windows.h>

#include <nvEncodeAPI.h>  // SDK 头（third_party/nvidia/include）

#include <cuviddec.h>     // 会引入 <cuda.h>（由 cuda_shim 提供）
#include <nvcuvid.h>

#include <string>

namespace vm::hw::nv {

// ---------------------------------------------------------------------------
// NVENC：一个入口函数 NvEncodeAPICreateInstance 填充整张函数表
// ---------------------------------------------------------------------------
struct NvEncApi {
    bool                        ok  = false;
    HMODULE                     dll = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn  = {};  // version 字段在加载时填充
};
// 不可用返回 nullptr（结果缓存，不会反复 LoadLibrary）
const NvEncApi* NvEnc();

// ---------------------------------------------------------------------------
// NVDEC（cuvid）：nvcuvid.dll 逐函数导出
// ---------------------------------------------------------------------------
struct CuvidApi {
    bool ok  = false;
    HMODULE dll = nullptr;

    CUresult(CUDAAPI* createParser)(CUvideoparser*, CUVIDPARSERPARAMS*)            = nullptr;
    CUresult(CUDAAPI* parseData)(CUvideoparser, CUVIDSOURCEDATAPACKET*)           = nullptr;
    CUresult(CUDAAPI* destroyParser)(CUvideoparser)                               = nullptr;
    CUresult(CUDAAPI* createDecoder)(CUvideodecoder*, CUVIDDECODECREATEINFO*)     = nullptr;
    CUresult(CUDAAPI* destroyDecoder)(CUvideodecoder)                             = nullptr;
    CUresult(CUDAAPI* decodePicture)(CUvideodecoder, CUVIDPICPARAMS*)             = nullptr;
    // 64 位变体：devPtr 用 unsigned long long，避免 32 位截断
    CUresult(CUDAAPI* mapFrame64)(CUvideodecoder, int, unsigned long long*, unsigned int*,
                                  CUVIDPROCPARAMS*)                               = nullptr;
    CUresult(CUDAAPI* unmapFrame64)(CUvideodecoder, unsigned long long)           = nullptr;
    CUresult(CUDAAPI* getDecoderCaps)(CUVIDDECODECAPS*)                           = nullptr;
    CUresult(CUDAAPI* ctxLockCreate)(CUvideoctxlock*, CUcontext)                  = nullptr;
    CUresult(CUDAAPI* ctxLockDestroy)(CUvideoctxlock)                             = nullptr;
};
const CuvidApi* Cuvid();

// ---------------------------------------------------------------------------
// CUDA 驱动 API（nvcuda.dll）：解码路径需要的最小函数集（v2 后缀做回退）
// ---------------------------------------------------------------------------
struct CudaDrvApi {
    bool ok  = false;
    HMODULE dll = nullptr;

    CUresult(CUDAAPI* init)(unsigned int)                    = nullptr;  // cuInit
    CUresult(CUDAAPI* deviceGetCount)(int*)                  = nullptr;
    CUresult(CUDAAPI* deviceGet)(CUdevice*, int)             = nullptr;
    CUresult(CUDAAPI* ctxCreate)(CUcontext*, unsigned int, CUdevice)   = nullptr;
    CUresult(CUDAAPI* ctxDestroy)(CUcontext)                 = nullptr;
    CUresult(CUDAAPI* ctxPush)(CUcontext)                    = nullptr;  // 每帧 push/pop，不绑线程
    CUresult(CUDAAPI* ctxPop)(CUcontext*)                    = nullptr;
    CUresult(CUDAAPI* memcpyDtoH)(void*, CUdeviceptr, size_t)          = nullptr;
};
const CudaDrvApi* Cuda();

// ---------------------------------------------------------------------------
// 工厂探测（决定优先级链走向；轻量：不建会话，只验 DLL + 函数表 + N 卡适配器）
// ---------------------------------------------------------------------------
bool NvEncodeAvailable(std::string* desc = nullptr);  // nvEncodeAPI64.dll + 函数表 + NVIDIA 适配器
bool NvDecAvailable(std::string* desc = nullptr);     // nvcuvid.dll + nvcuda.dll + NVIDIA 适配器
                                                      //   + 【真建一次解码器】（部分 OEM 驱动缺
                                                      //   PTX JIT 组件，DLL 在但 cuvidCreateDecoder
                                                      //   返回 0x321 JIT_COMPILER_NOT_FOUND）

// 枚举 DXGI 找 NVIDIA 适配器（VendorId=0x10DE）；找不到返回 false
bool HasNvidiaGpu(std::string* name = nullptr);

}  // namespace vm::hw::nv
