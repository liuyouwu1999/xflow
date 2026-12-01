# -*- coding: utf-8 -*-
# M3.3 时间轴接线：印章带判定+时间戳、InterpQuery 出路由、呈现按 route 执行
import io

def patch(path, reps):
    s = io.open(path, encoding='utf-8').read()
    for tag, old, new in reps:
        assert s.count(old) == 1, f'{path} anchor: {tag}'
        s = s.replace(old, new)
    io.open(path, 'w', encoding='utf-8', newline='').write(s)
    print(path, 'patched', len(reps))

# ============ present_d3d11.h ============
patch('engine/src/present/present_d3d11.h', [
    ('interp query fields',
     '''        // out：engine_app 回填（光流印章与帧对匹配才 usable）。
        // 同步说明（偏差 #3 后）：合成与 NVOFA 同上下文，FIFO 序保证 dispatch
        // 排在它依赖的 execute 之后——无需围栏值。
        bool usable = false;
        int flowIdx = 0; // 本帧对的流对基址（pair*2）
        float phi = 0.5f;''',
     '''        // out：engine_app 回填（光流印章与帧对匹配才 usable）。
        // 同步说明（偏差 #3 后）：合成与 NVOFA 同上下文，FIFO 序保证 dispatch
        // 排在它依赖的 execute 之后——无需围栏值。
        bool usable = false;
        int flowIdx = 0;  // 本帧对的流对基址（pair*2）
        float phi = 0.5f; // 时间轴 φ（engine 侧 LController 步进产出）
        uint8_t route = 0; // xs::route::Route（COMPOSE/PASSTHROUGH/HOLD）
        uint32_t flags = 0; // 判定位（遥测观测用）
        double pair_tA = 0.0; // 帧对时间（ms，绝对 QPC 域；观测用）
        double pair_tB = 0.0;'''),
    ('tick route execution',
     '''        // 内容门控（M2b）：撕裂呈现的 token 即取即还，不门控会以 CPU 速率重复
        // 呈现相同画面（实测 2364 帧/s 全是同一合成结果）。phi 恒定 → 同帧对合成
        // 一次即终像；按刷新拍做 dup/cut 调度是 M3 时间轴职责。
        if (interp) {
            if (q.prevSlot == lastInterpPrevSlot_ && q.prevGen == lastInterpPrevGen_
                && q.curSlot == lastInterpCurSlot_ && q.curGen == lastInterpCurGen_) {
                Sleep(1); // 同帧对已合成（屏上保持）：空拍让 CPU
                return false;
            }
        } else if (displayTicket_.generation == lastPassGen_) {
            Sleep(1); // 同张帧已呈现：空拍让 CPU
            return false;
        }''',
     '''        // 路由执行（M3.3）：engine 侧决策（判定位 + 时间轴），本侧只执行。
        // HOLD：lowConf 保持 A（屏上保持），t≥tB 后 engine 决策自动转直通。
        if (q.usable && q.route == xs::route::kHold) {
            Sleep(1);
            return false;
        }
        interp = q.usable && q.route == xs::route::kCompose;
        // 内容门控：合成拍按 φ 变化（时间轴推进才有新画面），直通拍按帧签名
        if (interp) {
            if (q.prevSlot == lastInterpPrevSlot_ && q.prevGen == lastInterpPrevGen_
                && q.curSlot == lastInterpCurSlot_ && q.curGen == lastInterpCurGen_
                && std::fabs(q.phi - lastInterpPhi_) < 0.02) {
                Sleep(1); // 同帧对 φ 未动：空拍让 CPU
                return false;
            }
        } else if (displayTicket_.generation == lastPassGen_) {
            Sleep(1); // 同张帧已呈现：空拍让 CPU
            return false;
        }'''),
    ('interp store phi',
     '''        if (ok && interp) {
            lastInterpPrevSlot_ = q.prevSlot;
            lastInterpPrevGen_ = q.prevGen;
            lastInterpCurSlot_ = q.curSlot;
            lastInterpCurGen_ = q.curGen;
            interpFrames_.fetch_add(1, std::memory_order_relaxed);
        }''',
     '''        if (ok && interp) {
            lastInterpPrevSlot_ = q.prevSlot;
            lastInterpPrevGen_ = q.prevGen;
            lastInterpCurSlot_ = q.curSlot;
            lastInterpCurGen_ = q.curGen;
            lastInterpPhi_ = q.phi;
            interpFrames_.fetch_add(1, std::memory_order_relaxed);
        }'''),
    ('gating members',
     '''    int lastInterpPrevSlot_ = -1;
    uint64_t lastInterpPrevGen_ = kNoGen;
    int lastInterpCurSlot_ = -1;
    uint64_t lastInterpCurGen_ = kNoGen;''',
     '''    int lastInterpPrevSlot_ = -1;
    uint64_t lastInterpPrevGen_ = kNoGen;
    int lastInterpCurSlot_ = -1;
    uint64_t lastInterpCurGen_ = kNoGen;
    float lastInterpPhi_ = -1.0f; // 内容门控：上次合成的 φ'''),
    ('interp route include',
     '''#include "../capture/shared_ring.h"
#include "../common/com.h"''',
     '''#include "../capture/shared_ring.h"
#include "../common/com.h"
#include "../process/route.h"'''),
])

# ============ engine_app.h ============
patch('engine/src/engine_app.h', [
    ('interp fn route',
     '''        flow::FlowStamp::Snap s;
        self->fstamp_.load(s);
        if (s.prevSlot == uint32_t(q.prevSlot) && s.curSlot == uint32_t(q.curSlot)
            && s.prevGen == q.prevGen && s.curGen == q.curGen && s.fenceVal > 0) {
            q.usable = true;
            q.flowIdx = s.pairIdx;
            q.phi = 0.5f; // M3 接时间轴控制器
        }''',
     '''        flow::FlowStamp::Snap s;
        self->fstamp_.load(s);
        if (s.prevSlot == uint32_t(q.prevSlot) && s.curSlot == uint32_t(q.curSlot)
            && s.prevGen == q.prevGen && s.curGen == q.curGen && s.fenceVal > 0) {
            q.usable = true;
            q.flowIdx = s.pairIdx;
            q.flags = s.flags;
            q.pair_tA = double(s.tAUs) / 1000.0;
            q.pair_tB = double(s.tBUs) / 1000.0;
            // 时间轴步进（呈现线程；LController 内部互斥）。绝对 ms = deltaMs(0, now)
            const double nowMs = Qpc::deltaMs(0, Qpc::now());
            const double tAms = double(s.tAUs) / 1000.0;
            const double tBms = double(s.tBUs) / 1000.0;
            const bool pairUsable = (s.flags & (xs::route::kFlagCut | xs::route::kFlagStall
                                                | xs::route::kFlagDup))
                                 == 0;
            const double t = self->tl_ ? self->tl_->step(nowMs, tAms, tBms, pairUsable)
                                       : nowMs;
            q.route = uint8_t(xs::route::decide(s.flags, t, tAms, tBms));
            const double span = tBms - tAms > 1.0 ? tBms - tAms : 1.0;
            q.phi = float(std::min(1.0, std::max(0.0, (t - tAms) / span)));
        }'''),
    ('publish with verdict',
     '''            } else {
                // 判据 dispatch（同锁同序列：读槽/流/cost，FIFO 保证数据就绪）
                if (criteriaReady_.load(std::memory_order_acquire)) {
                    criteriaGpu_.dispatchPair(nvPrev_.slot, cur.slot, int(pair));
                }
                const uint64_t v = ring_.signalAfterFlow();
                fstamp_.publish(v, nvPrev_.generation, cur.generation, uint32_t(nvPrev_.slot),
                                uint32_t(cur.slot), int(pair * 2));
                nvPairIdx_ = int(pair);
                runCriteriaOnce();
            }''',
     '''            } else {
                // 判据 dispatch（同锁同序列：读槽/流/cost，FIFO 保证数据就绪）
                if (criteriaReady_.load(std::memory_order_acquire)) {
                    criteriaGpu_.dispatchPair(nvPrev_.slot, cur.slot, int(pair));
                }
                const uint64_t v = ring_.signalAfterFlow();
                nvPairIdx_ = int(pair);
                runCriteriaOnce(); // 判定先行（publish 携带判定与时间戳）
                const int64_t tB = Qpc::now();
                uint32_t fl = 0;
                if (lastVerdict_.cut) fl |= xs::route::kFlagCut;
                if (lastVerdict_.lowConf) fl |= xs::route::kFlagLowConf;
                if (lastVerdict_.black) fl |= xs::route::kFlagBlack;
                if (lastVerdict_.stall) fl |= xs::route::kFlagStall;
                if (lastVerdict_.dup) fl |= xs::route::kFlagDup;
                fstamp_.publish(v, nvPrev_.generation, cur.generation, uint32_t(nvPrev_.slot),
                                uint32_t(cur.slot), int(pair * 2), fl, lastNvofQpc_, tB);
                lastNvofQpc_ = tB;
            }'''),
    ('criteria once timeline feed',
     '''        if (verdict.dup) counters_.dupCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.cut) counters_.cutCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.lowConf)
            counters_.lowConfCount.fetch_add(1, std::memory_order_relaxed);
        lastVerdict_ = verdict;
    }''',
     '''        if (verdict.dup) counters_.dupCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.cut) counters_.cutCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.lowConf)
            counters_.lowConfCount.fetch_add(1, std::memory_order_relaxed);
        lastVerdict_ = verdict;
        // 时间轴统计回填（valid = 非坑非切镜非重复且有光流；flow 用 execute 墙钟近似）
        if (tl_) {
            timeline::PairArrival pa;
            pa.tA = tA;
            pa.tB = tB;
            pa.flowMs = double(lastExecWallUs_) / 1000.0;
            pa.capMs = 0.0; // M4 遥测补采集延迟实测
            pa.valid = !verdict.stall && !verdict.cut && !verdict.dup;
            tl_->onPair(pa);
        }
    }'''),
    ('members timeline',
     '''    criteria::CriteriaEngine criteriaGpu_;
    criteria::Criteria criteriaState_;''',
     '''    criteria::CriteriaEngine criteriaGpu_;
    criteria::Criteria criteriaState_;
    std::unique_ptr<timeline::LController> tl_; // M3.3：呈现线程 step / 采集线程 onPair
    int64_t lastNvofQpc_ = 0;   // 上一帧对 tB（下一对 tA）
    int64_t lastExecWallUs_ = 0; // execute 墙钟（p 的近似）'''),
    ('init timeline',
     '''                if (criteriaReady_) {
                    logLine("M3.2: criteria gpu pass ready");
                } else {
                    logLine("M3.2: criteria gpu pass off (%s)", creason.c_str());
                }
            }
        }''',
     '''                if (criteriaReady_) {
                    logLine("M3.2: criteria gpu pass ready");
                } else {
                    logLine("M3.2: criteria gpu pass off (%s)", creason.c_str());
                }
            }
        }
        // M3.3：时间轴控制器（刷新周期取自呈现设备实测）
        {
            timeline::ControllerConfig tcfg;
            const double hz = present_.refreshHz();
            tcfg.refreshPeriodMs = hz > 1.0 ? 1000.0 / hz : 6.94;
            tl_ = std::make_unique<timeline::LController>(tcfg);
            logLine("M3.3: timeline controller on (%.1f Hz)", hz);
        }'''),
    ('exec wall measure',
     '''            int32_t st = -1;
            std::string err;
            if (!of11_.execute(&in, &out, &st, &err)) {''',
     '''            int32_t st = -1;
            std::string err;
            const int64_t execT0 = Qpc::now();
            if (!of11_.execute(&in, &out, &st, &err)) {'''),
    ('exec wall store',
     '''                nvPairIdx_ = int(pair);
                runCriteriaOnce(); // 判定先行（publish 携带判定与时间戳）''',
     '''                nvPairIdx_ = int(pair);
                lastExecWallUs_ = Qpc::deltaMs(execT0, Qpc::now()) * 1000.0;
                runCriteriaOnce(); // 判定先行（publish 携带判定与时间戳）'''),
    ('timeline include',
     '''#include "process/criteria_gpu.h"''',
     '''#include "process/criteria_gpu.h"
#include "process/route.h"
#include "timeline/controller.h"'''),
])

# ============ hw_test.h ============
patch('engine/src/hw_test.h', [
    ('hw publish args',
     '''                                        stampI.publish(vI, prevI.generation, curI.generation,
                                                       uint32_t(prevI.slot),
                                                       uint32_t(curI.slot), int(pr * 2));''',
     '''                                        const int64_t nowUsI =
                                            int64_t(Qpc::deltaMs(0, Qpc::now()) * 1000.0);
                                        stampI.publish(vI, prevI.generation,
                                                       curI.generation,
                                                       uint32_t(prevI.slot),
                                                       uint32_t(curI.slot), int(pr * 2), 0,
                                                       nowUsI - 16667, nowUsI);'''),
    ('hw qfn route',
     '''                        if (sv.prevSlot == uint32_t(q.prevSlot)
                            && sv.curSlot == uint32_t(q.curSlot) && sv.prevGen == q.prevGen
                            && sv.curGen == q.curGen && sv.fenceVal > 0) {
                            q.usable = true;
                            q.flowIdx = sv.pairIdx;
                            q.phi = 0.5f;
                        }''',
     '''                        if (sv.prevSlot == uint32_t(q.prevSlot)
                            && sv.curSlot == uint32_t(q.curSlot) && sv.prevGen == q.prevGen
                            && sv.curGen == q.curGen && sv.fenceVal > 0) {
                            q.usable = true;
                            q.flowIdx = sv.pairIdx;
                            q.flags = sv.flags;
                            q.pair_tA = double(sv.tAUs) / 1000.0;
                            q.pair_tB = double(sv.tBUs) / 1000.0;
                            q.route = uint8_t(xs::route::decide(sv.flags, 99.0,
                                                                q.pair_tA, q.pair_tB));
                            q.phi = 0.5f; // hw 简化：管线验证不校准 φ 轨迹
                        }'''),
])
print('ALL M3.3 WIRED')
