// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <ctime>

namespace idroid::sysprof {

enum class Kind { Bsd, Mach, Platform, Fault, NestedFault, Send, Method, IoTrap, Gap };

struct Message {
  uint32_t send_id, remote, local, receive, recv_id, member, reply, result;
  int send_dest, sender_pid, sender_tid;
  bool send, recv, waited, delivered;
};

struct Futex {
  uint64_t address;
  int result;  // negative errno, zero on wake from wait, positive number woken
  bool wake;
  int grant_tid;
};

struct Completions {
  uint64_t before, after;
  int result;
};

union Detail {
  Message message;
  Futex futex;
  Completions completions;
};

struct Call {
  Kind kind;
  uint32_t number;
  int destination = 0;  // guest pid for IPC, negative kernel object kind for MIG
  const char* service = nullptr;
  const Detail* detail = nullptr;
  bool waited = false;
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

bool init(const char* programs = nullptr);
void record(int pid, int tid, const char* path, Call call, uint64_t end, uint64_t elapsed,
            const char* thread = nullptr);
void flush(uint64_t end);
void* report(void*);

}  // namespace idroid::sysprof
