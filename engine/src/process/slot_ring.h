// 帧槽环（§6.4）：N=8 槽显式状态机
//   FREE → WRITING（采集在写）→ PUBLISHED（可被引用）→ PENDING_RECLAIM（等 GPU 完成边）→ FREE
// 每槽代际号（回收复用时 +1，惯例校验）。
//
// 并发模型（审阅门 P0-1/P1-3 处方落地）：状态+引用计数合并为**单原子字**
//   word_ = state(高8位) | refs(低24位)
// 所有转移都是对 word_ 的单次 CAS，不存在 check-then-act 窗口：
//   acquireForWrite  CAS (FREE,0)            → (WRITING,0)
//   publishWritten   CAS (WRITING,0)         → (PUBLISHED,0)
//   addRef           CAS (PUBLISHED,n)→(PUBLISHED,n+1)（循环重试；state 变了即过期）
//   releaseRef       refs>1 减一；refs==1 CAS (PUBLISHED,1)→(PENDING,0) 进待回收
//   dropUnconsumed   CAS (PUBLISHED,0)→(PENDING,0)——**只可能对零引用槽成功**（硬保证）
//   pumpReclaim      CAS (PENDING,0)→(FREE,0) + 代际+1
// 关键不变量：PENDING 只能从 refs==0 的 PUBLISHED 到达；完成边 = 呈现围栏 presVal
// （M2b 起另有处理围栏 procVal；值 0 = 该侧无读，视为已过）。
// pumpReclaim 由"回收者"线程调用：M1 = 采集线程；M2b 起按 §6.2 移交处理线程。
// 本头不含任何 D3D：围栏值是纯 uint64 输入，逻辑可 CI 单测。
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace xs {

class SlotRing {
public:
    static constexpr int kSlots = 8;

    enum State : uint32_t { kFree = 0, kWriting = 1, kPublished = 2, kPending = 3 };

    struct Ticket {
        int slot = -1;
        uint64_t generation = 0;
        uint64_t epoch = 0; // 所属环代际（尺寸重建时推进；旧代际 ticket 的认领/校验一律拒绝）
    };

    SlotRing()
    {
        for (int i = 0; i < kSlots; ++i) word_[i].store(pack(kFree, 0), std::memory_order_relaxed);
    }

    // 环代际（SharedRing::rebuild 推进，先于新快照发布）。槽纹理随重建整体换血：
    // 旧代际的 ticket 指向的是"同下标、已不是那张"的纹理——认领/校验必须拒绝，
    // 否则呈现/光流会读到未写入的新纹理。释放（releaseRef）不看代际：引用是真的。
    void setEpoch(uint64_t e) { epoch_.store(e, std::memory_order_release); }
    uint64_t epoch() const { return epoch_.load(std::memory_order_acquire); }

    // 采集线程（唯一生产者）：先 pumpReclaim 再取槽。失败 = 全部被持有（captureSkip）。
    Ticket acquireForWrite()
    {
        const uint64_t ep = epoch();
        for (int i = 0; i < kSlots; ++i) {
            uint32_t expect = pack(kFree, 0);
            if (word_[i].compare_exchange_strong(expect, pack(kWriting, 0),
                                                 std::memory_order_acq_rel)) {
                inUse_.fetch_add(1, std::memory_order_relaxed);
                return Ticket{i, gens_[i].load(std::memory_order_relaxed), ep};
            }
        }
        return Ticket{};
    }

    // 采集线程：写完成、采集围栏已 signal、已进 mailbox 后调用。
    void publishWritten(const Ticket& t)
    {
        uint32_t expect = pack(kWriting, 0);
        word_[t.slot].compare_exchange_strong(expect, pack(kPublished, 0),
                                              std::memory_order_acq_rel);
    }

    bool dropUnconsumed(const Ticket& t)
    {
        uint32_t expect = pack(kPublished, 0);
        if (word_[t.slot].compare_exchange_strong(expect, pack(kPending, 0),
                                                  std::memory_order_acq_rel)) {
            std::lock_guard<std::mutex> lock(pendingMutex_);
            pending_.push_back({t.slot, gens_[t.slot].load(std::memory_order_relaxed), 0, 0});
            inUse_.fetch_sub(1, std::memory_order_relaxed);
            return true;
        }
        // 引用非零：不是异常——光流消费者持有的就是信箱里那张票（暂停时呈现线程不取
        // 信箱，每帧都会走到这里），持有者按释放协议归还。旧实现在此记 anomaly，
        // 暂停 10 秒就刷出 339 条"异常"，真问题会被淹掉。
        if (stateOf(word_[t.slot].load(std::memory_order_acquire)) == kPublished) return false;
        anomalies_.fetch_add(1, std::memory_order_relaxed); // 状态机之外的状态才是异常
        return false;
    }

    // 消费者（呈现；M2b 起另有处理）：从 mailbox 认领时立即调用。
    // ticket 过期（代际不符/非 PUBLISHED）返回 false，消费者跳过该条目。
    // 单原子字消除 check-then-act 窗口（审阅门 P1-3）。
    bool addRef(const Ticket& t)
    {
        if (t.slot < 0 || t.slot >= kSlots) return false;
        if (t.epoch != epoch()) return false;
        for (;;) {
            uint32_t w = word_[t.slot].load(std::memory_order_acquire);
            if (stateOf(w) != kPublished) return false;
            if (gens_[t.slot].load(std::memory_order_relaxed) != t.generation) return false;
            if (word_[t.slot].compare_exchange_strong(w, w + 1, std::memory_order_acq_rel)) {
                return true; // state 位不变，refs+1
            }
        }
    }

    // 消费者：释放引用并携带 GPU 完成边。最后一个引用 → PENDING 进待回收表。
    // 协议要求：认领（addRef）与释放配对；同一张 ticket 只释放一次。
    void releaseRef(const Ticket& t, uint64_t presVal, uint64_t procVal = 0)
    {
        if (t.slot < 0 || t.slot >= kSlots) return;
        for (;;) {
            uint32_t w = word_[t.slot].load(std::memory_order_acquire);
            const uint32_t refs = refsOf(w);
            if (stateOf(w) != kPublished) {
                // 已被并发转走（理论不可达：释放配对协议）；记账不破坏状态
                anomalies_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (refs > 1) {
                if (word_[t.slot].compare_exchange_strong(w, w - 1, std::memory_order_acq_rel))
                    return;
                continue;
            }
            // refs==1：本调用是最后一个 → 转 PENDING
            uint32_t expect = pack(kPublished, 1);
            if (word_[t.slot].compare_exchange_strong(expect, pack(kPending, 0),
                                                      std::memory_order_acq_rel)) {
                std::lock_guard<std::mutex> lock(pendingMutex_);
                pending_.push_back({t.slot, gens_[t.slot].load(std::memory_order_relaxed),
                                    presVal, procVal});
                inUse_.fetch_sub(1, std::memory_order_relaxed);
                return;
            }
            // CAS 失败 = 有并发 addRef，重读重试
        }
    }

    // 回收者线程：非阻塞轮询。completedPres/completedProc = 围栏当前 GetCompletedValue()。
    // 返回本拍回收数（遥测）。
    int pumpReclaim(uint64_t completedPres, uint64_t completedProc)
    {
        int reclaimed = 0;
        std::vector<Pending> keep;
        {
            std::lock_guard<std::mutex> lock(pendingMutex_);
            keep.reserve(pending_.size());
            for (const Pending& p : pending_) {
                const bool presDone = p.presVal == 0 || completedPres >= p.presVal;
                const bool procDone = p.procVal == 0 || completedProc >= p.procVal;
                if (!presDone || !procDone) {
                    keep.push_back(p);
                    continue;
                }
                uint32_t expect = pack(kPending, 0);
                if (word_[p.slot].compare_exchange_strong(expect, pack(kFree, 0),
                                                          std::memory_order_acq_rel)) {
                    gens_[p.slot].fetch_add(1, std::memory_order_relaxed);
                    ++reclaimed;
                }
            }
            pending_.swap(keep);
        }
        return reclaimed;
    }

    int pendingCount() const
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        return int(pending_.size());
    }

    int inUse() const { return inUse_.load(std::memory_order_relaxed); }
    uint64_t anomalies() const { return anomalies_.load(std::memory_order_relaxed); }

    bool ticketValid(const Ticket& t) const
    {
        if (t.slot < 0 || t.slot >= kSlots) return false;
        if (t.epoch != epoch()) return false;
        if (gens_[t.slot].load(std::memory_order_relaxed) != t.generation) return false;
        return stateOf(word_[t.slot].load(std::memory_order_acquire)) == kPublished;
    }

private:
    struct Pending {
        int slot;
        uint64_t generation;
        uint64_t presVal;
        uint64_t procVal;
    };

    static constexpr uint32_t kRefsMask = 0x00FFFFFFu;
    static constexpr uint32_t kStateShift = 24;
    static uint32_t pack(State s, uint32_t refs)
    {
        return (uint32_t(s) << kStateShift) | (refs & kRefsMask);
    }
    static State stateOf(uint32_t w) { return State(w >> kStateShift); }
    static uint32_t refsOf(uint32_t w) { return w & kRefsMask; }

    std::atomic<uint32_t> word_[kSlots] = {}; // state(8) | refs(24)
    std::atomic<uint64_t> epoch_{0};           // 环代际（尺寸重建推进）
    std::atomic<uint64_t> gens_[kSlots] = {};
    mutable std::mutex pendingMutex_;
    std::vector<Pending> pending_;
    std::atomic<int> inUse_{0};
    std::atomic<uint64_t> anomalies_{0};
};

// 最新帧信箱（审阅门 P0-1 处方）：单格 CAS 交换，"丢最旧"语义且不再有共享下标。
//   生产者 publish(t)：原子换出旧条目 → 旧条目回到生产者手里 → dropUnconsumed
//   （它从未被消费者认领，refs==0，dropUnconsumed 的 CAS 硬保证成立）。
//   消费者 take()：原子换入 EMPTY 拿走当前条目；与生产者并发时二者必有一方
//   拿到非空——每张发布过的 ticket 要么被消费者拿走、要么由生产者丢弃，无第三种去向。
// M1 采集→呈现；M2b 采集→处理同构复用（latestRef 语义）。
class LatestMailbox {
public:
    struct Slot {
        bool isSet = false;
        SlotRing::Ticket ticket{};
    };

    // 生产者。返回被挤掉的旧条目（isSet=true，ticket 有效）或无（isSet=false）。
    Slot publish(const SlotRing::Ticket& t)
    {
        std::lock_guard<std::mutex> lock(m_);
        Slot old;
        old.isSet = has_;
        old.ticket = ticket_;
        has_ = true;
        ticket_ = t;
        return old;
    }

    // 消费者。空则 isSet=false。
    Slot take()
    {
        std::lock_guard<std::mutex> lock(m_);
        Slot out;
        out.isSet = has_;
        out.ticket = ticket_;
        has_ = false;
        return out;
    }

private:
    mutable std::mutex m_; // 每帧一次的无竞争锁；等价 CAS 信箱的可移植写法
    bool has_ = false;
    SlotRing::Ticket ticket_{};
};

} // namespace xs
