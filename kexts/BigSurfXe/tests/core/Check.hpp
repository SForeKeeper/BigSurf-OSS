// SPDX-License-Identifier: MIT
// Minimal host test harness: CHECK counts and aborts on failure; finish() prints the suite JSON that
// tools/test-gpu.py-style runners read ({"PASS": n, "FAIL": 0, ...}).
#ifndef BSXE_TESTS_CHECK_HPP
#define BSXE_TESTS_CHECK_HPP

#include <cstdio>
#include <cstdlib>
#include <string>

namespace bsxe_test {
inline unsigned &checks() {
    static unsigned n = 0;
    return n;
}
}  // namespace bsxe_test

#define CHECK(x)                                                                         \
    do {                                                                                 \
        ++bsxe_test::checks();                                                           \
        if (!(x)) {                                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);            \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

namespace bsxe_test {
inline std::string show(const std::string &s) { return "\"" + s + "\""; }
inline std::string show(const char *s) { return s ? show(std::string(s)) : "null"; }
template <class T> std::string show(const T &v) { return std::to_string(static_cast<long long>(v)); }
}  // namespace bsxe_test

#define CHECK_EQ(a, b)                                                                   \
    do {                                                                                 \
        ++bsxe_test::checks();                                                           \
        auto bsxeA_ = (a);                                                               \
        auto bsxeB_ = (b);                                                               \
        if (!(bsxeA_ == bsxeB_)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s == %s (%s vs %s)\n", __FILE__,          \
                         __LINE__, #a, #b, bsxe_test::show(bsxeA_).c_str(),              \
                         bsxe_test::show(bsxeB_).c_str());                               \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

inline int finishSuite(const char *name, const char *extra = nullptr) {
    std::printf("{\"suite\":\"%s\",\"PASS\":%u,\"FAIL\":0%s%s}\n", name, bsxe_test::checks(),
                extra ? "," : "", extra ? extra : "");
    return 0;
}

#endif
