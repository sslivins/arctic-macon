#pragma once

// ---------------------------------------------------------------------------
// MaconMaster — active bus-master runtime logic (Layer 3, portable core).
//
// This is the pure, host-testable heart of the "Tab5 is the sole bus master"
// mode: it polls the OEM telemetry/holding register windows over fc=0x03 reads
// and issues fc=0x06 verified setpoint/register writes (via MaconLink). It owns
// NONE of the platform: no FreeRTOS task, no UART driver, no esp_timer, no
// logging. Those live in the consumer's thin shim, which:
//
//   * implements MaconTransport over its concrete RS485 UART,
//   * implements MaconClock over its monotonic timer,
//   * implements MaconWindowSink to route decoded windows into its own state,
//   * owns the poll task and the bus mutex that serialises transactions.
//
// Keeping this logic in the library means the frame-draining/resync state
// machine and the bus-idle preflight are exercised by native unit tests with a
// fake transport, and the controller carries zero Tuya/Macon wire knowledge.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <cstddef>

#include "macon_link.h"   // MaconTransport, MaconLink, MaconResult
#include "tuya_codec.h"   // RegWindow, KNOWN_WINDOWS
#include "macon_image.h"  // MaconImage, MaconCoverage
#include "macon_listener.h"  // MaconObservedCatalog

namespace arctic {

// ---------------------------------------------------------------------------
// Injected monotonic clock (consumer owns the concrete timer)
// ---------------------------------------------------------------------------
class MaconClock {
public:
    virtual ~MaconClock() = default;

    /// Free-running millisecond counter. Only differences are used, so any
    /// monotonic epoch is fine (wraparound-safe via unsigned subtraction).
    virtual uint32_t now_ms() = 0;
};

// ---------------------------------------------------------------------------
// Sink for windows decoded while polling (consumer routes them into its state)
// ---------------------------------------------------------------------------
class MaconWindowSink {
public:
    virtual ~MaconWindowSink() = default;

    /// A telemetry/holding read response was decoded. `offset` is the wire
    /// byte offset (@N) of data[0]; `data`/`len` are the raw register bytes
    /// with the window prefix already stripped (data[k] is @(offset+k)).
    virtual void on_window(uint16_t offset, const uint8_t *data, size_t len) = 0;

    /// Raw observed window (wire addr/count + full payload) for the consumer's
    /// observed-register bookkeeping/diagnostics. Called once per matched
    /// response, alongside on_window.
    virtual void on_observed(uint16_t field_a, uint16_t field_b,
                             const uint8_t *payload, size_t payload_len) = 0;
};

// ---------------------------------------------------------------------------
// Per-instance poll outcome counters (RAM only; they reset with the master).
// Every poll_window() call lands in exactly one of ok / no_response /
// transport_error. checksum_errors counts checksum-failed frames seen while
// polling, independently of the outcome (a poll can see a corrupt frame and
// still succeed on the retry that follows it).
// ---------------------------------------------------------------------------
struct MaconPollStats {
    uint32_t ok                   = 0;  // matching response decoded
    uint32_t no_response          = 0;  // deadline expired without a match
    uint32_t transport_error      = 0;  // short write / transport read error
    uint32_t checksum_errors      = 0;  // frames rejected for a bad checksum
    uint32_t consecutive_failures = 0;  // failed polls since the last success
};

// ---------------------------------------------------------------------------
// MaconMaster
// ---------------------------------------------------------------------------
class MaconMaster {
public:
    /// `transport`, `clock` and `sink` must all outlive the MaconMaster.
    /// `response_timeout_ms` bounds each transport read slice; MaconLink writes
    /// use the same bound. `poll_txn_deadline_ms` bounds a whole window read.
    MaconMaster(MaconTransport &transport, MaconClock &clock,
                MaconWindowSink &sink, int response_timeout_ms = 200,
                int poll_txn_deadline_ms = 500);

    // --- polling ------------------------------------------------------------
    /// Poll one register window: send an fc=0x03 read, drain frames tolerating
    /// our own echo / unrelated frames / junk / the trailing block-tag, and
    /// feed the matching response to the sink. Returns true iff a matching
    /// response was decoded and fed. NOT thread-safe: the consumer serialises
    /// bus access with its own mutex.
    bool poll_window(const tuya_codec::RegWindow &win);

    /// Poll the OEM holding window (@50..@107 — electrical/status/mode).
    bool poll_holding() { return poll_window(tuya_codec::KNOWN_WINDOWS[1]); }

    /// Poll the OEM telemetry window (@0..@49 — setpoints/temps/EEV).
    bool poll_telemetry() { return poll_window(tuya_codec::KNOWN_WINDOWS[0]); }

    /// Outcome counters accumulated by poll_window(). Same threading rules as
    /// poll_window(): read it under the consumer's bus mutex.
    const MaconPollStats &poll_stats() const { return poll_stats_; }

    // --- preflight ----------------------------------------------------------
    /// Listen (read-only, no TX) for `window_ms`. Returns true only if NO valid
    /// Tuya frame was seen — i.e. no other master is driving the bus, so it is
    /// safe to become master. Returns false the instant live traffic is seen.
    bool preflight_bus_idle(int window_ms);

    // --- writes (fc=0x06, verified) ----------------------------------------
    // Each flushes stale RX under the caller's mutex, issues the write via
    // MaconLink, and flushes again on failure to leave the bus idle. NOT
    // thread-safe: the consumer holds its bus mutex across the call.
    MaconResult set_cooling_setpoint(int celsius);
    MaconResult set_heating_setpoint(int celsius);
    MaconResult set_hot_water_setpoint(int celsius);
    MaconResult set_working_mode(MaconWorkingMode mode);
    MaconResult write_register(uint16_t register_address, uint8_t value);
    // Execute a validated advanced-parameter plan (see advanced_prepare_write).
    // The library resolves the register; an invalid plan or a value that does
    // not fit one byte returns WriteFailed without any bus IO.
    MaconResult write_advanced(const AdvWritePlan &plan);

private:
    enum class PollOutcome { Ok, NoResponse, TransportError };

    MaconResult finish_write(MaconResult r);
    PollOutcome poll_window_once(const tuya_codec::RegWindow &win);

    MaconTransport   &tx_;
    MaconClock       &clock_;
    MaconWindowSink  &sink_;
    MaconLink         link_;
    int               resp_timeout_ms_;
    int               poll_deadline_ms_;
    MaconPollStats    poll_stats_;
};

// ---------------------------------------------------------------------------
// MaconImageSink — a MaconWindowSink that ingests decoded windows straight into
// an opaque MaconImage and catalogs observed windows, so the active-master path
// (like the passive listener) hands the consumer only semantic coverage, never
// a register address. The consumer feeds this sink to MaconMaster, then after a
// poll cycle calls take_coverage() to learn whether to re-decode the image.
//
// `image` and `catalog` must outlive the sink. NOT internally synchronised: the
// consumer serialises poll cycles (and thus sink callbacks) with its bus mutex,
// and holds its image mutex across the poll + take_coverage().
// ---------------------------------------------------------------------------
class MaconImageSink : public MaconWindowSink {
public:
    MaconImageSink(MaconImage &image, MaconObservedCatalog &catalog)
        : image_(image), catalog_(catalog) {}

    void on_window(uint16_t offset, const uint8_t *data, size_t len) override;
    void on_observed(uint16_t field_a, uint16_t field_b,
                     const uint8_t *payload, size_t payload_len) override;

    /// Wall-clock feed for observed-window timestamps (optional; defaults 0).
    void set_now_ms(uint32_t now_ms) { now_ms_ = now_ms; }

    /// Return the coverage accumulated since the last call and reset it. Also
    /// clears the "any window seen" flag; check .status_updated/.telemetry_updated
    /// (or any_since_reset()) to decide whether to re-decode + bookkeep.
    MaconCoverage take_coverage();
    bool any_since_reset() const { return any_; }

private:
    MaconImage           &image_;
    MaconObservedCatalog &catalog_;
    MaconCoverage         coverage_ = {false, false, 0};
    bool                  any_    = false;
    uint32_t              now_ms_ = 0;
};

}  // namespace arctic
