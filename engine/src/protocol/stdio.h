// 协议 I/O（附录 A.1）：stdout 单写者、逐行写后 flush；stdin 行读取。
// stdout 是协议通道（引擎→应用），stderr 才是人读日志——绝不混用。
#pragma once

#include <windows.h>

#include <cstdio>
#include <mutex>
#include <string>

#include "../common/json.h"

namespace xs::protocol {

class Output {
public:
    static void emit(const json::Value& msg)
    {
        static std::mutex m;
        const std::string line = json::dump(msg);
        std::lock_guard<std::mutex> lock(m);
        std::fputs(line.c_str(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }
};

// stdin 读一行（协议行；EOF 返回 false）。工作于主线程（协议读线程职责，§6.2）。
inline bool readLine(std::string& out)
{
    out.clear();
    int c;
    while ((c = std::fgetc(stdin)) != EOF) {
        if (c == '\n') return true;
        if (c != '\r') out.push_back(char(c));
    }
    return !out.empty();
}

} // namespace xs::protocol
