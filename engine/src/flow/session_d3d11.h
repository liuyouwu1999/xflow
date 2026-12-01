// NVOFA D3D11 光流会话（架构偏差 #1 的正式实现）：
// 610.88 驱动的 D3D12 NVOFA 路径不可用（execute GENERIC），D3D11 路径探针全链路通过
// （init/register×6/execute/矢量读回）。接口事实逐字段照录自 NVIDIA Optical Flow SDK
// 5.0 nvOpticalFlowD3D11.h（本机参考目录；SDK 不入库）。
//
// 与 D3D12 版的关键差异：
//   - CreateSession 额外收 ID3D11DeviceContext*（内部队列即 immediate context 排队）
//   - Register 是直接参数 (hOf, resource, &handle)，无 fence 点结构
//   - Execute 用通用 EXECUTE 参数（无 fence 字段）
//   - 同步靠 immediate context 的隐式顺序 + 客户端 Flush（处理线程串行，§6.2 合规）
//   - NVOFA 状态码是正数枚举：判定一律 != 0，绝不用 FAILED() 宏（<0 恒假阴性）
#pragma once


#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <string>

#include "../common/com.h"
#include "../common/log.h"

namespace xs::flow11 {

using Status = int32_t;
struct NvOFHandle_st;
struct NvOFGPUBufferHandle_st;
struct NvOFPrivDataHandle_st;
using NvOFHandle = NvOFHandle_st*;
using NvOFGPUBufferHandle = NvOFGPUBufferHandle_st*;
using NvOFPrivDataHandle = NvOFPrivDataHandle_st*;
using NvOFBool = int32_t;

enum PerfLevel : int32_t { kUndef = 0, kSlow = 5, kMedium = 10, kFast = 20 };
enum Grid : int32_t { kGridUndef = 0, kGrid1 = 1, kGrid2 = 2, kGrid4 = 4 };
enum Mode : int32_t { kModeUndef = 0, kModeOF = 1, kModeSt = 2 };
enum BufFmt : int32_t { kFmtUndef = 0, kGray8 = 1, kNv12 = 2, kAbgr8 = 3 };
enum Pred : int32_t { kFwd = 0, kBwd = 1, kBoth = 2 };
enum Disparity : int32_t { kDispUndef = 0 };

struct InitParams {
    uint32_t width;
    uint32_t height;
    Grid outGridSize;
    Grid hintGridSize;
    Mode mode;
    PerfLevel perfLevel;
    NvOFBool enableExternalHints;
    NvOFBool enableOutputCost;
    NvOFPrivDataHandle hPrivData;
    Disparity disparityRange;
    NvOFBool enableRoi;
    Pred predDirection;
    NvOFBool enableGlobalFlow;
    BufFmt inputBufferFormat;
};

// 通用 EXECUTE 参数（D3D11 路径无 fence 字段）
struct ExecuteInputParams {
    NvOFGPUBufferHandle inputFrame;
    NvOFGPUBufferHandle referenceFrame;
    NvOFGPUBufferHandle externalHints;
    NvOFBool disableTemporalHints;
    uint32_t padding;
    NvOFPrivDataHandle hPrivData;
    uint32_t padding2;
    uint32_t numRois;
    void* roiData;
    uint32_t padding3;
};

struct ExecuteOutputParams {
    NvOFGPUBufferHandle outputBuffer;
    NvOFGPUBufferHandle outputCostBuffer;
    NvOFPrivDataHandle hPrivData;
    NvOFGPUBufferHandle bwdOutputBuffer;
    NvOFGPUBufferHandle bwdOutputCostBuffer;
    NvOFGPUBufferHandle globalFlowBuffer;
    uint32_t padding[2];
};

using PFNCreateSession = Status(__stdcall*)(ID3D11Device* const, ID3D11DeviceContext* const,
                                            NvOFHandle*);
using PFNInit = Status(__stdcall*)(NvOFHandle, const InitParams*);
using PFNReg = Status(__stdcall*)(NvOFHandle, ID3D11Resource*, NvOFGPUBufferHandle* const);
using PFNUnreg = Status(__stdcall*)(NvOFHandle, NvOFGPUBufferHandle);
using PFNGetSurfaceFormatCount = Status(__stdcall*)(NvOFHandle, const int32_t, const Mode,
                                                    uint32_t* const);
using PFNGetSurfaceFormat = Status(__stdcall*)(NvOFHandle, const int32_t, const Mode,
                                               int32_t* const);
using PFNExec = Status(__stdcall*)(NvOFHandle, const ExecuteInputParams*,
                                   ExecuteOutputParams*);
using PFNDestroy = Status(__stdcall*)(NvOFHandle);
using PFNGetErr = Status(__stdcall*)(NvOFHandle, char[], uint32_t*);
using PFNGetCaps = Status(__stdcall*)(NvOFHandle, int32_t, uint32_t*, uint32_t*);
using PFNCreateInstance = Status(__stdcall*)(uint32_t, struct FunctionListD3D11*);
using PFNGetMaxVer = Status(__stdcall*)(uint32_t*);

// NV_OF_D3D11_API_FUNCTION_LIST（10 成员顺序照录官方头）
struct FunctionListD3D11 {
    PFNCreateSession nvCreateOpticalFlowD3D11;
    PFNInit nvOFInit;
    PFNGetSurfaceFormatCount nvOFGetSurfaceFormatCountD3D11;
    PFNGetSurfaceFormat nvOFGetSurfaceFormatD3D11;
    PFNReg nvOFRegisterResourceD3D11;
    PFNUnreg nvOFUnregisterResourceD3D11;
    PFNExec nvOFExecute;
    PFNDestroy nvOFDestroy;
    PFNGetErr nvOFGetLastError;
    PFNGetCaps nvOFGetCaps;
};

struct SessionCaps {
    bool ok = false;
    uint32_t apiVersion = 0;
    std::string lastError;
};

class OpticalFlowSessionD3D11 {
public:
    OpticalFlowSessionD3D11() = default;
    ~OpticalFlowSessionD3D11() { destroy(); }
    OpticalFlowSessionD3D11(const OpticalFlowSessionD3D11&) = delete;
    OpticalFlowSessionD3D11& operator=(const OpticalFlowSessionD3D11&) = delete;

    // 处理线程调用（NVOFA API 非线程安全）。ctx = 采集设备同款 immediate context。
    bool init(ID3D11Device* device, ID3D11DeviceContext* ctx, uint32_t width, uint32_t height,
              Grid grid, std::string& reason)
    {
        device_ = device;
        HMODULE dll = LoadLibraryW(L"nvofapi64.dll");
        if (!dll) {
            reason = "nvofapi64.dll not loaded";
            return false;
        }
        const auto getMax = reinterpret_cast<PFNGetMaxVer>(
            reinterpret_cast<void*>(GetProcAddress(dll, "NvOFGetMaxSupportedApiVersion")));
        const auto createI = reinterpret_cast<PFNCreateInstance>(
            reinterpret_cast<void*>(GetProcAddress(dll, "NvOFAPICreateInstanceD3D11")));
        if (!getMax || !createI) {
            reason = "nvofapi64.dll exports missing";
            return false;
        }
        uint32_t driverVer = 0;
        if (getMax(&driverVer) != 0 || driverVer == 0) {
            reason = "NvOFGetMaxSupportedApiVersion failed";
            return false;
        }
        caps_.apiVersion = driverVer;
        if (createI(driverVer, &funcs_) != 0 || !funcs_.nvCreateOpticalFlowD3D11) {
            reason = "NvOFAPICreateInstanceD3D11 failed (apiVer=" + std::to_string(driverVer)
                   + ")";
            return false;
        }
        if (funcs_.nvCreateOpticalFlowD3D11(device, ctx, &handle_) != 0) {
            reason = "nvCreateOpticalFlowD3D11 failed";
            return false;
        }
        (void)ctx; // 会话内部自持引用；不存裸指针（审阅 P2-15：调用方随即 Release）
        InitParams ip{};
        ip.width = width;
        ip.height = height;
        ip.outGridSize = grid;
        ip.hintGridSize = grid;
        ip.mode = kModeOF;
        ip.perfLevel = kMedium;
        ip.enableExternalHints = 0;
        ip.enableOutputCost = 1; // D4 置信判据来源；BOTH 模式下前后 cost 都要注册
        ip.hPrivData = nullptr;
        ip.disparityRange = kDispUndef;
        ip.enableRoi = 0;
        ip.predDirection = kBoth; // 探针实证 D3D11 BOTH 可用（D3D12 才是 GENERIC）
        ip.enableGlobalFlow = 0;
        ip.inputBufferFormat = kAbgr8;
        if (funcs_.nvOFInit(handle_, &ip) != 0) {
            reason = "nvOFInit failed (w=" + std::to_string(width)
                   + " h=" + std::to_string(height) + " grid=" + std::to_string(int(grid))
                   + ")";
            return false;
        }
        caps_.ok = true;
        return true;
    }

    bool registerResource(ID3D11Resource* res, NvOFGPUBufferHandle* out,
                          int32_t* lastStatus = nullptr)
    {
        const Status st = funcs_.nvOFRegisterResourceD3D11(handle_, res, out);
        if (lastStatus) *lastStatus = st;
        return st == 0;
    }

    bool unregisterResource(NvOFGPUBufferHandle h)
    {
        return funcs_.nvOFUnregisterResourceD3D11(handle_, h) == 0;
    }

    bool execute(const ExecuteInputParams* in, ExecuteOutputParams* out,
                 int32_t* lastStatus = nullptr, std::string* lastErrorStr = nullptr)
    {
        const Status st = funcs_.nvOFExecute(handle_, in, out);
        if (lastStatus) *lastStatus = st;
        if (st != 0 && lastErrorStr && funcs_.nvOFGetLastError) {
            char buf[512] = {};
            uint32_t sz = sizeof(buf);
            if (funcs_.nvOFGetLastError(handle_, buf, &sz) == 0) *lastErrorStr = buf;
        }
        return st == 0;
    }

    void destroy()
    {
        if (handle_ && funcs_.nvOFDestroy) {
            funcs_.nvOFDestroy(handle_);
            handle_ = nullptr;
        }
        caps_ = SessionCaps{};
    }

    const SessionCaps& caps() const { return caps_; }

private:
    ID3D11Device* device_ = nullptr;
    NvOFHandle handle_ = nullptr;
    FunctionListD3D11 funcs_{};
    SessionCaps caps_;
};

} // namespace xs::flow11
