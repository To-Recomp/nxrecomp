// nvdrv device layer shared with the NVN implementation: handle/address-space state lives in NvState.
#pragma once
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "nxrt/kernel.hpp"

namespace nxrt {

namespace nv {   // nvdrv result codes
constexpr uint32_t Success = 0, NotImplemented = 1, NotSupported = 2, NotInitialized = 3, BadParameter = 4, Timeout = 5,
    InsufficientMemory = 6, ReadOnlyAttribute = 7, InvalidState = 8, InvalidAddress = 9, InvalidSize = 10, BadValue = 11,
    AlreadyAllocated = 13, Busy = 14, ResourceError = 15, CountMismatch = 16, IoctlFailed = 0x3000F;
}

struct NvIoctl { uint32_t code; uint8_t nr; uint8_t type; uint32_t size; uint32_t dir; };

struct NvMapHandle {
    uint32_t size = 0, align = 0, flags = 0; uint8_t kind = 0; bool allocated = false; int refs = 1;
    uint64_t address = 0;           // guest address of the backing memory
    uint32_t dev_addr = 0; int pins = 0;   // device address a video engine uses (nvhost MAP_CMD_BUFFER), reference count
};

class NvDevice {
public:
    NvDevice(Process& p, const char* path) : proc(p), path(path) {}
    virtual ~NvDevice() = default;
    // `data` holds the argument block (n bytes, read-write); `inl` is the inline output buffer of Ioctl3 (may be null).
    virtual uint32_t ioctl(const NvIoctl& io, uint8_t* data, size_t n, uint8_t* inl, size_t inl_n) = 0;
    virtual std::shared_ptr<KReadableEvent> query_event(uint32_t) { return nullptr; }
    [[noreturn]] uint32_t unsupported(const NvIoctl& io);
    Process& proc;
    std::string path;
};

struct GpuMapping { uint64_t va = 0, size = 0, guest = 0; int32_t kind = 0, handle = 0; uint32_t page_size = 0; bool allocated_va = false; };

struct NvState {
    explicit NvState(Process&) {}
    std::mutex mtx;
    std::map<int32_t, std::shared_ptr<NvDevice>> fds;
    int32_t next_fd = 1;
    std::map<int32_t, NvMapHandle> maps;
    int32_t next_map = 0x100;
    uint32_t next_dev = 0x10000000;                     // next device address handed out to a pinned handle
    uint32_t next_syncpoint = 1;
    // GPU virtual address space (single, first fit over [0x20000000, 2^37)).
    std::map<uint64_t, uint64_t> va_used;               // start -> size of allocated ranges
    std::map<uint64_t, uint64_t> va_reservations;       // AllocSpace reservations (offset -> size)
    std::map<uint64_t, GpuMapping> gpu_maps;            // gpu va -> mapping
    uint64_t alloc_va(uint64_t size, uint32_t page, uint64_t) {
        uint64_t align = page ? page : 0x1000, pos = 0x20000000ull;
        size = (size + align - 1) & ~(align - 1);
        for (auto& [s, z] : va_used) {
            pos = (pos + align - 1) & ~(align - 1);
            if (pos + size <= s) break;
            if (s + z > pos) pos = s + z;
        }
        pos = (pos + align - 1) & ~(align - 1);
        if (pos + size > (1ull << 37)) return 0;
        va_used[pos] = size;
        return pos;
    }
    void reserve_va(uint64_t at, uint64_t size) { if (size) va_used[at] = size; }
    void free_va(uint64_t at, uint64_t) { va_used.erase(at); }
};
NvState& nv_state(Process& p);
std::shared_ptr<NvDevice> nv_open(Process& p, const std::string& path);

} // namespace nxrt
