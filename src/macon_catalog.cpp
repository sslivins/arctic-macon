#include "macon_catalog.h"

#include "macon_faults.h"
#include "macon_fields.h"
#include "macon_flag_map.h"
#include "macon_image.h"
#include "macon_registers.h"

namespace arctic {

namespace {

constexpr uint16_t kFirstAddr = TELEMETRY_FIRST;
constexpr uint16_t kEndAddr = HOLDING_FIRST + HOLDING_COUNT;
static_assert(TELEMETRY_FIRST + TELEMETRY_COUNT == HOLDING_FIRST, "the two read windows are contiguous");

// The run-state flags and their names, in bit-list order. MaconFlag::Cooling
// is deliberately absent: the codec's `cooling_on` mapping is proven, but what
// the bit means physically is not (it is also set during freeze protection),
// so the catalog leaves that bit unnamed. tests/test_catalog.cpp asserts it.
struct FlagName {
    MaconFlag flag;
    const char *name;
};
constexpr FlagName kFlags[] = {
    {MaconFlag::Defrost, "Defrost"},
    {MaconFlag::Fan, "Fan running"},
    {MaconFlag::CompressorIcon, "Compressor icon"},
    {MaconFlag::Pump, "Water pump running"},
    {MaconFlag::UnitOn, "Unit on"},
};
constexpr size_t kFlagCount = sizeof(kFlags) / sizeof(kFlags[0]);

// Display labels for the verified numeric fields: sentence case, no
// abbreviations, the names the dashboard and the fault report's charts use
// (the register map's names are short engineering names).
struct FieldLabel {
    MaconField field;
    const char *label;
};
constexpr FieldLabel kLabels[] = {
    {MaconField::WaterTankTemp, "Tank"},
    {MaconField::OutletWaterTemp, "Leaving water"},
    {MaconField::InletWaterTemp, "Entering water"},
    {MaconField::DischargeTemp, "Discharge"},
    {MaconField::SuctionTemp, "Suction"},
    {MaconField::OutdoorCoilTemp, "Outdoor coil"},
    {MaconField::IndoorCoilTemp, "Indoor coil"},
    {MaconField::OutdoorAmbientTemp, "Outdoor air"},
    {MaconField::IpmTemp, "Inverter module"},
    {MaconField::CoolingSetpoint, "Cooling setpoint"},
    {MaconField::HeatingSetpoint, "Heating setpoint"},
    {MaconField::HotWaterSetpoint, "Hot water setpoint"},
    {MaconField::HotWaterCeiling, "Hot water ceiling"},
    {MaconField::CompressorFreq, "Compressor"},
    {MaconField::FanLevel, "Fan"},
    {MaconField::AcVoltage, "Mains voltage"},
    {MaconField::AcCurrent, "Current"},
    {MaconField::DcVoltage, "DC bus"},
    {MaconField::PrimaryEev, "Main EEV"},
    {MaconField::AuxEev, "Aux EEV (EVI)"},
    {MaconField::RealtimePower, "Power"},
    {MaconField::HighPressure, "High pressure"},
    {MaconField::LowPressure, "Low pressure"},
};

const char *label_of(MaconField f) {
    for (const FieldLabel &l : kLabels) {
        if (l.field == f) return l.label;
    }
    return nullptr;
}

// The verified numeric field whose single register is `addr`, if any.
const MaconFieldDesc *verified_field_at(uint16_t addr) {
    for (size_t i = 0; i < MACON_FIELDS_COUNT; ++i) {
        const MaconFieldDesc &d = MACON_FIELDS[i];
        if (d.kind != MaconFieldKind::Number || !d.verified) continue;
        if (macon_field_address(d.field) == addr) return &d;
    }
    return nullptr;
}

bool describe(uint16_t addr, CatalogRegister *out) {
    const RegisterInfo *ri = register_lookup(addr);
    if (ri == nullptr) return false;
    const MaconFieldDesc *d = verified_field_at(addr);
    out->addr = addr;
    const char *label = d ? label_of(d->field) : nullptr;
    out->name = d ? (label ? label : ri->name) : nullptr;
    out->code = d ? d->oem_code : nullptr;
    out->unit = d ? ri->unit : nullptr;
    out->scale = ri->scale;
    out->is_signed = ri->is_signed;
    return true;
}

uint8_t bit_of(uint8_t mask) {
    uint8_t b = 0;
    while (b < 8 && !(mask & (1u << b))) ++b;
    return b;
}

// Bits before de-duplication: the fault table, then the flags.
bool raw_bit(size_t j, CatalogBit *out) {
    if (j < MACON_FAULT_BITS_COUNT) {
        const MaconFaultBit &f = MACON_FAULT_BITS[j];
        *out = {f.reg, f.bit, f.label, f.code};
        return true;
    }
    j -= MACON_FAULT_BITS_COUNT;
    if (j < kFlagCount) {
        uint16_t reg = 0;
        uint8_t mask = 0;
        if (!detail::flag_map(kFlags[j].flag, &reg, &mask) || mask == 0) return false;
        *out = {reg, bit_of(mask), kFlags[j].name, nullptr};
        return true;
    }
    return false;
}

bool duplicate_before(size_t j, const CatalogBit &b) {
    CatalogBit e;
    for (size_t k = 0; k < j && raw_bit(k, &e); ++k) {
        if (e.addr == b.addr && e.bit == b.bit) return true;
    }
    return false;
}

}  // namespace

bool catalog_register_at(size_t i, CatalogRegister *out) {
    size_t k = 0;
    for (uint16_t a = kFirstAddr; a < kEndAddr; ++a) {
        if (!describe(a, out)) continue;
        if (k++ == i) return true;
    }
    return false;
}

bool catalog_bit_at(size_t i, CatalogBit *out) {
    size_t k = 0;
    for (size_t j = 0; raw_bit(j, out); ++j) {
        if (duplicate_before(j, *out)) continue;
        if (k++ == i) return true;
    }
    return false;
}

CatalogSpan catalog_window(CatalogWindow w) {
    return w == CatalogWindow::Holding ? CatalogSpan{HOLDING_FIRST, HOLDING_COUNT}
                                       : CatalogSpan{TELEMETRY_FIRST, TELEMETRY_COUNT};
}

}  // namespace arctic
