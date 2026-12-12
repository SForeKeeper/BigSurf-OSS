#ifndef BIGSURF_MEI_RECEIVE_HPP
#define BIGSURF_MEI_RECEIVE_HPP
#include <stdint.h>
namespace BigSurfMEI {
// This legacy client's offsets and callback lengths are 16-bit. Validate before
// narrowing. See SurfaceManagementEngineClient.hpp:rx_cache_pos and
// MEIClientMessage::len; the transport's UInt16 addition must not wrap first.
inline bool receiveFits(uint32_t capacity,uint32_t used,uint32_t incoming) {
    return capacity && capacity<=0xffff && used<=capacity && incoming<=capacity-used;
}
}
#endif
