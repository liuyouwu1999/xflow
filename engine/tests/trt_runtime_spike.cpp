// TensorRT 运行时冒烟测试（AI 插帧 R1 路线的全部技术点，独立 exe 不进引擎）：
//   1) cudart64_12.dll / nvinfer_11.dll 动态加载（cuda_abi.h 手写声明 vs 真实 ABI）
//   2) 11.5 头文件 ABI 匹配：createInferRuntime_INTERNAL + 反序列化 plan
//   3) 推理正确性：结构化图案 A/B → t=0.5 应得中间帧（同 rife_onnx_spike 的判据）
//   4) 推理速度：960x512 fp16 单帧毫秒数（预算：每对 21ms 内完成）
//   5) CUDA-D3D11 图形互操作：BGRA8 纹理注册 → cudaArray 直读直写（CPU 零像素拷贝的关键）
//   6) D3D11 fence ↔ CUDA 外部信号量双向握手（采集/合成/AI 三方同步的关键）
// 运行库依赖（全部不入库，tools/fetch_ai_runtime.py 准备）：
//   <exe>/ai/trt/{nvinfer_11.dll, cudart64_12.dll, include/NvInfer*.h}
//   <exe>/ai/model/rife_v425lite_fp16_ai.plan
// 用法：trt_runtime_spike.exe [trt目录] [plan路径]（默认 exe 同级 ai/ 布局）
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "ai/cuda_abi.h"

// TRT 头（构建期下载到 ai/trt/include；版本必须与 DLL 一致，运行时校验）
#include <NvInferRuntime.h>
#include <NvInferVersion.h>

namespace {

constexpr int kW = 960; // 与 plan 固定尺寸一致（fetch_ai_runtime.py 默认值）
constexpr int kH = 512;

// 结构化内容（同 rife_onnx_spike.cpp：平滑底 + 低频条纹 + 移动方块）。
// shiftX ≥ 0：整幅内容右移 shiftX 像素。
std::vector<float> makeFrame(int shiftX)
{
    std::vector<float> f(size_t(3) * kW * kH);
    const int sqX = 200 + shiftX, sqY = 200, sqS = 96;
    for (int c = 0; c < 3; ++c) {
        float* plane = f.data() + size_t(c) * kW * kH;
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                const int sx = x - shiftX;
                float v = 0.25f + 0.15f * float(y) / float(kH);
                v += (((sx % 40) + 40) % 40 < 20) ? 0.2f : -0.2f;
                if (sx >= sqX && sx < sqX + sqS && y >= sqY && y < sqY + sqS) v = 0.95f;
                if (sx < 0) v = 0.05f;
                plane[size_t(y) * kW + x] = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
            }
        }
    }
    return f;
}

// TRT 日志（默认 logger 是 INFO 洪水；这里只要警告以上）
class QuietLogger : public nvinfer1::ILogger {
public:
    void log(Severity severity, const char* msg) noexcept override
    {
        if (severity <= Severity::kWARNING) std::printf("[trt] %s\n", msg);
    }
};

int fails = 0;

} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0); // 崩溃现场也要能看到走到哪一步
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    std::string base = exePath;
    base = base.substr(0, base.find_last_of("\\/") + 1);
    const std::string trtDirN = argc > 1 ? argv[1] : base + "ai\\trt";
    const std::string planPathN = argc > 2 ? argv[2] : base + "ai\\model\\rife_v425lite_fp16_ai.plan";
    const std::wstring trtDir(trtDirN.begin(), trtDirN.end());

    // ---- 1) cudart 动态加载（先于 nvinfer：TRT 运行时内部要找它）----
    std::string reason;
    const xs::ai::cuda::Api* cc = xs::ai::cuda::load(trtDir.c_str(), &reason);
    if (!cc) {
        std::printf("FAIL: %s\n", reason.c_str());
        return 1;
    }
    std::printf("cudart64_12.dll 已加载\n");

    // ---- 2) nvinfer 动态加载 + 版本校验（头文件 vs DLL，ABI 锁死）----
    {
        std::wstring nvPath = trtDir + L"\\nvinfer_11.dll";
        HMODULE nv = LoadLibraryExW(nvPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!nv) {
            std::printf("FAIL: LoadLibrary(nvinfer_11.dll) gle=%lu\n", GetLastError());
            return 1;
        }
        using GetVersionFn = int32_t (*)();
        const auto getVersion = reinterpret_cast<GetVersionFn>(
            reinterpret_cast<void*>(GetProcAddress(nv, "getInferLibVersion")));
        using CreateRuntimeFn = void* (*)(void* logger, int32_t version);
        const auto createRuntime = reinterpret_cast<CreateRuntimeFn>(
            reinterpret_cast<void*>(GetProcAddress(nv, "createInferRuntime_INTERNAL")));
        if (!getVersion || !createRuntime) {
            std::printf("FAIL: nvinfer 导出缺失\n");
            return 1;
        }
        const int32_t dllVer = getVersion();
        std::printf("nvinfer_11.dll 版本 %d.%d.%d.%d（头文件 NV_TENSORRT_VERSION=%d）\n",
                    NV_TENSORRT_MAJOR, NV_TENSORRT_MINOR, NV_TENSORRT_PATCH,
                    NV_TENSORRT_BUILD, dllVer);
        if (dllVer != NV_TENSORRT_VERSION) {
            std::printf("FAIL: 头文件与运行库版本不一致（ABI 锁死）\n");
            return 1;
        }
        QuietLogger logger;
        nvinfer1::IRuntime* runtime =
            static_cast<nvinfer1::IRuntime*>(createRuntime(&logger, NV_TENSORRT_VERSION));
        if (!runtime) {
            std::printf("FAIL: createInferRuntime 返回空（版本/ABI 不符？）\n");
            return 1;
        }

        // ---- 3) plan 反序列化 ----
        FILE* pf = std::fopen(planPathN.c_str(), "rb");
        if (!pf) {
            std::printf("FAIL: plan 打不开 %s（tools/fetch_ai_runtime.py 生成）\n",
                        planPathN.c_str());
            return 1;
        }
        std::fseek(pf, 0, SEEK_END);
        const long sz = std::ftell(pf);
        std::fseek(pf, 0, SEEK_SET);
        std::vector<char> blob((size_t)(sz));
        if (std::fread(blob.data(), 1, blob.size(), pf) != blob.size()) {
            std::printf("FAIL: plan 读不完整\n");
            return 1;
        }
        std::fclose(pf);
        const int64_t t0 = GetTickCount64();
        nvinfer1::ICudaEngine* engine = runtime->deserializeCudaEngine(blob.data(), blob.size());
        std::printf("plan 反序列化 %ldMB 用 %lld ms\n", sz / 1048576,
                    (long long)(GetTickCount64() - t0));
        blob.clear();
        if (!engine) {
            std::printf("FAIL: deserializeCudaEngine\n");
            return 1;
        }
        std::printf("runtime=%p engine=%p\n", (void*)runtime, (void*)engine);
        std::printf("step1: getNbIOTensors=%d\n", engine->getNbIOTensors());
        std::printf("step2: getNbIOTensors=%d\n", engine->getNbIOTensors());
        std::printf("step3: name=%s\n", engine->getName() ? engine->getName() : "?");
        std::printf("step4: ctx create...\n");
        nvinfer1::IExecutionContext* ctx = engine->createExecutionContext();
        if (!ctx) {
            std::printf("FAIL: createExecutionContext\n");
            return 1;
        }

        // ---- 4) 设备缓冲 + 推理（正确性 + 速度）----
        if (cc->cudaSetDevice(0) != 0) {
            std::printf("FAIL: cudaSetDevice %d\n", int(cc->cudaGetLastError()));
            return 1;
        }
        xs::ai::cuda::Stream stream = nullptr;
        if (cc->cudaStreamCreateWithFlags(&stream, 1 /*NonBlocking*/, 0) != 0) {
            std::printf("FAIL: stream create %d\n", int(cc->cudaGetLastError()));
            return 1;
        }
        void *dA = nullptr, *dB = nullptr, *dT = nullptr, *dO = nullptr;
        const size_t planeBytes = size_t(3) * kW * kH * sizeof(float);
        if (cc->cudaMalloc(&dA, planeBytes) || cc->cudaMalloc(&dB, planeBytes)
            || cc->cudaMalloc(&dO, planeBytes) || cc->cudaMalloc(&dT, 4)) {
            std::printf("FAIL: cudaMalloc %d\n", int(cc->cudaGetLastError()));
            return 1;
        }
        if (!ctx->setTensorAddress("img0", dA) || !ctx->setTensorAddress("img1", dB)
            || !ctx->setTensorAddress("timestep", dT)
            || !ctx->setTensorAddress("frame", dO)) {
            std::printf("FAIL: setTensorAddress（plan 张量名变了？）\n");
            return 1;
        }
        const std::vector<float> a = makeFrame(0);
        const std::vector<float> b = makeFrame(8);
        cc->cudaMemcpyAsync(dA, a.data(), planeBytes, xs::ai::cuda::kHostToDevice, stream);
        cc->cudaMemcpyAsync(dB, b.data(), planeBytes, xs::ai::cuda::kHostToDevice, stream);

        // 预热 + 计时（同一对、t=0.5）
        float t = 0.5f;
        cc->cudaMemcpyAsync(dT, &t, 4, xs::ai::cuda::kHostToDevice, stream);
        ctx->enqueueV3(stream);
        cc->cudaStreamSynchronize(stream);
        LARGE_INTEGER f{}, t0q{}, t1q{};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0q);
        constexpr int kN = 30;
        for (int i = 0; i < kN; ++i) ctx->enqueueV3(stream);
        cc->cudaStreamSynchronize(stream);
        QueryPerformanceCounter(&t1q);
        const double ms = double(t1q.QuadPart - t0q.QuadPart) / f.QuadPart * 1000.0 / kN;
        std::printf("TensorRT fp16: %.2f ms/帧 (%dx%d) —— 预算每对 21ms\n", ms, kW, kH);
        if (ms > 14.0) ++fails;

        // 正确性：t=0.5 → 期望 pattern(x-4)；t=0.25 → pattern(x-2)
        struct Case {
            float t;
            int shift;
        };
        std::vector<float> out(planeBytes / sizeof(float));
        for (const Case c : {Case{0.5f, 4}, Case{0.25f, 2}, Case{0.75f, 6}}) {
            cc->cudaMemcpyAsync(dT, &c.t, 4, xs::ai::cuda::kHostToDevice, stream);
            if (!ctx->enqueueV3(stream) || cc->cudaStreamSynchronize(stream) != 0) {
                std::printf("FAIL: enqueue t=%.2f err=%d\n", c.t, int(cc->cudaGetLastError()));
                ++fails;
                continue;
            }
            cc->cudaMemcpyAsync(out.data(), dO, planeBytes, xs::ai::cuda::kDeviceToHost, stream);
            cc->cudaStreamSynchronize(stream);
            const auto expect = makeFrame(c.shift);
            double maxD = 0.0, sumD = 0.0;
            for (size_t i = 0; i < expect.size(); ++i) {
                const double d = std::abs(double(out[i]) - expect[i]);
                maxD = maxD > d ? maxD : d;
                sumD += d;
            }
            std::printf("t=%.2f 期望右移 %dpx: 最大差 %.3f 平均差 %.4f (0..1 尺度)\n", c.t,
                        c.shift, maxD, sumD / expect.size());
            if (maxD > 0.25 || sumD / expect.size() > 0.03) ++fails;
        }

        // ---- 5) CUDA-D3D11 图形互操作（BGRA8 纹理 → cudaArray 直读）----
        {
            ID3D11Device* dev = nullptr;
            ID3D11DeviceContext* dctx = nullptr;
            if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                         nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr,
                                         &dctx))) {
                std::printf("FAIL: D3D11CreateDevice\n");
                ++fails;
            } else {
                constexpr int kIW = 128, kIH = 64;
                // 已知图案：x=字节列（0..3），行重复
                std::vector<uint8_t> px(size_t(kIW) * 4 * kIH);
                for (size_t i = 0; i < px.size(); i += 4) {
                    px[i] = uint8_t(i % 251);
                    px[i + 1] = uint8_t(i % 127);
                    px[i + 2] = uint8_t(i % 63);
                    px[i + 3] = 0xFF;
                }
                D3D11_TEXTURE2D_DESC td{};
                td.Width = kIW;
                td.Height = kIH;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                ID3D11Texture2D* tex = nullptr;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) {
                    std::printf("FAIL: 互操作纹理创建\n");
                    ++fails;
                } else {
                    // 共享 fence：D3D11 写完 → CUDA 读之前握手（显式同步，不赌 map 语义）
                    ID3D11Device5* d5 = nullptr;
                    ID3D11Fence* fence = nullptr;
                    HANDLE fenceNt = nullptr;
                    dev->QueryInterface(IID_PPV_ARGS(&d5));
                    d5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence));
                    fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceNt);
                    dctx->UpdateSubresource(tex, 0, nullptr, px.data(), kIW * 4, 0);
                    if (dctx) {
                        ID3D11DeviceContext4* c4 = nullptr;
                        dctx->QueryInterface(IID_PPV_ARGS(&c4));
                        c4->Signal(fence, 1);
                        c4->Release();
                    }
                    dctx->Flush();

                    xs::ai::cuda::ExternalSemaphore sem = nullptr;
                    xs::ai::cuda::ExternalSemaphoreHandleDesc hd{};
                    hd.type = xs::ai::cuda::kHandleD3D11Fence;
                    hd.handle.win32.handle = fenceNt;
                    if (cc->cudaImportExternalSemaphore(&sem, &hd) != 0) {
                        std::printf("FAIL: cudaImportExternalSemaphore %d\n",
                                    int(cc->cudaGetLastError()));
                        ++fails;
                    } else {
                        xs::ai::cuda::ExternalSemaphoreWaitParams wp{};
                        wp.params.fence.value = 1;
                        if (cc->cudaWaitExternalSemaphoresAsync(&sem, &wp, 1, stream) != 0) {
                            std::printf("FAIL: cudaWaitExternalSemaphoresAsync %d\n",
                                        int(cc->cudaGetLastError()));
                            ++fails;
                        }
                        xs::ai::cuda::GraphicsResource reg = nullptr;
                        if (cc->cudaGraphicsD3D11RegisterResource(
                                &reg, tex, xs::ai::cuda::kRegisterReadOnly)
                            != 0) {
                            std::printf("FAIL: RegisterResource %d\n",
                                        int(cc->cudaGetLastError()));
                            ++fails;
                        } else {
                            cc->cudaGraphicsResourceSetMapFlags(reg,
                                                                xs::ai::cuda::kMapReadOnly);
                            void* dPix = nullptr;
                            cc->cudaMalloc(&dPix, px.size());
                            if (cc->cudaGraphicsMapResources(1, &reg, stream) != 0) {
                                std::printf("FAIL: MapResources %d\n",
                                            int(cc->cudaGetLastError()));
                                ++fails;
                            } else {
                                xs::ai::cuda::Array arr = nullptr;
                                cc->cudaGraphicsSubResourceGetMappedArray(&arr, reg, 0, 0);
                                // 注意 width 参数是**字节**宽（FromArray 系列按字节算）
                                cc->cudaMemcpy2DFromArrayAsync(
                                    dPix, uint64_t(kIW) * 4, arr, 0, 0, uint64_t(kIW) * 4,
                                    kIH, xs::ai::cuda::kDeviceToDevice, stream);
                                cc->cudaGraphicsUnmapResources(1, &reg, stream);
                                cc->cudaStreamSynchronize(stream);
                                std::vector<uint8_t> back(px.size());
                                cc->cudaMemcpyAsync(back.data(), dPix, px.size(),
                                                    xs::ai::cuda::kDeviceToHost, stream);
                                cc->cudaStreamSynchronize(stream);
                                if (std::memcmp(back.data(), px.data(), px.size()) != 0) {
                                    std::printf("FAIL: 互操作读回内容不一致\n");
                                    ++fails;
                                } else {
                                    std::printf("互操作读回 OK（%dx%d BGRA8 → cudaArray 逐字节一致）\n",
                                                kIW, kIH);
                                }
                                // 反向：CUDA 写 → D3D11 读（AI 输出 → 合成 SRV 的路径）
                                {
                                    for (size_t i = 0; i < px.size(); i += 4) {
                                        px[i] = 0x11;
                                        px[i + 1] = 0x22;
                                        px[i + 2] = 0x33;
                                        px[i + 3] = 0xFF;
                                    }
                                    ID3D11Texture2D* tex2 = nullptr;
                                    dev->CreateTexture2D(&td, nullptr, &tex2);
                                    xs::ai::cuda::GraphicsResource reg2 = nullptr;
                                    if (cc->cudaGraphicsD3D11RegisterResource(&reg2, tex2, 0)
                                            == 0
                                        && cc->cudaGraphicsMapResources(1, &reg2, stream) == 0) {
                                        xs::ai::cuda::Array arr2 = nullptr;
                                        cc->cudaGraphicsSubResourceGetMappedArray(&arr2, reg2,
                                                                                  0, 0);
                                        cc->cudaMemcpy2DToArrayAsync(
                                            arr2, 0, 0, dPix, uint64_t(kIW) * 4,
                                            uint64_t(kIW) * 4, kIH,
                                            xs::ai::cuda::kDeviceToDevice, stream);
                                        cc->cudaGraphicsUnmapResources(1, &reg2, stream);
                                        // CUDA 写完 → D3D11 读之前握手（反向）
                                        xs::ai::cuda::ExternalSemaphoreSignalParams sp{};
                                        sp.params.fence.value = 2;
                                        cc->cudaSignalExternalSemaphoresAsync(&sem, &sp, 1,
                                                                              stream);
                                        cc->cudaStreamSynchronize(stream);
                                        // CPU 等 fence=2（SetEventOnCompletion）
                                        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                                        fence->SetEventOnCompletion(2, ev);
                                        const DWORD w = WaitForSingleObject(ev, 2000);
                                        // CPU 回读：staging 拷贝 + Map
                                        D3D11_TEXTURE2D_DESC sd = td;
                                        sd.Usage = D3D11_USAGE_STAGING;
                                        sd.BindFlags = 0;
                                        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                                        ID3D11Texture2D* stag = nullptr;
                                        dev->CreateTexture2D(&sd, nullptr, &stag);
                                        dctx->CopyResource(stag, tex2);
                                        D3D11_MAPPED_SUBRESOURCE m{};
                                        dctx->Map(stag, 0, D3D11_MAP_READ, 0, &m);
                                        bool ok2 = w == WAIT_OBJECT_0 && m.pData;
                                        if (ok2) {
                                            const uint8_t* q =
                                                static_cast<const uint8_t*>(m.pData);
                                            for (size_t i = 0; i < px.size(); i += 4) {
                                                if (q[i] != 0x11 || q[i + 1] != 0x22
                                                    || q[i + 2] != 0x33) {
                                                    ok2 = false;
                                                    break;
                                                }
                                            }
                                        }
                                        dctx->Unmap(stag, 0);
                                        if (ok2) {
                                            std::printf("互操作写入 OK（CUDA → BGRA8 纹理 + fence 握手 CPU 收到）\n");
                                        } else {
                                            std::printf("FAIL: 反向写入/fence 握手（w=%lu）\n",
                                                        (unsigned long)w);
                                            ++fails;
                                        }
                                        CloseHandle(ev);
                                        stag->Release();
                                        tex2->Release();
                                        cc->cudaGraphicsUnregisterResource(reg2);
                                    } else {
                                        std::printf("FAIL: 反向注册/映射 %d\n",
                                                    int(cc->cudaGetLastError()));
                                        ++fails;
                                    }
                                }
                                cc->cudaFree(dPix);
                                cc->cudaGraphicsUnregisterResource(reg);
                            }
                        }
                        if (sem) cc->cudaDestroyExternalSemaphore(sem);
                    }
                    if (fenceNt) CloseHandle(fenceNt);
                    if (fence) fence->Release();
                    if (d5) d5->Release();
                    tex->Release();
                }
                dctx->Release();
                dev->Release();
            }
        }

        // 收尾（探针通过后的正常路径；崩溃在收尾也要能报告前面的结果）。
        // TRT 10 起 destroy() 已移除：对象直接 delete（引用计数式析构）。
        cc->cudaStreamDestroy(stream);
        delete ctx;
        delete engine;
        delete runtime;
    }

    std::printf(fails ? "TRT-SPIKE FAIL (%d)\n" : "TRT-SPIKE PASS\n", fails);
    return fails ? 1 : 0;
}
