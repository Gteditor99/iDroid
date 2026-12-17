// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <ctime>

namespace idroid::sysprof {

enum class Kind { Bsd, Mach, Platform, Fault, NestedFault, Send, Method, IoTrap, Gap };

struct Call {
  Kind kind;
  uint32_t number;
  int destination = 0;  // guest pid for IPC, negative kernel object kind for MIG
  const char* service = nullptr;
};

inline uint64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// Installed before the first guest runs. No clock reads on ordinary boots.
inline void (*submit)(Call call, uint64_t end, uint64_t elapsed) = nullptr;

struct Scope {
  Call call;
  uint64_t start = submit ? now_ns() : 0;

  ~Scope() {
    if (start) {
      uint64_t end = now_ns();
      submit(call, end, end - start);
    }
  }
};

inline void swap(uint64_t previous, uint64_t queued) {
  if (submit && previous && queued >= previous + 60000000)
    submit({Kind::Gap, 0}, queued, queued - previous);
}

bool init();
void record(int pid, int tid, const char* path, Call call, uint64_t end, uint64_t elapsed);
void flush(uint64_t end);
void* report(void*);

}  // namespace idroid::sysprof
