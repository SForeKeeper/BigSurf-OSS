// #711: the fragment texture-slot null mask (plugin/nvmtl_null_mask.h): a nil bind sets the slot's bit, a real bind
// clears it, slots outside the 32-bit mask leave it alone, and the mask is pushed only when it changes.
//   xcrun clang -fsanitize=address,undefined -Wall -Wextra -Werror tests/NullMaskTests.c -o NullMaskTests
//   ./NullMaskTests
#include <assert.h>
#include <stdint.h>

#include "../plugin/nvmtl_null_mask.h"

int main(void)
{
    uint32_t m = 0;
    assert(nvmtl_null_mask_bind(m, 3, 0) == (1u << 3));          // nil on slot 3
    m = nvmtl_null_mask_bind(m, 3, 0);
    assert(nvmtl_null_mask_bind(m, 3, 1) == 0);                  // a real bind clears it
    m = 0;                                                       // a fresh mask
    m = nvmtl_null_mask_bind(m, 0, 0);                           // nil on slot 0
    m = nvmtl_null_mask_bind(m, 31, 0);                          // the last slot in the mask
    assert(m == ((1u << 0) | (1u << 31)));
    assert(nvmtl_null_mask_bind(m, 32, 0) == m);                 // outside the mask: unchanged
    assert(nvmtl_null_mask_bind(m, 100, 1) == m);
    assert(nvmtl_null_mask_bind(m, 31, 1) == (1u << 0));
    assert(nvmtl_null_mask_push(0xffffffffu, 0) == 1);           // first draw of a command buffer always pushes
    assert(nvmtl_null_mask_push(0, 0) == 0);                     // unchanged: no push
    assert(nvmtl_null_mask_push(0, 1u << 4) == 1);               // a nil bind changed it
    return 0;
}
