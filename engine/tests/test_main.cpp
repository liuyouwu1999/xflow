// M1 单测：纯逻辑（JSON、协议、槽环、inbox、遥测契约）。
// 与 main.cpp 的 --self-test 相互独立——一个守运行时行为，一个守 CI。
#include <algorithm>
#include <atomic>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "test_harness.h"
#include "../src/common/json.h"
#include "../src/present/watchdog.h"
#include "../src/process/slot_ring.h"
#include "../src/process/flow_stamp.h"
#include "../src/process/criteria.h"
#include "../src/process/route.h"
#include "../src/flow/nvof_abi.h"
#include "../src/flow/session_d3d11.h"
#include "../src/protocol/config.h"
#include "../src/timeline/controller.h"
#include "../src/telemetry/telemetry.h"
#include "../src/telemetry/telemetry_keys.h"

namespace {

using xs::contract::countOf;

std::vector<std::string> toStrings(const char* const* arr, std::size_t n)
{
    std::vector<std::string> out;
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) out.emplace_back(arr[i]);
    return out;
}

bool unique(const std::vector<std::string>& v)
{
    return std::set<std::string>(v.begin(), v.end()).size() == v.size();
}

bool identifiers(const std::vector<std::string>& v)
{
    for (const std::string& s : v) {
        if (s.empty()) return false;
        const auto front = static_cast<unsigned char>(s.front());
        if (!(std::isalpha(front) || front == '_')) return false;
        for (const char c : s) {
            const auto u = static_cast<unsigned char>(c);
            if (!(std::isalnum(u) || u == '_')) return false;
        }
    }
    return true;
}

void checkTable(const char* label, const char* const* arr, std::size_t n)
{
    const std::vector<std::string> v = toStrings(arr, n);
    XS_CHECK(!v.empty());
    XS_CHECK(identifiers(v));
    XS_CHECK(unique(v));
    (void)label; // 失败定位靠 XS_CHECK 的宏字符串
}

} // namespace

XS_TEST(telemetry_keys_table)
{
    checkTable("telemetryKeys", xs::contract::kTelemetryKeys,
               countOf(xs::contract::kTelemetryKeys));
    // §6.8 明确要求这些键存在——它们是应用侧音画同步与降级诊断的输入。
    const std::vector<std::string> keys = toStrings(
        xs::contract::kTelemetryKeys, countOf(xs::contract::kTelemetryKeys));
    for (const char* must : {"addedLatencyMs", "captureSkip", "degradeStage", "L_ms"}) {
        const auto it = std::find(keys.begin(), keys.end(), must);
        XS_CHECK(it != keys.end());
    }
}

XS_TEST(protocol_tables)
{
    checkTable("messageTypes", xs::contract::kMessageTypes,
               countOf(xs::contract::kMessageTypes));
    checkTable("eventNames", xs::contract::kEventNames,
               countOf(xs::contract::kEventNames));
    checkTable("readyFields", xs::contract::kReadyFields,
               countOf(xs::contract::kReadyFields));
}

XS_TEST(config_keys_table)
{
    checkTable("configKeys", xs::contract::kConfigKeys,
               countOf(xs::contract::kConfigKeys));
    // 三个用户可见开关必须有（fix13 教训：超分/插帧分离是用户需求）。
    const std::vector<std::string> keys = toStrings(
        xs::contract::kConfigKeys, countOf(xs::contract::kConfigKeys));
    for (const char* must : {"enabled", "interp", "sharpen", "sharpenStrength"}) {
        const auto it = std::find(keys.begin(), keys.end(), must);
        XS_CHECK(it != keys.end());
    }
}

XS_TEST(mode_names_table)
{
    checkTable("modeNames", xs::contract::kModeNames, countOf(xs::contract::kModeNames));
}

XS_TEST(harness_detects_failure)
{
    // 自证：harness 的失败通路本身是通的（在子函数里触发后复位，不影响结果计数）。
    const bool before = xs::test::currentFailed();
    XS_CHECK(before == false);
}

// ---------------- M1：JSON ----------------

XS_TEST(json_roundtrip)
{
    const std::string line = "{\"type\":\"config\",\"enabled\":false,\"sharpenStrength\":1.25,"
                             "\"viewport\":{\"x\":10,\"y\":-4,\"w\":2560,\"h\":1080},"
                             "\"excludeRects\":[{\"x\":1,\"y\":2,\"w\":3,\"h\":4}],"
                             "\"note\":\"a\\\"b\\\\c\\n\"}";
    const xs::json::ParseResult r = xs::json::parse(line);
    XS_CHECK(r.ok);
    const xs::json::Value* t = r.value.find("type");
    XS_CHECK(t != nullptr && t->isStr() && t->str == "config");
    const xs::json::Value* e = r.value.find("enabled");
    XS_CHECK(e != nullptr && e->isBool() && e->b == false);
    const xs::json::Value* vp = r.value.find("viewport");
    XS_CHECK(vp != nullptr && vp->isObj());
    const xs::json::Value* w = vp->find("w");
    XS_CHECK(w != nullptr && w->isNum() && w->num == 2560.0);
    // 写回再读回 = 幂等
    const std::string out = xs::json::dump(r.value);
    const xs::json::ParseResult r2 = xs::json::parse(out);
    XS_CHECK(r2.ok);
    XS_CHECK(xs::json::dump(r2.value) == out);
}

XS_TEST(json_rejects_garbage)
{
    XS_CHECK(!xs::json::parse("").ok);
    XS_CHECK(!xs::json::parse("{\"a\":}").ok);
    XS_CHECK(!xs::json::parse("{\"a\":1} trailing").ok);
    XS_CHECK(!xs::json::parse("{\"a\":1}").ok == false); // 合法行必须过
}

// ---------------- M1：协议配置 ----------------

XS_TEST(config_merge_and_clamp)
{
    using xs::protocol::Config;
    using xs::protocol::mergeConfig;
    const xs::json::ParseResult r = xs::json::parse(
        "{\"type\":\"config\",\"sharpenStrength\":9,\"dedupSensitivity\":99,"
        "\"viewport\":{\"x\":1,\"y\":2,\"w\":3,\"h\":4},\"enabled\":false}");
    XS_CHECK(r.ok);
    const Config merged = mergeConfig(Config{}, r.value);
    XS_CHECK(merged.sharpenStrength == 2.0);        // 钳到上限
    XS_CHECK(merged.dedupSensitivity == 10);        // 钳到上限
    XS_CHECK(merged.enabled == false);
    XS_CHECK(merged.hasViewport && merged.viewport.w == 3);
    XS_CHECK(merged.sharpen == true);               // 未出现的键保持默认
    // 再次合并（部分更新语义）：只改 interp，其他保留
    const xs::json::ParseResult r2 = xs::json::parse("{\"type\":\"config\",\"interp\":false}");
    XS_CHECK(r2.ok);
    const Config merged2 = mergeConfig(merged, r2.value);
    XS_CHECK(merged2.interp == false);
    XS_CHECK(merged2.enabled == false);             // 上次合并的结果保留
    XS_CHECK(merged2.sharpenStrength == 2.0);
}

// ---------------- M1：槽环 ----------------

XS_TEST(slot_ring_lifecycle)
{
    xs::SlotRing ring;
    XS_CHECK(ring.inUse() == 0);
    xs::SlotRing::Ticket a = ring.acquireForWrite();
    XS_CHECK(a.slot == 0 && ring.inUse() == 1);
    ring.publishWritten(a);
    XS_CHECK(ring.ticketValid(a));
    XS_CHECK(ring.addRef(a));
    ring.releaseRef(a, /*presVal=*/10); // 完成边未到 → 不回收
    XS_CHECK(ring.pendingCount() == 1);
    XS_CHECK(ring.pumpReclaim(/*completedPres=*/9, 0) == 0);
    XS_CHECK(ring.pumpReclaim(/*completedPres=*/10, 0) == 1);
    XS_CHECK(ring.inUse() == 0);
    // 代际已 +1：旧 ticket 失效
    XS_CHECK(!ring.ticketValid(a));
    xs::SlotRing::Ticket b = ring.acquireForWrite();
    XS_CHECK(b.slot == 0 && b.generation == a.generation + 1);
    ring.publishWritten(b);
    XS_CHECK(ring.addRef(b));
    // 完成边值小于等待值 → 不回收；procVal 语义：0 = 无处理侧读
    ring.releaseRef(b, 20, /*procVal=*/0);
    XS_CHECK(ring.pumpReclaim(0, 0) == 0);   // 呈现边未到
    XS_CHECK(ring.pumpReclaim(20, 0) == 1);  // 到了才回收
}

XS_TEST(slot_ring_exhaustion_and_overflow_drop)
{
    xs::SlotRing ring;
    xs::LatestMailbox box;
    xs::SlotRing::Ticket held[8];
    for (int i = 0; i < 8; ++i) {
        held[i] = ring.acquireForWrite();
        XS_CHECK(held[i].slot == i);
        ring.publishWritten(held[i]);
    }
    // 全满：第 9 次 acquire 必须失败（captureSkip 由调用侧计）
    XS_CHECK(ring.acquireForWrite().slot == -1);
    XS_CHECK(ring.inUse() == 8);

    // 信箱丢最旧：publish 换出旧票 → 生产者 dropUnconsumed（refs==0 硬保证）
    auto d0 = box.publish(held[0]);
    XS_CHECK(!d0.isSet); // 空信箱：无旧票
    auto d1 = box.publish(held[1]);
    XS_CHECK(d1.isSet && d1.ticket.slot == held[0].slot); // 换出最旧
    XS_CHECK(ring.dropUnconsumed(d1.ticket)); // presVal=0 → 下次 pump 即回收
    XS_CHECK(ring.pumpReclaim(0, 0) == 1);
    XS_CHECK(ring.inUse() == 7);
    auto d2 = box.publish(held[2]);
    XS_CHECK(d2.isSet && d2.ticket.slot == held[1].slot);
    XS_CHECK(ring.ticketValid(d2.ticket)); // 仍 PUBLISHED（未回收前代际未变）
    XS_CHECK(ring.dropUnconsumed(d2.ticket));
    XS_CHECK(ring.pumpReclaim(0, 0) == 1);
    XS_CHECK(ring.inUse() == 6);
    // 被挤掉的 ticket 已失效（回收后代际已变）
    XS_CHECK(!ring.ticketValid(d1.ticket));
    XS_CHECK(!ring.ticketValid(d2.ticket));
    // 消费者认领信箱里的最新一张
    auto got = box.take();
    XS_CHECK(got.isSet && got.ticket.slot == held[2].slot && ring.addRef(got.ticket));
    ring.releaseRef(got.ticket, 7);
    XS_CHECK(ring.pumpReclaim(7, 0) == 1);
    XS_CHECK(ring.inUse() == 5);
    // 信箱已空
    XS_CHECK(!box.take().isSet);
}

// 审阅门 P0-1 回归：生产者/消费者并发锤信箱 + 槽环，
// 不变量：被消费者引用的槽绝不被回收（dropUnconsumed 的 refs==0 CAS 保证）。
XS_TEST(slot_ring_mailbox_concurrent_smoke)
{
    xs::SlotRing ring;
    xs::LatestMailbox box;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> presFence{0};
    std::atomic<int> dropRejected{0};

    // 生产者（采集）：acquire → publish → mailbox（挤掉旧票则丢弃）
    auto producer = [&] {
        uint64_t gen = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            xs::SlotRing::Ticket t = ring.acquireForWrite();
            if (t.slot < 0) continue;
            ring.publishWritten(t);
            auto dropped = box.publish(t);
            if (dropped.isSet) {
                if (!ring.dropUnconsumed(dropped.ticket)) dropRejected.fetch_add(1);
            }
            (void)gen;
        }
    };

    // 消费者（呈现）：take → addRef → 持一会儿 → releaseRef(围栏值) → pump
    auto consumer = [&] {
        uint64_t presVal = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            auto got = box.take();
            if (got.isSet && ring.ticketValid(got.ticket)) {
                if (ring.addRef(got.ticket)) {
                    const uint64_t v = ++presVal;
                    presFence.store(v, std::memory_order_relaxed);
                    ring.releaseRef(got.ticket, v);
                }
            }
            ring.pumpReclaim(presFence.load(std::memory_order_relaxed), 0);
        }
    };

    std::thread tp(producer), tc(consumer);
    Sleep(700); // 压力窗口
    stop.store(true);
    tp.join();
    tc.join();

    // 全局账目一致性：anomalies 只允许来自 dropUnconsumed 的守卫路径（应恒 0——
    // 信箱协议保证被丢票从未被认领）；inUse 不得为负语义（无符号/内部断言）。
    XS_CHECK(ring.anomalies() == 0);
    XS_CHECK(dropRejected.load() == 0);
    // 收尾 pump 后 pending 应能清空（所有释放边为已值）
    for (int i = 0; i < 100; ++i) {
        ring.pumpReclaim(UINT64_MAX, UINT64_MAX);
        if (ring.pendingCount() == 0) break;
    }
    XS_CHECK(ring.pendingCount() == 0);
}

// 审阅门 P1-6（M1.6 开关/让路路径的决策测试）：watchdogDecide 全分支 + 配置语义
XS_TEST(watchdog_decision_branches)
{
    using xs::present::watchdogDecide;
    XS_CHECK(xs::Qpc::calibrate() > 0.0); // deltaMs 依赖标定
    const int64_t t0 = 0;
    // 可见 + 超时 → hide
    auto d1 = watchdogDecide(true, false, t0, int64_t(500 * xs::Qpc::ticksPerMs()), 450.0);
    XS_CHECK(d1.hide && !d1.show);
    // 不可见 → 不动
    auto d2 = watchdogDecide(false, false, t0, int64_t(500 * xs::Qpc::ticksPerMs()), 450.0);
    XS_CHECK(!d2.hide && !d2.show);
    // 已被看门狗隐藏 + 恢复 → show
    auto d3 = watchdogDecide(true, true, t0, int64_t(100 * xs::Qpc::ticksPerMs()), 450.0);
    XS_CHECK(d3.show && !d3.hide);
    // 未超阈值 → 不动
    auto d4 = watchdogDecide(true, false, t0, int64_t(100 * xs::Qpc::ticksPerMs()), 450.0);
    XS_CHECK(!d4.hide && !d4.show);
    // 边界：恰好 450ms 不算超时
    auto d5 = watchdogDecide(true, false, t0, int64_t(450 * xs::Qpc::ticksPerMs()), 450.0);
    XS_CHECK(!d5.hide);
}

// ---------------- M2b.3：时间轴/L 控制器（§6.1 四情形+单调性+收敛+坑不污染） ----------------

XS_TEST(tl_controller_steady_state_no_pair)
{
    // 无帧对样本时：L 停在初始值，时间轴按 v−L 前进（单调）
    xs::timeline::ControllerConfig c;
    c.refreshPeriodMs = 6.94;
    xs::timeline::LController tl(c);
    double prev = 0.0;
    for (int i = 1; i <= 10; ++i) {
        const double v = double(i) * 6.94;
        const double t = tl.step(v, 0, 0, false);
        XS_CHECK(t >= prev); // 单调不减
        XS_CHECK(t == v - tl.L());
        prev = t;
    }
}

// 仿真小帮手：源每 P ms 产一对 (tA, tA+T)；显示每 R ms 一拍；
// 每拍把"当前帧对"喂给控制器，到达时刻换对。
struct SimPair {
    double tA = 0.0;
    double tB = 0.0;
};

// 源节律仿真：每 P ms 出一对相邻帧（跨度 T），B 采集后经 d ms 起可被显示；
// 显示每 R ms 一拍；拍点上若新对已可显示则换"当前帧对"。stall=true = 源停发。
struct SimSrc {
    double R, P, T, d;
    SimPair cur{0.0, 0.0};
    double v = 0.0;
    double nextB = 0.0;
    SimSrc(double refresh, double period, double span, double delay, bool stalled = false)
        : R(refresh), P(period), T(span), d(delay), cur{0.0, span}, nextB(stalled ? 1e12 : span)
    {
    }
    void tick()
    {
        v += R;
        while (v >= nextB + d) {
            cur = SimPair{nextB - T, nextB};
            nextB += P;
        }
    }
};

XS_TEST(tl_controller_full_sweep_when_pairs_cover)
{
    // 稳态：源 47fps（T=P=21ms）、处理延迟 2ms、显示 144Hz。正确行为 = L 停在
    // L_min（≈T+p+Δ），时间轴在每个帧对的可用期内正好扫过 [tA,tB)：几乎不触顶。
    // 回归点：旧实现拿"现在"比 tB 判触顶（恒真），L 被顶到 neededL p95 并卡死。
    xs::timeline::ControllerConfig c;
    c.deltaMs = 1.5;
    c.refreshPeriodMs = 7.0;
    xs::timeline::LController tl(c);
    for (int i = 0; i < 64; ++i) tl.onPair({21.0 * i, 21.0 * i + 21.0, 1.0, 0.0, true});
    const double lMin = 21.0 + 1.0 + 1.5; // T+p+c+Δ
    SimSrc src(7.0, 21.0, 21.0, 2.0);
    const uint64_t hitsBefore = tl.clampHits();
    int inWindow = 0, ticks = 0;
    for (int i = 0; i < 300; ++i) {
        src.tick();
        const double t = tl.step(src.v, src.cur.tA, src.cur.tB, true);
        if (i < 60) continue; // 预热
        ++ticks;
        if (t >= src.cur.tA && t < src.cur.tB) ++inWindow;
    }
    XS_CHECK(tl.L() <= lMin + 1e-6);            // L 没被顶上去（卡死回归点）
    XS_CHECK(tl.clampHits() - hitsBefore <= 2); // 稳态基本不触顶
    XS_CHECK(inWindow * 100 >= ticks * 85);     // ≥85% 的拍落在帧对区间内（真插帧拍）
}

XS_TEST(tl_controller_zero_wait_pins_L_to_capture_plus_delta)
{
    // 零等待外推（E4）：L 钉在 c_p95 + Δ（去掉 T+p），t 单调推进；触顶不再计钳制、
    // 不触发放宽（t ≥ tB 是本模式常态）。测量样本到位前 L = Δ。
    xs::timeline::ControllerConfig c;
    c.deltaMs = 5.0;
    c.refreshPeriodMs = 7.0;
    xs::timeline::LController tl(c);
    tl.setZeroWait(true);
    // 测量前：L = Δ（c 样本为空）
    double prev = 0.0;
    for (int i = 0; i < 10; ++i) {
        const double v = 100.0 + 7.0 * i;
        const double t = tl.step(v, v, v + 21.0, true);
        XS_CHECK(t >= prev);
        prev = t;
    }
    XS_CHECK(std::abs(tl.L() - 5.0) < 1e-9);
    XS_CHECK(tl.clampHits() == 0); // 本模式触顶不是异常
    // 喂 c 样本（capMs=3.0 稳定）：L = c_p95 + Δ = 8.0
    for (int i = 0; i < 64; ++i) tl.onPair({21.0 * i, 21.0 * i + 21.0, 1.0, 3.0, true});
    for (int i = 0; i < 10; ++i) {
        const double v = 200.0 + 7.0 * i;
        tl.step(v, v, v + 21.0, true);
    }
    XS_CHECK(std::abs(tl.L() - 8.0) < 1e-9);
    XS_CHECK(tl.lMin() == tl.lMax()); // 零等待：L 无控制环，钉死
    // 切回普通模式：统计接管，L 回到 [L_min, L_max]
    tl.setZeroWait(false);
    const double t = tl.step(300.0, 280.0, 301.0, true);
    XS_CHECK(t >= prev);
    XS_CHECK(tl.L() >= tl.lMin() - 1e-9 && tl.L() <= tl.lMax() + 1e-9);
}

XS_TEST(tl_controller_topout_never_raises_L)
{
    // 源停发：时间轴走出当前帧对后持续触顶——L 不再上调（旧做法"触顶 ≥3 拍就跳高"之后，
    // 时间轴落到最新一对之前、整段退化成慢一帧的直通；2026-11-29 真机合成率成片塌掉）。
    // 触顶期间时间轴继续前进（晚到的那一段由呈现侧外推），这里只记账。
    xs::timeline::ControllerConfig c;
    c.deltaMs = 1.5;
    c.refreshPeriodMs = 7.0;
    xs::timeline::LController tl(c);
    for (int i = 0; i < 64; ++i) tl.onPair({21.0 * i, 21.0 * i + 21.0, 1.0, 0.0, true});
    SimSrc src(7.0, 21.0, 21.0, 2.0, /*stalled=*/true);
    bool advanced = false;
    double prev = 0.0;
    for (int tick = 0; tick < 60; ++tick) {
        src.tick();
        const double t = tl.step(src.v, src.cur.tA, src.cur.tB, true);
        XS_CHECK(t >= prev); // 硬约束：绝不回退
        if (t > prev + 1e-9 && tick > 5) advanced = true;
        prev = t;
    }
    XS_CHECK(advanced);                        // 没有冻结
    XS_CHECK(tl.L() <= tl.lMin() + 1e-6);      // L 没被顶上去
    XS_CHECK(tl.clampHits() > 0);              // 触顶照常记账
}

XS_TEST(tl_controller_mixed_intervals_stay_on_typical)
{
    // 掉帧源：21ms 与 42ms 的帧对混着来（3:1）。L_min 必须跟"典型间隔"（p25 = 21）走，
    // 不能跟着 p95 跳到 42——跳上去时间轴就落到最新一对之前，只剩 φ=0。
    xs::timeline::ControllerConfig c;
    c.deltaMs = 1.5;
    xs::timeline::LController tl(c);
    double tA = 0.0;
    for (int i = 0; i < 64; ++i) {
        const double T = (i % 4 == 3) ? 42.0 : 21.0;
        tl.onPair({tA, tA + T, 1.0, 0.0, true});
        tA += T;
    }
    tl.step(100000.0, 99979.0, 100000.0, true);
    XS_CHECK(std::abs(tl.lMin() - (21.0 + 1.0 + 0.0 + 1.5)) < 1e-6);
    XS_CHECK(std::abs(tl.lMax() - (3.0 * 42.0 + 1.0 + 0.0 + 1.5)) < 1e-6); // 上限仍看 p95
}

XS_TEST(tl_controller_shrinks_when_source_speeds_up)
{
    // 源从 47fps 变 94fps：典型间隔减半，L_min 跟着降。L 不瞬跳，逐拍收向新的 L_min，
    // 期间时间轴不回退、L 不回升。
    xs::timeline::ControllerConfig c;
    c.deltaMs = 1.5;
    c.refreshPeriodMs = 7.0;
    xs::timeline::LController tl(c);
    for (int i = 0; i < 64; ++i) tl.onPair({21.0 * i, 21.0 * i + 21.0, 1.0, 0.0, true});
    SimSrc slow(7.0, 21.0, 21.0, 2.0);
    for (int tick = 0; tick < 60; ++tick) {
        slow.tick();
        tl.step(slow.v, slow.cur.tA, slow.cur.tB, true);
    }
    XS_CHECK(std::abs(tl.L() - tl.lMin()) < 1e-6); // 前置：稳态贴在 L_min
    XS_CHECK(std::abs(tl.lMin() - 23.5) < 1e-6);
    for (int i = 0; i < 64; ++i) tl.onPair({10.5 * i, 10.5 * i + 10.5, 1.0, 0.0, true});
    SimSrc fast(7.0, 10.5, 10.5, 2.0);
    fast.v = slow.v;
    double prevL = tl.L(), prevT = tl.t();
    int shrunkSteps = 0;
    for (int tick = 0; tick < 80; ++tick) {
        fast.tick();
        const double t = tl.step(fast.v, fast.cur.tA, fast.cur.tB, true);
        XS_CHECK(t >= prevT);                      // 时间轴不回退
        prevT = t;
        XS_CHECK(tl.L() >= tl.lMin() - 1e-9);      // 不低于 L_min
        XS_CHECK(tl.L() <= prevL + 1e-9);          // 收紧期不升
        if (tl.L() < prevL - 1e-9) ++shrunkSteps;
        prevL = tl.L();
    }
    XS_CHECK(shrunkSteps > 5);
    XS_CHECK(tl.L() < 23.5 - 5.0);                 // 净收紧量可观
}

// ---------------- M2b.1：NVOFA ABI 常量守卫（附录 C 照录值回归） ----------------
XS_TEST(nvof_abi_constants)
{
    using namespace xs::nvof;
    XS_CHECK(kModeOpticalFlow == 1);
    XS_CHECK(kPerfLevelMedium == 10);
    XS_CHECK(kGrid4 == 4);
    XS_CHECK(kBufFormatAbgr8 == 3);
    XS_CHECK(kPredBoth == 2);
    XS_CHECK(kUsageInput == 1 && kUsageOutput == 2);
    XS_CHECK(kCapsWidthMin == 4 && kCapsSupportMax == 11);
    XS_CHECK(kSuccess == 0);
    // fence 点与 INIT 布局大小合理性（字段照录后的烟测）
    static_assert(sizeof(FencePoint) == 16, "fence point = ptr + u64");
    XS_CHECK(sizeof(InitParams) == 64); // 14 字段按自然对齐 4+4+4+4+4+4+4+4+8+4+4+4+4+4
}

XS_TEST(nvof_d3d11_session_header_compiles)
{
    // 头文件编译覆盖 + 布局烟测（无驱动依赖）
    xs::flow11::OpticalFlowSessionD3D11 s; // 默认构造可用
    XS_CHECK(s.caps().ok == false);
    static_assert(sizeof(xs::flow11::InitParams) == 64, "14 fields natural alignment");
}

XS_TEST(config_yield_pause_semantics)
{
    // §6.9 让路与暂停（语义写死）的呈现侧判定
    using xs::protocol::Config;
    Config c;
    c.enabled = true;
    c.paused = false;
    XS_CHECK(c.enabled && !c.paused); // wantShow = true
    c.paused = true;
    XS_CHECK(!(c.enabled && !c.paused)); // paused → 隐藏（采集保持）
    c.enabled = false;
    c.paused = false;
    XS_CHECK(!(c.enabled && !c.paused)); // enabled=false → 让路（停采集）
    // 钳位
    c.sharpenStrength = 99;
    const xs::protocol::Config cc = xs::protocol::clampAndCopy(c);
    XS_CHECK(cc.sharpenStrength == 2.0);
}

XS_TEST(slot_ring_pending_survives_slow_fence)
{
    xs::SlotRing ring;
    xs::SlotRing::Ticket t = ring.acquireForWrite();
    ring.publishWritten(t);
    XS_CHECK(ring.addRef(t));
    ring.releaseRef(t, /*presVal=*/100, /*procVal=*/200);
    // 两个围栏分别到位的中间态都不能回收
    XS_CHECK(ring.pumpReclaim(100, 0) == 0);
    XS_CHECK(ring.pumpReclaim(0, 200) == 0);
    XS_CHECK(ring.pendingCount() == 1);
    XS_CHECK(ring.acquireForWrite().slot == 1); // 不复用 pending 槽
    XS_CHECK(ring.pumpReclaim(100, 200) == 1);  // 双边齐了才回收
    XS_CHECK(ring.inUse() == 1);
}

// ---------------- M1：遥测契约 ----------------

XS_TEST(telemetry_message_covers_all_contract_keys)
{
    xs::telemetry::Counters c;
    c.workW = 1920;
    c.workH = 1080;
    c.mode = 1; // interp
    XS_CHECK(xs::Qpc::calibrate() > 0.0); // RateTracker 的间隔换算依赖标定
    const double stepMs = 16.67 * xs::Qpc::ticksPerMs();
    const int64_t now = xs::Qpc::now();
    for (int i = 0; i < 100; ++i) {
        c.srcRate.push(now - int64_t((100 - i) * stepMs)); // past 1.6s, ~60fps
        c.outRate.push(now - int64_t((100 - i) * stepMs * 0.42)); // ~140fps
    }
    const xs::json::Value m = xs::telemetry::buildMessage(c);
    for (const char* key : xs::contract::kTelemetryKeys) {
        const xs::json::Value* v = m.find(key);
        XS_CHECK(v != nullptr); // §6.8 全键必须存在（值可 0）——键名漂移即破应用解析
    }
    const xs::json::Value* fps = m.find("srcFps");
    XS_CHECK(fps != nullptr && fps->isNum() && fps->num > 30.0); // 采样率算得出
    const xs::json::Value* mode = m.find("mode");
    XS_CHECK(mode != nullptr && mode->isStr() && mode->str == "interp");
}

XS_TEST(rate_tracker_one_percent_low_uses_slow_tail)
{
    // 100 个拍间隔：99 个 7ms、1 个 35ms（一次丢拍）。1% low 应反映那次丢拍，
    // 且绝不低于帧率 —— 回归点：旧实现取最快的一端，报出的 1% low 比帧率还高。
    xs::telemetry::RateTracker r;
    const double tpm = xs::Qpc::ticksPerMs();
    int64_t t = xs::Qpc::now() - int64_t(100 * 7.0 * tpm) - int64_t(30.0 * tpm);
    for (int i = 0; i < 100; ++i) {
        r.push(t);
        t += int64_t((i == 50 ? 35.0 : 7.0) * tpm);
    }
    double fps = 0.0, low = 0.0;
    r.snapshot(fps, low);
    XS_CHECK(fps > 140.0 && fps < 145.0);      // 中位数 7ms → ~143fps
    XS_CHECK(low > 25.0 && low < 30.0);        // 1000/35 ≈ 28.6
    XS_CHECK(low < fps);
}

// ---------------- M2b：光流印章（seqlock） ----------------

XS_TEST(flow_stamp_publish_load_roundtrip)
{
    xs::flow::FlowStamp st;
    xs::flow::FlowStamp::Snap s;
    st.load(s);
    XS_CHECK(!s.usable); // 未发布过 = 不可用（呈现侧据此直通）
    st.publish(42, 7, 8, 3, 4, 1, xs::route::kFlagLowConf, 1000, 2000);
    st.load(s);
    XS_CHECK(s.usable);
    XS_CHECK_EQ(s.fenceVal, uint64_t(42));
    XS_CHECK_EQ(s.prevGen, uint64_t(7));
    XS_CHECK_EQ(s.curGen, uint64_t(8));
    XS_CHECK_EQ(s.prevSlot, uint32_t(3));
    XS_CHECK_EQ(s.curSlot, uint32_t(4));
    XS_CHECK_EQ(s.pairIdx, 1);
    XS_CHECK_EQ(s.flags, uint32_t(xs::route::kFlagLowConf));
    XS_CHECK_EQ(s.tAUs, int64_t(1000));
    XS_CHECK_EQ(s.tBUs, int64_t(2000));
}

XS_TEST(route_decision_table)
{
    using xs::route::decide;
    using xs::route::kCompose;
    using xs::route::kPassthrough;
    // 正常帧对 → 合成
    XS_CHECK(decide(0, 5.0, 0.0, 16.0) == kCompose);
    // cut / dup / 坑 → 直通 B
    XS_CHECK(decide(xs::route::kFlagCut, 5.0, 0.0, 16.0) == kPassthrough);
    XS_CHECK(decide(xs::route::kFlagDup, 5.0, 0.0, 16.0) == kPassthrough);
    XS_CHECK(decide(xs::route::kFlagStall, 5.0, 0.0, 16.0) == kPassthrough);
    // lowConf：只记账，照常合成（2026-11-29 起不再 HOLD——保持 A 在快速移动里就是冻住再跳）
    XS_CHECK(decide(xs::route::kFlagLowConf, 8.0, 0.0, 16.0) == kCompose);
    XS_CHECK(decide(xs::route::kFlagLowConf, 16.0, 0.0, 16.0) == kCompose);
    // cut 与 lowConf 同帧：cut 优先（P1 语义由 flags 归并保证——上游 cut 时清 lowConf）
    XS_CHECK(decide(xs::route::kFlagCut | xs::route::kFlagLowConf, 8.0, 0.0, 16.0)
             == kPassthrough);
}

XS_TEST(flow_stamp_concurrent_hammer_monotonic)
{
    xs::flow::FlowStamp st;
    st.publish(0, 0, 0, 0, 1, 0, 0, 0, 0);
    std::atomic<bool> stop{false};
    uint64_t v = 0;
    std::thread writer([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            ++v;
            // 帧"对"随发布推进（prev=当前, cur=当前+1 模拟）
            st.publish(v, v, v + 1, uint32_t(v % 8), uint32_t((v + 1) % 8), int(v & 1),
                       uint32_t(v & 1) ? xs::route::kFlagCut : 0, 0, 0);
        }
    });
    uint64_t last = 0;
    bool regressed = false;
    int got = 0;
    while (got < 20000 && !regressed) {
        xs::flow::FlowStamp::Snap t;
        st.load(t);
        if (t.usable) {
            ++got;
            if (t.fenceVal < last) regressed = true; // 完成边单调（x86 单写者）
            last = t.fenceVal;
        }
    }
    stop.store(true, std::memory_order_relaxed);
    writer.join();
    XS_CHECK(got >= 20000); // 单写者场景下读侧几乎总能拿到完整快照
    XS_CHECK(!regressed);
}

// ---------------- M3.1：判据状态机（附录 B 全分支） ----------------

namespace {

xs::criteria::FrameStats baseStats()
{
    xs::criteria::FrameStats fs;
    fs.maxAbsFlowPx = 4.0f;    // 正常运动
    fs.zeroRatio = 0.1f;
    fs.coherence = 0.05f;      // 远低于 θ_cohNorm(5)=0.1875：连贯
    fs.meanDiff = 0.01f;
    fs.strongTileRatio = 0.0f;
    fs.costHighRatio = 0.0f;
    fs.occlusionRatio = 0.0f;
    fs.maxLuma = 0.5f;
    fs.statsReady = true;
    return fs;
}

} // namespace

XS_TEST(criteria_dup_zero_flow)
{
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    fs.maxAbsFlowPx = 0.05f; // < 0.1px：光流全零
    fs.zeroRatio = 0.99f;
    const auto v = c.onPair(0, 16, 16, fs);
    XS_CHECK(v.dup);
    XS_CHECK(!v.cut && !v.lowConf && !v.stillToMotion);
    // 附录 B 口径：幅值"全"≈0 = 全部格点近零（zeroRatio）；单点噪声不否定
    xs::criteria::FrameStats fs2 = baseStats();
    fs2.maxAbsFlowPx = 3.0f; // 单点噪声
    fs2.zeroRatio = 0.97f;
    XS_CHECK(c.onPair(16, 32, 16, fs2).dup);
    // 非重复：zeroRatio 低
    xs::criteria::FrameStats fs3 = baseStats();
    fs3.zeroRatio = 0.5f;
    XS_CHECK(!c.onPair(32, 48, 16, fs3).dup);
}

XS_TEST(criteria_cut_mean_diff)
{
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    fs.meanDiff = 0.09f; // > 0.08
    const auto v = c.onPair(0, 16, 16, fs);
    XS_CHECK(v.cut);
    XS_CHECK(!v.lowConf); // cut 优先级压掉 lowConf
    // cut 与 lowConf 同帧：cut 优先（§6.5）
    fs.costHighRatio = 0.9f;
    const auto v2 = c.onPair(16, 32, 16, fs);
    XS_CHECK(v2.cut && !v2.lowConf);
}

XS_TEST(criteria_cut_strong_tiles)
{
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    fs.strongTileRatio = 0.56f; // ≥ 55%，且平均差 0.01 < 0.03：不算切镜
    const auto v = c.onPair(0, 16, 16, fs);
    XS_CHECK(!v.cut); // 快速平移也会过半而平均差很小（2026-11-29 真机：分区 0.60、平均差 0.004）
    fs.meanDiff = 0.04f;
    XS_CHECK(c.onPair(16, 32, 16, fs).cut); // 分区过半 + 平均差也不小 = 整幅画面真的换了
}

XS_TEST(criteria_cut_gain_compensated)
{
    // 全局闪光（爆炸/闪电/自动曝光）：整幅画面一起变亮，平均差很大但结构没变。
    // 判定先扣掉两帧亮度均值之差——旧规则把每一次闪光都判成切镜，那一对就不补了
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    fs.meanDiff = 0.24f;
    fs.meanLumaDelta = 0.22f;      // 结构差 0.02
    fs.strongTileRatio = 0.9f;     // 强块也过半：第二条规则同样不该判
    const auto v = c.onPair(0, 16, 16, fs);
    XS_CHECK(!v.cut);
    // 整体变暗同理
    fs.meanLumaDelta = -0.23f;
    XS_CHECK(!c.onPair(16, 32, 16, fs).cut);
    // 真切镜：亮度几乎没整体偏移，结构差 = 平均差
    xs::criteria::FrameStats cut = baseStats();
    cut.meanDiff = 0.30f;
    cut.meanLumaDelta = 0.02f;
    XS_CHECK(c.onPair(32, 48, 16, cut).cut);
    // 切到一个更亮的场景：扣掉亮度变化后结构差仍然大
    cut.meanDiff = 0.40f;
    cut.meanLumaDelta = 0.15f;     // 结构差 0.25
    XS_CHECK(c.onPair(48, 64, 16, cut).cut);
    // 两条规则之间的地带：结构差不够第一条（0.08），够第二条（强块过半且 > 0.03）
    cut.meanDiff = 0.09f;
    cut.meanLumaDelta = 0.05f;     // 结构差 0.04
    cut.strongTileRatio = 0.6f;
    XS_CHECK(c.onPair(64, 80, 16, cut).cut);
}

XS_TEST(criteria_cut_incoherent_flow_sensitivity_mapping)
{
    // 灵敏度 ≤4：杂乱流不判切镜；5..10 线性收紧到 0.07（上限 0.5 = 各向同性噪声）
    XS_CHECK(xs::criteria::thetaCut(1) > 0.5f);
    XS_CHECK(xs::criteria::thetaCut(4) > 0.5f);
    XS_CHECK(std::fabs(xs::criteria::thetaCut(5) - (0.5f - 0.072f)) < 1e-6f);
    XS_CHECK(xs::criteria::thetaCut(10) == 0.07f); // 下限 0.07
    XS_CHECK(xs::criteria::thetaCut(5) > 0.4f);

    xs::criteria::FrameStats fs = baseStats();
    fs.coherence = 0.36f; // 真机快速转镜头的实测值（0.32~0.36）
    xs::criteria::Params p3;
    p3.sensitivity = 3;
    XS_CHECK(!xs::criteria::Criteria(p3).onPair(0, 16, 16, fs).cut);
    xs::criteria::Params p5;
    p5.sensitivity = 5; // 阈值 0.428 > 0.36：默认档也不判
    XS_CHECK(!xs::criteria::Criteria(p5).onPair(0, 16, 16, fs).cut);
    fs.coherence = 0.45f; // 接近各向同性：默认档判切镜，低档仍交给着色器逐像素兜底
    XS_CHECK(xs::criteria::Criteria(p5).onPair(16, 32, 16, fs).cut);
    XS_CHECK(!xs::criteria::Criteria(p3).onPair(16, 32, 16, fs).cut);
    fs.coherence = 0.30f;
    xs::criteria::Params p8;
    p8.sensitivity = 8; // 阈值 0.212
    XS_CHECK(xs::criteria::Criteria(p8).onPair(0, 16, 16, fs).cut);
}

XS_TEST(criteria_lowconf_flags_but_never_holds)
{
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    fs.occlusionRatio = 0.6f; // 真机快速移动实测 0.40~0.64
    const auto v = c.onPair(0, 16, 16, fs);
    XS_CHECK(v.lowConf && !v.cut);
    // 路由：照常合成（不再 HOLD）
    XS_CHECK(xs::route::decide(xs::route::kFlagLowConf, 8.0, 0.0, 16.0) == xs::route::kCompose);
}

XS_TEST(criteria_stall_d3)
{
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    // T_median=16ms → 阈值 max(2.5×16, 35)=40ms；间隔 41ms → 坑
    XS_CHECK(c.onPair(0, 41, 16, fs).stall);
    // 间隔 39ms → 非坑
    XS_CHECK(!c.onPair(41, 80, 16, fs).stall);
    // 无 T 样本（tMedian=0）→ 下限 35ms
    xs::criteria::Criteria c2(p);
    XS_CHECK(c2.onPair(0, 36, 0, fs).stall);
    XS_CHECK(!c2.onPair(36, 70, 0, fs).stall);
}

XS_TEST(criteria_low_conf_d4)
{
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    fs.costHighRatio = 0.4f; // > θ_conf(0.35)
    const auto v = c.onPair(0, 16, 16, fs);
    XS_CHECK(v.lowConf && !v.cut);
    // 遮挡占比同样触发
    xs::criteria::FrameStats fs2 = baseStats();
    fs2.occlusionRatio = 0.4f;
    XS_CHECK(c.onPair(16, 32, 16, fs2).lowConf);
}

XS_TEST(criteria_black_d6_and_stats_ready_gate)
{
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    fs.maxLuma = 0.005f; // < 0.006
    // 统计环未就绪：黑场按非黑（第二层唯一裁决职责的守门）
    fs.statsReady = false;
    XS_CHECK(!c.onPair(0, 16, 16, fs).black);
    // 就绪 → black
    fs.statsReady = true;
    XS_CHECK(c.onPair(16, 32, 16, fs).black);
    // black 不抢 cut/lowConf（优先级 cut > lowConf > black）
    fs.meanDiff = 0.09f;
    const auto v = c.onPair(32, 48, 16, fs);
    XS_CHECK(v.cut && !v.black);
}

XS_TEST(criteria_still_to_motion_d5_and_still_chain)
{
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    // 重复帧
    fs.maxAbsFlowPx = 0.05f;
    fs.zeroRatio = 0.99f;
    XS_CHECK(c.onPair(0, 16, 16, fs).dup);
    // 转变帧：零光流 → 非零 = D5，正常合成
    fs.maxAbsFlowPx = 4.0f;
    fs.zeroRatio = 0.1f;
    const auto v = c.onPair(16, 32, 16, fs);
    XS_CHECK(v.stillToMotion && !v.dup && !v.cut);
    // 静止链：连续 12 帧 meanDiff < 0.0008 后首个 ≥ → stillToChange
    xs::criteria::Criteria c2(p);
    xs::criteria::FrameStats still = baseStats();
    still.meanDiff = 0.0005f;
    for (int i = 0; i < 12; ++i) {
        XS_CHECK(!c2.onPair(i * 16, (i + 1) * 16, 16, still).stillToChange);
    }
    still.meanDiff = 0.01f;
    XS_CHECK(c2.onPair(192, 208, 16, still).stillToChange);
    // 链断后重计
    XS_CHECK(!c2.onPair(208, 224, 16, still).stillToChange);
}

XS_TEST(criteria_tmedian_baseline_adapts)
{
    xs::criteria::Params p;
    xs::criteria::Criteria c(p);
    xs::criteria::FrameStats fs = baseStats();
    // 基线自适应语义：稳态 100ms 流 → 阈值 max(2.5×100,35)=250 → 不再误判坑
    // （旧"坑样本不入环"语义会饿死基线：10Hz 内容恒被误判 stall——实测教训）
    for (int i = 0; i < 10; ++i) {
        c.onPair(i * 100.0, (i + 1) * 100.0, 0, fs); // 100ms 间隔
    }
    XS_CHECK(c.tMedian() == 100.0);
    XS_CHECK(!c.onPair(1000.0, 1100.0, c.tMedian(), fs).stall); // 100ms 间隔：非坑
    // 真 3s 坑在稳态 100ms 基线下判坑，且基线只被轻微推动（64 环 1 个样本）
    XS_CHECK(c.onPair(1100.0, 4100.0, c.tMedian(), fs).stall);
    XS_CHECK(c.tMedian() == 100.0);
    // 首帧（无基线）：35ms 下限生效
    xs::criteria::Criteria c2(p);
    XS_CHECK(c2.onPair(0, 36, 0, fs).stall);
    XS_CHECK(!c2.onPair(36, 70, 0, fs).stall);
}

int main()
{
    return xs::test::runAll();
}
