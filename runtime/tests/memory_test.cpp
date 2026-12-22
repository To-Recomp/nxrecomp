// Guest memory manager: map/unmap/query ordering, permission splitting, alias copy semantics.
#include "check.hpp"
#include "nxrt/memory.hpp"
#include <cstring>

using namespace nxrt;

int main() {
    GuestMemory m; std::string err;
    CHECK(m.init(err));
    if (g_failures) return 1;

    // Initially everything is free: one block from 0 to the end of the address space.
    MemInfo q = m.query(0x12345000);
    CHECK_EQ(q.type, (uint32_t)MT_Unmapped); CHECK_EQ(q.base, 0ull); CHECK_EQ(q.size, 1ull << 39);

    // Map code, adjacent data: separate blocks (different type/perm), adjacent same-kind blocks merge.
    CHECK_EQ(m.map_new(0x8000000, 0x3000, MT_CodeStatic, MP_RX), 0u);
    CHECK_EQ(m.map_new(0x8003000, 0x1000, MT_CodeStatic, MP_R), 0u);
    CHECK_EQ(m.map_new(0x8004000, 0x2000, MT_CodeMutable, MP_RW), 0u);
    q = m.query(0x8001000);
    CHECK_EQ(q.base, 0x8000000ull); CHECK_EQ(q.size, 0x3000ull); CHECK_EQ(q.type, (uint32_t)MT_CodeStatic); CHECK_EQ(q.perm, (uint32_t)MP_RX);
    q = m.query(0x8003000);
    CHECK_EQ(q.base, 0x8003000ull); CHECK_EQ(q.size, 0x1000ull); CHECK_EQ(q.perm, (uint32_t)MP_R);
    q = m.query(0x7FFF000);
    CHECK_EQ(q.type, (uint32_t)MT_Unmapped); CHECK_EQ(q.base, 0ull); CHECK_EQ(q.size, 0x8000000ull);
    q = m.query(0x8006000);
    CHECK_EQ(q.type, (uint32_t)MT_Unmapped); CHECK_EQ(q.base, 0x8006000ull);

    // Heap: two adjacent maps merge into a single reported block.
    uint64_t H = 0x2000000000ull;
    CHECK_EQ(m.map_new(H, 0x200000, MT_Heap, MP_RW), 0u);
    CHECK_EQ(m.map_new(H + 0x200000, 0x200000, MT_Heap, MP_RW), 0u);
    q = m.query(H + 0x1000);
    CHECK_EQ(q.base, H); CHECK_EQ(q.size, 0x400000ull);
    std::memset(m.host(H), 0xAB, 0x400000);
    CHECK_EQ(m.host(H)[0x3FFFFF], 0xAB);

    // errors
    CHECK_EQ(m.map_new(H + 0x100000, 0x1000, MT_Heap, MP_RW), rc::InvalidCurrentMemory);   // overlaps
    CHECK_EQ(m.map_new(H + 0x1, 0x1000, MT_Heap, MP_RW), rc::InvalidAddress);               // unaligned
    CHECK_EQ(m.map_new((1ull << 39) - 0x1000, 0x2000, MT_Heap, MP_RW), rc::InvalidMemoryRegion);
    CHECK_EQ(m.unmap(H, 0x1000, MT_Normal), rc::InvalidCurrentMemory);                       // wrong type
    CHECK_EQ(m.unmap(H + 0x400000, 0x1000), rc::InvalidCurrentMemory);                       // not mapped

    // Permission change splits the block in three, and merges back when restored.
    CHECK_EQ(m.set_permission(H + 0x1000, 0x2000, MP_R), 0u);
    q = m.query(H); CHECK_EQ(q.size, 0x1000ull); CHECK_EQ(q.perm, (uint32_t)MP_RW);
    q = m.query(H + 0x1000); CHECK_EQ(q.size, 0x2000ull); CHECK_EQ(q.perm, (uint32_t)MP_R);
    q = m.query(H + 0x3000); CHECK_EQ(q.base, H + 0x3000); CHECK_EQ(q.size, 0x400000ull - 0x3000);
    CHECK(!m.is_accessible(H + 0x1000, 0x2000, MP_W));
    CHECK(m.is_accessible(H, 0x1000, MP_RW));
    CHECK(!m.is_accessible(H, 0x3000, MP_RW));
    CHECK_EQ(m.set_permission(H + 0x1000, 0x2000, MP_RW), 0u);
    q = m.query(H); CHECK_EQ(q.size, 0x400000ull);
    CHECK_EQ(m.set_permission(0x8000000, 0x1000, MP_R), rc::InvalidCurrentMemory);           // code static cannot change
    CHECK_EQ(m.set_permission(H, 0x1000, MP_X), rc::InvalidNewMemoryPermission);

    // attribute
    CHECK_EQ(m.set_attribute(H, 0x1000, MA_Uncached, MA_Uncached), 0u);
    q = m.query(H); CHECK_EQ(q.attr, (uint32_t)MA_Uncached); CHECK_EQ(q.size, 0x1000ull);
    CHECK_EQ(m.set_attribute(H, 0x1000, MA_Uncached, 0), 0u);
    CHECK_EQ(m.query(H).size, 0x400000ull);

    // MapMemory alias: copy at map, src inaccessible, copy back at unmap.
    uint64_t S = 0x3000000000ull;
    std::memset(m.host(H), 0x11, 0x2000);
    CHECK_EQ(m.map_alias(S, H, 0x2000), 0u);
    q = m.query(S); CHECK_EQ(q.type, (uint32_t)MT_Stack); CHECK_EQ(q.perm, (uint32_t)MP_RW); CHECK_EQ(q.size, 0x2000ull);
    q = m.query(H); CHECK_EQ(q.perm, (uint32_t)MP_None); CHECK_EQ(q.size, 0x2000ull);
    CHECK_EQ(m.host(S)[0x1FFF], 0x11);
    CHECK_EQ(m.map_alias(S + 0x10000, H, 0x2000), rc::InvalidCurrentMemory);               // src no longer RW
    m.host(S)[5] = 0x77;
    CHECK_EQ(m.unmap_alias(S, H + 0x1000, 0x2000), rc::InvalidCurrentMemory);               // wrong src
    CHECK_EQ(m.unmap_alias(S, H, 0x2000), 0u);
    CHECK_EQ(m.host(H)[5], 0x77);
    CHECK_EQ(m.query(S).type, (uint32_t)MT_Unmapped);
    CHECK_EQ(m.query(H).perm, (uint32_t)MP_RW); CHECK_EQ(m.query(H).size, 0x400000ull);

    // unmap in the middle of a block splits it
    CHECK_EQ(m.unmap(H + 0x100000, 0x100000, MT_Heap), 0u);
    q = m.query(H); CHECK_EQ(q.size, 0x100000ull);
    q = m.query(H + 0x100000); CHECK_EQ(q.type, (uint32_t)MT_Unmapped); CHECK_EQ(q.size, 0x100000ull);
    q = m.query(H + 0x200000); CHECK_EQ(q.base, H + 0x200000); CHECK_EQ(q.size, 0x200000ull);
    CHECK(!m.is_mapped(H + 0xFF000, 0x2000));

    // free-space search
    uint64_t out = 0;
    CHECK(m.find_free(H, H + 0x1000000, 0x180000, H, out)); CHECK_EQ(out, H + 0x400000);        // hole too small
    CHECK(m.find_free(H, H + 0x1000000, 0x100000, H, out)); CHECK_EQ(out, H + 0x100000);
    CHECK(!m.find_free(H, H + 0x400000, 0x180000, H, out));

    // beyond the address space
    q = m.query(1ull << 39);
    CHECK_EQ(q.type, (uint32_t)MT_Reserved); CHECK_EQ(q.base, 1ull << 39);

    // decommitted memory is zero again when mapped anew
    CHECK_EQ(m.unmap(H, 0x100000, MT_Heap), 0u);
    CHECK_EQ(m.map_new(H, 0x1000, MT_Heap, MP_RW), 0u);
    CHECK_EQ(m.host(H)[5], 0);
    TEST_MAIN_END();
}
