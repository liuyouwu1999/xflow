// CUDA Runtime API 手写声明（AI 插帧专用子集；零 CUDA SDK 头依赖）。
//
// 为什么不用官方头：引擎必须在没有 CUDA Toolkit 的 CI（msvc/clang-cl）上原样编译；
// NVIDIA SDK 头/DLL 也一律不进仓库（红线）。本文件的声明子集与 CUDA 12 ABI 逐字
// 对齐（cuda_runtime_api.h / driver_types.h 12.9 对照过；AI 侧只用到下面这些）：
//   - 图形互操作：注册/映射 D3D11 纹理 → cudaArray 直读直写（CPU 不回读像素）
//   - 外部信号量：D3D11 fence（NT 共享句柄）↔ CUDA stream 双向握手
// 任何结构体大小不匹配会在首次调用时报 cudaErrorInvalidValue（冒烟测试兜底）。
//
// CUDA API 一律经 GetProcAddress（cudart64_12.dll），不链接导入库——与本仓库
// NvOFAPI/version.dll 的动态加载模式一致。
#pragma once

#include <windows.h>

#include <cstdint>

namespace xs::ai::cuda {

// ---- 枚举（值与 CUDA 12 driver_types.h 一致）----
enum MemcpyKind {
    kHostToDevice = 1,
    kDeviceToHost = 2,
    kDeviceToDevice = 3,
};
enum GraphicsRegisterFlags {
    kRegisterNone = 0,
    kRegisterReadOnly = 1, // 本模块对 D3D11 资源只读时的声明（提示驱动省拷贝）
};
enum GraphicsMapFlags {
    kMapNone = 0,
    kMapReadOnly = 1,
    kMapWriteDiscard = 2,
};
enum ExternalSemaphoreHandleType {
    kHandleD3D11Fence = 5, // ID3D11Fence 的 NT 共享句柄（CreateSharedHandle 产物）
};

// ---- 结构体（布局与 CUDA 12 非版型定义逐字一致，driver_types.h 12.9 对照；
// reserved 数组必须带上——传小了的参数缓冲 = 运行时读越界）----
struct ExternalSemaphoreHandleDesc {
    int32_t type; // ExternalSemaphoreHandleType
    union {
        int32_t fd;
        struct {
            void* handle;
            const void* name;
        } win32;
        const void* nvSciSyncObj;
    } handle;
    uint32_t flags;
};

struct ExternalSemaphoreSignalParams {
    struct {
        struct {
            uint64_t value;
        } fence;
        union {
            void* fence;
            uint64_t reserved;
        } nvSciSync;
        struct {
            uint64_t key;
        } keyedMutex;
        uint32_t reserved[12];
    } params;
    uint32_t flags;
    uint32_t tailReserved[16];
};

struct ExternalSemaphoreWaitParams {
    struct {
        struct {
            uint64_t value;
        } fence;
        union {
            void* fence;
            uint64_t reserved;
        } nvSciSync;
        struct {
            uint64_t key;
            uint32_t timeoutMs;
        } keyedMutex;
        uint32_t reserved[10];
    } params;
    uint32_t flags;
    uint32_t tailReserved[16];
};

// ---- 句柄类型（CUDA 侧都是不透明指针）----
using Stream = void*;
using Array = void*;
using GraphicsResource = void*;
using ExternalSemaphore = void*;

// ---- 运行时 API 函数指针表（cudart64_12.dll 导出；名字 = 官方符号名）----
struct Api {
    int32_t (*cudaSetDevice)(int32_t dev);
    int32_t (*cudaMalloc)(void** devPtr, uint64_t bytes);
    int32_t (*cudaFree)(void* devPtr);
    int32_t (*cudaMemcpyAsync)(void* dst, const void* src, uint64_t bytes, int32_t kind,
                               Stream stream);
    int32_t (*cudaMemcpy2DFromArrayAsync)(void* dst, uint64_t dpitch, Array src,
                                          uint64_t wOffset, uint64_t hOffset,
                                          uint64_t width, uint64_t height, int32_t kind,
                                          Stream stream);
    int32_t (*cudaMemcpy2DToArrayAsync)(Array dst, uint64_t wOffset, uint64_t hOffset,
                                        const void* src, uint64_t spitch, uint64_t width,
                                        uint64_t height, int32_t kind, Stream stream);
    int32_t (*cudaStreamCreateWithFlags)(Stream* stream, uint32_t flags, uint32_t priority);
    int32_t (*cudaStreamSynchronize)(Stream stream);
    int32_t (*cudaStreamDestroy)(Stream stream);
    int32_t (*cudaGraphicsD3D11RegisterResource)(GraphicsResource* resource,
                                                 void* d3dResource, uint32_t flags);
    int32_t (*cudaGraphicsUnregisterResource)(GraphicsResource resource);
    int32_t (*cudaGraphicsResourceSetMapFlags)(GraphicsResource resource, uint32_t flags);
    int32_t (*cudaGraphicsMapResources)(int32_t count, GraphicsResource* resources,
                                        Stream stream);
    int32_t (*cudaGraphicsUnmapResources)(int32_t count, GraphicsResource* resources,
                                          Stream stream);
    int32_t (*cudaGraphicsSubResourceGetMappedArray)(Array* array, GraphicsResource resource,
                                                     uint32_t arrayIndex, uint32_t mipLevel);
    int32_t (*cudaImportExternalSemaphore)(ExternalSemaphore* sem, const ExternalSemaphoreHandleDesc* desc);
    int32_t (*cudaDestroyExternalSemaphore)(ExternalSemaphore sem);
    int32_t (*cudaSignalExternalSemaphoresAsync)(const ExternalSemaphore* sems,
                                                 const ExternalSemaphoreSignalParams* params,
                                                 int32_t numSems, Stream stream);
    int32_t (*cudaWaitExternalSemaphoresAsync)(const ExternalSemaphore* sems,
                                               const ExternalSemaphoreWaitParams* params,
                                               int32_t numSems, Stream stream);
    int32_t (*cudaGetLastError)();
    int32_t (*cudaPeekAtLastError)();
};

// 从 dir 目录加载 cudart64_12.dll 并解析全部符号（LOAD_WITH_ALTERED_SEARCH_PATH：
// nvinfer_11.dll 的运行时内部查找也会落到这个目录）。失败返回 nullptr，reason 给原因。
inline const Api* load(const wchar_t* dir, std::string* reason = nullptr)
{
    std::wstring dllPath = std::wstring(dir) + L"\\cudart64_12.dll";
    HMODULE crt = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!crt) {
        if (reason) *reason = "LoadLibrary(cudart64_12.dll) failed gle=" + std::to_string(GetLastError());
        return nullptr;
    }
    static Api api;
    static bool ok = false;
    if (!ok) {
#define XS_SYM(field, name)                                                                        \
    *reinterpret_cast<void**>(&api.field) = reinterpret_cast<void*>(GetProcAddress(crt, name));    \
    if (!api.field) {                                                                              \
        if (reason) *reason = std::string("missing export: ") + name;                              \
        return nullptr;                                                                            \
    }
        XS_SYM(cudaSetDevice, "cudaSetDevice")
        XS_SYM(cudaMalloc, "cudaMalloc")
        XS_SYM(cudaFree, "cudaFree")
        XS_SYM(cudaMemcpyAsync, "cudaMemcpyAsync")
        XS_SYM(cudaMemcpy2DFromArrayAsync, "cudaMemcpy2DFromArrayAsync")
        XS_SYM(cudaMemcpy2DToArrayAsync, "cudaMemcpy2DToArrayAsync")
        XS_SYM(cudaStreamCreateWithFlags, "cudaStreamCreateWithFlags")
        XS_SYM(cudaStreamSynchronize, "cudaStreamSynchronize")
        XS_SYM(cudaStreamDestroy, "cudaStreamDestroy")
        XS_SYM(cudaGraphicsD3D11RegisterResource, "cudaGraphicsD3D11RegisterResource")
        XS_SYM(cudaGraphicsUnregisterResource, "cudaGraphicsUnregisterResource")
        XS_SYM(cudaGraphicsResourceSetMapFlags, "cudaGraphicsResourceSetMapFlags")
        XS_SYM(cudaGraphicsMapResources, "cudaGraphicsMapResources")
        XS_SYM(cudaGraphicsUnmapResources, "cudaGraphicsUnmapResources")
        XS_SYM(cudaGraphicsSubResourceGetMappedArray, "cudaGraphicsSubResourceGetMappedArray")
        XS_SYM(cudaImportExternalSemaphore, "cudaImportExternalSemaphore")
        XS_SYM(cudaDestroyExternalSemaphore, "cudaDestroyExternalSemaphore")
        XS_SYM(cudaSignalExternalSemaphoresAsync, "cudaSignalExternalSemaphoresAsync")
        XS_SYM(cudaWaitExternalSemaphoresAsync, "cudaWaitExternalSemaphoresAsync")
        XS_SYM(cudaGetLastError, "cudaGetLastError")
        XS_SYM(cudaPeekAtLastError, "cudaPeekAtLastError")
#undef XS_SYM
        ok = true;
    }
    return &api;
}

// cudaError_t 值 = 成功 0（错误码只记数不打断：AI 侧失败即整段回退现有着色器）。
// 布局（非版型，官方头逐字对照）：HandleDesc = 32；Signal/WaitParams = params(72)
// + flags(4) + reserved[16](64) → 对齐 8 = 144。
static_assert(sizeof(ExternalSemaphoreHandleDesc) == 32, "CUDA 12 ABI: handle desc");
static_assert(sizeof(ExternalSemaphoreSignalParams) == 144, "CUDA 12 ABI: signal params");
static_assert(sizeof(ExternalSemaphoreWaitParams) == 144, "CUDA 12 ABI: wait params");

} // namespace xs::ai::cuda
