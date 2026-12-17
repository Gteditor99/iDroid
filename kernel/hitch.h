// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace idroid {

struct HitchBudget {
  uint64_t gaps[10]{}, pauses[2]{};

  bool take(uint64_t swap, uint64_t gap) {
    auto available = [swap](auto& times) -> uint64_t* {
      auto* oldest = &times[0];
      for (auto& t : times) if (t < *oldest) oldest = &t;
      if (*oldest && swap < *oldest + 60000000000ull) return nullptr;
      return oldest;
    };
    auto* slot = available(gaps);
    if (!slot) return false;
    // Reserve most of the budget for scrolling, even on an idle display.
    if (gap >= 250000000) {
      auto* pause = available(pauses);
      if (!pause) return false;
      *pause = swap;
    }
    *slot = swap;
    return true;
  }
};

}  // namespace idroid
