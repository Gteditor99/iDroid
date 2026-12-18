// SPDX-License-Identifier: GPL-3.0-or-later

// The display's pace: at which of the screen's refreshes each swap's picture is shown.
//
// A swap asks for a presentation time: the refresh its compositor drew it for, the next after
// the beat it began the frame at. A phone's display pipe shows the swap at that refresh, never
// before it, and at a later one only where the picture came late. The screen here is another
// compositor's (Android's SurfaceFlinger), which shows at each of its refreshes the newest
// picture it holds. One that is ready a refresh early is shown a refresh early, in place of
// the one before it, which is then never seen, and the refresh after has none to show. A heavy
// frame's way from its beat to that compositor (the render server's work, the translation, the
// GPU's, the host's copy) takes about a refresh, a little less or a little more from one frame
// to the next, so its pictures came now before a refresh's deadline and now after it: two for
// one refresh and none for the next, though neither the render server nor the GPU was late.
//
// So each picture goes to the screen with the time it is not to be shown before
// (kernel/gpu_link.h's kPresent, kernel/display_link.h's 'IDTM'), which the app gives
// SurfaceFlinger as the frame's desired present time: the refresh the swap asked for, or a
// whole number of refreshes after it where the frames' way is longer than a refresh. Shown
// each that many refreshes later, they are as even as on time. FramePace keeps that number:
//
// - It rises at once to what a picture needed that was sent too late for its refresh, as far
//   as most() allows. That picture is shown as soon as it can be, which is the refresh the
//   pictures after it then keep to.
// - It falls only once no picture has needed it, nor come within an eighth of a refresh of
//   needing it, for kCalmNs, and then where the frames pause (kPauseRefreshes with none),
//   where the step is not seen. In a stream of frames that never pauses it falls after
//   kCalmStreamNs, a step at a time, each at the cost of one picture never seen (the one
//   before the step and the one after it are for the same refresh).
//
// Plain C++ with no header of ikernel's, so its test builds it alone
// (tests/host/framepacetest.cpp). Every time is CLOCK_MONOTONIC nanoseconds. One thread's.
#pragma once
#include <cstdint>

namespace idroid {

class FramePace {
 public:
  // The longest a frame's way to the glass is taken to be, from the beat it began at: two
  // sixtieths of a second. Frames that take longer are shown as they come.
  static constexpr uint64_t kWayNs = 2 * (1000000000ull / 60);
  // From the host's picture to SurfaceFlinger holding it with its GPU copy done: the picture
  // has to be sent this long before the compositor takes the refresh's pictures.
  static constexpr uint64_t kTransitNs = 4500000;
  static constexpr uint64_t kCalmNs = 2000000000ull;
  static constexpr uint64_t kCalmStreamNs = 10000000000ull;
  static constexpr uint32_t kPauseRefreshes = 3;
  static constexpr uint32_t kDeepest = 7;

  // The most refreshes after the one it asked for that a picture is kept for: those that end
  // within kWayNs of the frame's beat, the refresh asked for being the first after it. None
  // where that refresh is already the whole of it, a screen of 50 Hz or slower.
  static uint32_t most(uint64_t period_ns) {
    if (!period_ns) return 0;
    // A period a little longer than its nominal one is still that rate's.
    const uint64_t whole = (kWayNs + period_ns / 8) / period_ns;
    return whole < 2 ? 0 : whole - 1 > kDeepest ? kDeepest : static_cast<uint32_t>(whole - 1);
  }

  // A swap given at `given_ns` asks for its picture on the glass at `asked_ns`, of a screen
  // that refreshes every `period_ns`: the time the picture is not to be shown before, a
  // quarter of a refresh ahead of the refresh meant, so that the screen's own clock, which
  // reads the same refresh a little earlier or later, names no other.
  uint64_t not_before(uint64_t asked_ns, uint64_t given_ns, uint64_t period_ns) {
    if (!period_ns) return 0;
    const uint32_t cap = most(period_ns);
    if (later_ > cap) later_ = cap;
    const bool paused = !given_ns_ || given_ns >= given_ns_ + kPauseRefreshes * period_ns;
    given_ns_ = given_ns;
    while (later_ && given_ns >= needed_ns_[later_] + (paused ? kCalmNs : kCalmStreamNs)) {
      --later_;
      if (paused) continue;
      // One picture is lost to the step: the next step waits as long again.
      for (uint32_t d = 1; d <= later_; ++d) needed_ns_[d] = given_ns;
      break;
    }
    return asked_ns + later_ * period_ns - period_ns / 4;
  }

  // The picture of a swap that asked for `asked_ns` went to the screen at `sent_ns`; the
  // screen's compositor takes a refresh's pictures `lead_ns` before the refresh.
  void sent(uint64_t asked_ns, uint64_t sent_ns, uint64_t lead_ns, uint64_t period_ns) {
    if (!period_ns) return;
    const uint64_t ahead = lead_ns + kTransitNs;
    const uint64_t due = asked_ns > ahead ? asked_ns - ahead : 0;  // sent by then, shown as asked
    const uint32_t needs = refreshes_after(due, sent_ns, period_ns);
    const uint32_t nearly = refreshes_after(due, sent_ns + period_ns / 8, period_ns);
    for (uint32_t d = 1; d <= nearly && d <= kDeepest; ++d) needed_ns_[d] = sent_ns;
    const uint32_t cap = most(period_ns);
    if (needs > later_) later_ = needs < cap ? needs : cap;
  }

  // How many refreshes after the one a swap asks for its picture is kept for.
  uint32_t later() const { return later_; }

 private:
  // How many refreshes after the one `due` is for a picture sent at `at` can be shown.
  static uint32_t refreshes_after(uint64_t due, uint64_t at, uint64_t period_ns) {
    if (at <= due) return 0;
    const uint64_t n = (at - due + period_ns - 1) / period_ns;
    return n > kDeepest + 1 ? kDeepest + 1 : static_cast<uint32_t>(n);
  }

  uint32_t later_ = 0;
  uint64_t given_ns_ = 0;                  // the last swap's
  uint64_t needed_ns_[kDeepest + 1] = {};  // [d]: when a picture last needed d refreshes, or nearly
};

}  // namespace idroid
