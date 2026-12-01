// 光流印章（M2b 活循环握手）：采集线程单写、呈现线程读的 seqlock 快照。
//
// 采集线程每次 NVOFA execute 成功后发布：
//   fenceVal = 采集围栏值，覆盖 execute 的完成边（signal 排在 execute 之后，同上下文有序）
//   (prevSlot,prevGen)-(curSlot,curGen) = 本次对光的帧对
//   pairIdx = 本次写入的前后向流对（双缓冲 0/1；合成读本对，下一拍写另一对）
// 呈现线程插帧前 load：槽位+代际与当前持有的帧对完全一致才插帧（不匹配 = 本拍直通）。
// 匹配的语义保证：合成队列 GPU 内等待 fenceVal 后才 dispatch，读到的流必是这对帧的
// 完整结果（跨设备 fence 有序），不会读到半成品或别的帧对的流。
//
// 单写者 seqlock：写侧两段 fence 包住普通字段，读侧有界重试（8 次），撕裂即报不可用。
// 纯逻辑无 D3D，CI 可并发锤测。
#pragma once

#include <atomic>
#include <cstdint>

namespace xs::flow {

class FlowStamp {
public:
    static constexpr uint32_t kNone = 0xFFFFFFFFu;

    struct Snap {
        bool usable = false;
        uint64_t fenceVal = 0;
        uint64_t prevGen = 0;
        uint64_t curGen = 0;
        uint32_t prevSlot = kNone;
        uint32_t curSlot = kNone;
        int pairIdx = 0;
        uint32_t flags = 0; // xs::route::Flags 位域（cut/lowConf/black/stall/dup）
        int64_t tAUs = 0;   // 帧对 A 的 QPC µs（时间轴 φ 输入）
        int64_t tBUs = 0;   // 帧对 B 的 QPC µs
    };

    // 采集线程（唯一写者）。flags = xs::route::Flags 位域；tAUs/tBUs = QPC µs。
    void publish(uint64_t fenceVal, uint64_t prevGen, uint64_t curGen, uint32_t prevSlot,
                 uint32_t curSlot, int pairIdx, uint32_t flags, int64_t tAUs, int64_t tBUs)
    {
        const uint64_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1, std::memory_order_relaxed); // 奇 = 写入中
        std::atomic_thread_fence(std::memory_order_release);
        fenceVal_ = fenceVal;
        prevGen_ = prevGen;
        curGen_ = curGen;
        prevSlot_ = prevSlot;
        curSlot_ = curSlot;
        pairIdx_ = pairIdx;
        flags_ = flags;
        tAUs_ = tAUs;
        tBUs_ = tBUs;
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(s + 2, std::memory_order_release); // 偶 = 稳定
    }

    // 采集线程（唯一写者）。判定结果晚于发布到达时**只回写它所属的那一对**：
    // 帧对已被新对顶替 = 返回 false（调用侧计 lateFlagUpdates），绝不外推到新对——
    // "上一对的判定贴到下一对上"正是切镜误判 100% 的旧路径（lastVerdict_ 粘滞）。
    bool updateFlags(uint32_t prevSlot, uint32_t curSlot, uint64_t prevGen, uint64_t curGen,
                     uint32_t flags)
    {
        bool hit = false;
        const uint64_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1, std::memory_order_relaxed); // 奇 = 写入中
        std::atomic_thread_fence(std::memory_order_release);
        if (prevSlot_ == prevSlot && curSlot_ == curSlot && prevGen_ == prevGen
            && curGen_ == curGen) {
            flags_ = flags;
            hit = true;
        }
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(s + 2, std::memory_order_release); // 偶 = 稳定
        return hit;
    }

    // 任意线程。写入中/撕裂 → usable=false（有界重试，绝不自旋等待）。
    // 可移植性边界（审阅 P2-8）：普通字段跨线程读依赖写侧 fence 的 seqlock 惯例
    // （formal data race 的惯例豁免，非标准保证）；x86/ARM 实践安全，CI 有并发锤测。
    void load(Snap& out) const
    {
        out.usable = false;
        for (int i = 0; i < 8; ++i) {
            const uint64_t s1 = seq_.load(std::memory_order_acquire);
            if (s1 & 1) continue;
            Snap t;
            t.fenceVal = fenceVal_;
            t.prevGen = prevGen_;
            t.curGen = curGen_;
            t.prevSlot = prevSlot_;
            t.curSlot = curSlot_;
            t.pairIdx = pairIdx_;
            t.flags = flags_;
            t.tAUs = tAUs_;
            t.tBUs = tBUs_;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq_.load(std::memory_order_relaxed) == s1) {
                t.usable = t.prevSlot != kNone && t.curSlot != kNone;
                out = t;
                return;
            }
        }
    }

private:
    std::atomic<uint64_t> seq_{0};
    uint64_t fenceVal_ = 0;
    uint64_t prevGen_ = 0;
    uint64_t curGen_ = 0;
    uint32_t prevSlot_ = kNone;
    uint32_t curSlot_ = kNone;
    int pairIdx_ = 0;
    uint32_t flags_ = 0;
    int64_t tAUs_ = 0;
    int64_t tBUs_ = 0;
};

} // namespace xs::flow
