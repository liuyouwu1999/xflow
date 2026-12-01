# -*- coding: utf-8 -*-
# 真机崩溃修复：resize 重建前先拆 NVOFA/判据（槽纹理带注册被释放 = 驱动 UAF）
import io

def patch(path, reps):
    s = io.open(path, encoding='utf-8').read()
    for tag, old, new in reps:
        assert s.count(old) == 1, f'{path}: {tag}'
        s = s.replace(old, new)
    io.open(path, 'w', encoding='utf-8', newline='').write(s)
    print(path, len(reps))

# 1) shared_ring：rebuild 前置钩子（释放旧纹理前回调）
patch('engine/src/capture/shared_ring.h', [
    ('hook field + call',
     '''    // 尺寸变化 → 全量重建（§6.9 重建路径；采集/呈现两侧都换血）。
    bool rebuild(uint32_t w, uint32_t h)
    {
        if (w == 0 || h == 0) return false;''',
     '''    // 尺寸变化 → 全量重建（§6.9 重建路径；采集/呈现两侧都换血）。
    // preRebuildHook_：旧纹理释放前回调（真机 0xC0000005 教训：NVOFA 注册在槽
    // 纹理上，先释放纹理后拆会话 = 驱动 UAF——必须先拆再换血）。
    void setPreRebuildHook(void (*fn)(void*), void* ctx)
    {
        preRebuildFn_ = fn;
        preRebuildCtx_ = ctx;
    }

    bool rebuild(uint32_t w, uint32_t h)
    {
        if (w == 0 || h == 0) return false;
        if (preRebuildFn_) preRebuildFn_(preRebuildCtx_);'''),
    ('members',
     '''    SlotRing::Ticket lastTicket_{}; // 采集线程专属（submit 与读同线程串行）
    Recorder* recorder_ = nullptr;''',
     '''    SlotRing::Ticket lastTicket_{}; // 采集线程专属（submit 与读同线程串行）
    Recorder* recorder_ = nullptr;
    void (*preRebuildFn_)(void*) = nullptr;
    void* preRebuildCtx_ = nullptr;'''),
])

# 2) engine_app：拆解函数 + 挂钩（WGC onSizeChanged 在 framepool 线程触发——
#    拆解与采集线程的 execute 用 ctxSeq_ 互斥）
patch('engine/src/engine_app.h', [
    ('hook install',
     '''        // 采集源：回放模式用录制文件；live 模式 WGC 优先，失败转 DDA（M1.3）''',
     '''        // resize 拆解钩子（真机 0xC0000005 教训）：WGC onSizeChanged 在 framepool
        // 线程触发 rebuild——旧槽纹理必须先解除 NVOFA 注册/判据 SRV 再释放
        ring_.setPreRebuildHook(&EngineApp::teardownForResize, this);

        // 采集源：回放模式用录制文件；live 模式 WGC 优先，失败转 DDA（M1.3）'''),
    ('teardown fn',
     '''    // M4 审阅 P1-4：录制运行时启停（A.3 recordFrames/recordPath 是运行时键）。''',
     '''    // resize 拆解（pre-rebuild 钩子，framepool 线程）：与采集线程 execute、
    // 呈现线程 compose submit 共用 ctxSeq_ 互斥——序列化后再销毁会话
    static void teardownForResize(void* ctx)
    {
        auto* self = static_cast<EngineApp*>(ctx);
        self->composeReady_.store(false, std::memory_order_release);
        self->criteriaReady_.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lock(self->ctxSeq_);
        self->of11_.destroy();
        self->criteriaGpu_.destroy();
        self->logLine("M5: resize -> nvof/criteria torn down (pre-rebuild)");
    }

    // M4 审阅 P1-4：录制运行时启停（A.3 recordFrames/recordPath 是运行时键）。'''),
])

print('RESIZE TEARDOWN DONE')
