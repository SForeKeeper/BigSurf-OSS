#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TrackpadDimensions.hpp"
#include <cassert>
#include <cstdio>
int main() {
    using TypeCover::validDimensions;
    assert(validDimensions(3200, 1800, 12000, 7000));
    assert(validDimensions(1, 1, 1, 1));
    assert(!validDimensions(0, 1800, 12000, 7000));
    assert(!validDimensions(3200, 0, 12000, 7000));
    assert(!validDimensions(3200, 1800, 0, 7000));
    assert(!validDimensions(3200, 1800, 12000, 0));
    assert(!validDimensions(0xffffffffU, 1800, 12000, 7000));
    assert(!validDimensions(3200, 1800, 12000, 0x80000000U));
    puts("Publication dimensions: positive maxima required; zero/wrapped negative rejected");
}
