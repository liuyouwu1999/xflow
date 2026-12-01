// 遥测聚合（§6.8）：原子计数 + 250ms 一行 JSON（全部契约键，顺序 = kTelemetryKeys）。
// 计数器由各工作线程 fetch_add；聚合只在遥测线程做（sum/load），无锁竞争。
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>

#include "../common/qpc.h"
#include "../common/json.h"
#include "telemetry_keys.h"

namespace xs::telemetry {

// 帧率与 1% low：环形采样最近 N 个到达时刻，250ms 快照时计算。
class RateTracker {
public:
    static constexpr int kSamples = 2048;

    void push(int64_t qpc)
    {
        std::lock_guard<std::mutex> lock(m_);
        buf_[head_] = qpc;
        head_ = (head_ + 1) % kSamples;
        if (count_ < kSamples) ++count_;
    }

    void snapshot(double& fps, double& fps1Low) const
    {
        std::lock_guard<std::mutex> lock(m_);
        fps = 0.0;
        fps1Low = 0.0;
        if (count_ < 8) return;
        std::vector<double> iv;
        iv.reserve(count_ - 1);
        int prev = (head_ - count_ + kSamples) % kSamples;
        for (int i = 1; i < count_; ++i) {
            const int cur = (prev + 1) % kSamples;
            const double ms = Qpc::deltaMs(buf_[prev], buf_[cur]);
            if (ms > 0.05 && ms < 5000.0) iv.push_back(ms); // 排除停顿段（坑）
            prev = cur;
        }
        if (iv.empty()) return;
        std::sort(iv.begin(), iv.end());
        const double median = iv[iv.size() / 2];
        fps = median > 0.0 ? 1000.0 / median : 0.0;
        // 1% low = 最差 1% 区间的等效帧率——取**慢的那一端**（分位 0.99 的间隔）。
        // 旧实现取分位 0.01（最快的间隔），报出来的"1% Low"比输出帧率还高
        // （复现台实测 144fps 输出报 155~159）。
        const size_t idx = std::min(iv.size() - 1, size_t(double(iv.size()) * 0.99 + 0.5));
        fps1Low = iv[idx] > 0.0 ? 1000.0 / iv[idx] : 0.0;
    }

    // 窗口计数帧率：最近 windowMs 内的样本数换算成每秒。中位数口径对"合成-合成-
    // 直通"这类突发序列会高估（复现台：真实占比不到 2/3 却报 142/144）。
    double perSecond(int64_t nowQpc, double windowMs) const
    {
        std::lock_guard<std::mutex> lock(m_);
        if (count_ < 2 || !(windowMs > 0.0)) return 0.0;
        const double tpm = Qpc::ticksPerMs();
        if (!(tpm > 0.0)) return 0.0;
        const int oldest = (head_ - count_ + kSamples) % kSamples;
        // 启动不足一个窗口：按"最早样本到现在"的时长折算
        const double span = std::min(windowMs, double(nowQpc - buf_[oldest]) / tpm);
        if (span < 50.0) return 0.0;
        const int64_t horizon = nowQpc - int64_t(span * tpm);
        int n = 0;
        for (int i = 1; i <= count_; ++i) {
            if (buf_[(head_ - i + kSamples) % kSamples] <= horizon) break;
            ++n;
        }
        return double(n) * 1000.0 / span;
    }

    // 节拍抖动：最近 ≤kJitterSamples 个拍间隔里，与节拍周期偏差的 p95（ms）。
    // 超过 2 个周期的间隔是漏拍不是抖动，不计。节拍样本不足 → 0。
    void snapshotJitter(double periodMs, double& p95Ms) const
    {
        std::lock_guard<std::mutex> lock(m_);
        p95Ms = 0.0;
        if (count_ < 8 || !(periodMs > 0.0)) return;
        double dev[kJitterSamples] = {};
        int n = 0;
        int prev = (head_ - count_ + kSamples) % kSamples;
        for (int i = 1; i < count_ && n < kJitterSamples; ++i) {
            const int cur = (prev + 1) % kSamples;
            const double ms = Qpc::deltaMs(buf_[prev], buf_[cur]);
            prev = cur;
            if (ms > 0.05 && ms < 2.0 * periodMs) dev[n++] = std::fabs(ms - periodMs);
        }
        if (n < 8) return;
        std::sort(dev, dev + n);
        p95Ms = dev[std::min(n - 1, int(double(n) * 0.95))];
    }

private:
    static constexpr int kJitterSamples = 256;
    mutable std::mutex m_;
    int64_t buf_[kSamples] = {};
    int head_ = 0;
    int count_ = 0;
};

struct Counters {
    RateTracker srcRate;                     // 采集接受帧到达时刻（源内容帧率口径）
    RateTracker outRate;                     // 呈现拍时刻
    RateTracker interpRate;                  // 合成帧呈现时刻（插帧产出帧率口径）
    RateTracker uniqueRate;                  // 画面真的变了的呈现拍（真实新帧 + 合成帧）= 输出帧率

    std::atomic<uint64_t> srcFrames{0};      // 采集接受帧
    std::atomic<uint64_t> dupCount{0};       // D1
    std::atomic<uint64_t> cutCount{0};       // D2/D3
    std::atomic<uint64_t> lowConfCount{0};   // D4
    std::atomic<uint64_t> invalidPairs{0};
    std::atomic<uint64_t> verdictStale{0};
    std::atomic<uint64_t> lateFlagUpdates{0};
    std::atomic<uint64_t> flowBacklog{0};
    std::atomic<uint64_t> stallCount{0};
    std::atomic<uint64_t> captureSkip{0};
    std::atomic<uint64_t> missedVblanks{0};
    std::atomic<uint64_t> watchdogHides{0};
    std::atomic<uint64_t> blackHides{0};
    std::atomic<uint64_t> yieldCount{0};
    std::atomic<uint64_t> presentFrames{0};
    std::atomic<uint64_t> clampHits{0};
    // 没补帧的原因（累计拍数，UI 按区间增量显示）——2026-11-29 用户反馈"掉帧很严重但显示 144"：
    // 旧的 outFps 是上屏拍数（= 刷新率，永远满格），这些键才说明画面为什么没在变
    std::atomic<uint64_t> stampWaits{0};      // 新帧已到、光流印章还没发布而等过的拍
    std::atomic<uint64_t> holdTicks{0};       // 保持上一帧的拍（等不到光流）
    std::atomic<uint64_t> passTicks{0};       // 切镜/重复/坑：整拍直通原画
    std::atomic<uint64_t> noComposeTicks{0};  // 该补而没补成（链路未就绪/提交被拒/引用认领失败）
    std::atomic<uint64_t> capTicks{0};        // 插帧上限（interpMultiplier）拦下的拍
    std::atomic<uint64_t> extrapTicks{0};     // 合成拍里的外推帧（下一帧晚到，沿 B 侧往前推）
    // AI 插帧（R2；worker 状态机 0=off 1=starting 2=ready 3=failed，UI 照此显示）
    std::atomic<uint64_t> aiState{0};
    std::atomic<uint64_t> aiTicks{0};         // AI 帧真的替代了着色器合成的拍
    std::atomic<uint64_t> aiLost{0};          // 结果发布后没被呈现消费（槽位复用被顶掉）
    std::atomic<uint64_t> aiSaturated{0};     // 采集侧排队已满跳过的帧对
    std::atomic<uint64_t> aiTimeouts{0};      // worker 结果超时
    std::atomic<uint64_t> aiRestarts{0};      // worker 重启次数
    std::atomic<int64_t> aiRtMsX10{0};        // 印章发布→结果发布 端到端 ms ×10
    std::atomic<int64_t> aiInferMsX10{0};     // worker 回写的单次推理 ms ×10
    std::atomic<uint64_t> hdrState{0};        // HDR 输出状态：0=关 1=激活 2=显示器不支持/未开
    std::atomic<uint64_t> splitTicks{0};      // 对比原画左带拷贝执行的拍
    std::atomic<uint64_t> splitLateTicks{0};  // 其中低延迟外推拍的次数（P1 判定用）

    std::atomic<int64_t> L_us{0};            // 显示滞后（微秒定点，防 double 原子）
    std::atomic<int64_t> delta_us{0};        // 呈现延迟 Δ
    std::atomic<int64_t> captureMsX100{0};   // captureMs ×100
    std::atomic<int64_t> flowGpuUs{0};
    std::atomic<int64_t> synthGpuUs{0};
    std::atomic<int64_t> rcasGpuUs{0};
    std::atomic<int64_t> presentCpuUs{0};
    std::atomic<int64_t> wakeJitterUs{0};
    std::atomic<double> refreshHz{0.0};
    std::atomic<int64_t> workW{0};
    std::atomic<int64_t> workH{0};
    std::atomic<int64_t> flowW{0};
    std::atomic<int64_t> flowH{0};
    std::atomic<int64_t> gpuFreqMHz{0};
    std::atomic<int64_t> degradeStage{0};
    std::atomic<uint64_t> mode{0};           // kModeNames 下标
};

inline const char* modeName(uint64_t idx)
{
    const size_t n = xs::contract::countOf(xs::contract::kModeNames);
    return idx < n ? xs::contract::kModeNames[idx] : xs::contract::kModeNames[0];
}

// 聚合 → 消息对象（键序 = 契约头顺序，审阅可逐键对）。
inline json::Value buildMessage(Counters& c)
{
    const int64_t now = Qpc::now();
    // outFps = 画面真的变了的帧率（真实新帧 + 合成帧）；上屏拍数另报 presentFps。
    // 旧口径把上屏拍数当输出帧率——它就是刷新率，链路卡成什么样都显示满格。
    double srcFps = 0.0, src1Low = 0.0, outFps = 0.0, out1Low = 0.0;
    c.srcRate.snapshot(srcFps, src1Low);
    c.uniqueRate.snapshot(outFps, out1Low);
    srcFps = c.srcRate.perSecond(now, 1000.0);   // 帧率 = 窗口计数（突发序列下中位数高估）
    outFps = c.uniqueRate.perSecond(now, 1000.0);
    const double presentFps = c.outRate.perSecond(now, 1000.0);

    const double lMs = double(c.L_us.load(std::memory_order_relaxed)) / 1000.0;
    const double dMs = double(c.delta_us.load(std::memory_order_relaxed)) / 1000.0;
    const double capMs = double(c.captureMsX100.load(std::memory_order_relaxed)) / 100.0;
    json::Value m = json::Value::makeObj();
    m.set("type", json::Value::makeStr(xs::contract::kMessageTypes[1])); // "telemetry"
    m.set("srcFps", json::Value::makeNum(srcFps));
    m.set("outFps", json::Value::makeNum(outFps));
    double interpFps = 0.0;
    interpFps = c.interpRate.perSecond(now, 1000.0);
    m.set("interpFps", json::Value::makeNum(interpFps));
    m.set("presentFps", json::Value::makeNum(presentFps));
    m.set("repeatFps", json::Value::makeNum(presentFps > outFps ? presentFps - outFps : 0.0));
    m.set("outFps1Low", json::Value::makeNum(out1Low));
    m.set("L_ms", json::Value::makeNum(lMs));
    m.set("clampHits", json::Value::makeNum(double(c.clampHits.load(std::memory_order_relaxed))));
    m.set("addedLatencyMs", json::Value::makeNum(lMs > 0.0 ? lMs : dMs + capMs));
    // 延迟拆解（全部实测，E1/E2）：addedLatency = L + Δ + capture
    m.set("displayLatencyMs", json::Value::makeNum(dMs)); // Δ：提交→上屏（GetFrameStatistics p50）
    m.set("captureMs", json::Value::makeNum(capMs));      // c：帧时间戳→引擎拿到（p95）
    m.set("dupCount", json::Value::makeNum(double(c.dupCount.load(std::memory_order_relaxed))));
    m.set("cutCount", json::Value::makeNum(double(c.cutCount.load(std::memory_order_relaxed))));
    m.set("lowConfCount", json::Value::makeNum(double(c.lowConfCount.load(std::memory_order_relaxed))));
    m.set("invalidPairs", json::Value::makeNum(double(c.invalidPairs.load(std::memory_order_relaxed))));
    m.set("verdictStale", json::Value::makeNum(double(c.verdictStale.load(std::memory_order_relaxed))));
    m.set("lateFlagUpdates", json::Value::makeNum(double(c.lateFlagUpdates.load(std::memory_order_relaxed))));
    m.set("flowBacklog", json::Value::makeNum(double(c.flowBacklog.load(std::memory_order_relaxed))));
    m.set("stallCount", json::Value::makeNum(double(c.stallCount.load(std::memory_order_relaxed))));
    m.set("captureSkip", json::Value::makeNum(double(c.captureSkip.load(std::memory_order_relaxed))));
    m.set("flowGpuMs", json::Value::makeNum(double(c.flowGpuUs.load(std::memory_order_relaxed)) / 1000.0));
    m.set("synthGpuMs", json::Value::makeNum(double(c.synthGpuUs.load(std::memory_order_relaxed)) / 1000.0));
    m.set("rcasGpuMs", json::Value::makeNum(double(c.rcasGpuUs.load(std::memory_order_relaxed)) / 1000.0));
    m.set("presentCpuMs", json::Value::makeNum(double(c.presentCpuUs.load(std::memory_order_relaxed)) / 1000.0));
    m.set("wakeJitterMs", json::Value::makeNum(double(c.wakeJitterUs.load(std::memory_order_relaxed)) / 1000.0));
    m.set("missedVblanks", json::Value::makeNum(double(c.missedVblanks.load(std::memory_order_relaxed))));
    m.set("watchdogHides", json::Value::makeNum(double(c.watchdogHides.load(std::memory_order_relaxed))));
    m.set("blackHides", json::Value::makeNum(double(c.blackHides.load(std::memory_order_relaxed))));
    m.set("yieldCount", json::Value::makeNum(double(c.yieldCount.load(std::memory_order_relaxed))));
    m.set("refreshHz", json::Value::makeNum(c.refreshHz.load(std::memory_order_relaxed)));
    m.set("workW", json::Value::makeNum(double(c.workW.load(std::memory_order_relaxed))));
    m.set("workH", json::Value::makeNum(double(c.workH.load(std::memory_order_relaxed))));
    m.set("flowW", json::Value::makeNum(double(c.flowW.load(std::memory_order_relaxed))));
    m.set("flowH", json::Value::makeNum(double(c.flowH.load(std::memory_order_relaxed))));
    m.set("gpuFreqMHz", json::Value::makeNum(double(c.gpuFreqMHz.load(std::memory_order_relaxed))));
    m.set("mode", json::Value::makeStr(modeName(c.mode.load(std::memory_order_relaxed))));
    m.set("degradeStage", json::Value::makeNum(double(c.degradeStage.load(std::memory_order_relaxed))));
    m.set("stampWaits", json::Value::makeNum(double(c.stampWaits.load(std::memory_order_relaxed))));
    m.set("holdTicks", json::Value::makeNum(double(c.holdTicks.load(std::memory_order_relaxed))));
    m.set("passTicks", json::Value::makeNum(double(c.passTicks.load(std::memory_order_relaxed))));
    m.set("noComposeTicks", json::Value::makeNum(double(c.noComposeTicks.load(std::memory_order_relaxed))));
    m.set("capTicks", json::Value::makeNum(double(c.capTicks.load(std::memory_order_relaxed))));
    m.set("extrapTicks", json::Value::makeNum(double(c.extrapTicks.load(std::memory_order_relaxed))));
    // AI 插帧（R2）
    m.set("aiState", json::Value::makeNum(double(c.aiState.load(std::memory_order_relaxed))));
    m.set("aiTicks", json::Value::makeNum(double(c.aiTicks.load(std::memory_order_relaxed))));
    m.set("aiLost", json::Value::makeNum(double(c.aiLost.load(std::memory_order_relaxed))));
    m.set("aiSaturated", json::Value::makeNum(double(c.aiSaturated.load(std::memory_order_relaxed))));
    m.set("aiTimeouts", json::Value::makeNum(double(c.aiTimeouts.load(std::memory_order_relaxed))));
    m.set("aiRestarts", json::Value::makeNum(double(c.aiRestarts.load(std::memory_order_relaxed))));
    m.set("aiRtMs", json::Value::makeNum(double(c.aiRtMsX10.load(std::memory_order_relaxed)) / 10.0));
    m.set("aiInferMs", json::Value::makeNum(double(c.aiInferMsX10.load(std::memory_order_relaxed)) / 10.0));
    m.set("hdrState", json::Value::makeNum(double(c.hdrState.load(std::memory_order_relaxed))));
    m.set("splitTicks", json::Value::makeNum(double(c.splitTicks.load(std::memory_order_relaxed))));
    m.set("splitLateTicks", json::Value::makeNum(double(c.splitLateTicks.load(std::memory_order_relaxed))));
    return m;
}

} // namespace xs::telemetry
