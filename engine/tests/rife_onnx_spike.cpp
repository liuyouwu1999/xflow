// RIFE ONNX spike（不进引擎，先量数据）：加载 onnxruntime.dll（DirectML EP），跑 RIFE 4.25 lite，
// 回答两个问题：
//   1) 半分辨率（960x512）一次推理多少毫秒（我们的预算：每拍 ≤3~4ms，144Hz）；
//   2) 输出对不对：A=pattern(x)、B=pattern(x-8px)、t=0.5 → 输出应等于 pattern(x-4px)；
//      t=0.25 → pattern(x-2px)。逐像素算最大/平均差。
// 运行时依赖（全部不入库）：build/local/ai/ort/runtimes/win-x64/native/onnxruntime.dll、
// build/local/ai/model/rife_v425lite.onnx（MIT； Practical-RIFE）。
// 头文件同样在构建期下载（-I 指向 ai/ort/build/native/include），仓库只保留本 .cpp。
//
// 用法：rife_onnx_spike.exe [ort目录] [模型路径]
//   默认 ort目录 = <exe目录>/ai/ort/runtimes/win-x64/native
//   默认模型    = <exe目录>/ai/model/rife_v425lite.onnx
#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// onnxruntime C++ 头（构建期下载，见文件头）。动态加载，不走链接。
#define ORT_API_MANUAL_INIT
// MinGW/zig 的 SAL 头没有这些注解宏（MSVC SDK 头才有）：置空即可
#ifndef _Frees_ptr_opt_
#define _Frees_ptr_opt_
#endif
#ifndef _In_
#define _In_
#endif
#ifndef _In_opt_
#define _In_opt_
#endif
#include <onnxruntime_cxx_api.h>
// 不含 dml_provider_factory.h（它拉 DirectML.h，整套 DML 头不想为 spike 下载）：
// 只需要这一个导出函数的原型，签名与官方头一致。
extern "C" {
struct OrtStatus;
OrtStatus* ORT_API_CALL OrtSessionOptionsAppendExecutionProvider_DML(OrtSessionOptions*, int device_id);
}

namespace {

constexpr int kW = 960; // 64 的倍数（模型约束）
constexpr int kH = 512;

// 结构化内容（平滑底 + 低频条纹 + 移动方块）：随机高频噪声会让任何光流/插帧模型的
// 多尺度对应失败——真实画面有结构，测试内容必须像真实画面。
// 内容(x,y)：底 = 0.25 + 0.15*(y/H)；条纹 = x 每 40px 一对黑白（低频）；方块 = 96px 亮块。
// shiftX ≥ 0：整幅内容右移 shiftX 像素（读取 x-shiftX，出界补 0.05）。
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

} // namespace

int main(int argc, char** argv)
{
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    std::string base = exePath;
    base = base.substr(0, base.find_last_of("\\/") + 1);
    const std::string ortDir = argc > 1 ? argv[1] : base + "ai\\ort\\runtimes\\win-x64\\native";
    const std::string modelPathN = argc > 2 ? argv[2] : base + "ai\\model\\rife_v425lite.onnx";
    wchar_t modelPath[MAX_PATH] = {};
    MultiByteToWideChar(CP_UTF8, 0, modelPathN.c_str(), -1, modelPath, MAX_PATH);

    const std::string dll = ortDir + "\\onnxruntime.dll";
    HMODULE ort = LoadLibraryA(dll.c_str());
    if (!ort) {
        std::printf("FAIL: LoadLibrary(%s) err=%lu\n", dll.c_str(), GetLastError());
        return 1;
    }
    using GetApiBaseFn = const OrtApiBase* (*)(void);
    auto getBase = reinterpret_cast<GetApiBaseFn>(
        reinterpret_cast<void*>(GetProcAddress(ort, "OrtGetApiBase")));
    if (!getBase) {
        std::printf("FAIL: OrtGetApiBase missing\n");
        return 1;
    }
    Ort::InitApi(getBase()->GetApi(ORT_API_VERSION)); // ORT_API_MANUAL_INIT
    auto appendDml = reinterpret_cast<decltype(&OrtSessionOptionsAppendExecutionProvider_DML)>(
        reinterpret_cast<void*>(GetProcAddress(ort, "OrtSessionOptionsAppendExecutionProvider_DML")));
    // 新入口（1.19+）：GetExecutionProviderApi("DML") → OrtDmlApi*，DML2 支持 HighPerformance 偏好
    struct OrtDmlDeviceOptionsRaw { int Preference; unsigned Filter; };
    struct OrtDmlApiRaw {
        OrtStatus* (ORT_API_CALL* SessionOptionsAppendExecutionProvider_DML)(OrtSessionOptions*, int);
        OrtStatus* (ORT_API_CALL* SessionOptionsAppendExecutionProvider_DML1)(OrtSessionOptions*, void*, void*);
        OrtStatus* (ORT_API_CALL* CreateGPUAllocationFromD3DResource)(void*, void**);
        OrtStatus* (ORT_API_CALL* FreeGPUAllocation)(void*);
        OrtStatus* (ORT_API_CALL* GetD3D12ResourceFromAllocation)(OrtAllocator*, void*, void**);
        OrtStatus* (ORT_API_CALL* SessionOptionsAppendExecutionProvider_DML2)(OrtSessionOptions*, OrtDmlDeviceOptionsRaw*);
    };
    OrtDmlApiRaw* dmlApi = nullptr;
    {
        const void* pa = nullptr;
        const char* epName = "DML";
        if (Ort::GetApi().GetExecutionProviderApi &&
            Ort::GetApi().GetExecutionProviderApi(epName, 1, &pa) == nullptr && pa) {
            dmlApi = (OrtDmlApiRaw*)pa;
        }
    }

    int fails = 0;
    try {
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "rife-spike");
        Ort::SessionOptions so;
        {
            // RIFE_PROFILE=路径 → 输出 ORT 性能剖析 JSON（哪些算子吃时间）
            char pf[MAX_PATH] = {};
            if (GetEnvironmentVariableA("RIFE_PROFILE", pf, MAX_PATH) > 0) {
                wchar_t wp[MAX_PATH] = {};
                MultiByteToWideChar(CP_UTF8, 0, pf, -1, wp, MAX_PATH);
                so.EnableProfiling(wp);
            }
        }
        // 先试 DirectML（device 0），不行退 CPU（只验证正确性，速度不算数）
        bool dml = false;
        const bool forceCpu = argc > 3 && std::strcmp(argv[3], "cpu") == 0;
        if (forceCpu) std::printf("(指定 cpu: 仅 CPU EP)");
        try {
            if (forceCpu) {
                std::printf("(指定 cpu: 仅 CPU EP)\n");
            } else if (dmlApi && dmlApi->SessionOptionsAppendExecutionProvider_DML2) {
                OrtDmlDeviceOptionsRaw opts{1 /*HighPerformance*/, 1 /*GPU*/};
                Ort::ThrowOnError(dmlApi->SessionOptionsAppendExecutionProvider_DML2(so, &opts));
                dml = true;
                std::printf("EP = DML2 (HighPerformance)\n");
            } else if (appendDml) {
                Ort::ThrowOnError(appendDml(so, 0));
                dml = true;
                std::printf("EP = DML(旧入口)\n");
            } else {
                std::printf("DML 入口缺失，退 CPU\n");
            }
        } catch (const Ort::Exception& e) {
            std::printf("DML EP 不可用（%s），退 CPU\n", e.what());
        }
        Ort::Session session(env, modelPath, so);

        auto makeTensor = [&](const std::vector<float>& d) {
            return Ort::Value::CreateTensor<float>(
                Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault),
                const_cast<float*>(d.data()), d.size(),
                std::array<int64_t, 4>{1, 3, kH, kW}.data(), 4);
        };
        auto makeT = [&](float t) {
            return Ort::Value::CreateTensor<float>(
                Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault),
                &t, 1, std::array<int64_t, 4>{1, 1, 1, 1}.data(), 4);
        };

        const char* in[] = {"img0", "img1", "timestep"};
        const char* out[] = {"frame"};

        const std::vector<float> a = makeFrame(0);
        const std::vector<float> b = makeFrame(8);
        auto ta = makeTensor(a);
        auto tb = makeTensor(b);

        // 预热 + 计时（同一对、t=0.5，跑 20 次）
        {
            auto tt = makeT(0.5f);
            Ort::Value feeds[] = {std::move(ta), std::move(tb), std::move(tt)};
            LARGE_INTEGER f{}, t0{}, t1{};
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&t0);
            for (int i = 0; i < 20; ++i)
                session.Run(Ort::RunOptions{}, in, feeds, 3, out, 1);
            QueryPerformanceCounter(&t1);
            const double ms = double(t1.QuadPart - t0.QuadPart) / f.QuadPart * 1000.0 / 20.0;
            std::printf("%s: %.2f ms/帧 (%dx%d, RIFE 4.25 lite, 预算 3~4ms)\n",
                        dml ? "DirectML" : "CPU", ms, kW, kH);
            if (ms > 4.0) ++fails;
        }

        // 正确性：t=0.5 → 期望 pattern(x-4)；t=0.25 → pattern(x-2)
        struct Case { float t; int shift; };
        for (const Case c : {Case{0.5f, 4}, Case{0.25f, 2}, Case{0.75f, 6}}) {
            auto ta = makeTensor(a);
            auto tb = makeTensor(b);
            auto tt = makeT(c.t);
            Ort::Value feeds[] = {std::move(ta), std::move(tb), std::move(tt)};
            auto outv = session.Run(Ort::RunOptions{}, in, feeds, 3, out, 1);
            const float* o = outv[0].GetTensorData<float>();
            const auto expect = makeFrame(c.shift);
            double maxD = 0.0, sumD = 0.0;
            for (size_t i = 0; i < expect.size(); ++i) {
                const double d = std::abs(double(o[i]) - expect[i]);
                maxD = maxD > d ? maxD : d;
                sumD += d;
            }
            std::printf("t=%.2f 期望右移 %dpx: 最大差 %.3f 平均差 %.4f (0..1 尺度)\n",
                        c.t, c.shift, maxD, sumD / expect.size());
            if (maxD > 0.25 || sumD / expect.size() > 0.03) ++fails;
        }
    } catch (const Ort::Exception& e) {
        std::printf("FAIL: ORT 异常 %s\n", e.what());
        return 1;
    }

    std::printf(fails ? "RIFE-SPIKE FAIL (%d)\n" : "RIFE-SPIKE PASS\n", fails);
    return fails ? 1 : 0;
}
