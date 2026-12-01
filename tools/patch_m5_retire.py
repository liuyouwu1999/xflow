# -*- coding: utf-8 -*-
# 真机 0xC0000005 工程兜底：重建时旧槽纹理进 2s 延迟释放垃圾箱
# （NVOFA/驱动对已释放纹理的异步内部引用 = UAF；hw-test 同路径不炸是因为
#  没有活跃 NVOFA 会话。延迟释放击败所有异步销毁路径。）
import io

def patch(path, reps):
    s = io.open(path, encoding='utf-8').read()
    for tag, old, new in reps:
        assert s.count(old) == 1, f'{path}: {tag}'
        s = s.replace(old, new)
    io.open(path, 'w', encoding='utf-8', newline='').write(s)
    print(path, len(reps))

patch('engine/src/capture/shared_ring.h', [
    ('retire in rebuild',
     '''        if (preRebuildFn_) preRebuildFn_(preRebuildCtx_);
        for (int i = 0; i < SlotRing::kSlots; ++i) {
            safeRelease(tex_[i]);
            if (texHandles_[i]) {
                CloseHandle(texHandles_[i]);
                texHandles_[i] = nullptr;
            }
        }''',
     '''        if (preRebuildFn_) preRebuildFn_(preRebuildCtx_);
        drainRetired();
        for (int i = 0; i < SlotRing::kSlots; ++i) {
            // 旧纹理进延迟释放垃圾箱（2s）：驱动（NVOFA 异步注销等）可能在
            // release 后仍短暂内引——立即释放 = 0xC0000005（真机三次复现）
            if (tex_[i]) retired_.push_back({tex_[i], GetTickCount64()});
            tex_[i] = nullptr;
            if (texHandles_[i]) {
                CloseHandle(texHandles_[i]);
                texHandles_[i] = nullptr;
            }
        }'''),
    ('retired drain fn',
     '''    bool submitFrame(ID3D11Texture2D* src)''',
     '''    // 垃圾箱回收（采集线程调用）：超 2s 的退役纹理安全释放
    void drainRetired()
    {
        const ULONGLONG now = GetTickCount64();
        for (size_t i = 0; i < retired_.size();) {
            if (now - retired_[i].second > 2000) {
                safeRelease(retired_[i].first);
                retired_[i] = retired_.back();
                retired_.pop_back();
            } else {
                ++i;
            }
        }
    }

    bool submitFrame(ID3D11Texture2D* src)'''),
    ('submit drain call',
     '''        // 回收者轮询（非阻塞）：M1 边 = {呈现围栏}；M2b 起另加处理围栏（移交处理线程）
        ring_.pumpReclaim(reclaimFence_ ? reclaimFence_->GetCompletedValue() : 0, 0);''',
     '''        // 回收者轮询（非阻塞）：M1 边 = {呈现围栏}；M2b 起另加处理围栏（移交处理线程）
        ring_.pumpReclaim(reclaimFence_ ? reclaimFence_->GetCompletedValue() : 0, 0);
        drainRetired();'''),
    ('members',
     '''    void (*preRebuildFn_)(void*) = nullptr;
    void* preRebuildCtx_ = nullptr;''',
     '''    void (*preRebuildFn_)(void*) = nullptr;
    void* preRebuildCtx_ = nullptr;
    std::vector<std::pair<ID3D11Texture2D*, ULONGLONG>> retired_; // 延迟释放垃圾箱'''),
    ('destroy drain',
     '''        safeRelease(fence_);
        safeRelease(reclaimFence_);
        safeRelease(device5_);''',
     '''        safeRelease(fence_);
        safeRelease(reclaimFence_);
        for (auto& r : retired_) safeRelease(r.first);
        retired_.clear();
        safeRelease(device5_);'''),
])

print('RETIRE BIN DONE')
