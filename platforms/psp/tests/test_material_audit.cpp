#include "vk_material_audit.hpp"
#include "check.hpp"

#include <sstream>

int main() {
    mhf::psp::vkimpl::MaterialAudit audit;
    MHF_CHECK(!audit.enabled());
    std::istringstream input("deadbeef 7 B\n12345678 10 D\n");
    MHF_CHECK(audit.load(input));
    auto tint = [&](const char *mode, unsigned current, unsigned hash = 0xdeadbeef) {
        audit.init(false, mode);
        return audit.observe(1, 142, 13, "area", hash, 0, 64, 64, 5, 0, current);
    };
    MHF_CHECK(tint("difference", 0) == 0x3d4);
    MHF_CHECK(tint("difference", 4) == 0);
    MHF_CHECK(tint("proposed", 4) == 0x8df);
    MHF_CHECK(tint("proposed", 0, 0x12345678) == 0xd3e);
    MHF_CHECK(tint("confidence", 0) == 0x2ef);
    MHF_CHECK(tint("unknown", 0) == 0xf1d);
    MHF_CHECK(tint("unknown", 1) == 0);
    MHF_CHECK(tint("1", 0) == 0);
    MHF_CHECK(tint("proposed", 16) == 0);
    audit.finish();
    MHF_CHECK(!audit.enabled());
    MHF_CHECK(tint("difference", 0) == 0);
    audit.finish();
    MHF_CHECK(!audit.enabled());
    for (auto bad : {"1 16 B", "1 5 D\n1 7 B", "1 5 B\n2", "1 0 B", "1 1 E", "1 5B", "-1 5 B",
                     "100000000 1 C", "1 1 B2 3 C", ""}) {
        std::istringstream invalid(bad);
        MHF_CHECK(!audit.load(invalid));
        MHF_CHECK(tint("difference", 0, 1) == 0);
    }
    return mhf::test::finish("material audit");
}
