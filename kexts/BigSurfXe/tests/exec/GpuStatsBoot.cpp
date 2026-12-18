// SPDX-License-Identifier: MIT
// Runs the Xe service configuration against boot-argument and registry doubles.
#include <cassert>
#include <cstdint>
#include <cstring>

int bsxe_gpu_stats;
static const char *arguments;
static unsigned reads;

static const char *PE_boot_args() {
    reads++;
    return arguments;
}

// The pasted slice of BigSurfXe.cpp also holds bsxe_own_requested, which reads its own boot argument this way; it is
// not called here.
static bool PE_parse_boot_argn(const char *, void *, int) { return false; }

struct IOService {
    unsigned writes = 0;
    bool enabled = false;
    void setProperty(const char *key, bool value) {
        assert(std::strcmp(key, "BigSurfXeGPUStats") == 0);
        writes++;
        enabled = value;
    }
};

// SERVICE_CONFIG

int main() {
    const struct { const char *text; bool enabled; } cases[] = {
        {nullptr, false}, {"", false}, {"bigsurf-gpu-stats", false}, {"bigsurf-gpu-stats=", false},
        {"bigsurf-gpu-stats=0", false}, {"bigsurf-gpu-stats=10", false}, {"bigsurf-gpu-stats=0x1", false},
        {"bigsurf-gpu-stats=01", false}, {"bigsurf-gpu-stats=1", true}, {"x=bigsurf-gpu-stats=1", false},
        {"quiet\tbigsurf-gpu-stats=1 other", true}, {"bigsurf-gpu-stats bigsurf-gpu-stats=1", true},
        {"bigsurf-gpu-stats=0 bigsurf-gpu-stats=1", false},
    };
    for (const auto &input : cases) {
        IOService service;
        arguments = input.text;
        reads = 0;
        configureGpuStats(&service);
        assert(reads == 1 && service.writes == 1);
        assert(service.enabled == input.enabled);
        assert(bsxe_gpu_stats == service.enabled);
    }
}
