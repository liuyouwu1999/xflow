// 判据状态机（M3.1，附录 B 全分支；纯逻辑无 D3D，CI 可测）。
//
// 分层（§6.5）：
//   第一层（零滞后，光流 + 本模块）：D1 重复 / D2 切镜 / D3 坑 / D4 低置信 / D5 静止→运动
//   第二层（滞后 ≤K=4 帧，统计环）：D6 黑场（统计环未就绪按非黑）
// 多置位优先级：**cut > lowConf > black**（§6.5 判定表）。
//
// 输入 = 每帧对的测量摘要（GPU 判据 pass 产出；字段定义见 FrameStats）+ 时间戳。
// 输出 = Verdict（呈现路由与记账的全部依据，时间轴接线消费）。
//
// 阈值来源：真机实测数据；切镜/杂乱度的口径 2026-11-29 按真机数据校准过（见 thetaCut）。
// 灵敏度（dedupSensitivity）：≤4 杂乱流照常补帧；5..10 线性收紧到 0.07。
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace xs::criteria {

// 每帧对的测量摘要（GPU 判据 pass 的输出契约）
struct FrameStats {
    float maxAbsFlowPx = 0.0f;    // 光流最大幅值（像素，S10.5 已换算）
    float zeroRatio = 0.0f;       // |v| < 0.1px 的格点占比
    float coherence = 0.0f;       // 杂乱度 [0, 0.5]：光流场协方差 λ2/(λ1+λ2)
                                  // （0=纯平移一致，0.5=各向同性噪声；GPU pass 充分统计
                                  // CPU 侧拟合。χ²(4) 刻度换算：θ_norm = θ_raw/160，
                                  // 实验口径，实测分布后校准）
    float meanDiff = 0.0f;        // 帧间平均差（0..1 归一化）
    float meanLumaDelta = 0.0f;   // 两帧亮度均值之差（B−A）：闪光/曝光变化时大，切镜时小。
                                  // 切镜判定先从 meanDiff 里扣掉它（一阶增益补偿）
    float strongTileRatio = 0.0f; // 强变化分区占比（|d| > 0.048）
    float costHighRatio = 0.0f;   // NVOFA cost 高像素占比
    float occlusionRatio = 0.0f;  // 前后向不一致（遮挡）占比
    float maxLuma = 1.0f;         // 最大亮度（0..1）
    bool statsReady = false;      // 第二层统计环就绪（未就绪：黑场按非黑）
};

struct Params {
    int sensitivity = 5;           // 1..10（配置 dedupSensitivity）
    float cutMeanDiff = 0.08f;     // 切镜：meanDiff（附录 B）
    float strongTileCut = 0.55f;   // 切镜：强变化分区占比（还要满足下面这条才算）
    float cutStrongMeanDiff = 0.03f; // 强变化分区过半时同时要求的帧间平均差（防快速平移被当成切镜）
    float strongTileDiff = 0.048f; // 强变化点阈值（归一化）
    float stillDiff = 0.0008f;     // 静止链阈值（只管"静止→变化"记账，不是重复帧口径）
    // 重复帧的亮度兜底：帧间平均亮度差低于它 = 与上帧逐像素相同（真重复帧解码结果
    // 相同，差值 ≈0）。此前借用 stillDiff(0.0008)：小目标慢速运动（约 0.001）被判成
    // 重复帧走直通——复现台 68% 的帧对被误判，把慢速运动当重复帧丢掉是同一类坑。
    float dupMeanDiff = 0.0002f;
    int stillFrames = 12;          // 静止链长度
    float blackLuma = 0.006f;      // 全黑（1.5/255）
    float dupFlowPx = 0.1f;        // 零光流：幅值 <0.1px 视为 0
    float stallBaseMs = 35.0f;     // 坑：max(2.5×T, 35ms)
    float stallTMult = 2.5f;
    float thetaConf = 0.35f;       // D4：cost 高/遮挡占比阈值（实验，M3.2 实测后调）
};

struct Verdict {
    bool dup = false;          // D1：重复帧（不发布帧对，latestRef 前移）
    bool stall = false;        // D3：到达坑（记账；呈现/处理行为并入 cut）
    bool cut = false;          // D2/D3：切镜/坑（t 越过 tA 显示 B，不合成，重置光流历史）
    bool lowConf = false;      // D4：拿不准（只记账，路由照常合成——见 route.h）
    bool black = false;        // D6：黑场计时（第二层）
    bool stillToMotion = false; // D5：零光流→非零转变（正常合成，清静止链）
    bool stillToChange = false; // 静止→变化链命中（遥测/调参口径）
};

// 切镜 / 光流杂乱的阈值（按灵敏度 dedupSensitivity 1..10）。
// 2026-11-29 改口径（用户真机："有些地方掉帧很严重"，2 分钟里 cut 297 次、lowConf 160 次）：
//   · 灵敏度 ≤4：光流杂乱**不**当切镜。快速转镜头时光流场本来就不是纯平移（实测杂乱度
//     0.32~0.36、强变化分区 0.60、平均差只有 0.004），整对帧对不补帧直接放原画 = 最需要补帧
//     的地方反而不补。合成着色器现在逐像素按光度代价验证矢量、对不上就退回真实帧，不再需要
//     靠"整对不放"来兜底。
//   · 灵敏度 5..10：线性收紧到 0.07（杂乱度刻度上限 0.5 = 各向同性噪声）。
//   文档口径 θ_coh = 30×2^((5−s)/3)（clamp 8..80，换算 θ_raw/160）来自早期实测，
//   搬到这里阈值偏低，已不再直接使用。
inline float thetaCut(int sensitivity)
{
    if (sensitivity <= 4) return 1.0f;
    return std::min(0.5f, std::max(0.07f, 0.5f - 0.072f * float(sensitivity - 4)));
}

class Criteria {
public:
    explicit Criteria(const Params& p = Params{}) : p_(p) {}

    // 每帧对一次（采集/处理线程串行）。tA/tB/tMedianMs 毫秒同钟域。
    // tMedianMs = 最近有效帧对跨度的中位数（T_median；调用侧可喂 LController 的
    // 同源统计；首次无样本传 0，坑判定退化为 stallBaseMs 下限）。
    Verdict onPair(double tA, double tB, double tMedianMs, const FrameStats& fs)
    {
        Verdict v;

        // D3 到达坑（采集侧）：间隔 > max(2.5×T_median, 35ms)
        const double stallMs = p_.stallTMult * (tMedianMs > 0.0 ? tMedianMs : 0.0);
        v.stall = (tB - tA) > std::max<double>(p_.stallBaseMs, stallMs);

        // D1 重复帧（第一层零滞后）：附录 B 原文"光流全零"。M3 审阅复验实测：
        // 无特征纯色内容上 NVOFA 输出垃圾矢量（maxFlow 18px），任何光流口径的
        // dup 都不可达 → 双口径：光流全零（zeroRatio≥95%）∨ 亮度逐像素同
        // （meanDiff < 静止阈值；重复帧 = 与上帧逐像素相同）
        v.dup = fs.zeroRatio >= 0.95f || fs.meanDiff < p_.dupMeanDiff;

        // 静止链（meanDiff 口径，遥测/调参）
        if (fs.meanDiff < p_.stillDiff) {
            ++stillRun_;
        } else {
            if (stillRun_ >= p_.stillFrames) v.stillToChange = true;
            stillRun_ = 0;
        }

        // D5 静止→运动（光流口径）：上一帧对重复、本帧对非重复
        v.stillToMotion = lastDup_ && !v.dup;
        lastDup_ = v.dup;

        // D2 切镜 = 整幅画面真的换了。先扣掉全局亮度变化：爆炸、闪电、自动曝光让整幅
        // 画面一起变亮变暗（meanDiff ≈ |亮度均值之差|），结构没变，不是切镜。旧规则把每一次
        // 闪光都判成切镜，那一对就不补了（画面提前跳一拍）。
        //   切镜 = 结构差大；或强变化分区过半**且**结构差也不小
        //（快速平移时强变化分区也会过半而平均差很小——只看分区会把平移当切镜）；
        // 或杂乱度超过按灵敏度定的阈值（≤4 档不判，见 thetaCut）。
        const float structuralDiff =
            std::max(0.0f, fs.meanDiff - std::fabsf(fs.meanLumaDelta));
        const int sens = sens_.load(std::memory_order_relaxed);
        v.cut = v.stall || structuralDiff > p_.cutMeanDiff
             || (fs.strongTileRatio > p_.strongTileCut && structuralDiff > p_.cutStrongMeanDiff)
             || fs.coherence > thetaCut(sens);

        // D4 拿不准（NVOFA 代价高 / 前后向不一致多）：只记账，路由照常合成（见 route.h）。
        // 旧规则"整对保持 A 到 tB 再显示 B"在快速移动里 = 画面冻住一两拍再跳。
        v.lowConf = !v.cut
                 && (fs.costHighRatio > p_.thetaConf || fs.occlusionRatio > p_.thetaConf);

        // D6 黑场（第二层统计环裁决；未就绪按非黑）
        v.black = fs.statsReady && fs.maxLuma < p_.blackLuma;

        // 优先级（§6.5）：cut > lowConf > black
        if (v.cut) v.lowConf = false;
        if (v.cut || v.lowConf) v.black = false;

        // T_median 基线环：收全部非退化帧对跨度。这是 stall 检测器自己的基线
        // （必须见稳态才能定阈值，否则永远饿死在下限——M3 审阅复验实测）；
        // "坑样本不进统计"的纪律作用于 LController 的 neededL/L 界（engine 侧已按
        // valid 门控），不适用于本基线。
        if (tB > tA) {
            tSamples_.push_back(tB - tA);
            if (tSamples_.size() > 64) tSamples_.erase(tSamples_.begin());
        }
        return v;
    }

    // 最近有效帧对跨度的中位数（供调用侧喂下一轮 tMedianMs；无样本返回 0）
    double tMedian() const
    {
        if (tSamples_.empty()) return 0.0;
        std::vector<double> s = tSamples_;
        std::sort(s.begin(), s.end());
        return s[s.size() / 2];
    }

    int stillRun() const { return stillRun_; }

    // 管线重建时清状态（含原子成员后不可赋值，用 reset 代替整体赋值）
    void reset()
    {
        stillRun_ = 0;
        lastDup_ = false;
        tSamples_.clear();
    }

    // 配置接线（dedupSensitivity 1..10）：遥测线程按当前配置刷新；onPair 在别的线程
    // 读——原子量，免锁（thetaCoh 只在本函数用）。
    void setSensitivity(int s)
    {
        sens_.store(s < 1 ? 1 : (s > 10 ? 10 : s), std::memory_order_relaxed);
    }
    int sensitivity() const { return sens_.load(std::memory_order_relaxed); }

private:
    Params p_;
    std::atomic<int> sens_{p_.sensitivity}; // 生效值（p_.sensitivity 只是初值）
    int stillRun_ = 0;
    bool lastDup_ = false;
    std::vector<double> tSamples_;
};

} // namespace xs::criteria
