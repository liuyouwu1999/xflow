// stderr 人类可读日志（协议通道在 stdout，绝不混用——附录 A.1）。
// 热路径禁止打日志；全部调用点在启动/降级/事件路径。
#pragma once

#include <cstdarg>
#include <cstdio>
#include <mutex>

#include <windows.h>

namespace xs {

inline void logLine(const char* fmt, ...)
{
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    FILE* f = stderr;
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::fprintf(f, "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(f, fmt, args);
    va_end(args);
    std::fputc('\n', f);
    std::fflush(f);
}

} // namespace xs
