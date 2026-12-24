// Host virtual-memory reservation: the one portable abstraction over mmap / VirtualAlloc.
// The guest address space is a single reservation; pages are committed on demand.
#pragma once
#include <cstdint>
#include <cstddef>

namespace nxrt {

// Host protection bits (same numeric values as the Horizon MemoryPermission R/W/X bits).
enum HostProt : int { kProtNone = 0, kProtR = 1, kProtW = 2, kProtX = 4 };

class HostReservation {
public:
    HostReservation() = default;
    ~HostReservation();
    HostReservation(const HostReservation&) = delete;
    HostReservation& operator=(const HostReservation&) = delete;

    // Reserve `size` bytes of address space, inaccessible, no commit charge. Returns false on failure.
    bool reserve(uint64_t size);
    void release();

    uint8_t* base() const { return base_; }
    uint64_t size() const { return size_; }

    // Make [off, off+size) usable with `prot` (page aligned). Newly committed pages read as zero;
    // already committed pages keep their contents. prot may be kProtNone (committed, inaccessible).
    bool commit(uint64_t off, uint64_t size, int prot);
    // Return the pages to the reserved-and-inaccessible state, dropping their contents.
    bool decommit(uint64_t off, uint64_t size);

    static constexpr uint64_t kPage = 0x1000;
private:
    uint8_t* base_ = nullptr;
    uint64_t size_ = 0;
};

// Physical memory the process holds now (resident set / working set), in bytes; 0 when the platform does not say. For the diagnostics that watch memory growth.
uint64_t host_resident_bytes();

} // namespace nxrt
