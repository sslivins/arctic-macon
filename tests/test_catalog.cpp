// Register catalog: names only for verified fields, scale and sign from the
// register map, each (addr, bit) once, the flag bits as MaconImage sets them,
// and the two poll windows.

#include "macon_catalog.h"

#include "macon_faults.h"
#include "macon_fields.h"
#include "macon_image.h"
#include "macon_registers.h"

#include <cstdio>
#include <set>
#include <string>
#include <utility>

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

using namespace arctic;

static bool find_reg(uint16_t addr, CatalogRegister *out) {
    for (size_t i = 0; catalog_register_at(i, out); ++i)
        if (out->addr == addr) return true;
    return false;
}

static void test_registers() {
    CatalogRegister r;
    size_t named = 0, total = 0;
    std::set<uint16_t> seen;
    uint16_t prev = 0;
    for (size_t i = 0; catalog_register_at(i, &r); ++i) {
        ++total;
        CHECK(seen.insert(r.addr).second);
        CHECK(i == 0 || r.addr > prev);
        prev = r.addr;
        CHECK(r.addr < HOLDING_FIRST + HOLDING_COUNT);
        const RegisterInfo *ri = register_lookup(r.addr);
        CHECK(ri != nullptr);
        if (ri) {
            CHECK(r.scale == ri->scale);
            CHECK(r.is_signed == ri->is_signed);
        }
        if (r.name) {
            ++named;
            bool backed = false;
            for (size_t k = 0; k < MACON_FIELDS_COUNT; ++k) {
                const MaconFieldDesc &d = MACON_FIELDS[k];
                if (d.kind == MaconFieldKind::Number && d.verified && macon_field_address(d.field) == r.addr)
                    backed = true;
            }
            CHECK(backed);
            // Display labels, not the register map's short names: sentence
            // case and no "Temp"/"Volt" abbreviations.
            const std::string nm(r.name);
            CHECK(nm.find("Temp") == std::string::npos && nm.find("Volt") == std::string::npos);
            CHECK(nm.find(" W") == std::string::npos && nm.find(" T") == std::string::npos);
        } else {
            CHECK(r.unit == nullptr && r.code == nullptr);
        }
    }
    CHECK(total >= 30);
    CHECK(named >= 15);
    CHECK(find_reg(REG_SUCTION_TEMP, &r) && r.name && std::string(r.name) == "Suction" && std::string(r.code) == "A3" &&
          r.is_signed && r.scale == 1.0f);
    CHECK(find_reg(REG_MAIN_EEV, &r) && r.scale == 10.0f && !r.is_signed);
    // Bitfield registers carry no name: their bits are listed instead.
    CHECK(find_reg(REG_FAULT, &r) && r.name == nullptr);
    CHECK(find_reg(REG_ICON_BITS2, &r) && r.name == nullptr);
    CatalogRegister none;
    CHECK(!catalog_register_at(total, &none));
}

static void test_bits() {
    CatalogBit b;
    std::set<std::pair<uint16_t, uint8_t>> seen;
    size_t faults = 0;
    for (size_t i = 0; catalog_bit_at(i, &b); ++i) {
        CHECK(b.bit < 8);
        CHECK(b.name && *b.name);
        CHECK(seen.insert({b.addr, b.bit}).second);
        if (b.code) ++faults;
    }
    // Every fault-table bit is listed with its code.
    std::set<std::pair<uint16_t, uint8_t>> table;
    for (size_t i = 0; i < MACON_FAULT_BITS_COUNT; ++i) {
        table.insert({MACON_FAULT_BITS[i].reg, MACON_FAULT_BITS[i].bit});
        CHECK(seen.count({MACON_FAULT_BITS[i].reg, MACON_FAULT_BITS[i].bit}) == 1);
    }
    CHECK(faults == table.size());
    // Each named flag is listed where MaconImage::set_flag puts it, and
    // set_flag changes that one bit only. The Cooling flag's bit is NOT named:
    // its physical meaning is unconfirmed (it is also set in freeze
    // protection), so the catalog must not publish a direction for it.
    const MaconFlag flags[] = {MaconFlag::Fan, MaconFlag::Cooling, MaconFlag::Pump,
                               MaconFlag::UnitOn, MaconFlag::Defrost, MaconFlag::CompressorIcon};
    for (MaconFlag f : flags) {
        MaconImage img;
        img.fill_baseline();
        static uint16_t before[256], after[256];
        uint16_t base = 0, base2 = 0;
        const uint16_t n = img.raw(&base, before, 256);
        img.set_flag(f, true);
        CHECK(img.raw(&base2, after, 256) == n && base2 == base);
        int changed = 0;
        for (uint16_t k = 0; k < n; ++k) {
            const uint16_t diff = before[k] ^ after[k];
            if (!diff) continue;
            ++changed;
            CHECK((diff & (diff - 1)) == 0);
            uint8_t bit = 0;
            while (!(diff & (1u << bit))) ++bit;
            CHECK(seen.count({(uint16_t)(base + k), bit}) == (f == MaconFlag::Cooling ? 0u : 1u));
        }
        CHECK(changed == 1);
    }
}

static void test_windows() {
    const CatalogSpan h = catalog_window(CatalogWindow::Holding);
    const CatalogSpan t = catalog_window(CatalogWindow::Telemetry);
    CHECK(h.first == HOLDING_FIRST && h.count == HOLDING_COUNT);
    CHECK(t.first == TELEMETRY_FIRST && t.count == TELEMETRY_COUNT);
}

int main() {
    test_registers();
    test_bits();
    test_windows();
    if (g_failures) {
        std::fprintf(stderr, "catalog: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("catalog: all passed\n");
    return 0;
}
