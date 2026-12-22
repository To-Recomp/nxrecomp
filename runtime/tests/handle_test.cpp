#include "check.hpp"
#include "nxrt/kernel.hpp"

using namespace nxrt;

struct Obj : KObject { KType type() const override { return KType::ResourceLimit; } };

int main() {
    HandleTable t;
    auto a = std::make_shared<Obj>(), b = std::make_shared<Obj>();
    uint32_t ha = t.add(a), hb = t.add(b);
    // handle = index | linear id << 15, hand-computed: (idx 0, id 1) and (idx 1, id 2)
    CHECK_EQ(ha, 0x8000u);
    CHECK_EQ(hb, 0x10001u);
    CHECK(t.get(ha) == a); CHECK(t.get(hb) == b);
    CHECK_EQ(t.count(), 2u);
    CHECK(!t.get(0));
    CHECK(!t.get(0x8001));                  // right index, wrong id
    CHECK(!t.get(HandleTable::kPseudoThread));
    CHECK(t.remove(ha) == a);
    CHECK(!t.get(ha));                       // closed
    CHECK(!t.remove(ha));                    // double close
    uint32_t hc = t.add(std::make_shared<Obj>());
    CHECK_EQ(hc, 0x18000u);                  // slot 0 reused with a new linear id (3): the stale handle stays invalid
    CHECK(!t.get(ha));
    CHECK(t.get(hc));
    CHECK_EQ(t.count(), 2u);
    CHECK(t.get_as<Obj>(hc) != nullptr);
    // capacity
    HandleTable full; uint32_t last = 1;
    for (uint32_t i = 0; i < HandleTable::kCapacity && last; i++) last = full.add(std::make_shared<Obj>());
    CHECK(last != 0);
    CHECK_EQ(full.add(std::make_shared<Obj>()), 0u);
    TEST_MAIN_END();
}
