// M2a prototype: per-refresh-tick synthesis with pre-seeded optical flow
// (one-off code, not part of the engine — plan task M2a.1).
//
//   --gpu-only  (default) no swapchain: dispatch per tick + timestamp queries
//               -> synth GPU time distribution. Runs on any display (incl. the
//               32Hz virtual display that breaks D3D12 flip).
//   --present   full mode: flip swapchain + Present -> delta / wake jitter.
//               Physical screens only (see M1 review doc).
//
// Output (JSON lines on stdout -> docs/m2a-numbers.md):
//   synthGpuMs p50/p95/p99, wake jitter, timestamp frequency, adapter name.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <timeapi.h>
#include <avrt.h>

#include <shaders/synth.h> // -I<build>/<cfg>（build_local / CMake 均提供）

namespace {

double g_qpcInvMs = 0.0;
int64_t qpcNow()
{
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}
double deltaMs(int64_t a, int64_t b) { return double(b - a) * g_qpcInvMs; }

[[noreturn]] void die(const char* what, HRESULT hr)
{
    std::fprintf(stderr, "fatal: %s failed hr=0x%08lX\n", what, (unsigned long)hr);
    std::exit(1);
}

void flushOut() { std::fflush(stdout); }

struct Upload {
    ID3D12Resource* buf = nullptr;
    uint8_t* mapped = nullptr;
};

Upload makeUpload(ID3D12Device* dev, SIZE_T bytes)
{
    Upload u;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&u.buf))))
        die("CreateCommittedResource(upload)", E_FAIL);
    D3D12_RANGE zero{};
    if (FAILED(u.buf->Map(0, &zero, reinterpret_cast<void**>(&u.mapped))))
        die("Map(upload)", E_FAIL);
    return u;
}

ID3D12Resource* makeTex2D(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                          D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES init)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Flags = flags;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, init, nullptr,
                                            IID_PPV_ARGS(&r))))
        die("CreateCommittedResource(tex)", E_FAIL);
    return r;
}

// Frame A: gradient + checker; frame B: same content shifted 8px (seeded motion)
void fillFrameBgra(uint8_t* base, UINT pitch, UINT w, UINT h, int shift)
{
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            const int sx = (int(x) + shift) % int(w);
            const bool checker = ((sx / 64) + (int(y) / 64)) % 2 == 0;
            uint8_t* px = base + y * pitch + x * 4;
            px[0] = uint8_t(x % 256);   // B
            px[1] = uint8_t(y % 256);   // G
            px[2] = checker ? 200 : 40; // R
            px[3] = 255;
        }
    }
}

double percentile(std::vector<double>& v, double q)
{
    std::sort(v.begin(), v.end());
    if (v.empty()) return 0.0;
    const size_t idx = std::min(v.size() - 1, size_t(double(v.size()) * q + 0.5));
    return v[idx];
}

D3D12_RESOURCE_BARRIER trans(ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                             D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return b;
}

} // namespace

int main(int argc, char** argv)
{
    bool presentMode = false;
    UINT w = 1920, h = 1080;
    int ticks = 600;
    int repeat = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--present") presentMode = true;
        else if (a == "--w" && i + 1 < argc) w = UINT(atoi(argv[++i]));
        else if (a == "--h" && i + 1 < argc) h = UINT(atoi(argv[++i]));
        else if (a == "--ticks" && i + 1 < argc) ticks = atoi(argv[++i]);
        else if (a == "--repeat" && i + 1 < argc) repeat = atoi(argv[++i]);
    }
    if (presentMode) {
        std::fprintf(stderr,
                     "present mode requires a physical screen (virtual display breaks D3D12 "
                     "flip, see M1 review doc); use --gpu-only here\n");
        return 2;
    }

    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    g_qpcInvMs = 1000.0 / double(f.QuadPart);
    timeBeginPeriod(1);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        DWORD idx = 0;
        if (const HANDLE m = AvSetMmThreadCharacteristicsW(L"Games", &idx))
            AvSetMmThreadPriority(m, AVRT_PRIORITY_CRITICAL);
    }

    // 调试层尝试（需可选组件 Graphics Tools；不可用则照跑）
    {
        using GetDebugFn = HRESULT(WINAPI*)(const IID&, void**);
        HMODULE d3d12mod = LoadLibraryW(L"d3d12.dll");
        const auto getDebug = reinterpret_cast<GetDebugFn>(
            reinterpret_cast<void*>(GetProcAddress(d3d12mod, "D3D12GetDebugInterface")));
        ID3D12Debug* dbg = nullptr;
        if (getDebug && SUCCEEDED(getDebug(IID_PPV_ARGS(&dbg)))) {
            dbg->EnableDebugLayer();
            dbg->Release();
            std::printf("{\"type\":\"protoNote\",\"msg\":\"debug layer enabled\"}\n");
        } else {
            std::printf("{\"type\":\"protoNote\",\"msg\":\"debug layer unavailable\"}\n");
        }
        flushOut();
    }

    IDXGIFactory5* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) die("factory", E_FAIL);
    IDXGIAdapter1* adapter = nullptr;
    factory->EnumAdapters1(0, &adapter);
    wchar_t desc[128] = L"?";
    DXGI_ADAPTER_DESC1 ad{};
    if (SUCCEEDED(adapter->GetDesc1(&ad))) lstrcpynW(desc, ad.Description, 128);

    ID3D12Device* dev = nullptr;
    const HRESULT hrDev = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0,
                                            IID_PPV_ARGS(&dev));
    if (FAILED(hrDev)) die("D3D12CreateDevice", hrDev);
    // InfoQueue 抽取（每 tick 后打印校验消息，前几条）
    ID3D12InfoQueue* infoQ = nullptr;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&infoQ)))) {
        std::printf("{\"type\":\"protoNote\",\"msg\":\"info queue available\"}\n");
    } else {
        std::printf("{\"type\":\"protoNote\",\"msg\":\"info queue unavailable\"}\n");
    }
    flushOut();
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) die("queue", E_FAIL);
    UINT64 tsFreq = 1;
    queue->GetTimestampFrequency(&tsFreq);

    // Seeded inputs
    Upload upA = makeUpload(dev, SIZE_T(w) * h * 4);
    Upload upB = makeUpload(dev, SIZE_T(w) * h * 4);
    fillFrameBgra(upA.mapped, w * 4, w, h, 0);
    fillFrameBgra(upB.mapped, w * 4, w, h, 8);
    Upload upFlow = makeUpload(dev, SIZE_T(w) * h * 8); // uniform field (8,4) px/frame
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            auto* fv = reinterpret_cast<float*>(upFlow.mapped + (SIZE_T(y) * w + x) * 8);
            fv[0] = 8.0f;
            fv[1] = 4.0f;
        }
    }
    Upload upConf = makeUpload(dev, SIZE_T(w) * h);
    std::memset(upConf.mapped, 0xFF, SIZE_T(w) * h);

    ID3D12Resource* texA = makeTex2D(dev, w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                     D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* texB = makeTex2D(dev, w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                     D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* flowF = makeTex2D(dev, w, h, DXGI_FORMAT_R32G32_FLOAT,
                                      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* flowB = makeTex2D(dev, w, h, DXGI_FORMAT_R32G32_FLOAT,
                                      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* conf = makeTex2D(dev, w, h, DXGI_FORMAT_R8_UNORM,
                                     D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* outTex = makeTex2D(dev, w, h, DXGI_FORMAT_R8G8B8A8_UNORM,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    ID3D12CommandAllocator* alloc = nullptr;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))))
        die("alloc", E_FAIL);
    ID3D12GraphicsCommandList* list = nullptr;
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                      IID_PPV_ARGS(&list))))
        die("list", E_FAIL);

    // Upload once + transition to COMMON (zero-barrier reads later, same as shared tex)
    list->Close();
    alloc->Reset();
    list->Reset(alloc, nullptr);
    auto copyUpload = [&](ID3D12Resource* tex, const Upload& up, UINT rowPitch, DXGI_FORMAT fmt) {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = tex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = up.buf;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Footprint.Width = w;
        src.PlacedFootprint.Footprint.Height = h;
        src.PlacedFootprint.Footprint.Depth = 1;
        src.PlacedFootprint.Footprint.RowPitch = rowPitch;
        src.PlacedFootprint.Footprint.Format = fmt;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    };
    copyUpload(texA, upA, w * 4, DXGI_FORMAT_B8G8R8A8_UNORM);
    copyUpload(texB, upB, w * 4, DXGI_FORMAT_B8G8R8A8_UNORM);
    copyUpload(flowF, upFlow, w * 8, DXGI_FORMAT_R32G32_FLOAT);
    copyUpload(flowB, upFlow, w * 8, DXGI_FORMAT_R32G32_FLOAT);
    copyUpload(conf, upConf, w, DXGI_FORMAT_R8_UNORM);
    ID3D12Resource* toCommon[5] = {texA, texB, flowF, flowB, conf};
    for (ID3D12Resource* r : toCommon) {
        D3D12_RESOURCE_BARRIER b = trans(r, D3D12_RESOURCE_STATE_COPY_DEST,
                                         D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &b);
    }
    list->Close();
    ID3D12CommandList* cl = list;
    queue->ExecuteCommandLists(1, &cl);

    ID3D12Fence* fence = nullptr;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fenceVal = 0;
    auto flushGpu = [&] {
        queue->Signal(fence, ++fenceVal);
        fence->SetEventOnCompletion(fenceVal, fenceEvent);
        WaitForSingleObject(fenceEvent, 5000);
    };
    flushGpu(); // 上传完成

    // Descriptors: 5 SRV + 1 UAV in one shader-visible heap
    ID3D12DescriptorHeap* heap = nullptr;
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 6;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) die("heap", E_FAIL);
    }
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = heap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = heap->GetGPUDescriptorHandleForHeapStart();
    auto cpuAt = [&](UINT i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = cpu0;
        h.ptr += SIZE_T(i) * inc;
        return h;
    };
    auto gpuAt = [&](UINT i) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = gpu0;
        h.ptr += SIZE_T(i) * inc;
        return h;
    };
    auto makeSrv = [&](ID3D12Resource* r, DXGI_FORMAT fmt, UINT slot) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(r, &d, cpuAt(slot));
    };
    makeSrv(texA, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    makeSrv(texB, DXGI_FORMAT_B8G8R8A8_UNORM, 1);
    makeSrv(flowF, DXGI_FORMAT_R32G32_FLOAT, 2);
    makeSrv(flowB, DXGI_FORMAT_R32G32_FLOAT, 3);
    makeSrv(conf, DXGI_FORMAT_R8_UNORM, 4);
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(outTex, nullptr, &d, cpuAt(5));
    }

    // Root signature: SRV table + UAV table + 4 root constants + static point sampler
    ID3D12RootSignature* rs = nullptr;
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 5;
        srvRange.BaseShaderRegister = 0;
        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1;
        uavRange.BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable.NumDescriptorRanges = 1;
        params[0].DescriptorTable.pDescriptorRanges = &srvRange;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &uavRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants.Num32BitValues = 4;
        params[2].Constants.ShaderRegister = 0;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.MaxLOD = D3D12_FLOAT32_MAX;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 3;
        rd.pParameters = params;
        rd.NumStaticSamplers = 1;
        rd.pStaticSamplers = &samp;
        rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*,
                                             D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**,
                                             ID3DBlob**);
        const HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
        const auto serialize = reinterpret_cast<SerializeFn>(
            reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")));
        ID3DBlob* blob = nullptr;
        ID3DBlob* err = nullptr;
        if (!serialize || FAILED(serialize(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
            die("SerializeRootSignature", E_FAIL);
        if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(),
                                            blob->GetBufferSize(), IID_PPV_ARGS(&rs))))
            die("CreateRootSignature", E_FAIL);
    }

    ID3D12PipelineState* pso = nullptr;
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs;
        pd.CS.pShaderBytecode = xs::shaders::synth;
        pd.CS.BytecodeLength = xs::shaders::synth_len;
        if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso))))
            die("CreateComputePipelineState", E_FAIL);
    }

    ID3D12QueryHeap* qheap = nullptr;
    {
        D3D12_QUERY_HEAP_DESC qhd{};
        qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qhd.Count = 2;
        if (FAILED(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qheap)))) die("qheap", E_FAIL);
    }
    ID3D12Resource* tsReadback = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = sizeof(uint64_t) * 2;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&tsReadback))))
            die("tsReadback", E_FAIL);
    }

    double refreshHz = 60.0;
    {
        const HWND cw = GetConsoleWindow();
        const HMONITOR mon = MonitorFromWindow(cw ? cw : GetDesktopWindow(),
                                               MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
                && dm.dmDisplayFrequency > 1)
                refreshHz = double(dm.dmDisplayFrequency);
        }
    }
    HANDLE beat = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    std::vector<double> gpuMs;
    std::vector<double> jitterMs;
    gpuMs.reserve(size_t(ticks));
    jitterMs.reserve(size_t(ticks));
    const int phiTicks = std::max(1, int(refreshHz / 30.0 + 0.5)); // assume 30fps source

    std::printf("{\"type\":\"proto\",\"mode\":\"gpu-only\",\"w\":%u,\"h\":%u,\"ticks\":%d,"
                "\"refreshHz\":%.3f,\"phiTicksPerFrame\":%d,\"tsFreq\":%llu,\"gpu\":\"%ls\"}\n",
                w, h, ticks, refreshHz, phiTicks, (unsigned long long)tsFreq, desc);
    flushOut();

    for (int t = 0; t < ticks; ++t) {
        LARGE_INTEGER due{};
        due.QuadPart = -int64_t(1e7 / refreshHz);
        SetWaitableTimer(beat, &due, 0, nullptr, nullptr, FALSE);
        const int64_t tPlanned = qpcNow() + int64_t((1e7 / refreshHz) * g_qpcInvMs * 1000.0);
        if (WaitForSingleObject(beat, 1000) == WAIT_TIMEOUT) break;
        const int64_t tWake = qpcNow();
        jitterMs.push_back(deltaMs(tPlanned, tWake) < 0 ? 0.0 : deltaMs(tPlanned, tWake));

        const float phi = float((t % phiTicks) + 1) / float(phiTicks);
        const HRESULT hrAR = alloc->Reset();
        const HRESULT hrLR = list->Reset(alloc, nullptr);
        ID3D12DescriptorHeap* heaps[] = {heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetPipelineState(pso); // 审阅教训：漏了这句 dispatch 全是官方 no-op
        list->SetComputeRootSignature(rs);
        list->SetComputeRootDescriptorTable(0, gpuAt(0));
        list->SetComputeRootDescriptorTable(1, gpuAt(5));
        const float consts[4] = {phi, float(w), float(h), 0.0f};
        list->SetComputeRoot32BitConstants(2, 4, consts, 0);
        list->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
        D3D12_RESOURCE_BARRIER uavB{};
        uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        for (int r = 0; r < repeat; ++r) {
            list->Dispatch(UINT((w + 7) / 8), UINT((h + 7) / 8), 1);
            if (r + 1 < repeat) list->ResourceBarrier(1, &uavB);
        }
        list->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
        D3D12_RESOURCE_BARRIER b = trans(outTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &b);
        list->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, tsReadback, 0);
        b = trans(outTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &b);
        const HRESULT hrC = list->Close();
        const int64_t subT = qpcNow();
        queue->ExecuteCommandLists(1, &cl);
        flushGpu();
        if (infoQ) {
            const UINT64 n = infoQ->GetNumStoredMessages();
            UINT printed = 0;
            for (UINT64 i = 0; i < n && printed < 3; ++i) {
                SIZE_T len = 0;
                if (SUCCEEDED(infoQ->GetMessage(i, nullptr, &len)) && len) {
                    std::vector<char> buf(len);
                    if (SUCCEEDED(infoQ->GetMessage(
                            i, reinterpret_cast<D3D12_MESSAGE*>(buf.data()), &len))) {
                        const auto* m = reinterpret_cast<const D3D12_MESSAGE*>(buf.data());
                        const std::string d = m->pDescription ? m->pDescription : "";
                        const bool rel = d.find("Dispatch") != std::string::npos
                            || d.find("Pipeline") != std::string::npos
                            || d.find("Root") != std::string::npos
                            || d.find("Shader") != std::string::npos
                            || d.find("escriptor") != std::string::npos
                            || d.find("UAV") != std::string::npos
                            || d.find("resource") != std::string::npos
                            || d.find("Resource") != std::string::npos;
                        if (!rel) continue;
                        std::printf("d3d12msg: %.500s\n", d.c_str());
                        ++printed;
                    }
                }
            }
            infoQ->ClearStoredMessages();
            flushOut();
        }
        const int64_t doneT = qpcNow();
        if (int(gpuMs.size()) < 3) {
            std::printf("rawProbe: tick=%d allocReset=0x%08lX listReset=0x%08lX close=0x%08lX cpuSubmitToDone=%.3fms\n",
                        t, (unsigned long)hrAR, (unsigned long)hrLR, (unsigned long)hrC,
                        deltaMs(subT, doneT));
        }

        uint64_t ts[2] = {};
        void* mapped = nullptr;
        D3D12_RANGE rr{};
        if (SUCCEEDED(tsReadback->Map(0, &rr, &mapped))) {
            std::memcpy(ts, mapped, sizeof(ts));
            D3D12_RANGE none{};
            tsReadback->Unmap(0, &none);
            if (int(gpuMs.size()) < 3) {
                std::printf("rawProbe: tick=%d ts0=%llu ts1=%llu delta=%llu\n", t,
                            (unsigned long long)ts[0], (unsigned long long)ts[1],
                            (unsigned long long)(ts[1] - ts[0]));
            }
            gpuMs.push_back(double(ts[1] - ts[0]) * 1000.0 / double(tsFreq));
        }
    }

    if (!gpuMs.empty()) {
        double worst = 0.0;
        for (double v : gpuMs) worst = std::max(worst, v);
        std::printf("{\"type\":\"protoResult\",\"n\":%zu,\"synthGpuMs\":"
                    "{\"p50\":%.4f,\"p95\":%.4f,\"p99\":%.4f,\"max\":%.4f},"
                    "\"wakeJitterMs\":{\"p50\":%.4f,\"p95\":%.4f},\"p95Over16p7\":%.5f}\n",
                    gpuMs.size(), percentile(gpuMs, 0.5), percentile(gpuMs, 0.95),
                    percentile(gpuMs, 0.99), worst, percentile(jitterMs, 0.5),
                    percentile(jitterMs, 0.95), percentile(gpuMs, 0.95) / 16.7);
    } else {
        std::printf("{\"type\":\"protoResult\",\"n\":0}\n");
    }
    flushOut();
    return 0;
}
