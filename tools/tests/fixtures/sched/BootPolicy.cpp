// The installer test substitutes a daemon's first selector-0 message for its executable.
// Emit the current daemon's policy, or submit the bytes selected at boot to the kext's channel.
#include "Rules.hpp"
#include "Control.hpp"
#include <cstdio>
#include <cstring>

int main(int argc, char **argv) {
    using namespace bss;
    if (argc == 2 && !strcmp(argv[1], "publish")) {
        const PolicyInput input = makeInput(Rules{}, PolicyMode::Performance, 1, {}, nullptr);
        return fwrite(&input, sizeof(input), 1, stdout) != 1;
    }
    PolicyInput input {};
    const size_t size = fread(&input, 1, sizeof(input), stdin);
    Channel channel {};
    auto resolve = [](int32_t, uint64_t, int32_t) -> uint64_t { return 0; };
    auto sync = [] {};
    const auto error = channel.daemon(input, size, DefaultTopology, 1, 1, 1, resolve, sync);
    printf("policy v%u, %zu bytes, %s, publications=%u rejections=%u\n",
           input.version, size, inputErrorName(error), channel.publications, channel.rejections);
    return error != InputError::None || channel.publications != 1 || channel.rejections != 0 ||
           !channel.published->enabled || channel.published->mode != PolicyMode::Performance;
}
