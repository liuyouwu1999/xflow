# -*- coding: utf-8 -*-
# M3 审阅门修复批次：3 P0 + 3 P1 + P2 快赢
import io

def patch(path, reps):
    s = io.open(path, encoding='utf-8').read()
    for tag, old, new in reps:
        assert s.count(old) == 1, f'{path}: {tag}'
        s = s.replace(old, new)
    io.open(path, 'w', encoding='utf-8', newline='').write(s)
    print(path, len(reps))

patch('engine/src/engine_app.h', [
    ('P0-1 ms base',
     '''        if (!got) return; // GPU 未完成：下一帧对再收（绝不阻塞采集）
        const int64_t now = Qpc::now();
        const double tA = double(lastCriteriaQpc_);
        const double tB = double(now);
        lastCriteriaQpc_ = now;''',
     '''        if (!got) return; // GPU 未完成：下一帧对再收（绝不阻塞采集）
        // 时间基必须是 ms（审阅 P0-1：raw ticks 恒 >35ms → stall 恒真 → 恒直通）
        const int64_t now = Qpc::now();
        const double tA = Qpc::deltaMs(0, lastCriteriaQpc_);
        const double tB = Qpc::deltaMs(0, now);
        lastCriteriaQpc_ = now;'''),
    ('P0-2 publish us',
     '''                runCriteriaOnce(); // 判定先行（publish 携带判定与时间戳）
                const int64_t tB = Qpc::now();
                uint32_t fl = 0;
                if (lastVerdict_.cut) fl |= xs::route::kFlagCut;
                if (lastVerdict_.lowConf) fl |= xs::route::kFlagLowConf;
                if (lastVerdict_.black) fl |= xs::route::kFlagBlack;
                if (lastVerdict_.stall) fl |= xs::route::kFlagStall;
                if (lastVerdict_.dup) fl |= xs::route::kFlagDup;
                fstamp_.publish(v, nvPrev_.generation, cur.generation, uint32_t(nvPrev_.slot),
                                uint32_t(cur.slot), int(pair * 2), fl, lastNvofQpc_, tB);
                lastNvofQpc_ = tB;''',
     '''                runCriteriaOnce(); // 判定先行（publish 携带判定与时间戳）
                // 印章时间戳 = QPC us（审阅 P0-2：raw ticks /1000 后仍大 100 倍，
                // phi 恒钳 1.0、topOut 恒真、lowConf HOLD 永不出现）
                const int64_t tBus = int64_t(Qpc::deltaMs(0, Qpc::now()) * 1000.0);
                const int64_t tAus = int64_t(Qpc::deltaMs(0, lastNvofQpc_) * 1000.0);
                uint32_t fl = 0;
                if (lastVerdict_.cut) fl |= xs::route::kFlagCut;
                if (lastVerdict_.lowConf) fl |= xs::route::kFlagLowConf;
                if (lastVerdict_.black) fl |= xs::route::kFlagBlack;
                if (lastVerdict_.stall) fl |= xs::route::kFlagStall;
                if (lastVerdict_.dup) fl |= xs::route::kFlagDup;
                fstamp_.publish(v, nvPrev_.generation, cur.generation, uint32_t(nvPrev_.slot),
                                uint32_t(cur.slot), int(pair * 2), fl, tAus, tBus);
                lastNvofQpc_ = Qpc::now();'''),
    ('P1-2 dispatch pair times',
     '''                // 判据 dispatch（同锁同序列：读槽/流/cost，FIFO 保证数据就绪）
                if (criteriaReady_.load(std::memory_order_acquire)) {
                    criteriaGpu_.dispatchPair(nvPrev_.slot, cur.slot, int(pair));
                }''',
     '''                // 判据 dispatch（同锁同序列：读槽/流/cost，FIFO 保证数据就绪）；
                // 帧对时间随 dispatch 排队（审阅 P1-2：摘要滞后一对，龄期需对账）
                if (criteriaReady_.load(std::memory_order_acquire)) {
                    criteriaGpu_.dispatchPair(nvPrev_.slot, cur.slot, int(pair));
                    critPairTimes_.push_back({lastNvofQpc_, Qpc::now()});
                }'''),
    ('P1-2 criteria once uses pair times',
     '''        if (!got) return; // GPU 未完成：下一帧对再收（绝不阻塞采集）
        // 时间基必须是 ms（审阅 P0-1：raw ticks 恒 >35ms → stall 恒真 → 恒直通）
        const int64_t now = Qpc::now();
        const double tA = Qpc::deltaMs(0, lastCriteriaQpc_);
        const double tB = Qpc::deltaMs(0, now);
        lastCriteriaQpc_ = now;''',
     '''        if (!got) return; // GPU 未完成：下一帧对再收（绝不阻塞采集）
        // 摘要对应的帧对时间（FIFO 出队；消费掉队 2 对以上 = 龄期超限丢弃，审阅 P1-2）
        if (critPairTimes_.empty()) return;
        const int64_t tAraw = critPairTimes_.front().first;
        const int64_t tBraw = critPairTimes_.front().second;
        critPairTimes_.pop_front();
        if (critPairTimes_.size() > 2) return;
        // 时间基必须是 ms（审阅 P0-1：raw ticks 恒 >35ms → stall 恒真 → 恒直通）
        const double tA = Qpc::deltaMs(0, tAraw);
        const double tB = Qpc::deltaMs(0, tBraw);'''),
    ('P1-2 member',
     '''    int64_t lastNvofQpc_ = 0;   // 上一帧对 tB（下一对 tA）
    int64_t lastExecWallUs_ = 0; // execute 墙钟（p 的近似）''',
     '''    int64_t lastNvofQpc_ = 0;   // 上一帧对 tB（下一对 tA）
    int64_t lastExecWallUs_ = 0; // execute 墙钟（p 的近似）
    std::deque<std::pair<int64_t, int64_t>> critPairTimes_; // 判据摘要龄期对账'''),
    ('deque include',
     '''#include <atomic>
#include <memory>
#include <mutex>''',
     '''#include <atomic>
#include <deque>
#include <memory>
#include <mutex>'''),
    ('P2-8 stall counter',
     '''        if (verdict.dup) counters_.dupCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.cut) counters_.cutCount.fetch_add(1, std::memory_order_relaxed);''',
     '''        if (verdict.dup) counters_.dupCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.stall) counters_.stallCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.cut) counters_.cutCount.fetch_add(1, std::memory_order_relaxed);'''),
    ('P2-8 mode truth',
     '''            // mode 口径（审阅门 P2-7）：M1 恒直通；让路/暂停报 off
            counters_.mode.store(uint64_t(cfg->enabled && !cfg->paused ? 0 : 3));''',
     '''            // mode 口径（§6.8）：interp 激活=1，直通=0，让路/暂停=off(3)（审阅 P2-8）
            const bool interpOn = composeReady_.load(std::memory_order_relaxed)
                               && cfg->interp && cfg->enabled && !cfg->paused;
            counters_.mode.store(uint64_t(interpOn ? 1 : (cfg->enabled && !cfg->paused ? 0 : 3)));'''),
    ('P2-1 black reset',
     '''                } else if (blackHidden_) {
                    blackHidden_ = false;
                    overlay_.setVisible(true);
                    logLine("M3.4: content resumed -> overlay shown");
                } else {''',
     '''                } else if (blackHidden_) {
                    blackHidden_ = false;
                    blackSinceUs_ = 0; // 复位起始点（审阅 P2-1：旧起点会让单帧黑即闪隐）
                    overlay_.setVisible(true);
                    logLine("M3.4: content resumed -> overlay shown");
                } else {'''),
    ('P2-3 black 800',
     '''                    } else if (!blackHidden_ && nowUs - blackSinceUs_ > 500000) {''',
     '''                    } else if (!blackHidden_ && nowUs - blackSinceUs_ > 800000) { // §6.9 >800ms'''),
])

patch('engine/src/present/present_d3d11.h', [
    ('P2-2 hold heartbeat',
     '''        if (q.usable && q.route == xs::route::kHold) {
            Sleep(1);
            return false;
        }''',
     '''        if (q.usable && q.route == xs::route::kHold) {
            // 保持显示 A ≠ 卡死：刷新心跳防看门狗误隐藏（审阅 P2-2）
            if (lastPresentQpc_)
                lastPresentQpc_->store(Qpc::now(), std::memory_order_relaxed);
            Sleep(1);
            return false;
        }'''),
])

patch('engine/src/process/criteria_gpu.h', [
    ('P0-3 uint params',
     '''        {
            const float params[8] = {
                float(gridW_), float(gridH_), float(fullW_), float(fullH_),
                float(costHigh_), 0.048f * 1048576.0f, 0.0f, 0.0f};
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, params, sizeof(params));
                ctx->Unmap(cb_, 0);
            }
            ID3D11Buffer* cb = cb_;
            ctx->CSSetConstantBuffers(0, 1, &cb);
        }''',
     '''        {
            // 位型必须 uint（审阅 P0-3：shader 读 uint4，float 位型被读成 1e9：
            // inGrid 恒真（padding 越界）、cost/strongTile 阈值恒不触发）
            const uint32_t params[8] = {gridW_, gridH_, fullW_, fullH_, costHigh_,
                                        strongDiffQ20_, 0, 0};
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, params, sizeof(params));
                ctx->Unmap(cb_, 0);
            }
            ID3D11Buffer* cb = cb_;
            ctx->CSSetConstantBuffers(0, 1, &cb);
        }'''),
    ('P2-6 strong param',
     '''    bool init(ID3D11Device* device, uint32_t fullW, uint32_t fullH, uint32_t gridW,
              uint32_t gridH, uint8_t costHighThreshold, std::string& reason)
    {
        device_ = device;
        fullW_ = fullW;
        fullH_ = fullH;
        gridW_ = gridW;
        gridH_ = gridH;
        costHigh_ = costHighThreshold;''',
     '''    bool init(ID3D11Device* device, uint32_t fullW, uint32_t fullH, uint32_t gridW,
              uint32_t gridH, uint8_t costHighThreshold, std::string& reason,
              float strongTileDiff = 0.048f)
    {
        device_ = device;
        fullW_ = fullW;
        fullH_ = fullH;
        gridW_ = gridW;
        gridH_ = gridH;
        costHigh_ = costHighThreshold;
        strongDiffQ20_ = uint32_t(strongTileDiff * 1048576.0f); // q4.20（审阅 P2-6 接线）'''),
    ('P2-6 member',
     '''    uint8_t costHigh_ = 64;''',
     '''    uint8_t costHigh_ = 64;
    uint32_t strongDiffQ20_ = 50332; // 0.048 x 2^20'''),
    ('P2-10 reset',
     '''        safeRelease(zero_);
        safeRelease(outUav_);
        safeRelease(outBuf_);
        safeRelease(cb_);
        safeRelease(cs_);
        device_ = nullptr;''',
     '''        safeRelease(zero_);
        safeRelease(outUav_);
        safeRelease(outBuf_);
        safeRelease(cb_);
        safeRelease(cs_);
        for (int i = 0; i < 2; ++i) pending_[i] = false; // 审阅 P2-10：重建路径防残留
        dispatchIndex_ = 0;
        device_ = nullptr;'''),
])

patch('engine/src/capture/replay.h', [
    ('P1-3 size check',
     '''            std::vector<uint8_t> data(bytes);
            if (std::fread(data.data(), 1, bytes, file_) != bytes) break;''',
     '''            const uint32_t expect = d.Width * d.Height * 4;
            if (bytes != expect) {
                logLine("replay: frame size mismatch (%u != %u)", bytes, expect);
                break; // 文件损坏/截断（审阅 P1-3：不校验 = 堆越界读）
            }
            std::vector<uint8_t> data(bytes);
            if (std::fread(data.data(), 1, bytes, file_) != bytes) break;'''),
])

patch('engine/src/capture/recorder.h', [
    ('P2-4 fwrite check',
     '''            uint32_t bytes = uint32_t(f.data.size());
            std::fwrite(&f.qpc, 1, 8, file_);
            std::fwrite(&bytes, 1, 4, file_);
            std::fwrite(f.data.data(), 1, f.data.size(), file_);
            framesWritten_.fetch_add(1, std::memory_order_relaxed);''',
     '''            uint32_t bytes = uint32_t(f.data.size());
            const bool ok = std::fwrite(&f.qpc, 1, 8, file_) == 8
                         && std::fwrite(&bytes, 1, 4, file_) == 4
                         && std::fwrite(f.data.data(), 1, f.data.size(), file_)
                                == f.data.size();
            if (!ok) {
                shortWrites_.fetch_add(1, std::memory_order_relaxed);
                break; // 磁盘满/IO 错误：停止虚增帧数（审阅 P2-4）
            }
            framesWritten_.fetch_add(1, std::memory_order_relaxed);'''),
    ('P2-4 member',
     '''    std::atomic<uint64_t> framesWritten_{0};
    std::atomic<uint64_t> dropped_{0};''',
     '''    std::atomic<uint64_t> framesWritten_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> shortWrites_{0};'''),
])

print('M3 REVIEW FIX BATCH DONE')
