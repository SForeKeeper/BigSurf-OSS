#ifndef TYPECOVER_TRACKPAD_DIMENSIONS_HPP
#define TYPECOVER_TRACKPAD_DIMENSIONS_HPP
#include <stdint.h>
namespace TypeCover {
// HID axis maxima are signed. Reject zero and wrapped negative values before
// exposing dimensions to clients that divide by the logical maxima.
inline bool validDimensions(uint32_t logicalX, uint32_t logicalY,
                            uint32_t physicalX, uint32_t physicalY) {
    return logicalX && logicalX <= 0x7fffffffU &&
           logicalY && logicalY <= 0x7fffffffU &&
           physicalX && physicalX <= 0x7fffffffU &&
           physicalY && physicalY <= 0x7fffffffU;
}
}
#endif
