// SPDX-License-Identifier: MIT
#include "GpuBuffer.hpp"

namespace BigSurfGpu {
Result RamBuffer::allocate(uint64_t bytes) {
    if (allocated_) return Result::Busy;
    if (!validPages({0, bytes})) return Result::Invalid;
    // Even an unsuccessful backend allocation can leave resources to clean up.
    allocated_ = true;
    auto result = ram_.allocate(bytes);
    if (result != Result::Ok) {
        if (ram_.release() == Result::Ok) allocated_ = false;
        return result;
    }
    bytes_ = bytes;
    return Result::Ok;
}
Result RamBuffer::bind(uint64_t alignment, uint8_t pat) {
    if (!allocated_ || !bytes_) return Result::NotReady;
    if (mapping_.state != MappingState::Empty) return Result::Busy;
    auto result = ggtt_.reserve(bytes_, alignment, mapping_);
    if (result != Result::Ok) return result;
    result = ram_.publishCpuWrites();
    if (result == Result::Ok)
        result = ggtt_.bind(mapping_, ram_.devicePages(), bytes_ / pageSize, pat);
    // Pre-write validation/publication failure leaves a releasable reservation.
    // A failed hardware write leaves Faulted and must never release backing.
    if (result != Result::Ok && mapping_.state == MappingState::Reserved)
        ggtt_.discard(mapping_);
    return result;
}
Result RamBuffer::publishCpuWrites() {
    if (!allocated_ || !bytes_ || mapping_.state == MappingState::Faulted)
        return Result::NotReady;
    return ram_.publishCpuWrites();
}
Result RamBuffer::unmap() {
    if (!allocated_) return Result::Ok;
    if (mapping_.state == MappingState::Faulted) return Result::Fault;
    if (mapping_.state == MappingState::Bound) {
        auto result = ggtt_.unbind(mapping_);
        if (result != Result::Ok) return result;
        result = ggtt_.verifyCleared(mapping_);
        if (result != Result::Ok) return result;
    }
    if (mapping_.state == MappingState::Reserved) {
        auto result = ggtt_.discard(mapping_);
        if (result != Result::Ok) return result;
    }
    return Result::Ok;
}
Result RamBuffer::close() {
    if (!allocated_) return Result::Ok;
    auto detached=unmap();
    if(detached!=Result::Ok) return detached;
    auto result = ram_.release();
    if (result == Result::Ok) { allocated_ = false; bytes_ = 0; }
    return result;
}
}
