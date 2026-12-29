#pragma once

// Register catalog: what a consumer may say about a raw register image
// without carrying the register map itself (arctic-controller's fault report
// names the registers in a fault capture with it).
//
//   registers  every register this library describes, by wire offset: scale
//              and sign always; a name, unit and OEM display code only where
//              the register backs a verified numeric field.
//   bits       named single bits: the fault table, then the run-state flags.
//              Each (addr, bit) appears once.
//   windows    the two read windows the bus master polls.
//
// Everything comes from the library's const tables; nothing is allocated.
// Does not include macon_registers.h, so a controller can use it without
// compiling in the register map.

#include <cstddef>
#include <cstdint>

namespace arctic {

struct CatalogRegister {
    uint16_t addr;        // wire byte offset (@N)
    const char *name;     // display label (sentence case); nullptr: not a verified named field
    const char *code;     // OEM display code, or nullptr
    const char *unit;     // "°C", "Hz", ... or nullptr
    float scale;          // display = raw * scale
    bool is_signed;       // one-byte register: raw > 127 is negative
};

struct CatalogBit {
    uint16_t addr;
    uint8_t bit;          // 0..7
    const char *name;
    const char *code;     // fault code as the OEM shows it, or nullptr for a flag
};

// Iteration in address order (registers) or table order (bits). An index past
// the end returns false.
bool catalog_register_at(size_t i, CatalogRegister *out);
bool catalog_bit_at(size_t i, CatalogBit *out);

// The bus master's two poll windows (MaconMaster::poll_holding /
// poll_telemetry): first wire offset and register count.
enum class CatalogWindow : uint8_t { Holding, Telemetry };
struct CatalogSpan {
    uint16_t first;
    uint16_t count;
};
CatalogSpan catalog_window(CatalogWindow w);

}  // namespace arctic
