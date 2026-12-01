# -*- coding: utf-8 -*-
# nvofapi64.dll 导出表解析（PE 导出目录）
import struct
import sys

sys.stdout.reconfigure(encoding="utf-8")
data = open(r"C:\Windows\System32\nvofapi64.dll", "rb").read()
pe = struct.unpack_from("<I", data, 0x3C)[0]
opt = pe + 24
magic = struct.unpack_from("<H", data, opt)[0]
ddir_off = opt + (112 if magic == 0x20B else 96)  # export table 的 data directory 偏移
exp_rva, exp_size = struct.unpack_from("<II", data, ddir_off)
nsec = struct.unpack_from("<H", data, pe + 6)[0]
opt_size = struct.unpack_from("<H", data, pe + 20)[0]
sec_off = opt + opt_size
secs = []
for i in range(nsec):
    o = sec_off + i * 40
    va = struct.unpack_from("<I", data, o + 12)[0]
    raw = struct.unpack_from("<I", data, o + 20)[0]
    vsize = struct.unpack_from("<I", data, o + 8)[0]
    secs.append((va, vsize, raw))


def r2o(rva):
    for va, vsize, raw in secs:
        if va <= rva < va + vsize:
            return raw + (rva - va)
    return None


eo = r2o(exp_rva)
if eo is None:
    print("no export directory")
    sys.exit(0)
nnames = struct.unpack_from("<I", data, eo + 24)[0]
names_rva = struct.unpack_from("<I", data, eo + 32)[0]
no = r2o(names_rva)
names = []
for i in range(nnames):
    nrva = struct.unpack_from("<I", data, no + i * 4)[0]
    o = r2o(nrva)
    end = data.index(b"\x00", o)
    names.append(data[o:end].decode())
print("total exports:", nnames)
for n in names:
    if any(k in n for k in ("D3D12", "CreateInstance", "ApiVersion", "GetCaps")):
        print(" ", n)
