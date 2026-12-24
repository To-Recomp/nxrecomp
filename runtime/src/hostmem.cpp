#include "nxrt/hostmem.hpp"
#include <cinttypes>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#else
#include <sys/mman.h>
#include <cstdio>
#endif

namespace nxrt {

#if defined(_WIN32)
static DWORD win_prot(int p) {
    bool r = p & kProtR, w = p & kProtW, x = p & kProtX;
    if (x) return w ? PAGE_EXECUTE_READWRITE : (r ? PAGE_EXECUTE_READ : PAGE_EXECUTE);
    if (w) return PAGE_READWRITE;
    if (r) return PAGE_READONLY;
    return PAGE_NOACCESS;
}
bool HostReservation::reserve(uint64_t size) {
    void* p = VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
    if (!p) return false;
    base_ = static_cast<uint8_t*>(p); size_ = size; return true;
}
void HostReservation::release() {
    if (base_) VirtualFree(base_, 0, MEM_RELEASE);
    base_ = nullptr; size_ = 0;
}
bool HostReservation::commit(uint64_t off, uint64_t size, int prot) {
    if (off + size > size_) return false;
    void* p = VirtualAlloc(base_ + off, size, MEM_COMMIT, win_prot(prot));
    if (!p) return false;
    DWORD old;
    return VirtualProtect(base_ + off, size, win_prot(prot), &old) != 0;
}
bool HostReservation::decommit(uint64_t off, uint64_t size) {
    if (off + size > size_) return false;
    return VirtualFree(base_ + off, size, MEM_DECOMMIT) != 0;
}
#else
static int posix_prot(int p) {
    return ((p & kProtR) ? PROT_READ : 0) | ((p & kProtW) ? PROT_WRITE : 0) | ((p & kProtX) ? PROT_EXEC : 0);
}
bool HostReservation::reserve(uint64_t size) {
    void* p = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return false;
    base_ = static_cast<uint8_t*>(p); size_ = size; return true;
}
void HostReservation::release() {
    if (base_) munmap(base_, size_);
    base_ = nullptr; size_ = 0;
}
bool HostReservation::commit(uint64_t off, uint64_t size, int prot) {
    if (off + size > size_) return false;
    return mprotect(base_ + off, size, posix_prot(prot)) == 0;
}
bool HostReservation::decommit(uint64_t off, uint64_t size) {
    if (off + size > size_) return false;
    void* p = mmap(base_ + off, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    return p != MAP_FAILED;
}
#endif

uint64_t host_resident_bytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS c{};
    return GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof c) ? uint64_t(c.WorkingSetSize) : 0;
#elif defined(__linux__)
    uint64_t pages = 0; unsigned long total = 0;
    if (std::FILE* f = std::fopen("/proc/self/statm", "r")) { if (std::fscanf(f, "%lu %" SCNu64, &total, &pages) != 2) pages = 0; std::fclose(f); }
    return pages * 4096;
#else
    return 0;
#endif
}

HostReservation::~HostReservation() { release(); }

} // namespace nxrt
