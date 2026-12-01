// QPC 时间基（全引擎唯一时钟）。遥测/时间轴/看门狗一律用它，禁止混用 GetTickCount。
#pragma once

#include <windows.h>

namespace xs {

struct Qpc {
    static int64_t now()
    {
        LARGE_INTEGER v;
        QueryPerformanceCounter(&v);
        return v.QuadPart;
    }

    // 初始化时调用一次；线程安全性由"只在 main 启动段调用"保证。
    static double calibrate()
    {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freqInv = 1e6 / static_cast<double>(f.QuadPart); // 1 tick = ? 微秒
        freqHz = static_cast<double>(f.QuadPart);
        calibrated = true;
        return static_cast<double>(f.QuadPart);
    }

    // 两 QPC 值之差换算为毫秒。calibrate() 之前调用返回 0（编程错误，由断言守卫）。
    static double deltaMs(int64_t from, int64_t to)
    {
        return (static_cast<double>(to - from) * freqInv) / 1000.0;
    }

    static double ticksToMs(int64_t ticks) { return static_cast<double>(ticks) * freqInv / 1000.0; }

    // 每毫秒多少 tick（给"按毫秒构造 QPC 序列"的测试用）。
    static double ticksPerMs() { return freqInv > 0.0 ? 1000.0 / freqInv : 0.0; }

    static bool isCalibrated() { return calibrated; }
    // QPC 频率（Hz）：外部时间戳（WGC SystemRelativeTime = 100ns 单位、同 QPC 基准）换算用
    static double frequency() { return freqHz; }

private:
    inline static double freqInv = 0.0;
    inline static double freqHz = 0.0;
    inline static bool calibrated = false;
};

} // namespace xs
