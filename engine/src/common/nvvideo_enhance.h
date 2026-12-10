// NVIDIA RTX 视频驱动设置读取（VSR / RTX 视频 HDR）。
// 控制面板把这两个开关存在显示类注册表键的适配器子键里（_User_Global_VAL_*），
// 官方没有公开 API（NVIDIA 开发者论坛确认）；VsrSwitcher/ProfileInspector 走的都是私有通道。
// 这里只读不写：值含义 0=关 1..4=质量档 5=自动/开（2026-12-09 本机 4070 Ti 实测 5/5）。
// 读不到 = (-1, -1)，UI 显示"--"如实降级。注册表读取失败不影响任何功能。
#pragma once

#include <windows.h>

#include <utility>

namespace xs::nvvideo {

inline std::pair<int, int> readEnhanceSettings()
{
    const wchar_t* kClass =
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
    HKEY cls = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kClass, 0, KEY_READ, &cls) != ERROR_SUCCESS) return {-1, -1};
    int vsr = -1, hdr = -1;
    wchar_t name[16];
    for (DWORD i = 0; RegEnumKeyW(cls, i, name, 16) == ERROR_SUCCESS; ++i) {
        if (name[0] != L'0' || name[1] != L'0') continue; // 适配器子键形如 00XX
        HKEY k = nullptr;
        if (RegOpenKeyExW(cls, name, 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
        wchar_t desc[128] = {};
        DWORD sz = sizeof(desc);
        DWORD type = 0;
        const bool nv = RegQueryValueExW(k, L"DriverDesc", nullptr, &type, (LPBYTE)desc, &sz) == ERROR_SUCCESS
                        && type == REG_SZ && wcsncmp(desc, L"NVIDIA", 6) == 0;
        if (nv) {
            DWORD v = 0;
            sz = sizeof(v);
            if (RegQueryValueExW(k, L"_User_Global_VAL_SuperResolution", nullptr, &type, (LPBYTE)&v, &sz)
                    == ERROR_SUCCESS
                && type == REG_DWORD)
                vsr = int(v);
            sz = sizeof(v);
            if (RegQueryValueExW(k, L"_User_Global_VAL_TrueHDR", nullptr, &type, (LPBYTE)&v, &sz)
                    == ERROR_SUCCESS
                && type == REG_DWORD)
                hdr = int(v);
        }
        RegCloseKey(k);
        if (vsr >= 0) break; // 找到有该值的 NVIDIA 适配器即止
    }
    RegCloseKey(cls);
    return {vsr, hdr};
}

} // namespace xs::nvvideo
