// WGC 采集源（M1.1）：D3D11 设备 + FreeThreaded FramePool（无 FrameArrived 事件，见 wgc_abi.h 决策注）。
// 尺寸变化 → FramePool::Recreate + sink.rebuild（§6.9 重建路径）。
// 线程约定：start/stop/drain 全部只被采集线程调用（活循环单写者）；引擎主线程
// 只负责构造（MTA 下 WinRT 自由线程对象跨线程合法）。
#pragma once

#include <windows.h>
#include <combaseapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <winstring.h>
#include <roapi.h>

#include <atomic>
#include <memory>

#include "../common/com.h"
#include "../common/log.h"
#include "shared_ring.h"
#include "wgc_abi.h"

namespace xs::capture {

// Win10 2104（build 21390）起基接口才有 StopCapture 槽位（RtlGetVersion，不碰 manifest 假版本）
inline bool osBuildAtLeast2104()
{
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const auto rtl = reinterpret_cast<RtlGetVersionFn>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
    if (!rtl) return false;
    RTL_OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (rtl(&vi) != 0) return false;
    return vi.dwBuildNumber >= 21390;
}

class WgcSource {
public:
    ~WgcSource() { stop(); }

    // hwnd = 被采集的目标窗口。失败返回 false（调用侧转 DDA）。
    bool start(HWND hwnd, ID3D11Device* device, SharedRing& sink)
    {
        hwnd_ = hwnd;
        device_ = device;
        sink_ = &sink;

        // RoGetActivationFactory / WindowsCreateString 都在 combase.dll（Win8+）。
        HMODULE combase = GetModuleHandleW(L"combase.dll")
            ? GetModuleHandleW(L"combase.dll")
            : LoadLibraryW(L"combase.dll");
        if (!combase) return false;
        const auto pRoGetActivationFactory =
            reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(HSTRING, REFIID, void**)>(
                reinterpret_cast<void*>(GetProcAddress(combase, "RoGetActivationFactory")));
        const auto pWindowsCreateString =
            reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(PCWSTR, UINT32, HSTRING*)>(
                reinterpret_cast<void*>(GetProcAddress(combase, "WindowsCreateString")));
        if (!pRoGetActivationFactory || !pWindowsCreateString) return false;

        // D3D11 设备 → IDirect3DDevice（WinRT 包装）
        const wgc::PFN_CreateDirect3D11DeviceFromDXGIDevice pCreateDevice =
            wgc::loadCreateDeviceFn();
        if (!pCreateDevice) {
            logLine("wgc: CreateDirect3D11DeviceFromDXGIDevice not found");
            return false;
        }
        IDXGIDevice* dxgiDevice = nullptr;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) return false;
        IInspectable* inspectable = nullptr;
        HRESULT hr = pCreateDevice(dxgiDevice, &inspectable);
        dxgiDevice->Release();
        if (FAILED(hr)) {
            logLine("wgc: CreateDirect3D11DeviceFromDXGIDevice failed hr=0x%08lX",
                    (unsigned long)hr);
            return false;
        }
        hr = inspectable->QueryInterface(__uuidof(wgc::IDirect3DDevice),
                                         reinterpret_cast<void**>(&deviceWrt_));
        inspectable->Release();
        if (FAILED(hr)) return false;

        // GraphicsCaptureItem（interop CreateForWindow）
        HSTRING classItem = nullptr;
        if (FAILED(pWindowsCreateString(L"Windows.Graphics.Capture.GraphicsCaptureItem",
                                        UINT32(sizeof(L"Windows.Graphics.Capture.GraphicsCaptureItem") / 2 - 1),
                                        &classItem)))
            return false;
        wgc::IGraphicsCaptureItemInterop* interop = nullptr;
        hr = pRoGetActivationFactory(classItem, wgc::kIID_IGraphicsCaptureItemInterop,
                                     reinterpret_cast<void**>(&interop));
        if (FAILED(hr)) {
            logLine("wgc: ItemInterop activation failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        hr = interop->CreateForWindow(hwnd_, wgc::kIID_IGraphicsCaptureItem,
                                      reinterpret_cast<void**>(&item_));
        interop->Release();
        if (FAILED(hr)) {
            logLine("wgc: CreateForWindow failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }

        // Direct3D11CaptureFramePool（free-threaded）
        HSTRING classPool = nullptr;
        if (FAILED(pWindowsCreateString(wgc::kRuntimeClassFramePool,
                                        UINT32(wcslen(wgc::kRuntimeClassFramePool)), &classPool)))
            return false;
        wgc::IDirect3D11CaptureFramePoolStatics2* poolStatics = nullptr;
        hr = pRoGetActivationFactory(classPool, wgc::kIID_IDirect3D11CaptureFramePoolStatics2,
                                     reinterpret_cast<void**>(&poolStatics));
        if (FAILED(hr)) {
            logLine("wgc: FramePoolStatics2 activation failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        const D3D11_TEXTURE2D_DESC sd = sinkTexDesc(sink);
        wgc::SizeInt32 size{int32_t(sd.Width), int32_t(sd.Height)};
        hr = poolStatics->CreateFreeThreaded(deviceWrt_, wgc::kPixelFormatB8G8R8A8, 2, size, &pool_);
        if (FAILED(hr)) {
            logLine("wgc: CreateFreeThreaded failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }

        // 会话 + 光标不入帧（插帧怕光标残影；2004+ 支持）
        hr = pool_->CreateCaptureSession(item_, &session_);
        if (FAILED(hr)) return false;
        wgc::IGraphicsCaptureSession2* session2 = nullptr;
        if (SUCCEEDED(session_->QueryInterface(wgc::kIID_IGraphicsCaptureSession2,
                                               reinterpret_cast<void**>(&session2)))) {
            session2->put_IsCursorCaptureEnabled(FALSE); // 光标不入帧（插帧怕残影）
            session2->Release();
        }

        hr = session_->StartCapture();
        if (FAILED(hr)) {
            logLine("wgc: StartCapture failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        started_ = true;
        return true;
    }

    void stop()
    {
        // 不调 StopCapture（2104 追加槽位有 ABI 风险）：先删 pool 再删 item，
        // 帧池销毁即停止投递，随后会话/条目随引用清零销毁。
        safeRelease(pool_);
        safeRelease(session_);
        safeRelease(item_);
        safeRelease(deviceWrt_);
        started_ = false;
    }

    // 采集线程轮询节奏：≤4ms 延迟（决策注见 wgc_abi.h）
    static constexpr DWORD kPollMs = 4;

    bool started() const { return started_; }

    // 帧时间戳诊断（观测用）：调用数 / 成功 / 值非正 / 调用失败
    struct TsDiag {
        uint64_t calls = 0, ok = 0, nonPositive = 0, failed = 0;
    };
    TsDiag tsDiag() const
    {
        return TsDiag{tsCalls_, tsOk_, tsNonPositive_, tsFail_};
    }

    // 采集线程：排水本次 FrameArrived 积累的全部帧；返回提交成功的帧数。
    // 尺寸变化时做 Recreate + sink.rebuild，之后继续排水。
    int drain(SharedRing& sink)
    {
        int submitted = 0;
        while (true) {
            wgc::IDirect3D11CaptureFrame* frame = nullptr;
            if (FAILED(pool_->TryGetNextFrame(&frame)) || !frame) break;
            wgc::SizeInt32 content{0, 0};
            frame->get_ContentSize(&content);
            std::shared_ptr<const RingSpec> specNow = sink.specSnapshot();
            if (content.width > 0 && (uint32_t(content.width) != specNow->width
                                      || uint32_t(content.height) != specNow->height)) {
                frame->Release();
                onSizeChanged(sink, uint32_t(content.width), uint32_t(content.height));
                continue;
            }
            wgc::IDirect3DSurface* surface = nullptr;
            if (SUCCEEDED(frame->get_Surface(&surface)) && surface) {
                wgc::IDirect3DDxgiInterfaceAccess* access = nullptr;
                if (SUCCEEDED(surface->QueryInterface(wgc::kIID_IDirect3DDxgiInterfaceAccess,
                                                      reinterpret_cast<void**>(&access)))) {
                    ID3D11Texture2D* tex = nullptr;
                    if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&tex)))) {
                        // 帧时间戳（SystemRelativeTime：100ns 单位，QPC 基准）→ QPC ticks
                        wgc::TimeSpan ts{};
                        int64_t frameQpc = 0;
                        ++tsCalls_;
                        const HRESULT tsHr = frame->get_SystemRelativeTime(&ts);
                        if (FAILED(tsHr))
                            ++tsFail_;
                        else if (ts.duration <= 0)
                            ++tsNonPositive_;
                        else {
                            ++tsOk_;
                            frameQpc = int64_t(double(ts.duration) * (Qpc::frequency() / 1e7));
                        }
                        if (sink.submitFrame(tex, frameQpc)) ++submitted;
                        tex->Release();
                    }
                    access->Release();
                }
                surface->Release();
            }
            frame->Release();
        }
        return submitted;
    }

private:
    static D3D11_TEXTURE2D_DESC sinkTexDesc(SharedRing& sink)
    {
        D3D11_TEXTURE2D_DESC d{};
        if (sink.slotTexture(0)) sink.slotTexture(0)->GetDesc(&d);
        return d;
    }

    void onSizeChanged(SharedRing& sink, uint32_t w, uint32_t h)
    {
        if (!sink.rebuild(w, h)) {
            // 失败退避 1s（审阅门 P2-4：防每帧重建尝试+日志刷屏）
            const ULONGLONG now = GetTickCount64();
            if (now - lastRebuildFailMs_ < 1000) return;
            lastRebuildFailMs_ = now;
            logLine("wgc: sink rebuild to %ux%u failed（1s 内不再尝试）", w, h);
            return;
        }
        lastRebuildFailMs_ = 0;
        wgc::SizeInt32 size{int32_t(w), int32_t(h)};
        HRESULT hr = pool_->Recreate(deviceWrt_, wgc::kPixelFormatB8G8R8A8, 2, size);
        logLine("wgc: size changed -> rebuild %ux%u (Recreate hr=0x%08lX)", w, h,
                (unsigned long)hr);
    }

    HWND hwnd_ = nullptr;
    ID3D11Device* device_ = nullptr;
    SharedRing* sink_ = nullptr;
    wgc::IDirect3DDevice* deviceWrt_ = nullptr;
    wgc::IGraphicsCaptureItem* item_ = nullptr;
    wgc::IDirect3D11CaptureFramePool* pool_ = nullptr;
    wgc::IGraphicsCaptureSession* session_ = nullptr;
    bool started_ = false;
    ULONGLONG lastRebuildFailMs_ = 0;
    uint64_t tsCalls_ = 0, tsOk_ = 0, tsNonPositive_ = 0, tsFail_ = 0;
};

} // namespace xs::capture
