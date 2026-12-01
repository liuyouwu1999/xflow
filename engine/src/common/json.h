// 协议 JSON：读（递归下降，RFC 8259 子集）与写（有序对象）。
// 范围刻意小：协议行都是单层/两层小对象，不追求通用库。
// 热路径外的辅助设施；解析失败返回错误而非异常（stdin 行可能残缺）。
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace xs::json {

struct Value {
    enum class Type { Null, Bool, Num, Str, Arr, Obj };
    Type type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj; // 保留插入序（消息字段有序可读）

    bool isNull() const { return type == Type::Null; }
    bool isNum() const { return type == Type::Num; }
    bool isBool() const { return type == Type::Bool; }
    bool isStr() const { return type == Type::Str; }
    bool isArr() const { return type == Type::Arr; }
    bool isObj() const { return type == Type::Obj; }

    const Value* find(std::string_view key) const
    {
        if (type != Type::Obj) return nullptr;
        for (const auto& kv : obj)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }

    void set(std::string key, Value v)
    {
        for (auto& kv : obj)
            if (kv.first == key) {
                kv.second = std::move(v);
                return;
            }
        obj.emplace_back(std::move(key), std::move(v));
    }

    static Value makeNum(double d)
    {
        Value v;
        v.type = Type::Num;
        v.num = d;
        return v;
    }
    static Value makeBool(bool x)
    {
        Value v;
        v.type = Type::Bool;
        v.b = x;
        return v;
    }
    static Value makeStr(std::string s)
    {
        Value v;
        v.type = Type::Str;
        v.str = std::move(s);
        return v;
    }
    static Value makeObj()
    {
        Value v;
        v.type = Type::Obj;
        return v;
    }
    static Value makeArr()
    {
        Value v;
        v.type = Type::Arr;
        return v;
    }
};

// ---------- 解析 ----------

struct ParseResult {
    bool ok = false;
    Value value;
    std::string error;
};

class Parser {
public:
    explicit Parser(std::string_view text) : s_(text) {}

    ParseResult run()
    {
        ParseResult r;
        skipWs();
        if (!parseValue(r.value)) {
            r.error = pos_ >= s_.size() ? "unexpected end" : std::string("at byte ") + std::to_string(pos_);
            return r;
        }
        skipWs();
        if (pos_ != s_.size()) {
            r.error = "trailing data at byte " + std::to_string(pos_);
            return r;
        }
        r.ok = true;
        return r;
    }

private:
    std::string_view s_;
    size_t pos_ = 0;

    void skipWs()
    {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    bool eat(char c)
    {
        if (pos_ < s_.size() && s_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool parseValue(Value& out)
    {
        if (pos_ >= s_.size()) return false;
        switch (s_[pos_]) {
        case '{': return parseObj(out);
        case '[': return parseArr(out);
        case '"': {
            out.type = Value::Type::Str;
            return parseString(out.str);
        }
        case 't': return parseLit("true", out, true);
        case 'f': return parseLit("false", out, false);
        case 'n': {
            if (s_.compare(pos_, 4, "null") != 0) return false;
            pos_ += 4;
            out.type = Value::Type::Null;
            return true;
        }
        default: return parseNum(out);
        }
    }

    bool parseLit(const char* lit, Value& out, bool v)
    {
        const size_t n = std::string_view(lit).size();
        if (s_.compare(pos_, n, lit) != 0) return false;
        pos_ += n;
        out.type = Value::Type::Bool;
        out.b = v;
        return true;
    }

    bool parseObj(Value& out)
    {
        out.type = Value::Type::Obj;
        ++pos_; // {
        skipWs();
        if (eat('}')) return true;
        while (true) {
            skipWs();
            std::string key;
            if (pos_ >= s_.size() || s_[pos_] != '"') return false;
            if (!parseString(key)) return false;
            skipWs();
            if (!eat(':')) return false;
            skipWs();
            Value v;
            if (!parseValue(v)) return false;
            out.obj.emplace_back(std::move(key), std::move(v));
            skipWs();
            if (eat(',')) continue;
            if (eat('}')) return true;
            return false;
        }
    }

    bool parseArr(Value& out)
    {
        out.type = Value::Type::Arr;
        ++pos_; // [
        skipWs();
        if (eat(']')) return true;
        while (true) {
            skipWs();
            Value v;
            if (!parseValue(v)) return false;
            out.arr.push_back(std::move(v));
            skipWs();
            if (eat(',')) continue;
            if (eat(']')) return true;
            return false;
        }
    }

    bool parseString(std::string& out)
    {
        ++pos_; // "
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (c == '\\') {
                ++pos_;
                if (pos_ >= s_.size()) return false;
                const char e = s_[pos_++];
                switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (pos_ + 4 > s_.size()) return false;
                    unsigned cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        const char h = s_[pos_++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= unsigned(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= unsigned(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= unsigned(h - 'A' + 10);
                        else return false;
                    }
                    encodeUtf8(out, cp);
                    break;
                }
                default: return false;
                }
                continue;
            }
            out.push_back(c);
            ++pos_;
        }
        return false;
    }

    static void encodeUtf8(std::string& out, unsigned cp)
    {
        if (cp < 0x80) {
            out.push_back(char(cp));
        } else if (cp < 0x800) {
            out.push_back(char(0xC0 | (cp >> 6)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(char(0xE0 | (cp >> 12)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        }
        // 代理对/星平面在协议键值里不出现，不支持（解析返回即视为合法子集外）。
    }

    bool parseNum(Value& out)
    {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        while (pos_ < s_.size() && ((s_[pos_] >= '0' && s_[pos_] <= '9') || s_[pos_] == '.'
                                    || s_[pos_] == 'e' || s_[pos_] == 'E'
                                    || s_[pos_] == '+' || s_[pos_] == '-'))
            ++pos_;
        if (pos_ == start) return false;
        const std::string tok(s_.substr(start, pos_ - start));
        char* endp = nullptr;
        const double d = std::strtod(tok.c_str(), &endp);
        if (endp != tok.c_str() + tok.size()) return false;
        out.type = Value::Type::Num;
        out.num = d;
        return true;
    }
};

inline ParseResult parse(std::string_view text)
{
    return Parser(text).run();
}

// ---------- 写 ----------

inline void writeEscaped(std::string& out, std::string_view s)
{
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04X", c);
                out += buf;
            } else {
                out.push_back(c);
            }
        }
    }
}

// 数值：整数值打印为整数（遥测可读），其余 %.3f 足够遥测精度。
inline void writeNum(std::string& out, double v)
{
    char buf[32];
    if (!std::isfinite(v)) { // NaN/Inf 非合法 JSON（审阅门 P2-11）
        out += "null";
        return;
    }
    if (v == static_cast<double>(static_cast<long long>(v))
        && v >= -9.0e15 && v <= 9.0e15) {
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
    } else {
        std::snprintf(buf, sizeof(buf), "%.3f", v);
    }
    out += buf;
}

inline void writeValue(std::string& out, const Value& v)
{
    switch (v.type) {
    case Value::Type::Null: out += "null"; break;
    case Value::Type::Bool: out += v.b ? "true" : "false"; break;
    case Value::Type::Num: writeNum(out, v.num); break;
    case Value::Type::Str:
        out.push_back('"');
        writeEscaped(out, v.str);
        out.push_back('"');
        break;
    case Value::Type::Arr: {
        out.push_back('[');
        bool first = true;
        for (const Value& e : v.arr) {
            if (!first) out.push_back(',');
            first = false;
            writeValue(out, e);
        }
        out.push_back(']');
        break;
    }
    case Value::Type::Obj: {
        out.push_back('{');
        bool first = true;
        for (const auto& kv : v.obj) {
            if (!first) out.push_back(',');
            first = false;
            out.push_back('"');
            writeEscaped(out, kv.first);
            out += "\":";
            writeValue(out, kv.second);
        }
        out.push_back('}');
        break;
    }
    }
}

inline std::string dump(const Value& v)
{
    std::string out;
    out.reserve(256);
    writeValue(out, v);
    return out;
}

} // namespace xs::json
