# -*- coding: utf-8 -*-
# build_local.py：dxc 着色器步骤（与 CMake 同规则：engine/shaders/*.hlsl → 字节码头文件）
import io

p = 'tools/build_local.py'
s = io.open(p, encoding='utf-8').read()

old = '''def shaders_or_warn() -> None:
    hlsl = sorted((ENGINE / "shaders").glob("*.hlsl"))
    if hlsl:
        print("[warn] shaders/ 已有 .hlsl，本地 zig 链无法编译着色器；"
              "请在 CI（CMake+dxc）验证后合并")
'''
new = '''def find_dxc() -> str | None:
    """与 CMake 同规则的 dxc 发现：env DXC_DIR → Windows SDK bins。"""
    import glob
    import os
    env_dir = os.environ.get("DXC_DIR")
    if env_dir:
        cand = Path(env_dir) / "dxc.exe"
        if cand.is_file():
            return str(cand)
    sdk = os.environ.get("WindowsSdkDir", "C:/Program Files (x86)/Windows Kits/10/")
    versions = sorted(glob.glob(str(Path(sdk) / "bin" / "*")), reverse=True)
    for v in versions:
        cand = Path(v) / "x64" / "dxc.exe"
        if cand.is_file():
            return str(cand)
    return None


def build_shaders(out_dir: Path) -> None:
    """engine/shaders/*.hlsl → build/<cfg>/shaders/<name>.h（bin2h，与 CI 同链）。"""
    hlsls = sorted((ENGINE / "shaders").glob("*.hlsl"))
    if not hlsls:
        return
    dxc = find_dxc()
    if not dxc:
        print("[error] 有 .hlsl 但找不到 dxc.exe（Windows SDK 自带，或设 DXC_DIR）",
              file=sys.stderr)
        sys.exit(2)
    shader_dir = out_dir / "shaders"
    shader_dir.mkdir(parents=True, exist_ok=True)
    for hlsl in hlsls:
        name = hlsl.stem
        cso = shader_dir / f"{name}.cso"
        hdr = shader_dir / f"{name}.h"
        subprocess.run([dxc, "-nologo", "-T", "cs_6_0", "-E", "main",
                        "-Fo", str(cso), str(hlsl)], check=True)
        subprocess.run([sys.executable, str(REPO / "tools" / "bin2h.py"),
                        str(cso), str(hdr), name], check=True)
        print(f"[shader] {name} -> {hdr}")
'''
assert s.count(old) == 1, 'shaders_or_warn block'
s = s.replace(old, new)

old = """    cmd += [f"-include{REPO / 'engine' / 'src' / 'common' / 'platform.h'}"]
    cmd += [f"-I{ENGINE / 'src'}"]"""
new = """    cmd += [f"-include{REPO / 'engine' / 'src' / 'common' / 'platform.h'}"]
    cmd += [f"-I{ENGINE / 'src'}", f"-I{OUT}"]"""
assert s.count(old) == 1, 'include out'
s = s.replace(old, new)

old = """    src = engine_sources()
    if not src:
        print("engine/src 下没有 .cpp", file=sys.stderr)
        return 2
    shaders_or_warn()"""
new = """    src = engine_sources()
    if not src:
        print("engine/src 下没有 .cpp", file=sys.stderr)
        return 2
    build_shaders(OUT)"""
assert s.count(old) == 1, 'call site'
s = s.replace(old, new)

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('build_local shader step ok')
