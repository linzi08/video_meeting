// =============================================================================
// 最小 CUDA 类型 shim（非官方头文件）
//
// 为什么存在：NVIDIA Video Codec SDK 的 cuviddec.h / nvcuvid.h #include <cuda.h>，
// 但它们实际只依赖 4 个类型（CUcontext / CUdeviceptr / CUstream / CUresult）。
// 本机未安装 CUDA 工具包 → 提供这个 30 行的类型 shim 满足编译，功能零损失。
//
// 注意：本文件必须位于 include 搜索路径中 SDK include 目录之前。
// 所有 CUDA 驱动函数（cuInit 等）不在此声明——由 nv_loader.h/.cpp 从
// nvcuda.dll 动态加载（见那里的函数指针类型）。
// =============================================================================
#ifndef VM_CUDA_TYPE_SHIM_H__
#define VM_CUDA_TYPE_SHIM_H__

#include <stddef.h>  // Windows 头会间接提供；这里显式包含以防万一

#ifdef __cplusplus
extern "C" {
#endif

// CUDA 调用约定（与官方 cuda.h 一致）
#ifndef CUDAAPI
#define CUDAAPI __stdcall
#endif

// —— cuvid 头文件用到的全部类型（手写，无依赖）——
typedef int CUdevice;                          // 设备句柄（官方即 int）
typedef struct CUctx_st* CUcontext;            // 上下文（不透明指针）
typedef struct CUstream_st* CUstream;          // 流（不透明指针）
typedef unsigned long long CUdeviceptr;        // 设备内存地址

// 错误码（只列我们检查的值；编号与官方 cuda.h 完全一致）
typedef enum CUresult {
    CUDA_SUCCESS = 0,                          // 成功
    CUDA_ERROR_NOT_INITIALIZED = 3,
    CUDA_ERROR_INVALID_VALUE = 1,
    CUDA_ERROR_OUT_OF_MEMORY = 2,
} CUresult;

// nv_loader 动态加载的驱动函数数量之外不需要任何函数声明

#ifdef __cplusplus
}
#endif

#endif  // VM_CUDA_TYPE_SHIM_H__
