// NVOFA 光流会话（M2b.2，§6.6）：动态加载 nvofapi64.dll、能力查询、会话创建
// （只收 device——NVOFA 内部队列执行，外部同步只走 FENCE_POINT 显式模型）、
// 资源注册/注销、每帧对 Execute、失败降级上报。
// 线程约定（§6.2）：全部调用只发生在处理线程（"NVOFA APIs are not thread safe"）。
#pragma once

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <string>

#include "../common/com.h"
#include "../common/log.h"
#include "nvof_abi.h"

namespace xs::flow {

struct SessionCaps {
    bool ok = false;
    uint32_t apiVersion = 0;
    uint32_t widthMin = 0, heightMin = 0, widthMax = 0, heightMax = 0;
    uint32_t gridSizes = 0; // NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES 位掩码
    std::string lastError;
};

class OpticalFlowSession {
public:
    OpticalFlowSession() = default;
    ~OpticalFlowSession() { destroy(); }
    OpticalFlowSession(const OpticalFlowSession&) = delete;
    OpticalFlowSession& operator=(const OpticalFlowSession&) = delete;

    // 处理线程调用。device = D3D12 处理设备。失败返回 false（调用侧降级：插帧关、
    // 锐化保留——§6.9 重建路径），reason 带给 ready/event 上报。
    bool init(ID3D12Device* device, uint32_t width, uint32_t height, std::string& reason)
    {
        device_ = device;
        HMODULE dll = LoadLibraryW(L"nvofapi64.dll");
        if (!dll) {
            reason = "nvofapi64.dll not loaded";
            return false;
        }
        const auto getMaxVer = reinterpret_cast<nvof::PFNNvOFGetMaxSupportedApiVersion>(
            reinterpret_cast<void*>(GetProcAddress(dll, "NvOFGetMaxSupportedApiVersion")));
        const auto createInstance = reinterpret_cast<nvof::PFNNvOfAPICreateInstanceD3D12>(
            reinterpret_cast<void*>(GetProcAddress(dll, "NvOFAPICreateInstanceD3D12")));
        if (!getMaxVer || !createInstance) {
            reason = "nvofapi64.dll exports missing";
            return false;
        }
        uint32_t driverVer = 0;
        if (FAILED(getMaxVer(&driverVer)) || driverVer == 0) {
            reason = "NvOFGetMaxSupportedApiVersion failed";
            return false;
        }
        caps_.apiVersion = driverVer;
        // apiVer 契约：驱动返回的 MaxSupported 值（=major<<4|minor，如 80=5.0）原样回传。
        // 注意 NV_OF_STATUS 是【正数错误码】——绝不能用 FAILED() 宏判（<0），一律 != kSuccess。
        // 教训：CreateInstance(5) 返回 7（ERR_INVALID_VERSION）被 FAILED() 放行 → 表空假象。
        if (createInstance(driverVer, &funcs_) != nvof::kSuccess || !funcs_.nvCreateOpticalFlowD3D12) {
            reason = "NvOFAPICreateInstanceD3D12 failed (apiVer=" + std::to_string(driverVer)
                   + "；表空=ABI 版本不符)";
            return false;
        }
        if (FAILED(funcs_.nvCreateOpticalFlowD3D12(device, &handle_))) {
            reason = "nvCreateOpticalFlowD3D12 failed";
            return false;
        }
        nvof::InitParams ip{};
        ip.width = width;
        ip.height = height;
        // 网格大小必须按 caps(SUPPORTED_OUTPUT_GRID_SIZES) 选——本机驱动 mask=1 仅 GRID_1
        ip.outGridSize = nvof::kGrid1;
        ip.hintGridSize = nvof::kGrid1;
        ip.mode = nvof::kModeOpticalFlow;
        ip.perfLevel = nvof::kPerfLevelFast; // 变体：MEDIUM(10) 被拒（INVALID_PARAM），试 FAST(20)
        ip.enableExternalHints = 0;
        ip.enableOutputCost = 1; // D4 置信判据的 cost 来源（附录 B）；BOTH 模式下
                                 // 前后向 cost buffer 都必须注册（INVALID_PTR 教训）
        ip.hPrivData = nullptr;
        ip.disparityRange = nvof::kDisparityUndefined;
        ip.enableRoi = 0;
        // FORWARD 先行：BOTH 在 610.88 驱动 D3D12 路径返回 GENERIC（冒烟实测）。
        // 后向光流 = 交换 (A,B) 再跑一次前向——工程等价，M2b 配对器排两趟即可。
        ip.predDirection = nvof::kPredForward;
        ip.enableGlobalFlow = 0;
        ip.inputBufferFormat = nvof::kBufFormatAbgr8;
        if (funcs_.nvOFInit(handle_, &ip) != nvof::kSuccess) {
            reason = "nvOFInit failed (w=" + std::to_string(width)
                   + " h=" + std::to_string(height) + ")";
            return false;
        }
        // 能力查询（附录 C）
        queryCaps();
        caps_.ok = true;
        return true;
    }

    const SessionCaps& caps() const { return caps_; }

    // 尺寸重建（§6.9）：销毁重建会话。
    bool recreate(uint32_t width, uint32_t height, std::string& reason)
    {
        destroy();
        return init(device_, width, height, reason);
    }

    // 注册资源（处理线程；fence 点语义见 nvof_abi.h 注）。
    // 完成后 *out = 不透明句柄。
    bool registerResource(ID3D12Resource* tex, nvof::FencePoint inWait,
                          nvof::FencePoint outSignal, nvof::NvOFGPUBufferHandle* out,
                          int32_t* lastStatus = nullptr)
    {
        nvof::RegisterResourceParamsD3D12 rp{};
        rp.resource = tex;
        rp.inputFencePoint = inWait;
        rp.hOFGpuBuffer = out;
        rp.outputFencePoint = outSignal;
        const nvof::Status st = funcs_.nvOFRegisterResourceD3D12(handle_, &rp);
        if (lastStatus) *lastStatus = st;
        return st == nvof::kSuccess;
    }

    bool unregisterResource(nvof::NvOFGPUBufferHandle h)
    {
        nvof::UnregisterResourceParamsD3D12 up{};
        up.hOFGpuBuffer = h;
        return funcs_.nvOFUnregisterResourceD3D12(&up) == nvof::kSuccess;
    }

    // 每帧对一次（§6.6）。完成 = outSignal fence signal（处理线程轮询，非阻塞）。
    bool execute(const nvof::ExecuteInputParamsD3D12* in, nvof::ExecuteOutputParamsD3D12* out,
                 int32_t* lastStatus = nullptr, std::string* lastErrorStr = nullptr)
    {
        const nvof::Status st = funcs_.nvOFExecuteD3D12(handle_, in, out);
        if (lastStatus) *lastStatus = st;
        if (st != nvof::kSuccess && lastErrorStr && funcs_.nvOFGetLastError) {
            char buf[512] = {};
            uint32_t sz = sizeof(buf);
            if (funcs_.nvOFGetLastError(handle_, buf, &sz) == nvof::kSuccess) {
                *lastErrorStr = buf;
            }
        }
        return st == nvof::kSuccess;
    }

    void destroy()
    {
        if (handle_ && funcs_.nvOFDestroy) {
            funcs_.nvOFDestroy(handle_);
            handle_ = nullptr;
        }
        caps_ = SessionCaps{};
    }

private:
    void queryCaps()
    {
        if (!funcs_.nvOFGetCaps) return;
        uint32_t v = 0, size = sizeof(v);
        if (funcs_.nvOFGetCaps(handle_, nvof::kCapsWidthMin, &v, &size) == nvof::kSuccess)
            caps_.widthMin = v;
        size = sizeof(v);
        if (funcs_.nvOFGetCaps(handle_, nvof::kCapsHeightMin, &v, &size) == nvof::kSuccess)
            caps_.heightMin = v;
        size = sizeof(v);
        if (funcs_.nvOFGetCaps(handle_, nvof::kCapsWidthMax, &v, &size) == nvof::kSuccess)
            caps_.widthMax = v;
        size = sizeof(v);
        if (funcs_.nvOFGetCaps(handle_, nvof::kCapsHeightMax, &v, &size) == nvof::kSuccess)
            caps_.heightMax = v;
        size = sizeof(v);
        if (funcs_.nvOFGetCaps(handle_, nvof::kCapsSupportedOutputGridSizes, &v, &size)
            == nvof::kSuccess)
            caps_.gridSizes = v;
    }

    ID3D12Device* device_ = nullptr;
    nvof::NvOFHandle handle_ = nullptr;
    nvof::D3D12ApiFunctionList funcs_{};
    SessionCaps caps_;
};

} // namespace xs::flow
