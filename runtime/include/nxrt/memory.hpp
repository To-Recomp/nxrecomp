// Guest address space (AS39): one host reservation plus the Horizon memory-state map
// (what QueryMemory reports). All operations are thread-safe.
#pragma once
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include "nxrt/hostmem.hpp"
#include "nxrt/context.hpp"

namespace nxrt {

using Result = uint32_t;

// Horizon MemoryType as reported by svcQueryMemory (low 8 bits of MemoryInfo.type).
enum MemType : uint32_t {
    MT_Unmapped = 0x00, MT_Io = 0x01, MT_Normal = 0x02, MT_CodeStatic = 0x03, MT_CodeMutable = 0x04,
    MT_Heap = 0x05, MT_SharedMemory = 0x06, MT_ModCodeStatic = 0x08, MT_ModCodeMutable = 0x09,
    MT_IpcBuffer0 = 0x0A, MT_Stack = 0x0B, MT_ThreadLocal = 0x0C, MT_TransferMemoryIsolated = 0x0D,
    MT_TransferMemory = 0x0E, MT_ProcessMemory = 0x0F, MT_Reserved = 0x10, MT_IpcBuffer1 = 0x11,
    MT_IpcBuffer3 = 0x12, MT_KernelStack = 0x13, MT_CodeReadOnly = 0x14, MT_CodeWritable = 0x15,
};
// MemoryPermission (R=1 W=2 X=4). DontCare (0x10000000) is only valid as an argument.
enum MemPerm : uint32_t { MP_None = 0, MP_R = 1, MP_W = 2, MP_RW = 3, MP_X = 4, MP_RX = 5, MP_DontCare = 0x10000000 };
// MemoryAttribute bits.
enum MemAttr : uint32_t { MA_Locked = 1, MA_IpcLocked = 2, MA_DeviceShared = 4, MA_Uncached = 8 };

// Horizon kernel result codes (module 1).
namespace rc {
constexpr Result Success = 0;
constexpr Result OutOfSessions = 0xE01, InvalidArgument = 0x1C01, NotImplemented = 0x4201,
    NoSynchronizationObject = 0x7201, TerminationRequested = 0x7601, InvalidSize = 0xCA01,
    InvalidAddress = 0xCC01, OutOfResource = 0xCE01, OutOfMemory = 0xD001, OutOfHandles = 0xD201,
    InvalidCurrentMemory = 0xD401, InvalidNewMemoryPermission = 0xD801, InvalidMemoryRegion = 0xDC01,
    InvalidPriority = 0xE001, InvalidCoreId = 0xE201, InvalidHandle = 0xE401, InvalidPointer = 0xE601,
    InvalidCombination = 0xE801, TimedOut = 0xEA01, Cancelled = 0xEC01, OutOfRange = 0xEE01,
    InvalidEnumValue = 0xF001, NotFound = 0xF201, Busy = 0xF401, SessionClosed = 0xF601,
    NotHandled = 0xF801, InvalidState = 0xFA01, ReservedUsed = 0xFC01, NotSupported = 0xFE01,
    PortClosed = 0x10601, LimitReached = 0x10801;
}

struct MemInfo {
    uint64_t base = 0, size = 0;
    uint32_t type = 0, attr = 0, perm = 0, ipc_refs = 0, device_refs = 0;
};

class GuestMemory {
public:
    static constexpr uint64_t kAsSize = 1ull << 39;
    static constexpr uint64_t kPage = 0x1000;

    GuestMemory() = default;
    // Reserve the whole 512 GiB. Returns false (with `err`) if the host refuses.
    bool init(std::string& err);
    uint8_t* base() const { return res_.base(); }
    uint8_t* host(uint64_t addr) const { return res_.base() + addr; }

    // ---- state-changing operations (all validate like the kernel; return Horizon results) ------
    // Map fresh zero-filled memory of `type` into a completely unmapped range.
    Result map_new(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm);
    // Unmap a range that is entirely mapped with one of `expect_type` (any if expect_type==~0u).
    Result unmap(uint64_t addr, uint64_t size, uint32_t expect_type = ~0u);
    // svcMapMemory: dst (unmapped) becomes Stack RW with a copy of src; src (Normal/Heap RW) becomes
    // inaccessible. The host space is flat, so the two ranges do not alias: content is copied at
    // map time and copied back at unmap time (guest code must not touch src meanwhile, which the
    // kernel guarantees by making it inaccessible).
    Result map_alias(uint64_t dst, uint64_t src, uint64_t size);
    Result unmap_alias(uint64_t dst, uint64_t src, uint64_t size);
    Result set_permission(uint64_t addr, uint64_t size, uint32_t perm);
    Result set_attribute(uint64_t addr, uint64_t size, uint32_t mask, uint32_t value);
    // Change the type of an already mapped range (used by the process loader for code segments).
    Result retype(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm);

    // ---- queries -----------------------------------------------------------------------------
    MemInfo query(uint64_t addr) const;                 // merged block containing addr
    bool is_mapped(uint64_t addr, uint64_t size) const; // entire range mapped (any type, any perm)
    bool is_accessible(uint64_t addr, uint64_t size, uint32_t need_perm) const; // range has perm bits
    uint64_t mapped_bytes() const;                      // sum of non-code, non-thread-local memory
    // Find a free (unmapped) page-aligned hole of `size` inside [lo, hi), searching upward from `hint`.
    bool find_free(uint64_t lo, uint64_t hi, uint64_t size, uint64_t hint, uint64_t& out) const;

    // ---- host copies ---------------------------------------------------------------------------
    template <class T> T read(uint64_t a) const { T v; std::memcpy(&v, host(a), sizeof(T)); return v; }
    template <class T> void write(uint64_t a, const T& v) { std::memcpy(host(a), &v, sizeof(T)); }

private:
    struct Blk { uint32_t type = 0, perm = 0, attr = 0, ipc = 0, dev = 0;
        bool operator==(const Blk& o) const { return type == o.type && perm == o.perm && attr == o.attr && ipc == o.ipc && dev == o.dev; } };
    using Map = std::map<uint64_t, Blk>;
    void split_(uint64_t a);
    void merge_(uint64_t lo, uint64_t hi);
    bool range_all_(uint64_t addr, uint64_t size, uint32_t type_or_all, bool unmapped) const;
    static int host_prot_(uint32_t perm) { return int(perm & 7); }
    struct Alias { uint64_t src, size; };

    HostReservation res_;
    mutable std::mutex mtx_;
    Map map_;
    std::map<uint64_t, Alias> aliases_;   // dst -> src
};

constexpr uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
constexpr uint64_t align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }

} // namespace nxrt
