# -*- coding: utf-8 -*-
# 显示设备树探针（一次性诊断工具）
import ctypes
import ctypes.wintypes as wt
import sys

sys.stdout.reconfigure(encoding="utf-8")
u = ctypes.windll.user32
u.EnumDisplayDevicesW.argtypes = [wt.LPCWSTR, wt.ULONG, ctypes.c_void_p, wt.ULONG]


class DD(ctypes.Structure):
    _fields_ = [("cb", wt.USHORT), ("DeviceName", wt.WCHAR * 32),
                ("DeviceString", wt.WCHAR * 128), ("StateFlags", wt.ULONG),
                ("DeviceID", wt.WCHAR * 128), ("DeviceKey", wt.WCHAR * 128)]


i = 0
while True:
    d = DD()
    d.cb = ctypes.sizeof(d)
    if not u.EnumDisplayDevicesW(None, i, ctypes.byref(d), 0):
        break
    print("[%d] %s flags=0x%08x active=%s attached=%s primary=%s | %s" % (
        i, d.DeviceName, d.StateFlags, bool(d.StateFlags & 1),
        bool(d.StateFlags & 0x20), bool(d.StateFlags & 0x4), d.DeviceString[:44]))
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
print("EnumDisplayMonitors:")
mon = []


class RECT(ctypes.Structure):
    _fields_ = [("l", wt.LONG), ("t", wt.LONG), ("r", wt.LONG), ("b", wt.LONG)]


MONITORENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HMONITOR, wt.HDC,
                                     ctypes.POINTER(RECT), wt.LPARAM)


def cb(hmon, hdc, rc, lp):
    mi = type("MI", (), {})()
    print("  hmon=0x%X rect=(%d,%d)-(%d,%d)" % (hmon or 0, rc.contents.l, rc.contents.t,
                                                rc.contents.r, rc.contents.b))
    return True


u.EnumDisplayMonitors(None, None, MONITORENUMPROC(cb), 0)
