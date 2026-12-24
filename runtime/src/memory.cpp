#include "nxrt/memory.hpp"
#include <algorithm>
#include <vector>

namespace nxrt {

bool GuestMemory::init(std::string& err) {
    if (!res_.reserve(kAsSize)) { err = "cannot reserve 512 GiB of address space for the guest"; return false; }
    map_.clear();
    map_[0] = Blk{};
    Blk sentinel; sentinel.type = MT_Reserved;
    map_[kAsSize] = sentinel;
    return true;
}

void GuestMemory::split_(uint64_t a) {
    auto it = map_.upper_bound(a);
    --it;
    if (it->first != a) map_[a] = it->second;
}

void GuestMemory::merge_(uint64_t lo, uint64_t hi) {
    auto it = map_.lower_bound(lo);
    if (it != map_.begin()) --it;
    while (it != map_.end()) {
        auto nx = std::next(it);
        if (nx == map_.end() || it->first > hi) break;
        if (nx->first != kAsSize && it->second == nx->second) map_.erase(nx);
        else it = nx;
    }
}

bool GuestMemory::range_all_(uint64_t addr, uint64_t size, uint32_t type, bool unmapped) const {
    if (size == 0 || addr + size > kAsSize || addr + size < addr) return false;
    auto it = map_.upper_bound(addr); --it;
    uint64_t end = addr + size;
    for (; it != map_.end() && it->first < end; ++it) {
        if (unmapped) { if (it->second.type != MT_Unmapped) return false; }
        else if (type == ~0u) { if (it->second.type == MT_Unmapped) return false; }
        else if (it->second.type != type) return false;
    }
    return true;
}

static bool aligned(uint64_t a, uint64_t s) { return (a % 0x1000) == 0 && (s % 0x1000) == 0 && s != 0; }

Result GuestMemory::map_new(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) {
    if (!aligned(addr, size)) return rc::InvalidAddress;
    std::lock_guard<std::mutex> lk(mtx_);
    if (addr + size > kAsSize || addr + size < addr) return rc::InvalidMemoryRegion;
    if (!range_all_(addr, size, 0, true)) return rc::InvalidCurrentMemory;
    if (!res_.commit(addr, size, host_prot_(perm))) return rc::OutOfMemory;
    split_(addr); split_(addr + size);
    for (auto it = map_.find(addr); it->first < addr + size; ++it) { it->second = Blk{}; it->second.type = type; it->second.perm = perm; }
    merge_(addr, addr + size);
    return rc::Success;
}

Result GuestMemory::unmap(uint64_t addr, uint64_t size, uint32_t expect) {
    if (!aligned(addr, size)) return rc::InvalidAddress;
    std::lock_guard<std::mutex> lk(mtx_);
    if (!range_all_(addr, size, expect, false)) return rc::InvalidCurrentMemory;
    res_.decommit(addr, size);
    split_(addr); split_(addr + size);
    for (auto it = map_.find(addr); it->first < addr + size; ++it) it->second = Blk{};
    merge_(addr, addr + size);
    return rc::Success;
}

static bool type_in(uint32_t t, std::initializer_list<uint32_t> l) { for (auto v : l) if (v == t) return true; return false; }

Result GuestMemory::map_alias(uint64_t dst, uint64_t src, uint64_t size) {
    if (!aligned(dst, size) || !aligned(src, size)) return rc::InvalidAddress;
    std::lock_guard<std::mutex> lk(mtx_);
    if (dst + size > kAsSize || src + size > kAsSize) return rc::InvalidMemoryRegion;
    if (!(src + size <= dst || dst + size <= src)) return rc::InvalidCombination;
    // every src block must be a MapAllowed type, RW, without IPC lock
    {
        auto it = map_.upper_bound(src); --it;
        for (; it != map_.end() && it->first < src + size; ++it)
            if (!type_in(it->second.type, {MT_CodeMutable, MT_Heap, MT_Normal}) || it->second.perm != MP_RW) return rc::InvalidCurrentMemory;
    }
    if (!range_all_(dst, size, 0, true)) return rc::InvalidCurrentMemory;
    if (!res_.commit(dst, size, kProtR | kProtW)) return rc::OutOfMemory;
    std::memcpy(host(dst), host(src), size);
    res_.commit(src, size, kProtNone);
    split_(src); split_(src + size); split_(dst); split_(dst + size);
    for (auto it = map_.find(src); it->first < src + size; ++it) it->second.perm = MP_None;
    for (auto it = map_.find(dst); it->first < dst + size; ++it) { it->second = Blk{}; it->second.type = MT_Stack; it->second.perm = MP_RW; }
    merge_(src, src + size); merge_(dst, dst + size);
    aliases_[dst] = Alias{src, size};
    return rc::Success;
}

Result GuestMemory::unmap_alias(uint64_t dst, uint64_t src, uint64_t size) {
    if (!aligned(dst, size) || !aligned(src, size)) return rc::InvalidAddress;
    std::lock_guard<std::mutex> lk(mtx_);
    auto a = aliases_.find(dst);
    if (a == aliases_.end() || a->second.src != src || a->second.size != size) return rc::InvalidCurrentMemory;
    if (!range_all_(dst, size, MT_Stack, false)) return rc::InvalidCurrentMemory;
    res_.commit(src, size, kProtR | kProtW);
    std::memcpy(host(src), host(dst), size);
    res_.decommit(dst, size);
    split_(src); split_(src + size); split_(dst); split_(dst + size);
    for (auto it = map_.find(src); it->first < src + size; ++it) it->second.perm = MP_RW;
    for (auto it = map_.find(dst); it->first < dst + size; ++it) it->second = Blk{};
    merge_(src, src + size); merge_(dst, dst + size);
    aliases_.erase(a);
    return rc::Success;
}

Result GuestMemory::set_permission(uint64_t addr, uint64_t size, uint32_t perm) {
    if (!aligned(addr, size)) return rc::InvalidAddress;
    if (perm != MP_None && perm != MP_R && perm != MP_RW) return rc::InvalidNewMemoryPermission;
    std::lock_guard<std::mutex> lk(mtx_);
    if (addr + size > kAsSize) return rc::InvalidMemoryRegion;
    {
        auto it = map_.upper_bound(addr); --it;
        for (; it != map_.end() && it->first < addr + size; ++it)
            if (!type_in(it->second.type, {MT_CodeMutable, MT_Heap, MT_Normal, MT_ModCodeMutable})) return rc::InvalidCurrentMemory;
    }
    res_.commit(addr, size, host_prot_(perm));
    split_(addr); split_(addr + size);
    for (auto it = map_.find(addr); it->first < addr + size; ++it) it->second.perm = perm;
    merge_(addr, addr + size);
    return rc::Success;
}

// MemoryAttribute bit 0x10 (PermissionLocked, firmware 19+): recorded, never enforced.
constexpr uint32_t kPermissionLocked = 0x10;

Result GuestMemory::set_attribute(uint64_t addr, uint64_t size, uint32_t mask, uint32_t value) {
    if (!aligned(addr, size)) return rc::InvalidAddress;
    if ((mask | value) != mask || (mask & ~uint32_t(MA_Uncached | kPermissionLocked)) != 0) return rc::InvalidCombination;
    std::lock_guard<std::mutex> lk(mtx_);
    if (addr + size > kAsSize) return rc::InvalidMemoryRegion;
    {
        auto it = map_.upper_bound(addr); --it;
        for (; it != map_.end() && it->first < addr + size; ++it)
            if ((mask & MA_Uncached) && !type_in(it->second.type, {MT_CodeMutable, MT_Heap, MT_Normal})) return rc::InvalidCurrentMemory;
    }
    split_(addr); split_(addr + size);
    for (auto it = map_.find(addr); it->first < addr + size; ++it) it->second.attr = (it->second.attr & ~mask) | value;
    merge_(addr, addr + size);
    return rc::Success;
}

Result GuestMemory::retype(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) {
    if (!aligned(addr, size)) return rc::InvalidAddress;
    std::lock_guard<std::mutex> lk(mtx_);
    if (!range_all_(addr, size, ~0u, false)) return rc::InvalidCurrentMemory;
    // Shared-memory views stay host-writable even when the guest may only read them: the host side
    // (hid, ...) publishes updates through them. Guest permission is what QueryMemory reports.
    res_.commit(addr, size, host_prot_(perm) | (type == MT_SharedMemory ? int(kProtW) : 0));
    split_(addr); split_(addr + size);
    for (auto it = map_.find(addr); it->first < addr + size; ++it) { it->second.type = type; it->second.perm = perm; }
    merge_(addr, addr + size);
    return rc::Success;
}

MemInfo GuestMemory::query(uint64_t addr) const {
    std::lock_guard<std::mutex> lk(mtx_);
    MemInfo mi;
    if (addr >= kAsSize) { mi.base = kAsSize; mi.size = 0 - kAsSize; mi.type = MT_Reserved; return mi; }
    auto it = map_.upper_bound(addr); --it;
    const Blk& b = it->second;
    auto lo = it;
    while (lo != map_.begin()) { auto p = std::prev(lo); if (p->second == b) lo = p; else break; }
    auto hi = std::next(it);
    while (hi->first != kAsSize && hi->second == b) ++hi;
    mi.base = lo->first; mi.size = hi->first - lo->first;
    mi.type = b.type; mi.attr = b.attr; mi.perm = b.perm; mi.ipc_refs = b.ipc; mi.device_refs = b.dev;
    return mi;
}

bool GuestMemory::is_mapped(uint64_t addr, uint64_t size) const {
    std::lock_guard<std::mutex> lk(mtx_);
    return range_all_(addr, size, ~0u, false);
}

bool GuestMemory::is_accessible(uint64_t addr, uint64_t size, uint32_t need) const {
    if (size == 0) return true;
    std::lock_guard<std::mutex> lk(mtx_);
    if (addr + size > kAsSize || addr + size < addr) return false;
    auto it = map_.upper_bound(addr); --it;
    for (; it != map_.end() && it->first < addr + size; ++it)
        if (it->second.type == MT_Unmapped || (it->second.perm & need) != need) return false;
    return true;
}

uint64_t GuestMemory::mapped_bytes() const {
    std::lock_guard<std::mutex> lk(mtx_);
    uint64_t total = 0;
    for (auto it = map_.begin(); std::next(it) != map_.end(); ++it) {
        uint32_t t = it->second.type;
        if (t == MT_Heap || t == MT_Normal || t == MT_SharedMemory || t == MT_TransferMemory || t == MT_Stack)
            total += std::next(it)->first - it->first;
    }
    return total;
}

bool GuestMemory::find_free(uint64_t lo, uint64_t hi, uint64_t size, uint64_t hint, uint64_t& out) const {
    std::lock_guard<std::mutex> lk(mtx_);
    uint64_t pos = std::max(lo, align_up(hint, kPage));
    while (pos + size <= hi) {
        auto it = map_.upper_bound(pos); --it;
        // walk blocks from pos; find first mapped block overlapping [pos, pos+size)
        bool ok = true;
        for (auto j = it; j != map_.end() && j->first < pos + size; ++j) {
            if (j->second.type != MT_Unmapped) { pos = align_up(std::next(j)->first, kPage); ok = false; break; }
        }
        if (ok) { out = pos; return true; }
    }
    return false;
}

} // namespace nxrt
