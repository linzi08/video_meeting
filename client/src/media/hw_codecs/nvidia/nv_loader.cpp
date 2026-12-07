#include "nv_loader.h"

#include "../../../util/log.h"

#include <dxgi1_2.h>
#include <mutex>
#include <wrl/client.h>

namespace vm::hw::nv {

static const char* TAG = "nvidia";

// ---------------------------------------------------------------------------
// 通用：LoadLibrary + GetProcAddress（找不到返回 nullptr）
// ---------------------------------------------------------------------------
static FARPROC Proc(HMODULE dll, const char* name) {
    return GetProcAddress(dll, name);
}

// CUDA 驱动函数有 _v2 后缀导出（cuCtxCreate_v2 等），逐个回退尝试
static FARPROC Proc2(HMODULE dll, const char* name, const char* alt) {
    FARPROC p = GetProcAddress(dll, name);
    return p ? p : GetProcAddress(dll, alt);
}

// ---------------------------------------------------------------------------
// NVENC 单例
// ---------------------------------------------------------------------------
static NvEncApi  g_nvenc;
static std::once_flag g_nvencOnce;

static void LoadNvEnc() {
    g_nvenc.dll = LoadLibraryA("nvEncodeAPI64.dll");  // NVIDIA 驱动随系统安装
    if (!g_nvenc.dll) {
        return;  // 无 N 卡/驱动未装 NVENC → 保持 ok=false（兜底链生效）
    }

    // 入口一：NvEncodeAPICreateInstance —— 填充整张函数表
    using PFN_CreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
    auto createInstance = (PFN_CreateInstance)Proc(g_nvenc.dll, "NvEncodeAPICreateInstance");
    if (!createInstance) return;

    g_nvenc.fn = {};
    g_nvenc.fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (createInstance(&g_nvenc.fn) != NV_ENC_SUCCESS) {
        g_nvenc.fn = {};
        return;
    }

    g_nvenc.ok = true;
    LOGT(TAG, "NVENC 已加载 (nvEncodeAPI64.dll, SDK %d.%d)", NVENCAPI_MAJOR_VERSION,
         NVENCAPI_MINOR_VERSION);
}

const NvEncApi* NvEnc() {
    std::call_once(g_nvencOnce, LoadNvEnc);
    return g_nvenc.ok ? &g_nvenc : nullptr;
}

// ---------------------------------------------------------------------------
// NVDEC（cuvid）单例
// ---------------------------------------------------------------------------
static CuvidApi   g_cuvid;
static std::once_flag g_cuvidOnce;

static void LoadCuvid() {
    g_cuvid.dll = LoadLibraryA("nvcuvid.dll");
    if (!g_cuvid.dll) return;

    // 逐函数取地址（字段类型即头文件中声明的函数指针类型）
    #define VM_PROC(field, name) \
        g_cuvid.field = reinterpret_cast<decltype(g_cuvid.field)>(Proc(g_cuvid.dll, name))
    VM_PROC(createParser,   "cuvidCreateVideoParser");
    VM_PROC(parseData,      "cuvidParseVideoData");
    VM_PROC(destroyParser,  "cuvidDestroyVideoParser");
    VM_PROC(createDecoder,  "cuvidCreateDecoder");
    VM_PROC(destroyDecoder, "cuvidDestroyDecoder");
    VM_PROC(decodePicture,  "cuvidDecodePicture");
    VM_PROC(mapFrame64,     "cuvidMapVideoFrame64");
    VM_PROC(unmapFrame64,   "cuvidUnmapVideoFrame64");
    VM_PROC(getDecoderCaps, "cuvidGetDecoderCaps");
    VM_PROC(ctxLockCreate,  "cuvidCtxLockCreate");
    VM_PROC(ctxLockDestroy, "cuvidCtxLockDestroy");
    #undef VM_PROC

    g_cuvid.ok = g_cuvid.createParser && g_cuvid.parseData && g_cuvid.destroyParser &&
                 g_cuvid.createDecoder && g_cuvid.destroyDecoder && g_cuvid.decodePicture &&
                 g_cuvid.mapFrame64 && g_cuvid.unmapFrame64;
    if (g_cuvid.ok) LOGT(TAG, "NVDEC 已加载 (nvcuvid.dll)");
}

const CuvidApi* Cuvid() {
    std::call_once(g_cuvidOnce, LoadCuvid);
    return g_cuvid.ok ? &g_cuvid : nullptr;
}

// ---------------------------------------------------------------------------
// CUDA 驱动单例
// ---------------------------------------------------------------------------
static CudaDrvApi g_cuda;
static std::once_flag g_cudaOnce;

static void LoadCuda() {
    g_cuda.dll = LoadLibraryA("nvcuda.dll");
    if (!g_cuda.dll) return;

    #define VM_PROC(field, name, alt) \
        g_cuda.field = reinterpret_cast<decltype(g_cuda.field)>(Proc2(g_cuda.dll, name, alt))
    VM_PROC(init,            "cuInit",            "cuInit");
    VM_PROC(deviceGetCount,  "cuDeviceGetCount",  "cuDeviceGetCount");
    VM_PROC(deviceGet,       "cuDeviceGet",       "cuDeviceGet");
    VM_PROC(ctxCreate,       "cuCtxCreate_v2",    "cuCtxCreate");
    VM_PROC(ctxDestroy,      "cuCtxDestroy_v2",   "cuCtxDestroy");
    VM_PROC(ctxPush,         "cuCtxPushCurrent_v2", "cuCtxPushCurrent");
    VM_PROC(ctxPop,          "cuCtxPopCurrent_v2",  "cuCtxPopCurrent");
    VM_PROC(memcpyDtoH,      "cuMemcpyDtoH",      "cuMemcpyDtoH_v2");
    #undef VM_PROC

    g_cuda.ok = g_cuda.init && g_cuda.ctxCreate && g_cuda.ctxPush && g_cuda.ctxPop &&
                g_cuda.memcpyDtoH && g_cuda.deviceGet;
    if (g_cuda.ok) LOGT(TAG, "CUDA driver 已加载 (nvcuda.dll)");
}

const CudaDrvApi* Cuda() {
    std::call_once(g_cudaOnce, LoadCuda);
    return g_cuda.ok ? &g_cuda : nullptr;
}

// ---------------------------------------------------------------------------
// GPU 探测
// ---------------------------------------------------------------------------
bool HasNvidiaGpu(std::string* name) {
    // 优先看 NVENC 驱动库是否可用（比 DXGI 更贴近"能否真的硬编解"）
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

    for (UINT i = 0;; ++i) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc = {};
        adapter->GetDesc1(&desc);
        if (desc.VendorId == 0x10DE) {  // NVIDIA
            if (name) {
                char buf[128] = {0};
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, buf, sizeof(buf), nullptr,
                                    nullptr);
                *name = buf;
            }
            return true;
        }
    }
    return false;
}

bool NvEncodeAvailable(std::string* desc) {
    if (!NvEnc()) return false;
    std::string gpu;
    if (!HasNvidiaGpu(&gpu)) return false;
    if (desc) *desc = "NVIDIA NVENC 直连 (" + gpu + ")";
    return true;
}

// 真建一次 1280x720 H264 解码器再销毁——比"DLL 存在"可靠得多：
// 部分 OEM 驱动缺 PTX JIT 组件，cuvidCreateDecoder 返回 0x321 (JIT_COMPILER_NOT_FOUND)
bool NvDecProbeDecoder() {
    const CuvidApi*   cu = Cuvid();
    const CudaDrvApi* ca = Cuda();
    if (!cu || !ca || !cu->ctxLockCreate || !cu->createDecoder || !cu->destroyDecoder) {
        LOGT(TAG, "NVDEC 探测: API 函数表缺失 (cu=%p ca=%p)", (void*)cu, (void*)ca);
        return false;
    }
    CUresult r = ca->init(0);
    if (r != CUDA_SUCCESS) {
        LOGT(TAG, "NVDEC 探测: cuInit 失败 0x%x", (unsigned)r);
        return false;
    }

    int devCount = 0;
    CUdevice dev = 0;
    if (ca->deviceGetCount && ca->deviceGet && ca->deviceGetCount(&devCount) == CUDA_SUCCESS &&
        devCount > 0 && ca->deviceGet(&dev, 0) == CUDA_SUCCESS) {
        LOGT(TAG, "NVDEC 探测: CUDA 设备数=%d (使用设备 0)", devCount);
    }

    CUcontext ctx = nullptr;
    r = ca->ctxCreate(&ctx, 0, dev);
    if (r != CUDA_SUCCESS) {
        LOGT(TAG, "NVDEC 探测: ctxCreate 失败 0x%x", (unsigned)r);
        return false;
    }

    bool ok = false;
    if (ca->ctxPush(ctx) == CUDA_SUCCESS) {
        CUvideoctxlock lock = nullptr;
        r = cu->ctxLockCreate(&lock, ctx);
        if (r != CUDA_SUCCESS) {
            LOGT(TAG, "NVDEC 探测: ctxLockCreate 失败 0x%x", (unsigned)r);
        } else {
            CUVIDDECODECREATEINFO di = {};
            di.ulWidth             = 1280;
            di.ulHeight            = 720;
            di.ulNumDecodeSurfaces = 4;
            di.CodecType           = cudaVideoCodec_H264;
            di.ChromaFormat        = cudaVideoChromaFormat_420;
            di.OutputFormat        = cudaVideoSurfaceFormat_NV12;
            di.ulTargetWidth       = 1280;
            di.ulTargetHeight      = 720;
            di.ulNumOutputSurfaces = 2;
            di.vidLock             = lock;
            CUvideodecoder dec    = nullptr;
            r = cu->createDecoder(&dec, &di);
            if (r == CUDA_SUCCESS) {
                ok = true;
                cu->destroyDecoder(dec);
            } else {
                LOGT(TAG, "NVDEC 探测: cuvidCreateDecoder 失败 0x%x (H264 1280x720)",
                     (unsigned)r);
            }
            cu->ctxLockDestroy(lock);
        }
        ca->ctxPop(nullptr);
    } else {
        LOGT(TAG, "NVDEC 探测: ctxPush 失败");
    }
    ca->ctxDestroy(ctx);
    return ok;
}

bool NvDecAvailable(std::string* desc) {
    if (!Cuvid() || !Cuda()) return false;
    std::string gpu;
    if (!HasNvidiaGpu(&gpu)) return false;
    if (!NvDecProbeDecoder()) {
        LOGT(TAG, "NVDEC 解码器探测创建失败（驱动缺 PTX JIT？）→ 回退 MF 解码");
        return false;
    }
    if (desc) *desc = "NVIDIA NVDEC 直连 (" + gpu + ")";
    return true;
}

}  // namespace vm::hw::nv
