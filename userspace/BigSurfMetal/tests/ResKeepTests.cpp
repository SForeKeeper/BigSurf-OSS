#include <cassert>
#include <cstdint>
#include "../plugin/nvmtl_res_keep.h"

// The encoder's use: skip the add when the rule allows it, otherwise add and note.
static bool bind(nvmtl_res_keep *k, uint64_t gen, int fragment, uint32_t index, bool same) {
    if (nvmtl_res_keep_skip(k, gen, fragment, index, same)) return false;   // no add
    nvmtl_res_keep_note(k, fragment, index);
    return true;                                                            // added
}

int main() {
    {   // The first bind adds; the same buffer again at the same index does not.
        nvmtl_res_keep k{};
        assert(bind(&k, 0, 0, 3, false));
        assert(!bind(&k, 0, 0, 3, true));
    }
    {   // Another buffer at that index is added; the vertex and fragment bits are separate.
        nvmtl_res_keep k{};
        assert(bind(&k, 0, 0, 3, false));
        assert(bind(&k, 0, 0, 3, false));
        assert(bind(&k, 0, 1, 3, true));
        assert(!bind(&k, 0, 1, 3, true));
    }
    {   // Members left the set (a part took them): the next bind of the same buffer adds it again.
        nvmtl_res_keep k{};
        assert(bind(&k, 5, 0, 0, false));
        assert(!bind(&k, 5, 0, 0, true));
        assert(bind(&k, 6, 0, 0, true));
        assert(!bind(&k, 6, 0, 0, true));
        assert(bind(&k, 6, 1, 1, false));          // a generation change voids the fragment bits too
        assert(bind(&k, 7, 1, 1, true));
    }
    {   // setBytes at an index forgets it: the buffer bound there after it is added even if it was there before.
        nvmtl_res_keep k{};
        assert(bind(&k, 0, 0, 2, false));
        nvmtl_res_keep_forget(&k, 0, 2);
        assert(bind(&k, 0, 0, 2, true));
    }
    {   // An index past the slots never skips.
        nvmtl_res_keep k{};
        assert(bind(&k, 0, 0, NVMTL_RES_KEEP_SLOTS, false));
        assert(bind(&k, 0, 0, NVMTL_RES_KEEP_SLOTS, true));
        assert(bind(&k, 0, 0, 31, false) && !bind(&k, 0, 0, 31, true));
    }
    return 0;
}
