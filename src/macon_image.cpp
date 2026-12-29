#include "macon_image.h"

#include "macon_advanced_params.h"
#include "macon_flag_map.h"
#include "macon_registers.h"
#include "tuya_codec.h"

#include <cstring>
#include <initializer_list>

namespace arctic {

// The MaconImage window bounds are declared as plain literals in the public
// header so that header carries no register-map dependency. Keep them honest:
static_assert(MaconImage::window_base() == TELEMETRY_FIRST,
              "MaconImage window base drifted from TELEMETRY_FIRST");
static_assert(MaconImage::window_count() >= HOLDING_FIRST + HOLDING_COUNT,
              "MaconImage window no longer spans both read windows");
static_assert(TELEMETRY_FIRST + TELEMETRY_COUNT <= HOLDING_FIRST,
              "telemetry window overlaps the holding window");

// ---------------------------------------------------------------------------
// Field -> wire mapping. Kind determines the inverse scaling / range applied
// when a semantic value is stored into the one-byte register.
// ---------------------------------------------------------------------------
namespace {

enum class Kind : uint8_t {
    SignedTemp,   // signed int8 low byte (whole °C, or a signed raw reading)
    Raw,          // 0..255, no scaling
    DivTen,       // volts / RPM / EEV steps stored as raw = value / 10
    DivHundred,   // watts stored as raw = value / 100
};

struct FieldMap { uint16_t reg; Kind kind; };

bool field_map(MaconField f, FieldMap *m) {
    switch (f) {
        case MaconField::WaterTankTemp:      *m = { REG_WATER_TANK_TEMP,      Kind::SignedTemp }; return true;
        case MaconField::OutletWaterTemp:    *m = { REG_OUTLET_WATER_TEMP,    Kind::SignedTemp }; return true;
        case MaconField::InletWaterTemp:     *m = { REG_INLET_WATER_TEMP,     Kind::SignedTemp }; return true;
        case MaconField::DischargeTemp:      *m = { REG_DISCHARGE_TEMP,       Kind::SignedTemp }; return true;
        case MaconField::SuctionTemp:        *m = { REG_SUCTION_TEMP,         Kind::SignedTemp }; return true;
        case MaconField::OutdoorCoilTemp:    *m = { REG_COIL_TEMP,            Kind::SignedTemp }; return true;
        case MaconField::IndoorCoilTemp:     *m = { REG_COOL_COIL_TEMP,       Kind::SignedTemp }; return true;
        case MaconField::OutdoorAmbientTemp: *m = { REG_OUTDOOR_AMBIENT_TEMP, Kind::SignedTemp }; return true;
        case MaconField::IpmTemp:            *m = { REG_IPM_TEMP,             Kind::SignedTemp }; return true;
        case MaconField::CompressorFreq:     *m = { REG_COMPRESSOR_FREQ,      Kind::Raw };        return true;
        case MaconField::FanLevel:           *m = { REG_DC_MOTOR_SPEED,       Kind::DivTen };     return true;
        case MaconField::AcVoltage:          *m = { REG_AC_VOLTAGE,           Kind::Raw };        return true;
        case MaconField::AcCurrent:          *m = { REG_AC_CURRENT,           Kind::Raw };        return true;
        case MaconField::DcVoltage:          *m = { REG_DC_BUS_VOLTAGE,       Kind::DivTen };     return true;
        case MaconField::PrimaryEev:         *m = { REG_MAIN_EEV,             Kind::DivTen };        return true;
        case MaconField::RealtimePower:      *m = { REG_REALTIME_POWER,       Kind::DivHundred }; return true;
        case MaconField::CoolingSetpoint:    *m = { REG_COOLING_SETPOINT,     Kind::SignedTemp }; return true;
        case MaconField::HeatingSetpoint:    *m = { REG_HEATING_SETPOINT,     Kind::SignedTemp }; return true;
        case MaconField::HotWaterSetpoint:   *m = { REG_HOT_WATER_SETPOINT,   Kind::SignedTemp }; return true;
        case MaconField::HotWaterCeiling:    *m = { REG_HOT_WATER_CEILING,    Kind::Raw };        return true;
        case MaconField::AuxEev:             *m = { REG_AUX_EEV,              Kind::DivTen };        return true;
        case MaconField::HighPressure:       *m = { REG_HIGH_PRESSURE,        Kind::SignedTemp }; return true;
        case MaconField::LowPressure:        *m = { REG_LOW_PRESSURE,         Kind::Raw };        return true;
    }
    return false;
}

}  // namespace

namespace detail {

// Register + mask for each run-state flag (declared in macon_flag_map.h).
bool flag_map(MaconFlag f, uint16_t *reg, uint8_t *mask) {
    switch (f) {
        case MaconFlag::Fan:     *reg = REG_ICON_BITS2;    *mask = 0x10; return true;  // @36 bit4
        case MaconFlag::Cooling: *reg = REG_ICON_BITS2;    *mask = 0x04; return true;  // @36 bit2
        case MaconFlag::Pump:    *reg = REG_STATUS_BYTE;   *mask = 0x08; return true;  // @37 bit3
        case MaconFlag::UnitOn:  *reg = REG_FAULT_RUNSTATE; *mask = 0x20; return true; // @57 bit5
        case MaconFlag::Defrost: *reg = REG_ICON_BITS2;    *mask = 0x02; return true;  // @36 bit1
        case MaconFlag::CompressorIcon: *reg = REG_STATUS_BYTE; *mask = 0x04; return true; // @37 bit2
    }
    *reg = 0; *mask = 0;
    return false;
}

}  // namespace detail

// ---------------------------------------------------------------------------

uint16_t macon_field_address(MaconField f) {
    FieldMap m;
    return field_map(f, &m) ? m.reg : MACON_NO_ADDRESS;
}

void MaconImage::clear() {
    std::memset(values_, 0, sizeof(values_));
    std::memset(present_, 0, sizeof(present_));
}

int MaconImage::index_of(uint16_t addr) const {
    if (!in_window(addr)) return -1;
    return static_cast<int>(addr - kBase);
}

void MaconImage::put(uint16_t addr, uint16_t value) {
    const int idx = index_of(addr);
    if (idx < 0) return;
    values_[idx] = static_cast<uint16_t>(value & 0xFF);
    present_[idx] = true;
}

// Coverage of the wire range [base, base + count).
static MaconCoverage coverage_of(uint16_t base, size_t count) {
    MaconCoverage cov = { false, false, 0 };
    const uint32_t end = static_cast<uint32_t>(base) + static_cast<uint32_t>(count);
    cov.status_updated    = base <= REG_OPERATING_MODE  && end > REG_OPERATING_MODE;
    cov.telemetry_updated = base <= REG_COMPRESSOR_FREQ && end > REG_COMPRESSOR_FREQ;
    for (uint8_t i = 0; i < MACON_FIELD_COUNT; ++i) {
        FieldMap m;
        if (field_map(static_cast<MaconField>(i), &m) && base <= m.reg && end > m.reg) {
            cov.fields |= 1u << i;
        }
    }
    return cov;
}

MaconCoverage MaconImage::ingest(uint16_t base, const uint16_t *regs, size_t count) {
    MaconCoverage cov = { false, false, 0 };
    if (regs == nullptr || count == 0) return cov;
    cov = coverage_of(base, count);
    for (size_t i = 0; i < count; ++i) {
        put(static_cast<uint16_t>(base + i), regs[i]);
    }
    return cov;
}

MaconCoverage MaconImage::ingest_bytes(uint16_t base, const uint8_t *regs, size_t count) {
    MaconCoverage cov = { false, false, 0 };
    if (regs == nullptr || count == 0) return cov;
    cov = coverage_of(base, count);
    for (size_t i = 0; i < count; ++i) {
        put(static_cast<uint16_t>(base + i), regs[i]);
    }
    return cov;
}

MaconSetResult MaconImage::set_temp(MaconField f, int celsius) {
    FieldMap m;
    if (!field_map(f, &m) || m.kind != Kind::SignedTemp) return MaconSetResult::UnknownField;
    const bool clamped = celsius < -128 || celsius > 127;
    int c = celsius < -128 ? -128 : (celsius > 127 ? 127 : celsius);
    put(m.reg, static_cast<uint16_t>(static_cast<uint8_t>(static_cast<int8_t>(c))));
    return clamped ? MaconSetResult::Truncated : MaconSetResult::Ok;
}

MaconSetResult MaconImage::set_value(MaconField f, int32_t value) {
    FieldMap m;
    if (!field_map(f, &m)) return MaconSetResult::UnknownField;

    switch (m.kind) {
        case Kind::SignedTemp: {
            const bool clamped = value < -128 || value > 127;
            int32_t c = value < -128 ? -128 : (value > 127 ? 127 : value);
            put(m.reg, static_cast<uint16_t>(static_cast<uint8_t>(static_cast<int8_t>(c))));
            return clamped ? MaconSetResult::Truncated : MaconSetResult::Ok;
        }
        case Kind::Raw: {
            const bool bad = value < 0 || value > 255;
            int32_t raw = value < 0 ? 0 : (value > 255 ? 255 : value);
            put(m.reg, static_cast<uint16_t>(raw));
            return bad ? MaconSetResult::Truncated : MaconSetResult::Ok;
        }
        case Kind::DivTen: {
            int32_t raw = value / 10;
            const bool lossy = value < 0 || (value % 10) != 0 || raw > 255;
            if (raw < 0) raw = 0; else if (raw > 255) raw = 255;
            put(m.reg, static_cast<uint16_t>(raw));
            return lossy ? MaconSetResult::Truncated : MaconSetResult::Ok;
        }
        case Kind::DivHundred: {
            int32_t raw = value / 100;
            const bool lossy = value < 0 || (value % 100) != 0 || raw > 255;
            if (raw < 0) raw = 0; else if (raw > 255) raw = 255;
            put(m.reg, static_cast<uint16_t>(raw));
            return lossy ? MaconSetResult::Truncated : MaconSetResult::Ok;
        }
    }
    return MaconSetResult::UnknownField;
}

void MaconImage::set_flag(MaconFlag f, bool on) {
    uint16_t reg = 0; uint8_t mask = 0;
    if (!detail::flag_map(f, &reg, &mask)) return;
    const int idx = index_of(reg);
    if (idx < 0) return;
    uint16_t v = values_[idx];
    if (on) v |= mask; else v &= static_cast<uint16_t>(~mask);
    values_[idx] = static_cast<uint16_t>(v & 0xFF);
    present_[idx] = true;
}

void MaconImage::set_working_mode(MaconWorkingMode mode) {
    put(REG_WORKING_MODE, static_cast<uint16_t>(static_cast<uint8_t>(mode)));
}

void MaconImage::set_operating_direction(MaconMode mode) {
    if (mode == MaconMode::Unknown) return;
    put(REG_OPERATING_MODE, mode == MaconMode::Cooling ? MODE_COOL_BIT : 0);
}

bool MaconImage::set_fault_site(MaconFaultSiteId site, bool active) {
    const MaconFaultBit *fb = macon_fault_bit_for_site(site);
    if (fb == nullptr || fb->severity == FaultSeverity::INFO) return false;
    const int idx = index_of(fb->reg);
    if (idx < 0) return false;
    const uint16_t mask = static_cast<uint16_t>(1u << fb->bit);
    if (active) values_[idx] |= mask;
    else        values_[idx] &= static_cast<uint16_t>(~mask);
    values_[idx] = static_cast<uint16_t>(values_[idx] & 0xFF);
    present_[idx] = true;
    return true;
}

void MaconImage::fill_baseline() {
    for (size_t w = 0; w < tuya_codec::KNOWN_WINDOWS_COUNT; ++w) {
        const tuya_codec::RegWindow &win = tuya_codec::KNOWN_WINDOWS[w];
        const uint16_t n = static_cast<uint16_t>(win.field_b - win.prefix_len);
        for (uint16_t i = 0; i < n; ++i) {
            const int idx = index_of(static_cast<uint16_t>(win.field_a + i));
            if (idx >= 0) present_[idx] = true;
        }
    }
}

size_t MaconImage::read_window(uint16_t field_a, uint16_t field_b,
                               uint8_t *out, size_t cap) const {
    const tuya_codec::RegWindow *win = tuya_codec::find_window(field_a, field_b);
    if (win == nullptr || out == nullptr || cap < win->field_b) return 0;
    std::memset(out, 0, win->field_b);   // static prefix bytes (none today) read as 0
    for (uint16_t i = win->prefix_len; i < win->field_b; ++i) {
        const int idx = index_of(static_cast<uint16_t>(win->field_a + i - win->prefix_len));
        out[i] = idx >= 0 ? static_cast<uint8_t>(values_[idx]) : 0;
    }
    return win->field_b;
}

bool MaconImage::apply_write(uint16_t wire_addr, const uint8_t *data, size_t len) {
    if (data == nullptr || len == 0) return false;
    // Resolve every byte first so a partially-out-of-window write changes nothing.
    int idx[64];
    if (len > sizeof(idx) / sizeof(idx[0])) return false;
    for (size_t i = 0; i < len; ++i) {
        const uint32_t a = static_cast<uint32_t>(wire_addr) + i;
        idx[i] = -1;
        for (size_t w = 0; w < tuya_codec::KNOWN_WINDOWS_COUNT; ++w) {
            const tuya_codec::RegWindow &win = tuya_codec::KNOWN_WINDOWS[w];
            if (a < static_cast<uint32_t>(win.field_a) + win.prefix_len ||
                a >= static_cast<uint32_t>(win.field_a) + win.field_b) continue;
            idx[i] = index_of(static_cast<uint16_t>(a - win.prefix_len));
            break;
        }
        if (idx[i] < 0) return false;
    }
    for (size_t i = 0; i < len; ++i) {
        values_[idx[i]] = data[i];
        present_[idx[i]] = true;
    }
    return true;
}

void MaconImage::set_fault(MaconFaultId id, bool active) {
    if (id == MaconFaultId::Unknown) return;
    for (size_t i = 0; i < MACON_FAULT_BITS_COUNT; ++i) {
        const MaconFaultBit &fb = MACON_FAULT_BITS[i];
        if (fb.id != id) continue;
        const int idx = index_of(fb.reg);
        if (idx < 0) continue;
        const uint16_t mask = static_cast<uint16_t>(1u << fb.bit);
        if (active) values_[idx] |= mask;
        else        values_[idx] &= static_cast<uint16_t>(~mask);
        values_[idx] = static_cast<uint16_t>(values_[idx] & 0xFF);
        present_[idx] = true;
    }
}

int MaconImage::set_fault_by_code(const char *code, bool active) {
    if (!code) return -1;
    int written = 0;
    for (size_t i = 0; i < MACON_FAULT_BITS_COUNT; ++i) {
        const MaconFaultBit &fb = MACON_FAULT_BITS[i];
        if (std::strcmp(fb.code, code) != 0) continue;
        const int idx = index_of(fb.reg);
        if (idx < 0) continue;
        const uint16_t mask = static_cast<uint16_t>(1u << fb.bit);
        if (active) values_[idx] |= mask;
        else        values_[idx] &= static_cast<uint16_t>(~mask);
        values_[idx] = static_cast<uint16_t>(values_[idx] & 0xFF);
        present_[idx] = true;
        ++written;
    }
    return written;
}

void MaconImage::clear_faults() {
    // Clear the four telemetry fault registers entirely; on the run/state
    // register keep the RUN indicator bit (0x20) and clear only the fault bits.
    for (uint16_t reg : { REG_FAULT_RUNSTATE, REG_FAULT_SENSOR_EE,
                          REG_FAULT_SENSOR_COMP, REG_FAULT_ELEC, REG_FAULT }) {
        const int idx = index_of(reg);
        if (idx < 0) continue;
        values_[idx] = (reg == REG_FAULT_RUNSTATE)
                           ? static_cast<uint16_t>(values_[idx] & 0x20)
                           : 0;
        present_[idx] = true;
    }
}

bool MaconImage::set_register(uint16_t addr, uint16_t value) {
    if (!in_window(addr) || value > 0xFF) return false;
    put(addr, value);
    return true;
}

bool MaconImage::get_register(uint16_t addr, uint16_t *out) const {
    const int idx = index_of(addr);
    if (idx < 0 || out == nullptr) return false;
    *out = values_[idx];
    return true;
}

bool MaconImage::read_advanced(uint8_t ap, uint16_t *raw_out) const {
    if (raw_out == nullptr || !advanced_param_reg_known(ap)) return false;
    const int idx = index_of(advanced_register_address(ap));
    if (idx < 0 || !present_[idx]) return false;
    *raw_out = values_[idx];
    return true;
}

bool MaconImage::apply_advanced(const AdvWritePlan &plan) {
    if (!plan.valid() || plan.raw() > 0xFF) return false;
    const uint16_t addr = advanced_register_address(plan.ap());
    if (!in_window(addr)) return false;
    put(addr, plan.raw());
    return true;
}

uint16_t MaconImage::raw(uint16_t *base_out, uint16_t *buf, uint16_t cap) const {
    if (base_out) *base_out = kBase;
    if (buf == nullptr) return 0;
    const uint16_t n = cap < kCount ? cap : kCount;
    for (uint16_t i = 0; i < n; ++i) buf[i] = values_[i];
    return n;
}

DecodeStatus MaconImage::decode(MaconState *out) const {
    return decode_state(kBase, values_, kCount, out, present_);
}

}  // namespace arctic
