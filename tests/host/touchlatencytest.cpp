// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of touch-to-swap and touch-to-present latency tracking (kernel/touch_latency.h).
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "../../kernel/touch_latency.h"

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

using idroid::TouchLatency;

constexpr uint64_t kMs = 1'000'000ull;
constexpr uint64_t kBase = 37'000'000'000'000ull;  // ~37,000 s monotonic, as on device

}  // namespace

int main() {
  // Zero cost fast path when idle.
  {
    TouchLatency tl;
    check(!tl.has_pending() && !tl.has_awaiting() && !tl.needs_present(), "idle tracker has nothing pending");
    TouchLatency::Summary sum{};
    check(!tl.on_swap(1, kBase + 16 * kMs, &sum) && !sum.valid, "swap with no touches is a no-op");
    TouchLatency::Sample smp{};
    tl.on_present(1, kBase + 32 * kMs, &smp, &sum);
    check(!smp.valid && !sum.valid, "present with no awaiting touches is a no-op");
  }

  // Basic touch -> swap -> present matching with multiple moves in one swap.
  {
    TouchLatency tl;
    tl.on_touch(kBase + 10 * kMs, kBase + 11 * kMs, 0);  // DOWN, 1 ms deliver
    tl.on_touch(kBase + 14 * kMs, kBase + 15 * kMs, 1);  // MOVE, 1 ms deliver
    tl.on_touch(kBase + 18 * kMs, kBase + 19 * kMs, 1);  // MOVE, 1 ms deliver
    tl.on_touch(kBase + 20 * kMs, kBase + 21 * kMs, 3);  // CANCEL: ignored
    check(tl.has_pending() && tl.needs_present(), "pending touches set active flags");

    // A swap at 22 ms matches all 3 touches (swap delays: 12, 8, 4 ms).
    TouchLatency::Summary sum{};
    check(tl.on_swap(10, kBase + 22 * kMs, &sum) && !sum.valid, "swap matches touches and awaits present");
    check(!tl.has_pending() && tl.has_awaiting() && tl.needs_present(), "pending drained into awaiting");

    // Glass present at 40 ms (present delays: 30, 26, 22 ms; swap->present: 18 ms).
    TouchLatency::Sample smp{};
    tl.on_present(10, kBase + 40 * kMs, &smp, &sum);
    check(smp.valid && smp.swap_id == 10 && smp.touches == 3, "sample records swap id and touch count");
    check(smp.first_touch_ns == kBase + 10 * kMs && smp.last_touch_ns == kBase + 18 * kMs,
          "sample records first and last touch timestamps");
    check(smp.first_swap_us == 12000 && smp.last_swap_us == 4000, "sample records swap delays");
    check(smp.first_present_us == 30000 && smp.last_present_us == 22000, "sample records present delays");
    check(!tl.has_awaiting() && !tl.needs_present(), "awaiting cleared after present");

    char line[256];
    TouchLatency::format_sample(smp, line, sizeof line);
    check(std::string(line).find("latency: sample swap=10") == 0 &&
              std::string(line).find("touches=3") != std::string::npos &&
              std::string(line).find("swap_ms=12.0..4.0") != std::string::npos &&
              std::string(line).find("present_ms=30.0..22.0") != std::string::npos,
          "sample line formats multi-touch range cleanly");

    sum = tl.flush();
    check(sum.valid && sum.swap.n == 3 && sum.swap.p50_us == 8000 && sum.swap.max_us == 12000,
          "summary computes swap percentiles");
    check(sum.deliver.n == 3 && sum.deliver.p50_us == 1000, "summary computes deliver delay");
    check(sum.present.n == 3 && sum.present.p50_us == 26000 && sum.present.max_us == 30000,
          "summary computes present percentiles");
    check(sum.swap_to_present.n == 3 && sum.swap_to_present.p50_us == 18000,
          "summary computes swap->present delay");
    TouchLatency::format_summary(sum, line, sizeof line);
    check(std::string(line).find("latency: touch->swap n=3 p50=8.0 p95=12.0 max=12.0 ms") == 0 &&
              std::string(line).find("touch->present n=3 p50=26.0 p95=30.0 max=30.0 ms") != std::string::npos,
          "summary line matches expected format");
  }

  // Causality: a touch delivered AFTER swap_ns is NOT matched to that swap.
  {
    TouchLatency tl;
    tl.on_touch(kBase + 10 * kMs, kBase + 25 * kMs, 1);  // delivered at 25 ms
    tl.on_swap(1, kBase + 20 * kMs);                     // swap at 20 ms: before delivery!
    check(tl.has_pending() && !tl.has_awaiting(), "touch delivered after swap waits for the next swap");
    tl.on_swap(2, kBase + 36 * kMs);
    check(!tl.has_pending() && tl.has_awaiting(), "next swap at 36 ms matches the touch");
    TouchLatency::Summary sum = tl.flush();
    check(sum.valid && sum.swap.n == 1 && sum.swap.p50_us == 26000,
          "causal match measures full delay from event time (36 - 10 = 26 ms)");
  }

  // Dropped frame by SurfaceFlinger: swap 10 never presented, swap 11 presented -> touches from
  // swap 10 match swap 11's glass time (first visible frame on the glass).
  {
    TouchLatency tl;
    tl.on_touch(kBase + 10 * kMs, kBase + 11 * kMs, 1);
    tl.on_swap(10, kBase + 20 * kMs);
    TouchLatency::Sample smp{};
    tl.on_present(11, kBase + 52 * kMs, &smp);
    check(smp.valid && smp.swap_id == 11 && smp.touches == 1 && smp.first_present_us == 42000,
          "dropped swap rolls forward to the first later swap presented on the glass");
    check(!tl.has_awaiting(), "awaiting cleared after later swap present");
  }

  // Shown without glass time (present_ns == 0): discards that swap's awaiting entries so they
  // are NOT falsely attributed to a later swap's glass time.
  {
    TouchLatency tl;
    tl.on_touch(kBase + 10 * kMs, kBase + 11 * kMs, 1);
    tl.on_swap(20, kBase + 20 * kMs);
    tl.on_present(20, 0);
    check(!tl.has_awaiting(), "untimed swap discards awaiting entries");
    tl.on_touch(kBase + 30 * kMs, kBase + 31 * kMs, 1);
    tl.on_swap(21, kBase + 40 * kMs);
    TouchLatency::Sample smp{};
    tl.on_present(21, kBase + 55 * kMs, &smp);
    check(smp.valid && smp.touches == 1 && smp.first_touch_ns == kBase + 30 * kMs && smp.first_present_us == 25000,
          "later timed swap only gets its own touch");
  }

  // Invalid/stale touch timestamps fall back to delivered_ns; idle taps (>1 s) are ignored.
  {
    TouchLatency tl;
    tl.on_touch(0, kBase + 10 * kMs, 0);                           // zero stamp -> delivered_ns
    tl.on_touch(kBase + 50 * kMs, kBase + 10 * kMs, 1);            // future stamp -> delivered_ns
    tl.on_touch(kBase, kBase + 400 * kMs, 1);                      // >250 ms old -> delivered_ns
    tl.on_swap(1, kBase + 412 * kMs);
    TouchLatency::Summary sum = tl.flush();
    check(sum.valid && sum.swap.n == 3 && sum.deliver.max_us == 0,
          "invalid touch timestamps safely fall back to delivered_ns");

    tl.on_touch(kBase + 1000 * kMs, kBase + 1001 * kMs, 0);
    tl.on_swap(2, kBase + 3000 * kMs);  // 2 s later: static screen tap
    sum = tl.flush();
    check(!sum.valid, "taps waiting >1 s for an unrelated swap are discarded");
  }

  // Periodic summary emission every 3 s during a continuous scroll.
  {
    TouchLatency tl;
    int emitted = 0;
    uint32_t total_swap_n = 0, total_present_n = 0;
    for (uint32_t i = 0; i < 400; ++i) {
      const uint64_t t = kBase + static_cast<uint64_t>(i) * 16 * kMs;
      TouchLatency::Summary sum{};
      tl.on_touch(t, t + 1 * kMs, 1, &sum);
      if (sum.valid) ++emitted, total_swap_n += sum.swap.n, total_present_n += sum.present.n;
      tl.on_swap(100 + i, t + 10 * kMs, &sum);
      if (sum.valid) ++emitted, total_swap_n += sum.swap.n, total_present_n += sum.present.n;
      tl.on_present(100 + i, t + 26 * kMs, nullptr, &sum);
      if (sum.valid) ++emitted, total_swap_n += sum.swap.n, total_present_n += sum.present.n;
    }
    TouchLatency::Summary last = tl.flush();
    if (last.valid) total_swap_n += last.swap.n, total_present_n += last.present.n;
    check(emitted >= 2, "continuous scroll emits periodic summaries every 3 s");
    check(total_swap_n == 400 && total_present_n == 400, "all 400 scroll samples accounted for across windows");
  }

  printf("%s\n", failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
