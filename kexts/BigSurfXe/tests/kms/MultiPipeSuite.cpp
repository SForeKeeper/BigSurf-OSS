// SPDX-License-Identifier: MIT
// #675, #626: runs tests/kms/multipipe/predict_multipipe.py inside the suites.json host gate.
#include "../core/Check.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/wait.h>

int main() {
    const char *testsDir = std::getenv("BSXE_TESTS_DIR");
    std::string script;
    if (testsDir && testsDir[0] != '\0') {
        script = std::string(testsDir) + "/kms/multipipe/predict_multipipe.py";
    } else {
        std::string here(__FILE__);
        const auto slash = here.find_last_of('/');
        script = (slash == std::string::npos ? "." : here.substr(0, slash)) + "/multipipe/predict_multipipe.py";
    }

    std::string cmd = "python3 -I -B \"" + script + "\" 2>&1";
    FILE *fp = ::popen(cmd.c_str(), "r");
    CHECK(fp != nullptr);
    std::string out;
    char buf[256];
    while (std::fgets(buf, sizeof(buf), fp) != nullptr) {
        out += buf;
    }
    const int status = ::pclose(fp);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::fprintf(stderr, "%s\n", out.c_str());
    }
    CHECK(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), 0);
    CHECK(out.find("xe2 multipipe + dp link PASS") != std::string::npos);
    return finishSuite("kms-multipipe");
}
