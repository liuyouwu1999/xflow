# -*- coding: utf-8 -*-
# 显示设备探针 + 标准挂载（ChangeDisplaySettingsEx ATTACH_TO_DESKTOP）
import ctypes
import ctypes.wintypes as wt
import sys

sys.stdout.reconfigure(encoding="utf-8")
u = ctypes.windll.user32
u.EnumDisplayDevicesW.argtypes = [wt.LPCWSTR, wt.ULONG, ctypes.c_void_p, wt.ULONG]
u.EnumDisplaySettingsW.argtypes = [wt.LPCWSTR, wt.ULONG, ctypes.c_void_p]


class DD(ctypes.Structure):
    _fields_ = [("cb", wt.USHORT), ("DeviceName", wt.WCHAR * 32),
                ("DeviceString", wt.WCHAR * 128), ("StateFlags", wt.ULONG),
                ("DeviceID", wt.WCHAR * 128), ("DeviceKey", wt.WCHAR * 128)]


class DEVMODEW(ctypes.Structure):
    _fields_ = [
        ("dmDeviceName", wt.WCHAR * 32), ("dmSpecVersion", wt.WORD),
        ("dmDriverVersion", wt.WORD), ("dmSize", wt.WORD), ("dmDriverExtra", wt.WORD),
        ("dmFields", wt.ULONG), ("dmPositionX", wt.LONG), ("dmPositionY", wt.LONG),
        ("dmDisplayOrientation", wt.ULONG), ("dmDisplayFixedOutput", wt.ULONG),
        ("dmColor", wt.SHORT), ("dmDuplex", wt.SHORT), ("dmYResolution", wt.SHORT),
        ("dmTTOption", wt.SHORT), ("dmCollate", wt.SHORT),
        ("dmFormName", wt.WCHAR * 32), ("dmLogPixels", wt.WORD),
        ("dmBitsPerPel", wt.ULONG), ("dmPelsWidth", wt.ULONG), ("dmPelsHeight", wt.ULONG),
        ("dmDisplayFlags", wt.ULONG), ("dmDisplayFrequency", wt.ULONG),
        ("dmICMMethod", wt.ULONG), ("dmICMIntent", wt.ULONG), ("dmMediaType", wt.ULONG),
        ("dmDitherType", wt.ULONG), ("dmReserved1", wt.ULONG), ("dmReserved2", wt.ULONG),
        ("dmPanningWidth", wt.ULONG), ("dmPanningHeight", wt.ULONG),
    ]


print("== EnumDisplayDevicesW(None) ==")
i = 0
while True:
    d = DD()
    d.cb = ctypes.sizeof(d)
    if not u.EnumDisplayDevicesW(None, i, ctypes.byref(d), 0):
        break
    print("[%d] %s flags=0x%08x active=%s attached=%s primary=%s | %s" % (
        i, d.DeviceName, d.StateFlags, bool(d.StateFlags & 1),
        bool(d.StateFlags & 0x20), bool(d.StateFlags & 4), d.DeviceString[:44]))
    j = 0
    while True:
        m = DD()
        m.cb = ctypes.sizeof(m)
        if not u.EnumDisplayDevicesW(d.DeviceName, j, ctypes.byref(m), 0):
            break
        print("    mon[%d] %s | %s | %s" % (j, m.DeviceName, m.DeviceString[:40],
                                            m.DeviceID[:48]))
        j += 1
    i += 1

print("== EnumDisplaySettingsW per DISPLAYn ==")
for n in range(0, 6):
    name = "\\\\.\\DISPLAY%d" % n
    dm = DEVMODEW()
    dm.dmSize = ctypes.sizeof(dm)
    if u.EnumDisplaySettingsW(name, ctypes.c_ulong(0xFFFFFFFF), ctypes.byref(dm)):  # ENUM_CURRENT_SETTINGS
        print("%s: %ux%u@%u flags=0x%x" % (name, dm.dmPelsWidth, dm.dmPelsHeight,
                                           dm.dmDisplayFrequency, dm.dmFields))
    else:
        print("%s: no current settings" % name)
