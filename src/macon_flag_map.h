#pragma once

// Library-private: the run-state flags' wire location (macon_image.cpp owns
// the table; macon_catalog.cpp names the bits).

#include <cstdint>

#include "macon_image.h"

namespace arctic {
namespace detail {

// Register + mask for each run-state flag. Returns false for an unmapped flag.
bool flag_map(MaconFlag f, uint16_t *reg, uint8_t *mask);

}  // namespace detail
}  // namespace arctic
