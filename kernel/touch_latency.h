// SPDX-License-Identifier: GPL-3.0-or-later

// Touch-to-swap and touch-to-present latency tracking (CLOCK_MONOTONIC nanoseconds).
//
// Each touch event delivered to iOS carries Android's MotionEvent timestamp (CLOCK_MONOTONIC,
// same clock as swap_ns in gpu-host and SwapEnd in ikernel) and the moment ikernel enqueued
// it to the guest HID queue. On the first SwapEnd after delivery, each pending touch records
// touch->swap = swap_ns - touch_ns and stays associated with that swap's id until Android's
// display link reports the present fence's glass timestamp (CLOCK_MONOTONIC) for that swap
// (or a later swap if SurfaceFlinger dropped it without latching), recording
// touch->present = present_ns - touch_ns.
//
// Zero work on the swap/present path when no touches are in flight (single atomic load).
// Plain C++ with no ikernel headers, so tests/host/touchlatencytest.cpp builds it alone.
#pragma once
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>

namespace idroid {

class TouchLatency {
 public:
  static constexpr uint64_t kMaxTouchAgeNs = 250'000'000ull;       // 250 ms sanity bound on input stamp
  static constexpr uint64_t kMaxWaitNs = 1'000'000'000ull;         // ignore taps on static screens (>1 s)
  static constexpr uint64_t kSummaryWindowNs = 3'000'000'000ull;   // emit summary every 3 s while touching
  static constexpr size_t kMaxPending = 64;
  static constexpr size_t kMaxAwaiting = 256;
  static constexpr size_t kMaxSamples = 2048;

  struct Stats {
    uint32_t n = 0;
    uint32_t p50_us = 0;
    uint32_t p95_us = 0;
    uint32_t max_us = 0;
  };

  struct Summary {
    bool valid = false;
    Stats swap;
    Stats deliver;
    Stats present;
    Stats swap_to_present;
  };

  struct Sample {
    bool valid = false;
    uint32_t swap_id = 0;
    uint32_t touches = 0;
    uint64_t swap_ns = 0;
    uint64_t present_ns = 0;
    uint64_t first_touch_ns = 0;
    uint64_t last_touch_ns = 0;
    uint32_t first_swap_us = 0;
    uint32_t last_swap_us = 0;
    uint32_t first_present_us = 0;
    uint32_t last_present_us = 0;
  };

  // Fast-path lockless checks: zero overhead when no touches are active.
  bool has_pending() const { return has_pending_.load(std::memory_order_relaxed); }
  bool needs_present() const {
    return has_pending_.load(std::memory_order_relaxed) || has_awaiting_.load(std::memory_order_relaxed);
  }
  bool has_awaiting() const { return has_awaiting_.load(std::memory_order_relaxed); }

  // Records a touch event delivered to iOS. phase: 0 down, 1 move, 2 up, 3 cancel (ignored).
  // Both timestamps are CLOCK_MONOTONIC nanoseconds.
  void on_touch(uint64_t touch_ns, uint64_t delivered_ns, uint32_t phase, Summary* out_summary = nullptr) {
    if (out_summary) *out_summary = {};
    if (phase > 2 || !delivered_ns) return;
    // Validate Android's MotionEvent timestamp against our CLOCK_MONOTONIC read, matching
    // mach_time_of()'s guard: reject zero, future, or stale timestamps.
    uint64_t event_ns = delivered_ns;
    if (touch_ns && touch_ns <= delivered_ns && delivered_ns - touch_ns < kMaxTouchAgeNs) event_ns = touch_ns;

    std::lock_guard<std::mutex> hold(lock_);
    maybe_flush_locked(delivered_ns, false, out_summary);
    if (pending_count_ == kMaxPending) {
      pending_head_ = (pending_head_ + 1) % kMaxPending;
      --pending_count_;
    }
    pending_[(pending_head_ + pending_count_++) % kMaxPending] = {event_ns, delivered_ns};
    has_pending_.store(true, std::memory_order_relaxed);
  }

  // Matches all pending touches delivered at or before `swap_ns` to `swap_id`.
  // Returns true if this swap matched at least one touch (or touches are already awaiting present).
  bool on_swap(uint32_t swap_id, uint64_t swap_ns, Summary* out_summary = nullptr) {
    if (out_summary) *out_summary = {};
    if (!swap_ns) return has_awaiting();
    if (!has_pending_.load(std::memory_order_relaxed)) return has_awaiting();

    std::lock_guard<std::mutex> hold(lock_);
    // Prune stale awaiting entries that never got a present report.
    prune_awaiting_locked(swap_ns);

    while (pending_count_) {
      const Pending& p = pending_[pending_head_];
      if (p.delivered_ns > swap_ns) break;
      pending_head_ = (pending_head_ + 1) % kMaxPending;
      --pending_count_;

      if (swap_ns < p.event_ns || swap_ns - p.event_ns > kMaxWaitNs) continue;
      if (!window_start_ns_) window_start_ns_ = swap_ns;
      const uint32_t swap_us = to_us(swap_ns - p.event_ns);
      const uint32_t deliver_us = p.delivered_ns >= p.event_ns ? to_us(p.delivered_ns - p.event_ns) : 0;
      if (swap_n_ < kMaxSamples) swap_us_[swap_n_++] = swap_us;
      if (deliver_n_ < kMaxSamples) deliver_us_[deliver_n_++] = deliver_us;

      if (swap_id) {
        if (awaiting_count_ == kMaxAwaiting) {
          awaiting_head_ = (awaiting_head_ + 1) % kMaxAwaiting;
          --awaiting_count_;
        }
        awaiting_[(awaiting_head_ + awaiting_count_++) % kMaxAwaiting] = {swap_id, p.event_ns, swap_ns};
      }
    }

    has_pending_.store(pending_count_ != 0, std::memory_order_relaxed);
    has_awaiting_.store(awaiting_count_ != 0, std::memory_order_relaxed);
    maybe_flush_locked(swap_ns, swap_n_ >= kMaxSamples, out_summary);
    return awaiting_count_ != 0;
  }

  // Matches awaiting touches for `swap_id` (and any earlier swap dropped by SurfaceFlinger) to
  // `present_ns` (CLOCK_MONOTONIC glass presentation time). When `present_ns` is 0, the swap was
  // shown without a glass timestamp: drop its entries so they are not misattributed to a later swap.
  void on_present(uint32_t swap_id, uint64_t present_ns, Sample* out_sample = nullptr,
                  Summary* out_summary = nullptr) {
    if (out_sample) *out_sample = {};
    if (out_summary) *out_summary = {};
    if (!swap_id || !has_awaiting_.load(std::memory_order_relaxed)) return;

    std::lock_guard<std::mutex> hold(lock_);
    Sample sample{};
    sample.swap_id = swap_id;
    sample.present_ns = present_ns;

    while (awaiting_count_) {
      const Awaiting& a = awaiting_[awaiting_head_];
      if (static_cast<int32_t>(swap_id - a.swap_id) < 0) break;
      awaiting_head_ = (awaiting_head_ + 1) % kMaxAwaiting;
      --awaiting_count_;

      if (!present_ns) continue;  // shown without a glass time: discard rather than shift to next swap
      if (present_ns < a.event_ns || present_ns - a.event_ns > kMaxWaitNs) continue;
      if (!window_start_ns_) window_start_ns_ = present_ns;

      const uint32_t pres_us = to_us(present_ns - a.event_ns);
      const uint32_t s2p_us = present_ns >= a.swap_ns ? to_us(present_ns - a.swap_ns) : 0;
      const uint32_t sw_us = a.swap_ns >= a.event_ns ? to_us(a.swap_ns - a.event_ns) : 0;
      if (present_n_ < kMaxSamples) present_us_[present_n_++] = pres_us;
      if (s2p_n_ < kMaxSamples) s2p_us_[s2p_n_++] = s2p_us;

      if (!sample.touches) {
        sample.swap_ns = a.swap_ns;
        sample.first_touch_ns = a.event_ns;
        sample.first_swap_us = sw_us;
        sample.first_present_us = pres_us;
      }
      sample.swap_ns = a.swap_ns;
      sample.last_touch_ns = a.event_ns;
      sample.last_swap_us = sw_us;
      sample.last_present_us = pres_us;
      ++sample.touches;
    }

    has_awaiting_.store(awaiting_count_ != 0, std::memory_order_relaxed);
    if (sample.touches && out_sample) {
      sample.valid = true;
      *out_sample = sample;
    }
    if (present_ns) maybe_flush_locked(present_ns, present_n_ >= kMaxSamples, out_summary);
  }

  // Drops all awaiting-present entries (e.g., if host tells no glass times).
  void clear_awaiting() {
    std::lock_guard<std::mutex> hold(lock_);
    awaiting_head_ = awaiting_count_ = 0;
    has_awaiting_.store(false, std::memory_order_relaxed);
  }

  // Forces a summary flush if any samples are accumulated.
  Summary flush() {
    std::lock_guard<std::mutex> hold(lock_);
    Summary out{};
    build_summary_locked(&out);
    return out;
  }

  static int format_summary(const Summary& s, char* buf, size_t cap) {
    if (!s.valid || !buf || !cap) return 0;
    if (s.present.n) {
      return snprintf(buf, cap,
                      "latency: touch->swap n=%u p50=%.1f p95=%.1f max=%.1f ms (deliver p50=%.1f ms); "
                      "touch->present n=%u p50=%.1f p95=%.1f max=%.1f ms (swap->present p50=%.1f ms)",
                      s.swap.n, s.swap.p50_us / 1000.0, s.swap.p95_us / 1000.0, s.swap.max_us / 1000.0,
                      s.deliver.p50_us / 1000.0, s.present.n, s.present.p50_us / 1000.0,
                      s.present.p95_us / 1000.0, s.present.max_us / 1000.0, s.swap_to_present.p50_us / 1000.0);
    }
    return snprintf(buf, cap,
                    "latency: touch->swap n=%u p50=%.1f p95=%.1f max=%.1f ms (deliver p50=%.1f ms); "
                    "touch->present n=0",
                    s.swap.n, s.swap.p50_us / 1000.0, s.swap.p95_us / 1000.0, s.swap.max_us / 1000.0,
                    s.deliver.p50_us / 1000.0);
  }

  static int format_sample(const Sample& s, char* buf, size_t cap) {
    if (!s.valid || !buf || !cap) return 0;
    if (s.touches == 1) {
      return snprintf(buf, cap,
                      "latency: sample swap=%u swap_ns=%" PRIu64 " touches=1 touch_ns=%" PRIu64
                      " swap_ms=%.1f present_ms=%.1f",
                      s.swap_id, s.swap_ns, s.first_touch_ns, s.first_swap_us / 1000.0,
                      s.first_present_us / 1000.0);
    }
    return snprintf(buf, cap,
                    "latency: sample swap=%u swap_ns=%" PRIu64 " touches=%u touch_ns=%" PRIu64 "..%" PRIu64
                    " swap_ms=%.1f..%.1f present_ms=%.1f..%.1f",
                    s.swap_id, s.swap_ns, s.touches, s.first_touch_ns, s.last_touch_ns,
                    s.first_swap_us / 1000.0, s.last_swap_us / 1000.0,
                    s.first_present_us / 1000.0, s.last_present_us / 1000.0);
  }

 private:
  struct Pending {
    uint64_t event_ns;
    uint64_t delivered_ns;
  };
  struct Awaiting {
    uint32_t swap_id;
    uint64_t event_ns;
    uint64_t swap_ns;
  };

  static uint32_t to_us(uint64_t ns) {
    const uint64_t us = ns / 1000;
    return us > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(us);
  }

  static Stats summarize(uint32_t* vals, uint32_t n) {
    Stats st{};
    if (!n) return st;
    std::sort(vals, vals + n);
    st.n = n;
    st.p50_us = vals[(n - 1) / 2];
    const uint32_t p95_idx = (n * 95 + 99) / 100 - 1;
    st.p95_us = vals[p95_idx < n ? p95_idx : n - 1];
    st.max_us = vals[n - 1];
    return st;
  }

  void prune_awaiting_locked(uint64_t now_ns) {
    while (awaiting_count_) {
      const Awaiting& a = awaiting_[awaiting_head_];
      if (now_ns >= a.event_ns && now_ns - a.event_ns <= kMaxWaitNs) break;
      awaiting_head_ = (awaiting_head_ + 1) % kMaxAwaiting;
      --awaiting_count_;
    }
  }

  void maybe_flush_locked(uint64_t now_ns, bool full, Summary* out) {
    if (!out || (!swap_n_ && !present_n_)) return;
    const bool due = window_start_ns_ && now_ns >= window_start_ns_ + kSummaryWindowNs;
    if (!full && !due) return;
    build_summary_locked(out);
  }

  void build_summary_locked(Summary* out) {
    if (!swap_n_ && !present_n_) return;
    out->valid = true;
    out->swap = summarize(swap_us_, swap_n_);
    out->deliver = summarize(deliver_us_, deliver_n_);
    out->present = summarize(present_us_, present_n_);
    out->swap_to_present = summarize(s2p_us_, s2p_n_);
    swap_n_ = deliver_n_ = present_n_ = s2p_n_ = 0;
    window_start_ns_ = 0;
  }

  std::mutex lock_;
  std::atomic<bool> has_pending_{false};
  std::atomic<bool> has_awaiting_{false};
  Pending pending_[kMaxPending] = {};
  size_t pending_head_ = 0, pending_count_ = 0;
  Awaiting awaiting_[kMaxAwaiting] = {};
  size_t awaiting_head_ = 0, awaiting_count_ = 0;
  uint64_t window_start_ns_ = 0;
  uint32_t swap_us_[kMaxSamples] = {};
  uint32_t deliver_us_[kMaxSamples] = {};
  uint32_t present_us_[kMaxSamples] = {};
  uint32_t s2p_us_[kMaxSamples] = {};
  uint32_t swap_n_ = 0, deliver_n_ = 0, present_n_ = 0, s2p_n_ = 0;
};

}  // namespace idroid
