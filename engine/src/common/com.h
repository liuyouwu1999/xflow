// COM/D3D 帮助：HR 检查与启动期 fail-fast。
// 约定：启动路径失败 = die（打印诊断后退出码 1，让应用监督到）；
// 热路径失败 = 返回错误码走降级，绝不抛异常（活循环零异常）。
#pragma once

#include <string>

#include <windows.h>

#include "../common/log.h"

namespace xs {

[[noreturn]] inline void dieHr(const char* what, HRESULT hr)
{
    logLine("fatal: %s failed hr=0x%08lX", what, static_cast<unsigned long>(hr));
    std::exit(1);
}

inline HRESULT checkHr(const char* what, HRESULT hr)
{
    if (FAILED(hr)) {
        logLine("error: %s failed hr=0x%08lX", what, static_cast<unsigned long>(hr));
    }
    return hr;
}

template <typename T>
void safeRelease(T*& p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

} // namespace xs
