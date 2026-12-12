// SPDX-License-Identifier: MIT
#pragma once
#include "GpuMemory.hpp"

namespace BigSurfGpu {
// One backend per buffer. allocate() returns a complete, validated DMA page list
// or retains any partially acquired resources until release() succeeds. Neither
// destruction nor an allocation error is permission to free GPU-visible RAM.
class RamIo {
public:
    virtual Result allocate(uint64_t bytes) = 0;
    virtual const uint64_t *devicePages() const = 0;
    virtual Result publishCpuWrites() = 0;
    virtual Result release() = 0;
protected:
    ~RamIo() = default;
};

// #103: a second GGTT binding of another buffer's pages (same RAM, another
// GPU address). It owns no backing: allocate() only checks the size, release()
// forgets the borrowed source. The service pins the source while it exists.
class AliasRam final : public RamIo {
public:
    void borrow(RamIo *source, uint64_t bytes) { source_ = source; bytes_ = bytes; }
    Result allocate(uint64_t bytes) override {
        return source_ && bytes && bytes == bytes_ ? Result::Ok : Result::Invalid;
    }
    const uint64_t *devicePages() const override { return source_ ? source_->devicePages() : nullptr; }
    Result publishCpuWrites() override { return source_ ? source_->publishCpuWrites() : Result::NotReady; }
    Result release() override { source_ = nullptr; bytes_ = 0; return Result::Ok; }
private:
    RamIo *source_ = nullptr;
    uint64_t bytes_ = 0;
};

// Controller-serialized lifecycle shared by scanout and DPT allocations. The
// owner must close successfully before destroying this and its backend. A
// fault deliberately leaves the DMA allocation and reservation alive; only a
// separately proven device reset/quiescence can make recovery safe.
class RamBuffer final {
public:
    RamBuffer(RamIo &ram, Ggtt &ggtt) : ram_(ram), ggtt_(ggtt) {}
    RamBuffer(const RamBuffer &) = delete;
    RamBuffer &operator=(const RamBuffer &) = delete;
    Result allocate(uint64_t bytes);
    Result bind(uint64_t alignment, uint8_t pat);
    Result publishCpuWrites();
    Result verify(uint8_t pat) { return ggtt_.verify(mapping_,ram_.devicePages(),bytes_/pageSize,pat); }
    Result retain() { return ggtt_.retain(mapping_); }
    Result releaseUser() { return ggtt_.releaseUser(mapping_); }
    // GGTT-only half of close(), suitable for a command gate. DMA completion
    // and backing release must run outside the workloop gate via close().
    Result unmap();
    uint32_t users() const { return mapping_.users; }
    Result close();
    bool allocated() const { return allocated_; }
    MappingState state() const { return mapping_.state; }
    uint64_t gpuAddress() const {
        return mapping_.state == MappingState::Bound ? mapping_.reservation.range.base : 0;
    }
private:
    RamIo &ram_;
    Ggtt &ggtt_;
    Mapping mapping_;
    uint64_t bytes_ = 0;
    bool allocated_ = false;
};
}
