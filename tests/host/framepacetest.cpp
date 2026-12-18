// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the display's pace (kernel/frame_pace.h): how many refreshes after the one it
// asked for a swap's picture is shown, as the frames' way to the screen gets longer and shorter.
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>

#include "../../kernel/frame_pace.h"

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

using idroid::FramePace;

constexpr uint64_t kMs = 1000000;
constexpr uint64_t k60 = 1000000000ull / 60, k120 = 1000000000ull / 120;
constexpr uint64_t kLead = 10 * kMs;

// A screen of `period` and a stream of frames on it: frame n begins at beat n, asks for the
// refresh after its beat, is given `render` after the beat and its picture sent `way` after it.
struct Stream {
  FramePace pace;
  uint64_t period;
  uint64_t beat = 1000000000ull;  // the next frame's; the compositor takes its pictures at the beats
  explicit Stream(uint64_t p) : period(p) {}
  uint64_t asked() const { return beat + period + kLead; }
  // The next frame: the refreshes after the one it asked for that its picture is kept for,
  // and (through `shown`) those after it that it is shown at.
  uint32_t frame(uint64_t way, uint32_t* shown = nullptr, uint64_t beats = 1) {
    const uint64_t asks = asked();
    const uint64_t not_before = pace.not_before(asks, beat + 4 * kMs, period);
    const uint32_t kept = static_cast<uint32_t>((not_before + period / 4 - asks) / period);
    // The compositor takes at each beat what it holds whose time has come: the refresh shown
    // `lead` after the beat is past `not_before`.
    if (shown) {
      uint64_t at = beat + period;  // the beat the asked refresh's pictures are taken at
      while (at < beat + way + FramePace::kTransitNs || at + kLead <= not_before) at += period;
      *shown = static_cast<uint32_t>((at - beat) / period - 1);
    }
    pace.sent(asks, beat + way, kLead, period);
    beat += beats * period;
    return kept;
  }
};

}  // namespace

int main() {
  check(FramePace::most(k60) == 1, "at 60 Hz a picture is kept one refresh at most");
  check(FramePace::most(1000000000ull / 90) == 2, "at 90 Hz two");
  check(FramePace::most(k120) == 3, "at 120 Hz three: the same two sixtieths from the beat");
  check(FramePace::most(k120 + 20000) == 3, "a period a little over its nominal one is the same rate's");
  check(FramePace::most(1000000000ull / 240) == FramePace::kDeepest, "and no more than kDeepest");
  check(FramePace::most(1000000000ull / 50) == 0, "at 50 Hz none: a second refresh ends past the two sixtieths");
  check(FramePace::most(1000000000ull / 30) == 0, "nor at 30 Hz, where the refresh asked for is all of them");
  check(FramePace::most(1000000000ull / 24) == 0, "nor on a slower screen");
  check(FramePace::most(0) == 0, "no period, no pace");

  {
    FramePace pace;
    check(pace.not_before(5000 * kMs, 4990 * kMs, 0) == 0, "with no period a picture has no time");
    pace.sent(5000 * kMs, 5100 * kMs, kLead, 0);
    check(pace.later() == 0, "and nothing is learnt of it");
  }

  // Light frames: each is at the screen well before its refresh is taken, and is shown at it.
  {
    Stream s(k60);
    bool as_asked = true;
    for (int i = 0; i < 200; ++i) {
      uint32_t shown = 9;
      as_asked = as_asked && s.frame(8 * kMs, &shown) == 0 && shown == 0;
    }
    check(as_asked, "light frames are shown at the refresh they ask for");
    const uint64_t asks = s.asked();
    check(s.pace.not_before(asks, s.beat + 4 * kMs, k60) == asks - k60 / 4,
          "the time is a quarter of a refresh ahead of the refresh meant");
  }

  // Heavy frames, whose way is longer than a refresh: the first is late, the ones after it are
  // each kept for the refresh after the one they asked for, and shown there, one a refresh.
  {
    Stream s(k60);
    uint32_t shown = 9;
    check(s.frame(8 * kMs, &shown) == 0 && shown == 0, "a light frame first");
    check(s.frame(20 * kMs, &shown) == 0 && shown == 1, "the first heavy frame is shown a refresh late");
    check(s.pace.later() == 1, "and the pace is a refresh later from it on");
    bool even = true;
    for (int i = 0; i < 100; ++i) {
      const uint64_t way = (i % 3 == 0 ? 14 : i % 3 == 1 ? 22 : 28) * kMs;
      even = even && s.frame(way, &shown) == 1 && shown == 1;
    }
    check(even, "heavy frames are each shown a refresh after the one they asked for");
    check(s.frame(45 * kMs, &shown) == 1 && shown == 2, "one too slow for that is shown as it comes");
    check(s.pace.later() == 1, "and at 60 Hz the pace goes no deeper");
  }

  // At 30 Hz the refresh a frame asks for is two sixtieths from its beat already.
  {
    const uint64_t k30 = 1000000000ull / 30;
    Stream s(k30);
    uint32_t shown = 9;
    check(s.frame(8 * kMs, &shown) == 0 && shown == 0, "at 30 Hz, a light frame first");
    check(s.frame(40 * kMs, &shown) == 0 && shown == 1, "a late frame is shown a refresh late");
    check(s.pace.later() == 0, "and the pace stays at the refresh asked for");
    const uint64_t asks = s.asked();
    check(s.pace.not_before(asks, s.beat + 4 * kMs, k30) == asks - k30 / 4, "so the next picture's time is its own refresh's");
    check(s.frame(8 * kMs, &shown) == 0 && shown == 0, "and a light frame after the late one is shown as it asked");
    bool as_asked = true;
    for (int i = 0; i < 50; ++i) as_asked = as_asked && s.frame((i % 2 ? 45 : 12) * kMs) == 0;
    check(as_asked && s.pace.later() == 0, "however many frames are late");
  }

  // A picture sent just inside the time the screen needs is late; one just outside is not.
  {
    FramePace pace;
    const uint64_t asks = 5000 * kMs;
    const uint64_t due = asks - kLead - FramePace::kTransitNs;
    pace.not_before(asks, due - 5 * kMs, k60);
    pace.sent(asks, due, kLead, k60);
    check(pace.later() == 0, "sent by the time its refresh's pictures are taken, less the transit: as asked");
    pace.sent(asks, due + 1, kLead, k60);
    check(pace.later() == 1, "a nanosecond after: a refresh later");
  }

  // At 120 Hz a frame's way of two and a half refreshes takes two more, and one of four takes three.
  {
    Stream s(k120);
    uint32_t shown = 9;
    s.frame(20 * kMs, &shown);
    check(s.pace.later() == 2 && shown == 2, "at 120 Hz a 20 ms way is two refreshes later");
    check(s.frame(20 * kMs, &shown) == 2 && shown == 2, "and the frames after it keep to that");
    s.frame(31 * kMs, &shown);
    check(s.pace.later() == 3, "a 31 ms way, three");
    s.frame(80 * kMs, &shown);
    check(s.pace.later() == 3, "and no deeper than the most");
  }

  // The pace falls where the frames pause, once none has needed it for kCalmNs.
  {
    Stream s(k60);
    s.frame(20 * kMs);
    for (int i = 0; i < 30; ++i) s.frame(20 * kMs);
    check(s.pace.later() == 1, "heavy frames keep the pace a refresh later");
    s.beat += 60 * k60;
    uint32_t shown = 9;
    check(s.frame(20 * kMs, &shown) == 1 && shown == 1, "a second's pause keeps the pace");
    bool kept = true;
    for (int i = 0; i < 150; ++i) kept = kept && s.frame(8 * kMs) == 1;
    check(kept, "light frames in an unbroken stream keep it for a while");
    s.beat += 10 * k60;
    check(s.frame(8 * kMs, &shown) == 0 && shown == 0, "after the calm, a pause lets the pace fall");
  }

  // A frame that nearly needed the pace keeps it: within an eighth of a refresh of late.
  {
    Stream s(k60);
    s.frame(20 * kMs);
    check(s.pace.later() == 1, "a heavy frame");
    const uint64_t nearly = k60 - FramePace::kTransitNs - k60 / 16;
    for (int i = 0; i < 200; ++i) s.frame(nearly);
    s.beat += 10 * k60;
    check(s.frame(8 * kMs) == 1, "frames that nearly needed it keep the pace through a pause");
    for (int i = 0; i < 200; ++i) s.frame(8 * kMs);
    s.beat += 10 * k60;
    check(s.frame(8 * kMs) == 0, "frames with room to spare let it fall");
  }

  // In a stream that never pauses it falls after kCalmStreamNs, a step at a time.
  {
    Stream s(k120);
    s.frame(31 * kMs);
    check(s.pace.later() == 3, "three refreshes later");
    const int calm = static_cast<int>(FramePace::kCalmStreamNs / k120);
    bool kept = true;
    for (int i = 0; i < calm - 10; ++i) kept = kept && s.frame(4 * kMs) == 3;
    check(kept, "an unbroken stream keeps the pace for kCalmStreamNs");
    int steps = 0;
    uint32_t last = 3;
    for (int i = 0; i < 20; ++i) {
      const uint32_t now = s.frame(4 * kMs);
      if (now != last) ++steps;
      last = now;
    }
    check(steps == 1 && last == 2, "then it falls one step");
    for (int i = 0; i < calm - 30; ++i) s.frame(4 * kMs);
    check(s.pace.later() == 2, "and the next step waits as long again");
    for (int i = 0; i < 40; ++i) s.frame(4 * kMs);
    check(s.pace.later() == 1, "which then comes");
  }

  // The most falls with the screen's rate: a pace learnt at 120 Hz is cut to 60 Hz's.
  {
    FramePace pace;
    pace.not_before(5000 * kMs, 4990 * kMs, k120);
    pace.sent(5000 * kMs, 5030 * kMs, kLead, k120);
    check(pace.later() == 3, "three at 120 Hz");
    const uint64_t asks = 5100 * kMs;
    check(pace.not_before(asks, 5031 * kMs, k60) == asks + k60 - k60 / 4, "one at 60 Hz");
    const uint64_t k30 = 1000000000ull / 30;
    check(pace.not_before(asks + k30, 5100 * kMs, k30) == asks + k30 - k30 / 4, "none at 30 Hz");
  }

  printf("%s\n", failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
