// 协议（附录 A）：配置快照 + 消息构造。
// 读线程把每行 JSON 合并进快照；工作线程无锁地 acquire-load 快照指针。
// 快照不可变（合并 = 生成新快照 + 原子换指针），语义写死见 §6.9 让路与暂停。
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "../common/json.h"
#include "../telemetry/telemetry_keys.h"

namespace xs::protocol {

struct Rect {
    int64_t x = 0, y = 0, w = 0, h = 0;

    bool operator==(const Rect& o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
    bool operator!=(const Rect& o) const { return !(*this == o); }
};

struct Config {
    bool enabled = true;          // false = 让路：隐藏覆盖层、停采集（§6.9）
    bool paused = false;          // 暂停：停处理与呈现，采集保持热路径
    bool interp = true;
    bool enhance = true;          // false = 原画模式：呈现旁路锐化/VSR/影调（采集帧原样上屏）；插帧不受影响
    bool sharpen = true;
    double sharpenStrength = 0.5; // 0..2
    bool sharpenLumaOnly = true;  // 锐化只作用于亮度（4:2:0 彩色边缘不出红绿振铃）
    bool allowTearing = true;
    Rect viewport{};
    bool hasViewport = false;
    std::vector<Rect> excludeRects;
    int dedupSensitivity = 5;     // 1..10（附录 B）
    double uiProtection = 0.75;   // 界面保护 0..1（静态/低差像素直接显示 B，HUD 不糊）
    double splitCompare = 0.0;    // 分屏对比 0..1（左侧原画占比；0=关）
    int interpMultiplier = 0;     // 每帧对插帧上限：0=自动（随刷新率），2/3/4=封顶
    bool gpuTiming = true;        // 实验：false = 合成/锐化不再每帧新建 timestamp 查询对象
    double vsrScale = 100.0;      // VSR 重建实验：工作分辨率 %（50..95 生效；100=关）
    int toneLevel = 0;            // 影调增强（E6）：0=关 1..3=轻/中/强（对比+饱和+高光）
    bool hdrOutput = false;       // HDR 输出（HDR-M1）：桌面在 HDR 模式才生效；默认关
    bool recordFrames = false;
    std::string recordPath;
    bool frameLog = false;
};

inline Config clampAndCopy(const Config& c)
{
    Config out = c;
    if (out.sharpenStrength < 0.0) out.sharpenStrength = 0.0;
    if (out.sharpenStrength > 2.0) out.sharpenStrength = 2.0;
    if (out.dedupSensitivity < 1) out.dedupSensitivity = 1;
    if (out.dedupSensitivity > 10) out.dedupSensitivity = 10;
    if (out.uiProtection < 0.0) out.uiProtection = 0.0;
    if (out.uiProtection > 1.0) out.uiProtection = 1.0;
    if (out.splitCompare < 0.0) out.splitCompare = 0.0;
    if (out.splitCompare > 1.0) out.splitCompare = 1.0;
    if (out.interpMultiplier < 0 || out.interpMultiplier == 1 || out.interpMultiplier > 4)
        out.interpMultiplier = 0; // 1X = 永不插帧，无意义按自动处理
    if (out.vsrScale < 50.0) out.vsrScale = 50.0;
    if (out.vsrScale > 100.0) out.vsrScale = 100.0; // 100 = 关
    if (out.toneLevel < 0 || out.toneLevel > 3) out.toneLevel = 0;
    return out;
}

// 合并一条 config 消息（只动出现的键，其余保持），返回新快照。
inline Config mergeConfig(const Config& base, const json::Value& msg)
{
    Config out = base;
    const json::Value* v = msg.find("enabled");
    if (v && v->isBool()) out.enabled = v->b;
    v = msg.find("paused");
    if (v && v->isBool()) out.paused = v->b;
    v = msg.find("interp");
    if (v && v->isBool()) out.interp = v->b;
    v = msg.find("enhance");
    if (v && v->isBool()) out.enhance = v->b;
    v = msg.find("sharpen");
    if (v && v->isBool()) out.sharpen = v->b;
    v = msg.find("sharpenStrength");
    if (v && v->isNum()) out.sharpenStrength = v->num;
    v = msg.find("sharpenLumaOnly");
    if (v && v->isBool()) out.sharpenLumaOnly = v->b;
    v = msg.find("allowTearing");
    if (v && v->isBool()) out.allowTearing = v->b;
    v = msg.find("viewport");
    if (v && v->isObj()) {
        const json::Value* x = v->find("x");
        const json::Value* y = v->find("y");
        const json::Value* w = v->find("w");
        const json::Value* h = v->find("h");
        if (x && y && w && h && x->isNum() && y->isNum() && w->isNum() && h->isNum()) {
            out.viewport = Rect{int64_t(x->num), int64_t(y->num), int64_t(w->num), int64_t(h->num)};
            out.hasViewport = true;
        }
    }
    v = msg.find("excludeRects");
    if (v && v->isArr()) {
        out.excludeRects.clear();
        for (const json::Value& r : v->arr) {
            if (!r.isObj()) continue;
            const json::Value* x = r.find("x");
            const json::Value* y = r.find("y");
            const json::Value* w = r.find("w");
            const json::Value* h = r.find("h");
            if (x && y && w && h && x->isNum() && y->isNum() && w->isNum() && h->isNum())
                out.excludeRects.push_back(
                    Rect{int64_t(x->num), int64_t(y->num), int64_t(w->num), int64_t(h->num)});
        }
    }
    v = msg.find("dedupSensitivity");
    if (v && v->isNum()) out.dedupSensitivity = int(v->num);
    v = msg.find("uiProtection");
    if (v && v->isNum()) out.uiProtection = v->num;
    v = msg.find("splitCompare");
    if (v && v->isNum()) out.splitCompare = v->num;
    v = msg.find("interpMultiplier");
    if (v && v->isNum()) out.interpMultiplier = int(v->num);
    v = msg.find("vsrScale");
    if (v && v->isNum()) out.vsrScale = v->num;
    v = msg.find("toneLevel");
    if (v && v->isNum()) out.toneLevel = int(v->num);
    v = msg.find("hdrOutput");
    if (v && v->isBool()) out.hdrOutput = v->b;
    v = msg.find("recordFrames");
    if (v && v->isBool()) out.recordFrames = v->b;
    v = msg.find("recordPath");
    if (v && v->isStr()) out.recordPath = v->str;
    v = msg.find("frameLog");
    if (v && v->isBool()) out.frameLog = v->b;
    v = msg.find("gpuTiming");
    if (v && v->isBool()) out.gpuTiming = v->b;
    return clampAndCopy(out);
}

// ---------- 快照持有者 ----------

class ConfigStore {
public:
    std::shared_ptr<const Config> load() const
    {
        // 互斥 + shared_ptr 拷贝：三编译器（MSVC/clang-cl/zig-libc++）通吃的写法。
        // 读频率 = 每呈现拍一次，无竞争锁纳秒级，不构成热路径问题。
        std::lock_guard<std::mutex> lock(m_);
        return snap_;
    }
    void store(std::shared_ptr<const Config> s)
    {
        std::lock_guard<std::mutex> lock(m_);
        snap_ = std::move(s);
    }

private:
    mutable std::mutex m_;
    std::shared_ptr<const Config> snap_ = std::make_shared<const Config>();
};

// ---------- 消息构造（引擎 → 应用，附录 A.2）----------

inline json::Value readyMessage(bool capsInterp, bool capsNvofa, bool capsCrossAdapter,
                                bool capsHdr, const std::string& gpu,
                                const std::string& driver, const std::string& apiVersion,
                                const std::string& reason = "",
                                int capsVsr = -1, int capsVsrHdr = -1)
{
    json::Value caps = json::Value::makeObj();
    caps.set("interp", json::Value::makeBool(capsInterp));
    caps.set("nvofa", json::Value::makeBool(capsNvofa));
    caps.set("crossAdapter", json::Value::makeBool(capsCrossAdapter));
    caps.set("hdr", json::Value::makeBool(capsHdr));
    // 驱动 RTX 视频设置（注册表只读）：-1 未知 0 关 1..4 质量档 5 自动/开
    caps.set("vsr", json::Value::makeNum(capsVsr));
    caps.set("vsrHdr", json::Value::makeNum(capsVsrHdr));
    json::Value m = json::Value::makeObj();
    m.set("type", json::Value::makeStr(xs::contract::kMessageTypes[0])); // "ready"
    m.set("caps", std::move(caps));
    m.set("gpu", json::Value::makeStr(gpu));
    m.set("driver", json::Value::makeStr(driver));
    m.set("apiVersion", json::Value::makeStr(apiVersion));
    if (!reason.empty()) m.set("reason", json::Value::makeStr(reason));
    return m;
}

inline json::Value eventMessage(const char* name, const std::string& detail)
{
    json::Value m = json::Value::makeObj();
    m.set("type", json::Value::makeStr(xs::contract::kMessageTypes[2])); // "event"
    m.set("name", json::Value::makeStr(name));
    m.set("detail", json::Value::makeStr(detail));
    return m;
}

inline json::Value errorMessage(const std::string& message, bool fatal)
{
    json::Value m = json::Value::makeObj();
    m.set("type", json::Value::makeStr(xs::contract::kMessageTypes[3])); // "error"
    m.set("message", json::Value::makeStr(message));
    m.set("fatal", json::Value::makeBool(fatal));
    return m;
}

} // namespace xs::protocol
