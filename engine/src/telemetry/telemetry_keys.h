// 引擎 ↔ 应用契约：遥测键、消息类型、配置键、事件名、模式名。
// 唯一权威 = 设计文档 §6.8 / 附录 A.2 / A.3（修订版 4）。
// 改这里必须同步改设计文档，并让 tools/check_telemetry_keys.py（对编译产物逐键验字符串）通过。
#pragma once

#include <cstddef>

namespace xs::contract {

// §6.8 遥测键（每 250ms 一行 JSON 的字段名）
inline constexpr const char* kTelemetryKeys[] = {
    "srcFps",          "outFps",         "interpFps",
    "outFps1Low",
    "L_ms",            "clampHits",      "addedLatencyMs",
    "displayLatencyMs", "captureMs",     // 延迟拆解实测值（E1/E2）
    "dupCount",        "cutCount",       "lowConfCount",   "invalidPairs",
    "verdictStale",    "lateFlagUpdates", "flowBacklog",   "stallCount",
    "captureSkip",     "flowGpuMs",      "synthGpuMs",     "rcasGpuMs",
    "presentCpuMs",    "wakeJitterMs",   "missedVblanks",
    "watchdogHides",   "blackHides",     "yieldCount",
    "refreshHz",       "workW",          "workH",          "flowW",      "flowH",
    "gpuFreqMHz",      "mode",           "degradeStage",
    // 2026-11-29：真实输出帧率拆解（见 telemetry.h Counters）
    "presentFps", "repeatFps", "stampWaits", "holdTicks", "passTicks", "noComposeTicks", "capTicks",
    "extrapTicks",
    // 2026-11-29：AI 插帧（R2，aiInterp 配置键；见 docs AI 立项书）
    "aiState", "aiTicks", "aiLost", "aiSaturated", "aiTimeouts", "aiRestarts",
    "aiRtMs", "aiInferMs",
    // 2026-11-30：HDR 输出（HDR-M1；0=关 1=激活 2=显示器不支持/未开 HDR）
    "hdrState",
    // 2026-11-30：对比原画执行计数（splitTicks=普通拍；splitLateTicks=低延迟外推拍——
    // 2026-11-29 报的低延迟下不生效问题用这两个键判定：若 late 计数在涨，拷贝就在执行）
    "splitTicks", "splitLateTicks",
};

// §6.8 当前模式（mode 字段的取值）
inline constexpr const char* kModeNames[] = {
    "passthrough", "interp", "extrapolate", "off",
};

// 附录 A.2 消息类型（引擎 → 应用）
inline constexpr const char* kMessageTypes[] = {
    "ready", "telemetry", "event", "error", "selfTestResult",
};

// 附录 A.2 event.name 取值
inline constexpr const char* kEventNames[] = {
    "rebuild", "degraded", "deviceLost", "watchdog", "nvofaLost", "recordDone",
};

// 附录 A.2 ready 消息的能力字段（caps.* 与顶层字段）
inline constexpr const char* kReadyFields[] = {
    "caps", "interp", "nvofa", "crossAdapter", "hdr",
    "gpu", "driver", "apiVersion", "reason",
};

// 附录 A.3 配置键（应用 → 引擎）
inline constexpr const char* kConfigKeys[] = {
    "enabled", "paused", "interp", "enhance", "sharpen", "sharpenStrength", "sharpenLumaOnly",
    "allowTearing", "viewport", "excludeRects", "dedupSensitivity",
    "uiProtection", "splitCompare", "interpMultiplier", "vsrScale",
    "recordFrames", "recordPath", "frameLog",
    "gpuTiming", // 实验键：false = 不做 GPU 耗时采样（查询环已线程安全，一般不用动）
    "aiInterp",  // AI 插帧（R2 实验，默认关）：worker 进程补帧，失败自动回退着色器
    "toneLevel", // 影调增强（E6 实验）：0=关 1..3=轻/中/强（对比+饱和+高光）
    "hdrOutput", // HDR 输出（HDR-M1 实验）：显示器 HDR 模式下 SDR→PQ 反色调映射呈现
};

template <typename T, std::size_t N> constexpr std::size_t countOf(const T (&)[N]) { return N; }

} // namespace xs::contract
