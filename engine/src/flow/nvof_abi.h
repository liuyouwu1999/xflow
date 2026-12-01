// NVOFA（NVIDIA 光流加速器）D3D12 最小自声明 ABI（M2b.1，设计附录 C）。
//
// 权威来源：NVIDIA Optical Flow SDK 5.0 公开头（nvOpticalFlowCommon.h /
// nvOpticalFlowD3D12.h，本机 xs-inspect 参考目录逐字段核对；SDK 本体不入库——红线）。
// 接口身份信息（枚举值/结构布局/函数表顺序）照录；实现代码零复制。
// 运行时加载用户驱动自带的 nvofapi64.dll（System32），本仓库不分发任何 NVIDIA 二进制。
#pragma once

#include <windows.h> // 平台宏由 common/platform.h 强制包含
#include <d3d12.h>

#include <cstdint>

namespace xs::nvof {

// ---- 基础句柄（不透明指针）----
struct NvOFHandle_st;
struct NvOFGPUBufferHandle_st;
struct NvOFPrivDataHandle_st;
using NvOFHandle = NvOFHandle_st*;
using NvOFGPUBufferHandle = NvOFGPUBufferHandle_st*;
using NvOFPrivDataHandle = NvOFPrivDataHandle_st*;

using NvOFBool = int32_t; // NV_OF_BOOL

// ---- NV_OF_STATUS（common.h 顺序；SUCCESS=0，后续按枚举序）----
enum Status : int32_t {
    kSuccess = 0,
    kError = 1, // NV_OF_ERROR
};

// ---- 枚举（值照录）----
enum Mode : int32_t {
    kModeUndefined = 0,
    kModeOpticalFlow = 1,
    kModeStereoDisparity = 2,
};

enum PerfLevel : int32_t {
    kPerfLevelUndefined = 0,
    kPerfLevelSlow = 5,   // 最低性能/最好质量
    kPerfLevelMedium = 10, // 设计采用（§6.6）
    kPerfLevelFast = 20,
};

enum OutputVectorGridSize : int32_t {
    kGridUndefined = 0,
    kGrid1 = 1,
    kGrid2 = 2,
    kGrid4 = 4,
};

enum BufferFormat : int32_t {
    kBufFormatUndefined = 0,
    kBufFormatGrayscale8 = 1,
    kBufFormatNv12 = 2,
    kBufFormatAbgr8 = 3, // 输入帧格式（我们的帧槽纹理 BGRA8 对应此格式）
    kBufFormatShort = 4,
    kBufFormatShort2 = 5, // 光流矢量输出格式
    kBufFormatUint = 6,   // 旧版 32 位 cost
};

enum BufferUsage : int32_t {
    kUsageUndefined = 0,
    kUsageInput = 1,
    kUsageOutput = 2,
};

enum PredDirection : int32_t {
    kPredForward = 0,
    kPredBackward = 1,
    kPredBoth = 2, // 设计：前后双向光流（§6.6 NV_OF_PRED_DIRECTION_BOTH）
};

enum StereoDisparityRange : int32_t {
    kDisparityUndefined = 0,
    kDisparity128 = 128,
    kDisparity256 = 256,
};

// NV_OF_CAPS（偏移照录：按枚举序 0..N）
enum Caps : int32_t {
    kCapsSupportedOutputGridSizes = 0,
    kCapsSupportedHintGridSizes = 1,
    kCapsSupportHintWithOfMode = 2,
    kCapsSupportHintWithStMode = 3,
    kCapsWidthMin = 4,
    kCapsHeightMin = 5,
    kCapsWidthMax = 6,
    kCapsHeightMax = 7,
    kCapsSupportRoi = 8,
    kCapsSupportRoiMaxNum = 9,
    kCapsSupportStereo = 10,
    kCapsSupportMax = 11,
};

// ---- 结构（字段与顺序照录）----

// NV_OF_FENCE_POINT（D3D12 头）
struct FencePoint {
    ID3D12Fence* fence;
    uint64_t value;
};

// NV_OF_ROI_RECT（4×uint32，照录占位——M3 判据暂不用 ROI）
struct RoiRect {
    uint32_t x, y, width, height;
};

// NV_OF_INIT_PARAMS
struct InitParams {
    uint32_t width;
    uint32_t height;
    OutputVectorGridSize outGridSize;
    OutputVectorGridSize hintGridSize; // 枚举共享值域（1/2/4/8）
    Mode mode;
    PerfLevel perfLevel;
    NvOFBool enableExternalHints;
    NvOFBool enableOutputCost;
    NvOFPrivDataHandle hPrivData;   // 保留，必须 NULL
    StereoDisparityRange disparityRange;
    NvOFBool enableRoi;
    PredDirection predDirection;
    NvOFBool enableGlobalFlow;
    BufferFormat inputBufferFormat;
};

// NV_OF_REGISTER_RESOURCE_PARAMS_D3D12
struct RegisterResourceParamsD3D12 {
    ID3D12Resource* resource;
    FencePoint inputFencePoint;  // GPU 等待 fence>=value 后再动资源
    NvOFGPUBufferHandle* hOFGpuBuffer; // [out] 不透明句柄
    FencePoint outputFencePoint; // 完成后 signal
};

// NV_OF_UNREGISTER_RESOURCE_PARAMS_D3D12
struct UnregisterResourceParamsD3D12 {
    NvOFGPUBufferHandle hOFGpuBuffer;
};

// NV_OF_EXECUTE_INPUT_PARAMS_D3D12（字段/顺序/对齐照录，含 padding）
struct ExecuteInputParamsD3D12 {
    NvOFGPUBufferHandle inputFrame;      // 当前帧（OPTICALFLOW 模式）
    NvOFGPUBufferHandle referenceFrame;  // 参考帧
    NvOFGPUBufferHandle externalHints;   // 可选；不启用时忽略
    NvOFBool disableTemporalHints;       // 切镜后首对=1（§6.5 D2/D5 联动）
    uint32_t padding;
    NvOFPrivDataHandle hPrivData;        // 保留，NULL
    uint32_t padding2;
    uint32_t numRois;
    RoiRect* roiData;
    uint32_t padding3;
    uint32_t numFencePoints;
    FencePoint* fencePoint; // 输入等待栅栏数组
};

// NV_OF_EXECUTE_OUTPUT_PARAMS_D3D12
struct ExecuteOutputParamsD3D12 {
    NvOFGPUBufferHandle outputBuffer;       // 前向光流（NV_OF_FLOW_VECTOR=SHORT2）
    NvOFGPUBufferHandle outputCostBuffer;   // cost（置信度依据，§6.5 D4）
    NvOFPrivDataHandle hPrivData;           // 保留，NULL
    NvOFGPUBufferHandle bwdOutputBuffer;    // 后向光流（predDirection=BOTH 时）
    NvOFGPUBufferHandle bwdOutputCostBuffer;
    NvOFGPUBufferHandle globalFlowBuffer;   // enableGlobalFlow 时
    uint32_t padding[2];
    FencePoint* fencePoint; // 输出完成 signal 栅栏（§6.6 显式同步模型）
};

// ---- 函数表（NV_OF_D3D12_API_FUNCTION_LIST，顺序照录）----
using PFNNvCreateOpticalFlowD3D12 = Status(__stdcall*)(ID3D12Device* const, NvOFHandle*);
using PFNNvOFInit = Status(__stdcall*)(NvOFHandle, const InitParams*);
using PFNNvOFGetSurfaceFormatCountD3D12 = Status(__stdcall*)(NvOFHandle,
                                                             const BufferUsage, const Mode,
                                                             uint32_t* const);
using PFNNvOFGetSurfaceFormatD3D12 = Status(__stdcall*)(NvOFHandle, const BufferUsage,
                                                        const Mode, DXGI_FORMAT* const);
using PFNNvOFRegisterResourceD3D12 = Status(__stdcall*)(NvOFHandle,
                                                        RegisterResourceParamsD3D12*);
using PFNNvOFUnregisterResourceD3D12 = Status(__stdcall*)(UnregisterResourceParamsD3D12*);
using PFNNvOFExecuteD3D12 = Status(__stdcall*)(NvOFHandle,
                                               const ExecuteInputParamsD3D12*,
                                               ExecuteOutputParamsD3D12*);
using PFNNvOFDestroy = Status(__stdcall*)(NvOFHandle);
using PFNNvOFGetLastError = Status(__stdcall*)(NvOFHandle, char lastError[], uint32_t* size);
using PFNNvOFGetCaps = Status(__stdcall*)(NvOFHandle, Caps, uint32_t* capsVal, uint32_t* size);

struct D3D12ApiFunctionList {
    PFNNvCreateOpticalFlowD3D12 nvCreateOpticalFlowD3D12;
    PFNNvOFInit nvOFInit;
    PFNNvOFGetSurfaceFormatCountD3D12 nvOFGetSurfaceFormatCountD3D12;
    PFNNvOFGetSurfaceFormatD3D12 nvOFGetSurfaceFormatD3D12;
    PFNNvOFRegisterResourceD3D12 nvOFRegisterResourceD3D12;
    PFNNvOFUnregisterResourceD3D12 nvOFUnregisterResourceD3D12;
    PFNNvOFExecuteD3D12 nvOFExecuteD3D12;
    PFNNvOFDestroy nvOFDestroy;
    PFNNvOFGetLastError nvOFGetLastError;
    PFNNvOFGetCaps nvOFGetCaps;
};

// ---- DLL 导出入口（运行时加载，头文件里只有签名事实）----
//   NvOFAPICreateInstanceD3D12(uint32_t apiVer, NV_OF_D3D12_API_FUNCTION_LIST*)
//   NvOFGetMaxSupportedApiVersion(uint32_t* version)
using PFNNvOfAPICreateInstanceD3D12 = Status(__stdcall*)(uint32_t,
                                                         D3D12ApiFunctionList*);
using PFNNvOFGetMaxSupportedApiVersion = Status(__stdcall*)(uint32_t*);

} // namespace xs::nvof
