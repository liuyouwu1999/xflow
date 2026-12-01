// 时间轴与显示滞后 L 控制器（§6.1，纯逻辑，CI 可单测）。
//
// 符号：v=上屏时刻（glass time = 墙钟 + 实测呈现延迟 Δ；调用侧负责加——L 是玻璃滞后
//       口径，t = v − L 的年龄正好是 L）；pair.tA/tB=帧对时间；T=帧对跨度；p=光流耗时；
//       c=采集延迟；Δ=呈现延迟。
//
// 公式（2026-11-29 改口径，原因见文件头下半部分）：
//   L_min = T_p25 + p_p95 + c_p95 + Δ
//   L_max = 3 × T_p95 + p_p99 + c_p95 + Δ   （与 L_min 同源，永不倒置；硬上限 150ms）
//   t(v) = max(t(v−1), v − L)   单调不减（画面永不回跳）
//
// 物理含义：要在一对相邻帧之间插值，必须等后一帧到手——所以显示至少落后
// L ≈ T + c + Δ。稳态下 L 停在 L_min：每个帧对到手时，时间轴正好走到它的起点附近，
// 在它被下一对顶替之前扫过 [tA, tB)——这一段的每一拍都是真插帧。
//
// **时间轴必须始终落在"最新一对"里**（呈现侧只拿得到最新一对的光流印章）：
//   t < tA（落在最新一对的起点之前）= L 太大：φ 恒为 0，每拍只能原样显示 A → 整个管线退化成
//     慢一帧的直通。2026-11-29 真机：合成帧从 90/秒掉到 6~20/秒、持续 1~2 秒、反复出现，
//     每次都对应 L 从 35 跳到 55。
//   t ≥ tB（触顶，下一帧还没来）：外推——用这一对的流把 B 往前推（着色器 φ>1 分支，
//     engine_app 的 interpQueryFn + 呈现侧的门控接线），不再冻结等帧。
//
//   控制器：
//     t < tA − 0.5        → L 每拍 −1ms（快收），下限 L_min
//     L < L_min − 0.5     → L 每拍 +0.5ms（慢升；抬 L = 时间轴倒退，只能小步走）
//     连续 ≥30 拍不触顶    → L 每拍 −0.5ms（慢回归），死区 1ms
//     触顶                 → 只记账，不再上调 L
//
// 为什么不再用 T_p95、不再"触顶就放宽"：
//   · 源一掉帧（16.7ms / 33ms 混着来），T_p95 就在两个值之间翻；翻到高的那档 L_min 跳高
//     一整个帧间隔 → 时间轴落到最新一对之前 → 退化（见上）。p25 取的是"典型间隔"：掉帧的
//     少数对靠外推补，不靠把 L 抬高。
//   · 旧做法"触顶 ≥3 拍 → L 直接跳到刚好不触顶"：跳的瞬间时间轴被拉回帧对末端——有了外推
//     之后这就是一次可见的倒放；而且抬高后的 L 在"只有最新一对"的架构里正是上面那个退化。
//
// 踩过的坑（都别再犯）：
//   1. 触顶拿 v 去比 tB（恒真）：L 被顶到 48ms 并卡死，画面一直在显示旧帧。
//   2. neededL 采样用 v − tA（自指：L 越大它越大）：收紧判据永远不成立。
//   3. L_min 用 T_p95（2026-11-29）：掉帧源上统计量来回翻，合成率成片塌掉。
//
// 坑与光流积压不进统计：坑帧对不进 T/p/c 样本。
//
// 单位约定：全部毫秒（double）。调用侧负责 QPC→ms 换算。
#pragma once

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace xs::timeline {

struct ControllerConfig {
    double deltaMs = 1.5;       // 呈现延迟 Δ（M2a 实测回填）
    double refreshPeriodMs = 6.94; // 一个刷新周期（144Hz 默认）
    double hardCapMs = 150.0;   // L 硬上限
    int shrinkStreak = 30;      // 慢回归的触发拍数（连续不触顶）
    double shrinkStepMs = 0.5;  // 慢回归 / 慢升步长
    double shrinkDeadzoneMs = 1.0; // 慢回归死区
    double fastShrinkStepMs = 1.0; // 时间轴落在最新一对起点之前：每拍收紧
    double tQuantile = 0.25;    // L_min 用的帧间隔分位（典型间隔，见文件头）
};

// 帧对抵达（采集线程每个有效判据结果调用一次，含坑帧对）。
// valid = 非坑、非 cut、非重复（坑样本不进统计）。
struct PairArrival {
    double tA = 0.0;
    double tB = 0.0;
    double flowMs = 0.0; // p（光流完成耗时）
    double capMs = 0.0;  // c（采集延迟）
    bool valid = false;
};

class LController {
public:
    explicit LController(const ControllerConfig& cfg) : cfg_(cfg) {}

    // 帧对抵达：更新统计窗口（T/p/c 的分位数样本）。坑帧对丢弃。
    // 采集线程调用；与 step（呈现线程）互斥——每帧对/每拍一次的无竞争锁。
    void onPair(const PairArrival& pa)
    {
        std::lock_guard<std::mutex> lock(m_);
        if (!pa.valid || pa.tB <= pa.tA) return;
        push(tSamples_, pa.tB - pa.tA);
        push(pSamples_, pa.flowMs);
        push(cSamples_, pa.capMs);
    }

    // 跨线程只读快照（遥测线程；step/onPair 在别的线程持同一把锁）
    struct Stats {
        double L = 0.0;
        double lMin = 0.0;
        double lMax = 0.0;
        uint64_t clampHits = 0;
        int samples = 0;
    };
    Stats stats() const
    {
        std::lock_guard<std::mutex> lock(m_);
        return Stats{L_, lMin_, lMax_, clampHits_, int(tSamples_.size())};
    }

    // 每拍步进：v=当前拍时刻(ms)；pair_tA/tB=当前帧对时间；pairUsable=该帧对可插值。
    // 返回本拍显示时刻 t(v)（供呈现层换算 φ）。
    double step(double v, double pair_tA, double pair_tB, bool pairUsable)
    {
        std::lock_guard<std::mutex> lock(m_);
        const double tTyp = percentile(tSamples_, cfg_.tQuantile);
        const double tP95 = percentile(tSamples_, 0.95);
        const double pP95 = percentile(pSamples_, 0.95);
        const double cP95 = percentile(cSamples_, 0.95);
        if (zeroWait_.load(std::memory_order_relaxed)) {
            // 零等待：L 钉在 c_p95 + Δ（两个都是实测），时间轴只随墙钟推进。
            // 样本未到（cP95=0）时退回只用 Δ——首秒略激进，测量到位即正确。
            lMin_ = cP95 + cfg_.deltaMs;
            lMax_ = lMin_;
            L_ = lMin_;
            t_ = std::max(t_, v - L_);
            return t_; // 不判触顶：t ≥ tB 是本模式常态（外推接管）
        }
        lMin_ = tTyp + pP95 + cP95 + cfg_.deltaMs;
        lMax_ = std::min(cfg_.hardCapMs,
                         3.0 * tP95 + percentile(pSamples_, 0.99) + cP95 + cfg_.deltaMs);
        if (lMax_ < lMin_) lMax_ = lMin_; // 防御：样本退化时同源不倒置
        // 上限立刻生效；下限不瞬跳——抬 L = 时间轴倒退，只能靠下面的慢升逼近
        if (!tSamples_.empty() && L_ > lMax_) L_ = lMax_;

        // 时间轴先推进（单调不减），再判触顶
        const double raw = v - L_;
        t_ = std::max(t_, raw);
        const bool topOut = pairUsable && (t_ >= pair_tB);
        // 落在最新一对的起点之前 = L 比这一对需要的长（源变快了 / 统计刚下调）
        const bool beforePair = pairUsable && (t_ < pair_tA - 0.5);

        if (topOut) {
            ++topStreak_;
            idleStreak_ = 0;
            // 只记账：触顶由外推补，不再抬 L（见文件头）
        } else {
            topStreak_ = 0;
            if (pairUsable) ++idleStreak_;
            if (beforePair) {
                L_ = std::max(lMin_, L_ - cfg_.fastShrinkStepMs);
                t_ = std::max(t_, v - L_); // 收下的那一点当拍就让时间轴吃到（仍单调）
            } else if (L_ < lMin_ - 0.5 && !tSamples_.empty()) {
                // 离 L_min 还很远（刚启动 / 从零等待切回）：直接到位——头几拍本来就没有可对的时间轴。
                // 20ms 以内才慢升：源变慢时 L_min 涨一个帧间隔，慢升让画面只是稍微放慢，
                // 不冻结（抬 L 的瞬间时间轴会停住）。
                if (L_ < lMin_ - 20.0) L_ = lMin_;
                else L_ = std::min(lMin_, L_ + cfg_.shrinkStepMs);
            } else if (idleStreak_ >= cfg_.shrinkStreak && L_ > lMin_ + cfg_.shrinkDeadzoneMs) {
                L_ = std::max(lMin_, L_ - cfg_.shrinkStepMs);
            }
        }

        if (topOut) clampHits_ += 1;
        return t_;
    }

    double t() const { return t_; }
    double L() const { return L_; }
    double lMin() const { return lMin_; }
    double lMax() const { return lMax_; }
    uint64_t clampHits() const { return clampHits_; }
    int topStreak() const { return topStreak_; }
    void resetTimeline() { t_ = 0.0; } // 切镜/过渡重置由上层调用（时间轴只能被重置，不许回退）
    // Δ 实测回填（遥测线程按 GetFrameStatistics 测得的呈现→上屏 p50 刷新；step 在
    // 呈现线程读 cfg_——double 写非原子，但 250ms 一次的单写者实践上无撕裂风险；
    // 初值 = 一个刷新周期（实测刷新率推导），测量到位后即被替换）
    void setDeltaMs(double v)
    {
        if (v > 0.0) cfg_.deltaMs = v;
    }
    double refreshPeriodMs() const { return cfg_.refreshPeriodMs; }
    // 零等待外推模式（E4，cfg.extrapolate）：L 不再等帧对到手（去掉 T+p），只落后
    // 采集延迟 + 呈现延迟（L = c_p95 + Δ）——帧间空档由呈现层用上一帧对的光流外推
    // （φ 扫 1→2，最多一个帧周期）。触顶/收紧停用：t ≥ tB 是本模式的常态不是异常。
    void setZeroWait(bool on) { zeroWait_.store(on, std::memory_order_relaxed); }

private:
    static void push(std::vector<double>& v, double x)
    {
        constexpr int kMaxSamples = 64; // §6.1：最近 64 个
        v.push_back(x);
        if (v.size() > kMaxSamples) v.erase(v.begin());
    }

    static double percentile(const std::vector<double>& src, double q)
    {
        if (src.empty()) return 0.0;
        std::vector<double> v = src; // 值拷贝（nth_element 部分重排）
        const size_t idx = std::min(v.size() - 1, size_t(double(v.size()) * q + 0.5));
        std::nth_element(v.begin(), v.begin() + ptrdiff_t(idx), v.end());
        return v[idx];
    }

    mutable std::mutex m_; // onPair（采集）/step（呈现）跨线程互斥
    ControllerConfig cfg_;
    std::atomic<bool> zeroWait_{false}; // 零等待外推模式（cfg.extrapolate 接线）
    std::vector<double> tSamples_, pSamples_, cSamples_;
    double L_ = cfgMin(); // 初始：先用最小可能值，统计到位后控制器接管
    double t_ = 0.0;
    double lMin_ = 0.0, lMax_ = 0.0;
    int topStreak_ = 0;
    int idleStreak_ = 0;
    uint64_t clampHits_ = 0;

    static constexpr double cfgMin() { return 1.0; }
};

} // namespace xs::timeline
