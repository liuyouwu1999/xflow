// MMCSS + 关电源节流（§6.2 调度 QoS）。各工作线程启动时调用一次。
#pragma once

#include <windows.h>
#include <avrt.h>

#include "../common/log.h"

namespace xs {

inline void registerMmcss(const wchar_t* name)
{
    DWORD idx = 0;
    const HANDLE h = AvSetMmThreadCharacteristicsW(name, &idx);
    if (h) AvSetMmThreadPriority(h, AVRT_PRIORITY_CRITICAL);
    // 关电源节流（实测：后台线程 Sleep 精度被 Win11 拉到 15.6ms）
    THREAD_POWER_THROTTLING_STATE t{};
    t.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    t.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    t.StateMask = 0; // 0 = 显式禁用节流
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &t, sizeof(t));
}

} // namespace xs
