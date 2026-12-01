// WGC（Windows.Graphics.Capture）最小自声明 COM ABI。
// GUID 与 vtable 顺序逐条核对自本机 Windows SDK 10.0.22000 头
// （winrt/windows.graphics.capture.h、um/windows.graphics.directx.direct3d11.interop.h），
// 只声明用到的子集；接口属 Windows SDK，不随本仓库分发，不入库 SDK 头文件本体。
#pragma once

#include <windows.h>
#include <inspectable.h>
#include <eventtoken.h>

#include <cstdint>

namespace xs::wgc {

// ---- 基础值类型（windows.foundation.h / windows.graphics.h 同构）----
struct SizeInt32 {
    int32_t width;
    int32_t height;
};

struct TimeSpan {
    int64_t duration; // 100ns 单位
};

// DirectXPixelFormat.B8G8R8A8UIntNormalized == DXGI_FORMAT_B8G8R8A8_UNORM (87)
constexpr int32_t kPixelFormatB8G8R8A8 = 87;

// ---- IID（MIDL_INTERFACE 原文照录）----
inline constexpr IID kIID_IGraphicsCaptureItem = {
    0x79c3f95b, 0x31f7, 0x4ec2, {0xa4, 0x64, 0x63, 0x2e, 0xf5, 0xd3, 0x07, 0x60}};
inline constexpr IID kIID_IGraphicsCaptureSession = {
    0x814e42a9, 0xf70f, 0x4ad7, {0x93, 0x9b, 0xfd, 0xdc, 0xc6, 0xeb, 0x88, 0x0d}};
inline constexpr IID kIID_IGraphicsCaptureSession2 = {
    0x2c39ae40, 0x7d2e, 0x5044, {0x80, 0x4e, 0x8b, 0x67, 0x99, 0xd4, 0xcf, 0x9e}};
inline constexpr IID kIID_IDirect3D11CaptureFramePool = {
    0x24eb6d22, 0x1975, 0x422e, {0x82, 0xe7, 0x78, 0x0d, 0xbd, 0x8d, 0xdf, 0x24}};
inline constexpr IID kIID_IDirect3D11CaptureFramePoolStatics2 = {
    0x589b103f, 0x6bbc, 0x5df5, {0xa9, 0x91, 0x02, 0xe2, 0x8b, 0x3b, 0x66, 0xd5}};
inline constexpr IID kIID_IDirect3D11CaptureFrame = {
    0xfa50c623, 0x38da, 0x4b32, {0xac, 0xf3, 0xfa, 0x97, 0x34, 0xad, 0x80, 0x0e}};
inline constexpr IID kIID_IDirect3DDevice = {
    0xa37624ab, 0x8d5f, 0x4650, {0x9d, 0x3e, 0x9e, 0xae, 0x3d, 0x9b, 0xc6, 0x70}};
inline constexpr IID kIID_IDirect3DSurface = {
    0x0bf4a146, 0x13c1, 0x4694, {0xbe, 0xe3, 0x7a, 0xbf, 0x15, 0xea, 0xf5, 0x86}};
inline constexpr IID kIID_IDirect3DDxgiInterfaceAccess = {
    0xa9b3d012, 0x3df2, 0x4ee3, {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}};
inline constexpr IID kIID_IGraphicsCaptureItemInterop = {
    0x3628e81b, 0x3cac, 0x4c60, {0xb7, 0xf4, 0x23, 0xce, 0x0e, 0x0c, 0x33, 0x56}};

// RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool
inline constexpr wchar_t kRuntimeClassFramePool[] =
    L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";

// novtable 是 MSVC 专属优化属性；GNU 模式（zig/clang-cl 之外）不需要。
// FrameArrived 事件不用：参数化 handler 的 GUID 在任何公开头里都没有，
// 不值得为它引入隐藏 ABI 事实。采集线程固定节奏轮询 TryGetNextFrame（≤4ms）。
#if defined(_MSC_VER)
#define XS_NOVTABLE __declspec(novtable)
#define XS_UUID(x) __declspec(uuid(x))
#else
#define XS_NOVTABLE
#define XS_UUID(x)
#endif

// ---- 接口（vtable = IUnknown/IInspectable + 下列方法，顺序照录）----

struct XS_NOVTABLE IGraphicsCaptureItem : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_DisplayName(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(SizeInt32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_Closed(IUnknown* handler,
                                                 EventRegistrationToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_Closed(EventRegistrationToken token) = 0;
};

// 基接口在 SDK 22000 头里只有 StartCapture；IsCursorCaptureEnabled 在 Session2
// 且顺序是 get 在前 put 在后（SDK vtable 原文照录，勿按直觉排序）。
struct XS_NOVTABLE IGraphicsCaptureSession : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE StartCapture() = 0;
};

struct XS_NOVTABLE IGraphicsCaptureSession2 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_IsCursorCaptureEnabled(BOOLEAN* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsCursorCaptureEnabled(BOOLEAN value) = 0;
};

// StopCapture：Win10 2104（build 21390+）追加在基接口 StartCapture 之后的槽位，
// 22000 SDK 头尚无此方法。调用前必须用 osBuildOkForStopCapture() 门控。
struct XS_NOVTABLE IGraphicsCaptureSession2104 : public IGraphicsCaptureSession {
    virtual HRESULT STDMETHODCALLTYPE StopCapture() = 0;
};

struct XS_NOVTABLE XS_UUID("a37624ab-8d5f-4650-9d3e-9eae3d9bc670") IDirect3DDevice
    : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Trim() = 0;
};

struct Direct3DSurfaceDescription {
    int32_t format;
    SizeInt32 widthHeight;
    float dpiX;
    float dpiY;
    int32_t alphaMode;
    BOOL isStereo;
};

struct XS_NOVTABLE IDirect3DSurface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Description(Direct3DSurfaceDescription* value) = 0;
};

struct XS_NOVTABLE IDirect3DDxgiInterfaceAccess : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void** p) = 0;
};

struct XS_NOVTABLE IDirect3D11CaptureFrame : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Surface(IDirect3DSurface** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_SystemRelativeTime(TimeSpan* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ContentSize(SizeInt32* value) = 0;
};

struct XS_NOVTABLE IDirect3D11CaptureFramePool : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Recreate(IDirect3DDevice* device,
                                               int32_t pixelFormat, int32_t numberOfBuffers,
                                               SizeInt32 size) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryGetNextFrame(IDirect3D11CaptureFrame** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_FrameArrived(IUnknown* handler,
                                                       EventRegistrationToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_FrameArrived(EventRegistrationToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateCaptureSession(IGraphicsCaptureItem* item,
                                                           IGraphicsCaptureSession** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_DispatcherQueue(IInspectable** value) = 0;
};

// FramePoolStatics2：CreateFreeThreaded（无 Dispatcher 依赖，适合采集线程独占）。
struct XS_NOVTABLE IDirect3D11CaptureFramePoolStatics2 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateFreeThreaded(IDirect3DDevice* device,
                                                         int32_t pixelFormat,
                                                         int32_t numberOfBuffers,
                                                         SizeInt32 size,
                                                         IDirect3D11CaptureFramePool** result) = 0;
};

// IGraphicsCaptureItemInterop（um/Windows.Graphics.Capture.Interop.h）
struct XS_NOVTABLE IGraphicsCaptureItemInterop : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateForWindow(HWND window, REFIID iid, void** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateForMonitor(HMONITOR monitor, REFIID iid,
                                                       void** result) = 0;
};

// d3d11.dll 导出（windows.graphics.directx.direct3d11.interop.h 声明同名函数）：
//   HRESULT CreateDirect3D11DeviceFromDXGIDevice(IDXGIDevice*, IInspectable**);
// 经 GetProcAddress 取，避免依赖导入库差异。
using PFN_CreateDirect3D11DeviceFromDXGIDevice =
    HRESULT(STDMETHODCALLTYPE*)(void* dxgiDevice, IInspectable** graphicsDevice);

inline PFN_CreateDirect3D11DeviceFromDXGIDevice loadCreateDeviceFn()
{
    const HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll")
        ? GetModuleHandleW(L"d3d11.dll")
        : LoadLibraryW(L"d3d11.dll");
    if (!d3d11) return nullptr;
    return reinterpret_cast<PFN_CreateDirect3D11DeviceFromDXGIDevice>(
        reinterpret_cast<void*>(GetProcAddress(d3d11, "CreateDirect3D11DeviceFromDXGIDevice")));
}

} // namespace xs::wgc

// GNU 模式：__uuidof(IDirect3DDevice) 需要显式注册（MSVC 由 XS_UUID 提供）。
#if defined(__CRT_UUID_DECL) && !defined(_MSC_VER)
__CRT_UUID_DECL(xs::wgc::IDirect3DDevice, 0xa37624ab, 0x8d5f, 0x4650, 0x9d, 0x3e, 0x9e, 0xae,
                0x3d, 0x9b, 0xc6, 0x70)
#endif
