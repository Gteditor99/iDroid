// SPDX-License-Identifier: GPL-3.0-or-later

// The link between ikernel and the GPU's host process (--gpu SOCKET): a guest process's calls
// on reims-vgpu's accelerator client, carried as they are to the process that holds the device
// and does the accelerator kext's part for it (the control ring, the region's blocks, the
// queues' wakes). Plain C++ with no header of ikernel's, so the host builds it too.
//
// A SOCK_SEQPACKET unix socket, one request and one reply a packet, little-endian. A guest
// process holds as many connections as it has calls in flight: its first opens its client
// (kOpen), the others join it (kAttach). The client lives until one of its connections ends,
// which is the process's close of it, or its death.
#pragma once
#include <cstdint>

namespace idroid::gpulink {

inline constexpr uint32_t kMagic = 0x4b4c4749;  // "IGLK"
inline constexpr uint32_t kScalars = 16;
inline constexpr uint32_t kStructMax = 64 * 1024;

enum Op : uint32_t {
  // The device, before any client: the reply's bytes are a device record (kernel/gpu.cpp).
  kHello = 1,
  // A new client. The reply carries its number and key, and the region's file as SCM_RIGHTS.
  kOpen = 2,
  // This connection is `client`'s too, where `key` is its key.
  kAttach = 3,
  // A call of the client's: `selector`, the scalars in, the struct in after the request.
  kMethod = 4,

  // Shared events across processes, as reims-vgpu's kext carries them: a port of the kext's
  // (its 'RGSE' user client) that a process opens for an event of its own, which names the
  // event device-wide (Export) and of which any process that holds the port makes an event of
  // its own (Import). The port is ikernel's; its name is the host's.
  //
  // A new port: out[0] its name, which no other port has. Of no client.
  kEventPort = 5,
  // The port's Export, a call of the client's: in[0] the port's name, then the context, the
  // event's id and the listen queue's, as the kext's selector 10 takes them; out[0] the
  // device's status.
  kEventExport = 6,
  // The port's Import, a call of the client's: in as Export's (the kext's selector 11);
  // out[0] the device's status, out[1] the event's value.
  kEventImport = 7,
  // No process holds the port in[0] names. Of no client.
  kEventUnname = 8,

  // The display's part in a swap, which a phone's framebuffer driver does with the events its
  // swap names: it waits for one to reach a value before it shows the swap's surface, and
  // sets one once the surface is off the glass. Of no client; the host holds the events.
  //
  // Returns once the event of port in[0] is at least in[1], or after in[2] milliseconds
  // (kIOReturnTimeout): out[0] its value.
  kEventWait = 9,
  // Sets the event of port in[0] to in[1].
  kEventSignal = 10,
  // Shows the surface in[0] names (an IOSurface's id, as the textures made of it name it) on
  // the display, from the GPU's own picture of it, with no copy (kernel/display_link.h).
  // kIOReturnUnsupported where nothing takes the host's pictures now: the caller shows the
  // surface's pages itself. out[0] is 1 where the picture is in the display's own buffer as
  // the call returns (the host's window drew it, a copy on the GPU, ordered before any work
  // on the surface that comes after): the display reads the surface no more, so it may be
  // drawn into again at once, while this picture is still on the screen. in[1], where nonzero,
  // is when the compositor gave the swap (its SwapEnd, CLOCK_MONOTONIC nanoseconds) and in[2]
  // the panel's refresh period in nanoseconds: the host times its part of the frame, the swap
  // to the window's picture of it, against the refresh (gpu/host/frame_hint.hpp). in[3], where
  // nonzero, is the swap's id: kShown names the swap by it once its picture is on the screen.
  // in[4], where nonzero, is the time the screen is not to show the picture before
  // (CLOCK_MONOTONIC nanoseconds).
  kPresent = 11,

  // Surfaces in place: the GPU works on an IOSurface's own pages (reims-vgpu's surface blocks,
  // cached), which then are bytes of one file of the host's, the surface RAM, that ikernel
  // allocates every surface from. A surface block's call (kMethod, the kext's selector 0x109 in
  // its six-input form) then carries two inputs more: in[6] the offset of the surface's pixels
  // in the surface RAM and in[7] their length, both whole 16 KiB pages.
  //
  // The surface RAM: out[0] its size in bytes, the file as SCM_RIGHTS. kIOReturnUnsupported
  // where the device uses no surface in place. Of no client.
  kSurfaceRam = 12,
  // A CPU's lock of the surface in[0] (an IOSurface's id), in[1] nonzero for one that only
  // reads: returns once the surface's pages hold what the GPU drew, and has the GPU read them
  // again after a lock that writes. Of no client; at once for a surface with no block.
  kSurfaceLock = 13,
  // The surface in[0] is gone from every process: returns once no block names its pages, so
  // they may be another surface's. kIOReturnTimeout where one still does. Of no client.
  kSurfaceGone = 14,

  // One wait, one present and one release, in order. in[0..2] as kPresent,
  // in[3..5] as kEventWait and in[6..7] as kEventSignal; in[8..9], where given, as
  // kPresent's in[3..4]. out[0] is SwapResult.
  // An older host returns kIOReturnUnsupported before touching any event. One from before
  // in[8..9] takes eight scalars and no other count: it answers ten kIOReturnBadArgument, also
  // before touching any event, and is asked again with eight (ask_swap).
  kSwap = 15,

  // Upgrades a client connection (after kOpen or kAttach) to a shared-memory RPC channel
  // (kernel/gpu_shm.h): out[0] is sizeof(ShmChannel) and the memfd arrives via SCM_RIGHTS.
  // Once enabled, every subsequent call on this connection uses the shared channel while
  // the socket remains open for peer-death detection and blocking-wait wakeups.
  // An older host returns kIOReturnUnsupported and the connection stays on SOCK_SEQPACKET.
  kEnableShm = 16,

  // The swaps the screen has shown: returns once the app that shows the display's pictures
  // has said so of one (kernel/display_link.h's 'IDPT'), or after in[0] milliseconds. out[0] is
  // how many swaps follow (0 after the wait), kShownMax at most, three scalars each, oldest
  // first: the id its present gave (kPresent's in[3]), when its picture was on the glass
  // (CLOCK_MONOTONIC nanoseconds), and how long before that the screen's compositor took the
  // picture (nanoseconds, 0 where it is not known). A swap is told of once, to whoever asks
  // first; one whose picture never reached the glass, never. kIOReturnUnsupported where nothing
  // shows the host's pictures. Of no client.
  kShown = 17,
};
inline constexpr uint32_t kShownMax = 5;

enum class SwapResult : uint64_t {
  Separate,    // use the three individual requests
  WaitFailed,  // only the wait was attempted
  Panel,       // waited, host declined the picture
  Held,        // host still needs the surface
  Copied,      // caller must send the release
  Released,    // host sent the release after copying
};

// The host may release a surface only once the window has its own copy.
template <class Wait, class Present, class Signal>
SwapResult run_swap(Wait wait, Present present, Signal signal) {
  if (!wait()) return SwapResult::WaitFailed;
  uint64_t copied = 0;
  if (!present(&copied)) return SwapResult::Panel;
  if (!copied) return SwapResult::Held;
  return signal() ? SwapResult::Released : SwapResult::Copied;
}

// A kSwap asked of a host that may be from before the swap's id and time (in[8..9]).
// `ask(whole)` gives the request, with those two scalars or without, and returns the host's
// result. That host answers the whole request `refused` (kIOReturnBadArgument) before it touches
// an event, so the swap is given it once more without them, and `*plain` keeps that this host
// takes no more: the swaps after it are asked that way at once. Any other result is the swap's
// and stands: a reply that was lost may follow a present that was done, and nothing is asked
// twice for it.
template <class Ask>
int32_t ask_swap(Ask ask, int32_t refused, bool* plain) {
  if (*plain) return ask(false);
  const int32_t result = ask(true);
  if (result != refused) return result;
  const int32_t again = ask(false);
  if (again != refused) *plain = true;
  return again;
}

struct Request {
  uint32_t magic;
  uint32_t op;
  uint64_t client;
  uint64_t key;
  uint32_t selector;
  uint32_t scalars_in;
  uint32_t scalars_out;     // how many the caller asks for
  uint32_t struct_in_size;  // the bytes after this
  uint64_t struct_out_max;
  uint64_t in[kScalars];
};

struct Reply {
  int32_t result;  // an IOReturn
  uint32_t scalars_out;
  uint32_t struct_out_size;  // the bytes after this
  uint32_t reserved;
  uint64_t client;
  uint64_t key;
  // A block of the region the client now holds, to map at its window's base + the offset;
  // a size of 0 is none.
  uint64_t map_offset;
  uint64_t map_size;
  uint64_t out[kScalars];
};

}  // namespace idroid::gpulink
