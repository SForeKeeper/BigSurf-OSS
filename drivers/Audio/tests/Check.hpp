// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace Check {
inline int &failures() { static int n = 0; return n; }
inline std::vector<std::pair<std::string, std::function<void()>>> &tests() {
    static std::vector<std::pair<std::string, std::function<void()>>> t; return t;
}
struct Register { Register(const char *name, std::function<void()> f) { tests().emplace_back(name, std::move(f)); } };
inline int run() {
    for (auto &t : tests()) {
        const int before = failures();
        t.second();
        std::printf("%s %s\n", failures() == before ? "ok  " : "FAIL", t.first.c_str());
    }
    std::printf("%zu tests, %d failed checks\n", tests().size(), failures());
    return failures() ? 1 : 0;
}
}  // namespace Check

#define CHECK(cond) do { if (!(cond)) { ++Check::failures(); std::printf("  %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define TEST_CAT2(a, b) a##b
#define TEST_CAT(a, b) TEST_CAT2(a, b)
#define TEST(name) static void name(); static Check::Register TEST_CAT(reg_, name)(#name, name); static void name()
