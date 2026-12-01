// 零依赖单测框架（M0）。够用即可：注册 + 运行 + 计数，不做更多。
// 用法：
//   XS_TEST(group_name) { XS_CHECK(cond); XS_CHECK_EQ(a, b); }
//   int main() { return xs::test::runAll(); }
#pragma once

#include <cstdio>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace xs::test {

struct TestCase {
    std::string_view name;
    void (*fn)();
};

inline std::vector<TestCase>& registry()
{
    static std::vector<TestCase> r;
    return r;
}

inline bool& currentFailed()
{
    static bool f = false;
    return f;
}

inline std::string& failReason()
{
    static std::string m;
    return m;
}

inline void failAt(std::string_view file, int line, const std::string& what)
{
    if (!currentFailed()) {
        currentFailed() = true;
        failReason() = std::string(file) + ":" + std::to_string(line) + " " + what;
    }
}

template <typename A, typename B>
std::string describeEq(const A& a, const B& b)
{
    std::ostringstream os;
    os << "expected equal: lhs=" << a << " rhs=" << b;
    return os.str();
}

inline int runAll()
{
    int failures = 0;
    for (const TestCase& t : registry()) {
        currentFailed() = false;
        failReason().clear();
        t.fn();
        if (currentFailed()) {
            std::printf("FAIL %s (%s)\n", std::string(t.name).c_str(), failReason().c_str());
            ++failures;
        } else {
            std::printf("pass %s\n", std::string(t.name).c_str());
        }
    }
    std::printf("%zu tests, %d failures\n", registry().size(), failures);
    std::fflush(stdout);
    return failures;
}

} // namespace xs::test

#define XS_TEST(name)                                                        \
    static void xs_test_fn_##name();                                         \
    [[maybe_unused]] static const int xs_test_reg_##name = [] {              \
        ::xs::test::registry().push_back({#name, &xs_test_fn_##name});       \
        return 0;                                                            \
    }();                                                                     \
    static void xs_test_fn_##name()

#define XS_CHECK(cond)                                                       \
    do {                                                                     \
        if (!(cond)) {                                                       \
            ::xs::test::failAt(__FILE__, __LINE__, "check failed: " #cond);  \
            return;                                                          \
        }                                                                    \
    } while (0)

#define XS_CHECK_EQ(a, b)                                                    \
    do {                                                                     \
        const auto& xs_lhs_ = (a);                                           \
        const auto& xs_rhs_ = (b);                                           \
        if (!(xs_lhs_ == xs_rhs_)) {                                         \
            ::xs::test::failAt(__FILE__, __LINE__,                           \
                               ::xs::test::describeEq(xs_lhs_, xs_rhs_));    \
            return;                                                          \
        }                                                                    \
    } while (0)
