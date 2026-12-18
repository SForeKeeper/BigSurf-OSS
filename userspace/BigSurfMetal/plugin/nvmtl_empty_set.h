#ifndef NVMTL_EMPTY_SET_H
#define NVMTL_EMPTY_SET_H
#include <stdint.h>
#include <stdlib.h>

// #667: the shared empty stage set of bdfd094, behind a switch with a class mask, so the pipeline class that reads
// through its set while its slot mask is empty can be found on the Surface (3f77e2a took the branch out after menus
// and glass materials rendered plain white with it).
//
// bigsurf-metal-empty=M (a whole kern.bootargs token, decimal or 0x hex, bits within NVMTL_EMPTY_ALL; NVMTL_EMPTY=M
// overrides it for one process). Absent or malformed: the switch is off, no empty set is made and every draw takes
// the 3f77e2a path (set_empty 0). Present, even as 0: the two empty sets are made at Vulkan init (under 0x40 only)
// and WindowServer re-reads M from NVMTL_EMPTY_FILE when its mtime changes (checked at most every 250 ms), so one
// boot can step through class masks.
//
// A render stage is "capable" when bdfd094's condition holds for it, which is fixed per pipeline: its masks were read
// (gmask_ok, no compute bmask), it has no storage texture (stex_hi 0), no texel buffer in the pipeline (tbany; such a
// pipeline never reaches the branch) and its slot mask is empty. A capable stage has one class: one stage bit, one
// source bit and one kind bit. It takes the empty set when all three of its bits are in M.
enum {
    NVMTL_EMPTY_VERTEX   = 0x01,   // the vertex stage (set 0)
    NVMTL_EMPTY_FRAGMENT = 0x02,   // the fragment stage (set 1)
    NVMTL_EMPTY_BSN      = 0x04,   // the stage is a NIR-route container (bsn sidecar slot_mask)
    NVMTL_EMPTY_SPIRV    = 0x08,   // the stage is a SPIR-V module (nvmtl_spirv_bmask), nir-fallback or spirv route
    NVMTL_EMPTY_PLAIN    = 0x10,   // the pipeline is neither of the two kinds below
    NVMTL_EMPTY_LINKED   = 0x20,   // the pipeline has linked visible functions or a custom_effect function
    NVMTL_EMPTY_STEX     = 0x40,   // the pipeline's other stage has storage textures (not LINKED)
    NVMTL_EMPTY_ALL      = 0x7f,   // bdfd094's behaviour
    NVMTL_EMPTY_CELLS    = 12      // stage x source x kind
};
#define NVMTL_EMPTY_FILE "/tmp/nvmtl-empty-mask"

// The mask a token value spells (decimal or 0x hex up to the end of the token, no bit outside NVMTL_EMPTY_ALL), else -1.
static inline int nvmtl_empty_mask_of(const char *v)
{
    if (!v || !*v || *v == ' ' || *v == '\t' || *v == '\n' || *v == '-' || *v == '+') return -1;
    const int hex = v[0] == '0' && (v[1] == 'x' || v[1] == 'X');
    if (hex && !((v[2] >= '0' && v[2] <= '9') || (v[2] >= 'a' && v[2] <= 'f') || (v[2] >= 'A' && v[2] <= 'F'))) return -1;
    char *end = NULL;
    const unsigned long m = strtoul(v, &end, hex ? 16 : 10);
    if (end == v || !(*end == 0 || *end == ' ' || *end == '\t' || *end == '\n')) return -1;
    return m & ~(unsigned long)NVMTL_EMPTY_ALL ? -1 : (int)m;
}

// The class of stage `which` (0 vertex, 1 fragment), or 0 when the stage is not capable.
//   bsn: the stage is a container; linked: the pipeline links visible functions or names custom_effect;
//   stex_other: the other stage's stex_hi; empty_mask: the stage's slot mask is all zero.
static inline uint32_t nvmtl_empty_class(uint32_t which, int gmask_ok, int bmask_ok, uint32_t tbany, uint32_t stex_hi,
                                         int empty_mask, int bsn, int linked, uint32_t stex_other)
{
    if (which > 1 || !gmask_ok || bmask_ok || tbany || stex_hi || !empty_mask) return 0;
    return (which ? NVMTL_EMPTY_FRAGMENT : NVMTL_EMPTY_VERTEX) | (bsn ? NVMTL_EMPTY_BSN : NVMTL_EMPTY_SPIRV) |
           (linked ? NVMTL_EMPTY_LINKED : stex_other ? NVMTL_EMPTY_STEX : NVMTL_EMPTY_PLAIN);
}
// A capable stage of class cls takes the empty set under mask m.
static inline int nvmtl_empty_take(uint32_t m, uint32_t cls) { return cls && (cls & m) == cls; }
// Its counter cell 0..11: stage * 6 + source * 3 + kind; NVMTL_EMPTY_CELLS for cls 0.
static inline unsigned nvmtl_empty_cell(uint32_t cls)
{
    if (!cls) return NVMTL_EMPTY_CELLS;
    const unsigned st = (cls & NVMTL_EMPTY_FRAGMENT) ? 1 : 0, src = (cls & NVMTL_EMPTY_SPIRV) ? 1 : 0;
    const unsigned kind = (cls & NVMTL_EMPTY_LINKED) ? 1 : (cls & NVMTL_EMPTY_STEX) ? 2 : 0;
    return st * 6 + src * 3 + kind;
}
// The cell's name, e.g. "F/bsn/linked".
static inline const char *nvmtl_empty_cell_name(unsigned cell)
{
    static const char *const n[NVMTL_EMPTY_CELLS] = {
        "V/bsn/plain", "V/bsn/linked", "V/bsn/stex", "V/spv/plain", "V/spv/linked", "V/spv/stex",
        "F/bsn/plain", "F/bsn/linked", "F/bsn/stex", "F/spv/plain", "F/spv/linked", "F/spv/stex" };
    return cell < NVMTL_EMPTY_CELLS ? n[cell] : "none";
}
#endif
