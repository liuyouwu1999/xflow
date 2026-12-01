// 呈现路由决策（M3.3，纯逻辑 CI 可测）：印章判定 + 时间轴 → 呈现行为。
//
// 路由：
//   COMPOSE      正常帧对（含 lowConf）：按 phi 合成插帧
//   PASSTHROUGH  cut/dup/坑：直接显示 B（cut = t 越过 tA 即显示 B 的落地形式）
//   HOLD         （保留值）lowConf 且 t<tB 保持 A——2026-11-29 起不再产出：保持 A 在快速移动里
//                就是画面冻住一两拍再跳；合成着色器逐像素挑侧、对不上退回真实帧，不需要整对保持。
#pragma once

#include <cstdint>

namespace xs::route {

enum Route : uint8_t { kCompose = 0, kPassthrough = 1, kHold = 2 };

// 判定位（FlowStamp flags）
enum Flags : uint32_t {
    kFlagCut = 1u << 0,
    kFlagLowConf = 1u << 1,
    kFlagBlack = 1u << 2,
    kFlagStall = 1u << 3,
    kFlagDup = 1u << 4,
};

inline Route decide(uint32_t flags, double t, double tA, double tB)
{
    if (flags & (kFlagCut | kFlagDup | kFlagStall)) return kPassthrough;
    (void)t;
    (void)tA;
    (void)tB;
    return kCompose; // lowConf 只记账，照常合成
}

} // namespace xs::route
