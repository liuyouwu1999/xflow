# AI 插帧 worker（R2 路线）：独立 python 进程跑 TensorRT 推理。
#
# 为什么是进程外（M2 定案，2026-11-29）：pip wheel 的 nvinfer_11.dll 与 OSS 头文件的
# 虚表布局不一致（内部头有额外虚函数，NVIDIA 不随 wheel 发布头）——C++ 进程内直推
# 实测崩溃（trt_runtime_spike.cpp 的调查记录）；python 绑定 wheel 自带匹配内部头，
# 同机同 plan 实测：v4.25-lite 9.85ms/帧（2026-11-29），升级 v4.6 后 4.93ms/帧
# （2026-12-02，960x512 fp16）。引擎经共享内存 + 事件握手喂帧对、
# 取结果；任何一步失败引擎自动回退现有着色器（不打扰用户）。
#
# 协议（与 engine/src/ai/ai_worker.h 逐字对齐）：
#   argv: <plan> <aiH> <aiW> <ctlMap> <inMap> <outMap> <in0> <in1> <out0> <out1> <ready>
#   ctl（4096B）: I magic, I shutdown, I aiH, I aiW, 2f t[2], 2Q seq[2], 2f inferMs[2]
#   inMap：2 槽 × 2 帧 × aiH*aiW*4（BGRA8 行优先，pitch=aiW*4）
#   outMap：2 槽 × aiH*aiW*4（BGRA8）
#   引擎：seq[slot]=n → SetEvent(in[slot])；worker：写 out → SetEvent(out[slot])。
#   槽位 = seq&1（双缓冲天然免锁）；shutdown=1 → worker 尽快退出。
# 依赖（全部不入库）：tensorrt-cu12-bindings/libs、cupy、nvidia-cuda-runtime（pip）。
# 自检：--selftest 跑结构化图案正确性（同 rife_onnx_spike 判据），不进 shm 循环。
import ctypes
import os
import struct
import sys
import time

import numpy as np

CTL_FMT = struct.Struct("IIII2f2Q2f")  # 52 字节；映射页 4096（尾 padding）


def fail(msg):
    sys.stdout.write("worker FAIL: " + msg + "\n")
    sys.stdout.flush()
    sys.exit(1)


def log(msg):
    sys.stdout.write("[worker] " + msg + "\n")
    sys.stdout.flush()


# ---- Win32：文件映射 / 事件 ----
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.OpenFileMappingW.restype = ctypes.c_void_p
kernel32.MapViewOfFile.restype = ctypes.c_void_p
kernel32.CreateEventW.restype = ctypes.c_void_p
kernel32.SetEvent.restype = ctypes.c_int
kernel32.ResetEvent.restype = ctypes.c_int
kernel32.WaitForSingleObject.restype = ctypes.c_uint32

FILE_MAP_READ, FILE_MAP_WRITE = 4, 2
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1)
INFINITE = 0xFFFFFFFF
WAIT_OBJECT_0, WAIT_TIMEOUT = 0, 0x102


class Map:
    """文件映射视图 → ctypes 缓冲（numpy/struct 零拷贝共用）。"""

    def __init__(self, name, size):
        h = kernel32.OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, False, name)
        if not h:
            fail(f"OpenFileMapping({name}) err={ctypes.get_last_error()}")
        addr = kernel32.MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, size)
        if not addr:
            fail(f"MapViewOfFile({name}) err={ctypes.get_last_error()}")
        self.handle = h
        self.buf = (ctypes.c_char * size).from_address(addr)
        self.size = size


def open_event(name):
    h = kernel32.OpenEventW(0x1F0003, False, name)  # EVENT_ALL_ACCESS
    if not h:
        fail(f"OpenEvent({name}) err={ctypes.get_last_error()}")
    return h


def set_event(h):
    kernel32.SetEvent(h)


# ---- 模型 ----
def load_model(plan_path):
    """返回 (ctx, 张量设备指针 dict)。运行库在 pip 包里（不入库）。"""
    import site
    for base in site.getsitepackages() + [site.getusersitepackages()]:
        for sub in ("nvidia/cuda_nvrtc/bin", "nvidia/cuda_runtime/bin",
                    "tensorrt_libs", "tensorrt_cu12_libs/lib"):
            d = os.path.join(base, sub)
            if os.path.isdir(d):
                os.add_dll_directory(d)
                os.environ["PATH"] = d + ";" + os.environ["PATH"]
    import tensorrt as trt

    logger = trt.Logger(trt.Logger.WARNING)
    rt = trt.Runtime(logger)
    with open(plan_path, "rb") as f:
        blob = f.read()
    eng = rt.deserialize_cuda_engine(blob)
    del blob
    if eng is None:
        fail("plan 反序列化失败 " + plan_path)
    ctx = eng.create_execution_context()
    if ctx is None:
        fail("execution context 创建失败")
    return trt, eng, ctx


def load_cupy():
    import cupy as cp
    try:
        cp.cuda.runtime.driverGetVersion()
    except Exception as e:
        fail("CUDA driver runtime 不可用: " + repr(e))
    return cp


CONVERT_SRC = r"""
extern "C" __global__ void bgra_to_chw(const unsigned char* src, float* dst,
                                       int H, int W) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    int n = H * W;
    if (i >= n) return;
    const unsigned char* p = src + (size_t)i * 4;
    dst[i]                 = p[2] / 255.0f; // R（BGRA 内存序）
    dst[n + i]             = p[1] / 255.0f; // G
    dst[2 * (size_t)n + i] = p[0] / 255.0f; // B
}
extern "C" __global__ void chw_to_bgra(const float* src, unsigned char* dst,
                                       int H, int W) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    int n = H * W;
    if (i >= n) return;
    float r = src[i], g = src[n + i], b = src[2 * (size_t)n + i];
    r = fminf(fmaxf(r, 0.f), 1.f);
    g = fminf(fmaxf(g, 0.f), 1.f);
    b = fminf(fmaxf(b, 0.f), 1.f);
    unsigned char* p = dst + (size_t)i * 4;
    p[0] = (unsigned char)(b * 255.f + 0.5f);
    p[1] = (unsigned char)(g * 255.f + 0.5f);
    p[2] = (unsigned char)(r * 255.f + 0.5f);
    p[3] = 255;
}
"""


def make_kernels(cp):
    k = cp.RawModule(code=CONVERT_SRC)
    return k.get_function("bgra_to_chw"), k.get_function("chw_to_bgra")


# ---- 结构化图案（与 rife_onnx_spike.cpp 同判据）：平滑底 + 低频条纹 + 移动方块 ----
def make_frame(h, w, shift_x):
    """3xHxW float32 结构化图案（同 rife_onnx_spike.cpp：平滑底+低频条纹+移动方块）"""
    sq_x, sq_y, sq_s = 200 + shift_x, 200, 96
    y2, x2 = np.meshgrid(np.arange(h, dtype=np.float32), np.arange(w, dtype=np.float32),
                         indexing="ij")
    x2 = x2 - shift_x
    v = 0.25 + 0.15 * (y2 / float(h))
    v = v + np.where(((x2.astype(np.int64) % 40) + 40) % 40 < 20, 0.2, -0.2)
    v[(x2 >= sq_x) & (x2 < sq_x + sq_s) & (y2 >= sq_y) & (y2 < sq_y + sq_s)] = 0.95
    v[x2 < 0] = 0.05
    v = np.clip(v, 0.0, 1.0).astype(np.float32)
    return np.stack([v, v, v], axis=0)


def to_bgra8(frames_chw):
    """3xHxW float32 (0..1) → HxWx4 BGRA8 uint8（接受单帧 (H,W)：当作灰度复制）"""
    if frames_chw.ndim == 2:
        frames_chw = frames_chw[None, :, :]
    _, h, w = frames_chw.shape
    out = np.empty((h, w, 4), dtype=np.uint8)
    for i, name in enumerate((2, 1, 0)):  # BGRA 内存序
        out[:, :, i] = (np.clip(frames_chw[name], 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8)
    out[:, :, 3] = 255
    return out


def run_selftest(plan, h, w):
    trt, eng, ctx = load_model(plan)
    cp = load_cupy()
    k_in, k_out = make_kernels(cp)
    n = h * w
    frame_bytes = n * 4
    d_a = cp.empty(3 * n, dtype=cp.float32)
    d_b = cp.empty(3 * n, dtype=cp.float32)
    d_o = cp.empty(3 * n, dtype=cp.float32)
    d_t = cp.empty(1, dtype=cp.float32)
    d_in = cp.empty(frame_bytes, dtype=cp.uint8)
    d_out = cp.empty(frame_bytes, dtype=cp.uint8)
    ctx.set_tensor_address("img0", d_a.data.ptr)
    ctx.set_tensor_address("img1", d_b.data.ptr)
    ctx.set_tensor_address("timestep", d_t.data.ptr)
    ctx.set_tensor_address("frame", d_o.data.ptr)
    stream = cp.cuda.Stream()
    rt = cp.cuda.runtime
    grid = ((n + 255) // 256, 1, 1)
    block = (256, 1, 1)

    # 自检的宿主缓冲用托管内存（内容常驻，地址稳定）
    a8 = np.ascontiguousarray(to_bgra8(make_frame(h, w, 0)))
    b8 = np.ascontiguousarray(to_bgra8(make_frame(h, w, 8)))
    a_addr = a8.ctypes.data
    b_addr = b8.ctypes.data

    def infer(t):
        rt.memcpyAsync(d_in.data.ptr, a_addr, frame_bytes, 1, stream.ptr)
        k_in(grid, block, (d_in.data.ptr, d_a.data.ptr, h, w))
        rt.memcpyAsync(d_in.data.ptr, b_addr, frame_bytes, 1, stream.ptr)
        k_in(grid, block, (d_in.data.ptr, d_b.data.ptr, h, w))
        d_t[0] = t
        if not ctx.execute_async_v3(stream.ptr):
            fail("enqueue 失败")
        stream.synchronize()
        return cp.asnumpy(d_o).reshape(3, h, w)  # 同步 D2H

    infer(0.5)  # 预热
    t0 = time.perf_counter()
    for _ in range(20):
        infer(0.5)
    ms = (time.perf_counter() - t0) * 1000.0 / 20.0

    fails = 0
    for t, shift in ((0.5, 4), (0.25, 2), (0.75, 6)):
        host = infer(t)
        expect = make_frame(h, w, shift)
        d = np.abs(host - expect)
        max_d = float(d.max())
        mean_d = float(d.mean())
        hot = float((d.max(axis=0) > 0.25).mean())
        log("t=%.2f 期望右移 %dpx: 最大差 %.3f 平均差 %.4f 热点像素 %.4f%%"
            % (t, shift, max_d, mean_d, hot * 100.0))
        # 判据（fp16+BGRA8 量化后的口径）：
        # - 平均差是感知主判据（0..1 尺度不可见）；
        # - 最大差集中在移动方块边缘 1~2px 次像素带（fp16 GridSample 插值软化，
        #   真实内容等价于抗锯齿边）。
        # 门限按模型分别标定：v4.25-lite（2026-11-29 实测）均值 ~0.002 / 热点 0.037%；
        # v4.6（2026-12-02 实测 4070 Ti，4.93ms/帧）均值 0.0034~0.0048 / 热点
        # 0.16~0.28%——v4.6 的次像素边缘带更宽（合成硬边上等效更软的抗锯齿），
        # 感知判据不变，热点门放宽到 0.5%。
        if mean_d > 0.01 or hot > 0.005:
            fails += 1
    log("TRT fp16: %.2f ms/帧 (%dx%d) —— 预算每对 21ms" % (ms, w, h))
    if ms > 8.0:  # v4.6 实测 4.93；v4.25-lite 时代 9.85，退化到旧模型水平就报警
        fails += 1
    print("WORKER-SELFTEST " + ("FAIL" if fails else "PASS"))
    sys.exit(1 if fails else 0)


def worker_loop(plan, h, w, maps, events):
    trt, eng, ctx = load_model(plan)
    cp = load_cupy()
    k_in, k_out = make_kernels(cp)
    ctl, in_map, out_map = maps
    e_in, e_out, e_ready = events
    n = h * w
    frame_bytes = n * 4
    stream = cp.cuda.Stream()
    rt = cp.cuda.runtime
    H2D, D2H = 1, 2

    # 设备侧常驻缓冲（两槽共用：worker 串行处理）
    d_a = cp.empty(3 * n, dtype=cp.float32)
    d_b = cp.empty(3 * n, dtype=cp.float32)
    d_o = cp.empty(3 * n, dtype=cp.float32)
    d_t = cp.empty(1, dtype=cp.float32)
    d_in = cp.empty(frame_bytes, dtype=cp.uint8)
    d_out = cp.empty(frame_bytes, dtype=cp.uint8)
    ctx.set_tensor_address("img0", d_a.data.ptr)
    ctx.set_tensor_address("img1", d_b.data.ptr)
    ctx.set_tensor_address("timestep", d_t.data.ptr)
    ctx.set_tensor_address("frame", d_o.data.ptr)
    grid = ((n + 255) // 256, 1, 1)
    block = (256, 1, 1)

    in_addrs = []  # host 虚拟地址（共享内存视图）→ 直接 memcpyAsync，零中间拷贝
    out_addrs = []
    for slot in range(2):
        base = in_map.buf
        in_addrs.append(ctypes.addressof(base) + slot * 2 * frame_bytes)
        out_addrs.append(ctypes.addressof(out_map.buf) + slot * frame_bytes)
    ctl_addr = ctypes.addressof(ctl.buf)
    ctl_arr = np.frombuffer(ctl.buf, dtype=np.uint8, count=CTL_FMT.size)

    # 预热（必须先于 ready 事件）：RawModule 首次调用要 nvrtc 现场编译（秒级）、
    # 首次推理还有 plan 懒加载——都算在「就绪」里，引擎的第一个真任务不背这个成本。
    d_t[0] = 0.5
    d_in[:] = 114
    for _ in range(3):
        k_in(grid, block, (d_in.data.ptr, d_a.data.ptr, h, w))
        k_in(grid, block, (d_in.data.ptr, d_b.data.ptr, h, w))
        if not ctx.execute_async_v3(stream.ptr):
            fail("预热推理失败")
        k_out(grid, block, (d_o.data.ptr, d_out.data.ptr, h, w))
        stream.synchronize()

    log(f"ready ({w}x{h})")
    set_event(e_ready)
    processed = 0
    loops = 0
    while True:
        loops += 1
        # 只消费要处理的那个事件的脉冲（引擎严格交替 parity；超时圈顺带做关机检查）。
        # 旧写法把 in0/in1 的脉冲一圈吃掉两个、只处理一个槽——被吃掉脉冲的任务永远
        # 不会被处理（2026-11-29 回放台实测定位）。
        w1 = kernel32.WaitForSingleObject(e_in[1], 0)
        if w1 == WAIT_OBJECT_0:
            slot = 1
        else:
            w0 = kernel32.WaitForSingleObject(e_in[0], 1000)
            if w0 == WAIT_OBJECT_0:
                slot = 0
            else:
                if struct.unpack_from("I", ctl_arr, 4)[0]:  # shutdown
                    break
                continue
        if struct.unpack_from("I", ctl_arr, 4)[0]:  # shutdown
            break
        seq, = struct.unpack_from("Q", ctl_arr, 24 + slot * 8)
        t, = struct.unpack_from("f", ctl_arr, 16 + slot * 4)
        t0 = time.perf_counter()
        d_t[0] = t  # 标量 H2D（4 字节，隐式同步拷贝；先于流上其余操作）
        rt.memcpyAsync(d_in.data.ptr, in_addrs[slot], frame_bytes, H2D, stream.ptr)
        k_in(grid, block, (d_in.data.ptr, d_a.data.ptr, h, w))
        rt.memcpyAsync(d_in.data.ptr, in_addrs[slot] + frame_bytes, frame_bytes, H2D,
                       stream.ptr)
        k_in(grid, block, (d_in.data.ptr, d_b.data.ptr, h, w))
        t_h2d = time.perf_counter()
        if not ctx.execute_async_v3(stream.ptr):
            fail("enqueue 失败 seq=%d" % seq)
        t_inf = time.perf_counter()
        k_out(grid, block, (d_o.data.ptr, d_out.data.ptr, h, w))
        rt.memcpyAsync(out_addrs[slot], d_out.data.ptr, frame_bytes, D2H, stream.ptr)
        stream.synchronize()
        t_out = time.perf_counter()
        struct.pack_into("f", ctl_arr, 40 + slot * 4, float(t_out - t0) * 1000.0)
        if processed < 5:
            log(f"seq={seq} 唤醒→H2D完成 {1000*(t_h2d-t0):.1f}ms，推理 {1000*(t_inf-t_h2d):.1f}ms，"
                f"D2H {1000*(t_out-t_inf):.1f}ms，共 {1000*(t_out-t0):.1f}ms")
        set_event(e_out[slot])
        processed += 1
        if processed % 480 == 0:
            log("processed=%d" % processed)
    log("shutdown, processed=%d" % processed)


def main():
    argv = sys.argv[1:]
    selftest = "--selftest" in argv
    if selftest:
        argv.remove("--selftest")
    if selftest:
        if len(argv) < 3:
            fail("用法: trt_worker.py --selftest <plan> <aiH> <aiW>")
        run_selftest(argv[0], int(argv[1]), int(argv[2]))
        return
    if len(argv) < 11:
        fail("用法: trt_worker.py <plan> <aiH> <aiW> <ctlMap> <inMap> <outMap> "
             "<in0> <in1> <out0> <out1> <ready>")
    plan, h, w = argv[0], int(argv[1]), int(argv[2])
    ctl = Map(argv[3], 4096)
    frame_bytes = h * w * 4
    in_map = Map(argv[4], 2 * 2 * frame_bytes)
    out_map = Map(argv[5], 2 * frame_bytes)
    events = (
        [open_event(argv[6]), open_event(argv[7])],
        [open_event(argv[8]), open_event(argv[9])],
        open_event(argv[10]),
    )
    worker_loop(plan, h, w, (ctl, in_map, out_map), events)


if __name__ == "__main__":
    main()
