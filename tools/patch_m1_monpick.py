# -*- coding: utf-8 -*-
# hw-test/soak 选屏修复：只挑"能建出 D3D11 设备的适配器"上的屏（虚拟显卡屏自然被淘汰）
import io

p = 'engine/src/hw_test.h'
s = io.open(p, encoding='utf-8').read()

# 1) 共享助手（插在 readbackPixel 前）
old = """// 槽纹理回读（同设备 staging 拷贝）。"""
new = """// ---- 选屏：显示器候选（hz 降序）+ 适配器可用性过滤 ----
struct MonitorCandidate {
    HMONITOR mon = nullptr;
    int x = 0, y = 0, hz = 0;
};

inline std::vector<MonitorCandidate> collectMonitorCandidates()
{
    std::vector<MonitorCandidate> cands;
    EnumDisplayMonitors(nullptr, nullptr,
                        [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
                            auto* v = reinterpret_cast<std::vector<MonitorCandidate>*>(lp);
                            MONITORINFOEXW mi{};
                            mi.cbSize = sizeof(mi);
                            if (!GetMonitorInfoW(hmon, &mi)) return TRUE;
                            DEVMODEW dm{};
                            dm.dmSize = sizeof(dm);
                            int hz = 0;
                            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
                                hz = int(dm.dmDisplayFrequency);
                            v->push_back({hmon, mi.rcMonitor.left + 50, mi.rcMonitor.top + 50,
                                          hz});
                            return TRUE;
                        },
                        reinterpret_cast<LPARAM>(&cands));
    std::sort(cands.begin(), cands.end(),
              [](const MonitorCandidate& a, const MonitorCandidate& b) { return a.hz > b.hz; });
    return cands;
}

// 目标窗口挪到候选屏上 → 找适配器 → 试建 D3D11。成功返回 true 并输出三件套。
inline bool tryMonitorForDevice(IDXGIFactory1* factory, HWND target,
                                const MonitorCandidate& cand, HMONITOR* outMon,
                                IDXGIAdapter1** outAdapter, ID3D11Device** outDevice)
{
    SetWindowPos(target, nullptr, cand.x, cand.y, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
    Sleep(150); // 让 MonitorFromWindow 跟上
    const HMONITOR mon = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* out = nullptr;
        bool hit = false;
        for (UINT o = 0; adapter->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC d{};
            hit = SUCCEEDED(out->GetDesc(&d)) && d.Monitor == mon;
            out->Release();
            if (hit) break;
        }
        if (hit) break;
        adapter->Release();
        adapter = nullptr;
    }
    if (!adapter) {
        logLine("hw-test monitor: %p %dHz -> 无 DXGI 适配器（虚拟显卡屏，跳过）", cand.mon,
                cand.hz);
        return false;
    }
    ID3D11Device* device = nullptr;
    const HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                         D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                         D3D11_SDK_VERSION, &device, nullptr, nullptr);
    if (FAILED(hr)) {
        logLine("hw-test monitor: %p %dHz -> D3D11CreateDevice 失败 hr=0x%08lX", cand.mon,
                cand.hz, (unsigned long)hr);
        adapter->Release();
        return false;
    }
    logLine("hw-test monitor: %p %dHz -> OK", cand.mon, cand.hz);
    *outMon = mon;
    *outAdapter = adapter;
    *outDevice = device;
    return true;
}

// 槽纹理回读（同设备 staging 拷贝）。"""
assert s.count(old) == 1, 'helper anchor'
s = s.replace(old, new)

# 2) hwTestMain 的选屏+设备块替换
old = """    IDXGIFactory1* factory = nullptr;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    const HMONITOR mon = MonitorFromWindow(target.hwnd(), MONITOR_DEFAULTTONEAREST);
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* out = nullptr;
        bool hit = false;
        for (UINT o = 0; adapter->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC d{};
            hit = SUCCEEDED(out->GetDesc(&d)) && d.Monitor == mon;
            out->Release();
            if (hit) break;
        }
        if (hit) break;
        adapter->Release();
        adapter = nullptr;
    }
    factory->Release();
    ID3D11Device* device = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, nullptr, nullptr);
    if (FAILED(hr) || !adapter) {
        add("d3d11_device", false, "create failed");
        return 1;
    }"""
new = """    IDXGIFactory1* factory = nullptr;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    HMONITOR mon = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    ID3D11Device* device = nullptr;
    for (const MonitorCandidate& cand : collectMonitorCandidates()) {
        if (tryMonitorForDevice(factory, target.hwnd(), cand, &mon, &adapter, &device)) break;
    }
    factory->Release();
    if (!device) {
        add("d3d11_device", false, "无可用的物理适配器（全是虚拟显卡屏？）");
        json::Value out = json::Value::makeObj();
        out.set("type", json::Value::makeStr("selfTestResult"));
        out.set("hw", json::Value::makeBool(false));
        protocol::Output::emit(out);
        return 1;
    }
    add("d3d11_device", true, "adapter ok");"""
assert s.count(old) == 1, 'hwTestMain block'
s = s.replace(old, new)

# 3) hwSoakMain 的同构块替换
old = """    IDXGIFactory1* factory = nullptr;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    const HMONITOR mon = MonitorFromWindow(target.hwnd(), MONITOR_DEFAULTTONEAREST);
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* out = nullptr;
        bool hit = false;
        for (UINT o = 0; adapter->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC d{};
            hit = SUCCEEDED(out->GetDesc(&d)) && d.Monitor == mon;
            out->Release();
            if (hit) break;
        }
        if (hit) break;
        adapter->Release();
        adapter = nullptr;
    }
    factory->Release();
    ID3D11Device* device = nullptr;
    if (!adapter
        || FAILED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                    D3D11_SDK_VERSION, &device, nullptr, nullptr))) {
        protocol::Output::emit(protocol::errorMessage("soak: d3d11 failed", true));
        return 1;
    }"""
new = """    IDXGIFactory1* factory = nullptr;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    HMONITOR mon = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    ID3D11Device* device = nullptr;
    for (const MonitorCandidate& cand : collectMonitorCandidates()) {
        if (tryMonitorForDevice(factory, target.hwnd(), cand, &mon, &adapter, &device)) break;
    }
    factory->Release();
    if (!device) {
        protocol::Output::emit(protocol::errorMessage("soak: no usable physical adapter", true));
        return 1;
    }"""
assert s.count(old) == 1, 'soak block'
s = s.replace(old, new)

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('monitor pick fixed')
