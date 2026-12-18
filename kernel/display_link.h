// SPDX-License-Identifier: GPL-3.0-or-later

// The display link: the panel's pictures as the buffers the GPU drew them into, handed to the
// program that shows them with no copy. The GPU's host process draws each presented frame into
// an AHardwareBuffer (a Vulkan swapchain image) and sends the buffer's handle; the Android app
// gives it to SurfaceFlinger as its panel layer's buffer and says when it is off the screen, so
// the swapchain takes it back.
//
// A SOCK_SEQPACKET unix socket the app listens on, in the abstract namespace (IDROID_DISPLAY_LINK_NAME):
// one message a packet, 32-bit little-endian words. An app and a host of different users (a
// host run from adb's shell) cannot connect to each other; then a relay of the app's user
// carries the packets and their file descriptors between them (tools/display-relay.c).
//
// Host to app:
//   a buffer:  'IDBF', id low, id high, width, height. The next packet is the buffer's handle,
//              as AHardwareBuffer_sendHandleToUnixSocket writes it. Sent once a buffer, before
//              its first frame.
//   a frame:   'IDFR', id low, id high, sequence, flags. Bit 0 says the packet carries an
//              acquire fence. Bit 1 says this host accepts release fences and retains frames
//              until they are released even if the app's layer goes away. Bit 2 asks when the
//              frame is on the glass ('IDPT'), of an app that says it tells.
//              Buffer id 0 (no buffer has it), sequence 0, flags 0: the GPU's layer hides, so
//              the panel link's pictures under it show, until the next frame. The frame on the
//              layer stays there and is released as before. (An app before this finds no
//              buffer 0 and answers a release of sequence 0, which no frame has.)
//   its time:  'IDTM', sequence, time low, time high, 0. Ahead of the frame of that sequence,
//              to an app that says it keeps frames to their times: the screen is not to show
//              the frame before its refresh at that time (CLOCK_MONOTONIC nanoseconds), which
//              is the refresh the guest's compositor drew it for, or one a whole number of
//              refreshes after it (kernel/frame_pace.h). A frame ready early then waits for
//              its refresh, where it would else be shown a refresh early in place of the frame
//              before it. A frame with no time ahead of it is shown as soon as it can be.
// App to host:
//   released:  'IDRL', sequence, flags. Bit 0 says exactly one release fence is attached.
//              With flags 0 the frame is already safe to reuse. A mismatched packet never
//              releases the frame.
//   showing:   'IDSH', 1 or 0, supports release fences (1 or 0). Sent at connection and at
//              each surface change. Word c is the protocol version; version 1 apps mark
//              attached release fences and acknowledge only after release, and a host that
//              requires version 1 uses the copied panel link with older apps. Word d carries
//              flags: kDisplayShowingHidden is set when the app intentionally has no Android
//              surface (distinct from a foreground layer-creation fallback);
//              kDisplayTellsGlassTimes, when the app tells when frames are on the glass
//              ('IDPT'); kDisplayPacesFrames, when it keeps frames to their times ('IDTM').
//   refresh:   'IDRR', period_ns low, period_ns high. The physical display's live presented refresh
//              period in nanoseconds, bounded by its active mode. Sent at connection and when the
//              effective rate changes so host ADPF targets follow thermal or power caps without
//              reacting to idle LTPO dips. The host clears it on disconnect, and older hosts ignore
//              unknown magic.
//   on glass:  'IDPT', sequence, time low, time high, lead. Answers a frame that asked (its
//              bit 2) once the screen's compositor has shown it: when the panel lit it
//              (CLOCK_MONOTONIC nanoseconds, the present fence's time; 0 where the screen
//              gives none) and how many nanoseconds before that the compositor took the
//              frame (its latch; 0 where not known). A frame the compositor never took (a later
//              one replaced it first) gets no answer.
//
// Plain C, so the app's native side, the relay and the host all include it.
#pragma once
#include <stdint.h>

#define IDROID_DISPLAY_LINK_NAME "idroid-display"

enum {
  kDisplayBuffer = 0x46424449,    // 'IDBF'
  kDisplayFrame = 0x52464449,     // 'IDFR'
  kDisplayReleased = 0x4c524449,  // 'IDRL'
  kDisplayShowing = 0x48534449,   // 'IDSH'
  kDisplayRefresh = 0x52524449,   // 'IDRR'
  kDisplayOnGlass = 0x54504449,   // 'IDPT'
  kDisplayFrameTime = 0x4d544449,  // 'IDTM'
};

enum {
  kDisplayAcquireFence = 1u << 0,
  kDisplayReleaseFences = 1u << 1,
  kDisplayGlassTime = 1u << 2,
  kDisplayReleaseFence = 1u << 0,
  kDisplayShowingHidden = 1u << 0,    // of 'IDSH''s last word, as the two after it
  kDisplayTellsGlassTimes = 1u << 1,
  kDisplayPacesFrames = 1u << 2,
};

enum { kDisplayVersion = 1 };

enum {
  kDisplayRefreshMinHz = 30,
  kDisplayRefreshMaxHz = 480,
  kDisplayRefreshPeriodMinNs = 1000000000 / kDisplayRefreshMaxHz,
  kDisplayRefreshPeriodMaxNs = 1000000000 / kDisplayRefreshMinHz,
};

struct DisplayPacket {
  uint32_t magic;
  uint32_t a, b, c, d;  // as the message's kind says, in its order
};

// Converts a display refresh rate in Hz (30..480) to its period in nanoseconds, or 0 if invalid.
static inline int64_t display_refresh_period_ns(float hz) {
  if (!(hz >= (float)kDisplayRefreshMinHz && hz <= (float)kDisplayRefreshMaxHz)) return 0;
  return (int64_t)(1000000000.0 / (double)hz);
}

// Picks the refresh rate to report to ADPF from the active display mode, live presented rate,
// previously chosen rate, Android thermal/power-save state, and whether frames are actively
// flowing. Idle downward dips below mode_hz keep the previous rate instead of relaxing ADPF,
// while recovery to mode_hz applies immediately.
static inline float display_choose_refresh_hz(float mode_hz, float live_hz, float current_hz,
                                              int capped, int frames_flowing) {
  const int mode_ok = display_refresh_period_ns(mode_hz) > 0;
  const int live_ok = display_refresh_period_ns(live_hz) > 0;
  if (!mode_ok) return live_ok ? live_hz : 0.0f;
  if (!live_ok || live_hz >= mode_hz) return mode_hz;
  if (capped || frames_flowing) return live_hz;
  if (display_refresh_period_ns(current_hz) > 0 && current_hz < mode_hz) return current_hz;
  return mode_hz;
}

struct DisplayRefreshState {
  int32_t display_id;
  int has_display;
  float rate_hz;
};

// Updates refresh-selection state for the active physical display. Switching displays discards
// the previous display's accepted rate and ignores stale frame-flow state so a slower external
// display never carries into a faster panel. Sets *switched to 1 when the display ID changes.
static inline float display_update_refresh_state(struct DisplayRefreshState* st, int32_t display_id,
                                                 float mode_hz, float live_hz, int capped,
                                                 int frames_flowing, int* switched) {
  const int changed = !st->has_display || st->display_id != display_id;
  if (switched) *switched = changed;
  const float prev_hz = changed ? 0.0f : st->rate_hz;
  const int flowing = changed ? 0 : frames_flowing;
  const float hz = display_choose_refresh_hz(mode_hz, live_hz, prev_hz, capped, flowing);
  if (changed) {
    st->display_id = display_id;
    st->has_display = 1;
    st->rate_hz = 0.0f;
  }
  if (display_refresh_period_ns(hz) > 0) st->rate_hz = hz;
  return hz;
}

static inline struct DisplayPacket display_make_refresh_packet(int64_t period_ns) {
  const uint64_t v = period_ns > 0 ? (uint64_t)period_ns : 0;
  struct DisplayPacket p = {
      kDisplayRefresh,
      (uint32_t)v,
      (uint32_t)(v >> 32),
      0,
      0,
  };
  return p;
}

// Parses a kDisplayRefresh packet. Returns 1 and writes *period_ns on success.
static inline int display_parse_refresh_packet(const struct DisplayPacket* p, int64_t* period_ns) {
  if (!p || p->magic != kDisplayRefresh) return 0;
  const uint64_t v = ((uint64_t)p->b << 32) | p->a;
  if (v < (uint64_t)kDisplayRefreshPeriodMinNs || v > (uint64_t)kDisplayRefreshPeriodMaxNs) return 0;
  if (period_ns) *period_ns = (int64_t)v;
  return 1;
}

// Never ask ADPF for a shorter work duration than the physical panel's refresh period allows.
static inline int64_t display_clamp_period_ns(int64_t guest_period_ns, int64_t display_period_ns) {
  if (guest_period_ns <= 0) return guest_period_ns;
  return display_period_ns > guest_period_ns ? display_period_ns : guest_period_ns;
}
