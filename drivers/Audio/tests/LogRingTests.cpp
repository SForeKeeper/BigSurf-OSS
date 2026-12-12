// SPDX-License-Identifier: BSD-3-Clause
// The log ring the kext publishes as BigSurfAudioLog: lines oldest first, the
// oldest dropped once it is full, a long line cut.
#include "Check.hpp"
#include "../LogRing.hpp"
#include <cstdio>
#include <memory>
#include <string>

using namespace BigSurfAudio;

TEST(lines_are_kept_in_order_without_their_newline) {
    auto ring = std::make_unique<LogRing>();
    *ring = LogRing();
    ring->add("BigSurfAudio: A2 ok\n");
    ring->add("BigSurfAudio: A3 ok");
    CHECK(ring->count() == 2 && ring->dropped() == 0);
    CHECK(std::string(ring->at(0)) == "BigSurfAudio: A2 ok" && std::string(ring->at(1)) == "BigSurfAudio: A3 ok");
}

TEST(a_full_ring_drops_the_oldest_lines) {
    auto ring = std::make_unique<LogRing>();
    *ring = LogRing();
    char text[32];
    for (unsigned i = 0; i < LogRing::kLines + 5; ++i) {
        std::snprintf(text, sizeof(text), "line %u\n", i);
        ring->add(text);
    }
    CHECK(ring->count() == LogRing::kLines && ring->dropped() == 5);
    CHECK(std::string(ring->at(0)) == "line 5");
    std::snprintf(text, sizeof(text), "line %u", LogRing::kLines + 4);
    CHECK(std::string(ring->at(LogRing::kLines - 1)) == text);
}

TEST(a_long_line_is_cut_to_the_line_size) {
    auto ring = std::make_unique<LogRing>();
    *ring = LogRing();
    const std::string big(2 * LogRing::kLineBytes, 'x');
    ring->add(big.c_str());
    ring->add("next");
    CHECK(std::string(ring->at(0)) == std::string(LogRing::kLineBytes - 1, 'x') && std::string(ring->at(1)) == "next");
}

int main() { return Check::run(); }
