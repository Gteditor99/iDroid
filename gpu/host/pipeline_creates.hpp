// SPDX-License-Identifier: GPL-3.0-or-later

// gpu-host -v: a client's render and compute pipeline creates in its once-a-second `calls:`
// line, by whether the process waited for the device's answer. A create the host answers at
// once leaves its compile to the device's pool, and the command buffer that first draws with
// the pipeline waits for it on the device's lane instead: that wait is the library's to log
// (gpu/README.md, "Measuring frame rates"). A create the process waited for held its thread,
// Core Animation's render thread in backboardd, for the device's make of the pipeline.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

struct PipelineCreates {
  // Answered at once: the process's own equal create before (kRgfxSubmitDeferred), or another
  // create's answer the host keeps for the create's key (kRgfxSubmitShared), `earlier` of those
  // a key the host was seeded with from an earlier run of it.
  uint64_t known = 0, kept = 0, earlier = 0;
  // Posted and waited for, how long in all and the longest; `no_slot` of them asked to be
  // answered at once and found no deferred slot free.
  uint64_t waited = 0, waited_us = 0, longest_us = 0, no_slot = 0;

  void at_once(bool kept_answer, bool of_earlier_run) {
    if (!kept_answer) {
      known++;
      return;
    }
    kept++;
    if (of_earlier_run) earlier++;
  }

  void waited_for(uint64_t us, bool asked_at_once) {
    waited++;
    waited_us += us;
    if (us > longest_us) longest_us = us;
    if (asked_at_once) no_slot++;
  }

  // The line's part, "" where there were none, and the counts start again.
  std::string take_text() {
    if (known + kept + waited == 0) return {};
    char text[192];
    snprintf(text, sizeof text,
             "; pipeline creates: %llu at once (%llu known, %llu kept, %llu of an earlier run), "
             "%llu waited %.1f ms (longest %.1f, %llu found no slot)",
             (unsigned long long)(known + kept), (unsigned long long)known, (unsigned long long)kept,
             (unsigned long long)earlier, (unsigned long long)waited, waited_us / 1e3, longest_us / 1e3,
             (unsigned long long)no_slot);
    *this = {};
    return text;
  }
};
