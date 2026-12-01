// DDA 采集备选（M1.3）：IDXGIOutput1::DuplicateOutput。
// 适用：WGC 不可用（老系统/权限）时；HDR/混合显卡场景按设计走 WGC（采集器选路决定）。
// 超时语义：AcquireNextFrame 超时返回 DXGI_ERROR_WAIT_TIMEOUT → 调用侧按"无新帧"处理。
// 与 WGC 共用 SharedRing::submitFrame（活循环一条路径）。
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include "../common/com.h"
#include "../common/log.h"
#include "shared_ring.h"

namespace xs::capture {

// 找目标窗口所在显示器的 output（跨 adapter 枚举匹配 HMONITOR）。
inline IDXGIOutput* findOutputForMonitor(HMONITOR monitor, IDXGIFactory1* factory)
{
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) return output;
            output->Release();
        }
        adapter->Release();
    }
    return nullptr;
}

class DdaSource {
public:
    ~DdaSource() { stop(); }

    // monitor = 目标窗口所在显示器。device 须在该显示器适配器上。
    bool start(HMONITOR monitor, ID3D11Device* device)
    {
        device_ = device;
        monitor_ = monitor;
        IDXGIDevice* dxgiDevice = nullptr;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) return false;
        IDXGIAdapter* adapter = nullptr;
        if (FAILED(dxgiDevice->GetAdapter(&adapter))) {
            dxgiDevice->Release();
            return false;
        }
        IDXGIFactory1* factory = nullptr;
        if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
            adapter->Release();
            dxgiDevice->Release();
            return false;
        }
        IDXGIOutput* output = findOutputForMonitor(monitor, factory);
        factory->Release();
        adapter->Release();
        dxgiDevice->Release();
        if (!output) {
            logLine("dda: output for monitor not found");
            return false;
        }
        IDXGIOutput1* output1 = nullptr;
        HRESULT hr = output->QueryInterface(IID_PPV_ARGS(&output1));
        output->Release();
        if (FAILED(hr)) {
            logLine("dda: QI(IDXGIOutput1) failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        hr = output1->DuplicateOutput(device, &duplication_);
        output1->Release();
        if (FAILED(hr)) {
            logLine("dda: DuplicateOutput failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        return true;
    }

    void stop()
    {
        safeRelease(duplication_);
        device_ = nullptr;
    }

    bool alive() const { return duplication_ != nullptr; }

    // 失败自愈（AcquireNextFrame 遇模式切换/权限抖动后重建一次）。
    void restart()
    {
        safeRelease(duplication_);
        if (monitor_ && device_) start(monitor_, device_);
    }

    // 采集线程：取一帧尝试提交。true = 有新帧提交（或至少取到帧）。
    bool drainOnce(SharedRing& sink)
    {
        if (!duplication_) return false;
        IDXGIResource* resource = nullptr;
        DXGI_OUTDUPL_FRAME_INFO info{};
        const HRESULT hr = duplication_->AcquireNextFrame(8, &info, &resource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
        if (FAILED(hr)) {
            // 访问失败（模式切换/权限）→ 重建一次（§6.9 重建路径）
            safeRelease(duplication_);
            logLine("dda: AcquireNextFrame failed hr=0x%08lX，重建", (unsigned long)hr);
            return false;
        }
        bool submitted = false;
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&tex)))) {
            submitted = sink.submitFrame(tex, info.LastPresentTime.QuadPart);
            tex->Release();
        }
        resource->Release();
        duplication_->ReleaseFrame();
        return submitted;
    }

private:
    ID3D11Device* device_ = nullptr;
    HMONITOR monitor_ = nullptr;
    IDXGIOutputDuplication* duplication_ = nullptr;
};

} // namespace xs::capture
