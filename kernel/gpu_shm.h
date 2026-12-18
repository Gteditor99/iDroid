// SPDX-License-Identifier: GPL-3.0-or-later

// Per-connection shared-memory RPC channel between ikernel and gpu-host (C++17, no ikernel
// headers, so gpu-host and host unit tests include it directly).
//
// Negotiated once per client connection via gpulink::kEnableShm. Replaces SOCK_SEQPACKET
// sendmsg/recvmsg + sk_buff copies + scheduler wakeups on hot client calls with two
// cache-line-separated atomic sequence doorbells (req_seq, rep_seq), a shared half-duplex
// payload buffer, futex sleep/wake, and a bounded CPU-aware spin while frames are flowing.
//
// Skip spinning when the last CPU samples match. Either thread may migrate,
// so a deadline still bounds the cost when both land on the same CPU.
//
// Blocking waits (WaitCompletions, blocking TakeAnswers) set kShmReqSocketWake so the client
// sleeps in recv(fd, 1 byte) with zero periodic wakeups when idle and instant EOF if the
// host process exits.
#pragma once

#include <cstdlib>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <sched.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <vector>

#include "gpu_link.h"

namespace idroid::gpulink {

inline constexpr uint32_t kShmVersion = 1;
inline constexpr uint32_t kShmSleepBit = 1u << 0;
inline constexpr uint32_t kShmClosedBit = 1u << 1;
inline constexpr uint32_t kShmSeqStep = 1u << 2;
inline constexpr uint32_t kShmSeqMask = ~(kShmSleepBit | kShmClosedBit);

inline constexpr uint32_t kShmReqSocketWake = 1u << 0;
inline constexpr uint32_t kShmReqFrame = 1u << 1;

inline constexpr uint64_t kShmClientSpinNs = 100000;   // 100 us
inline constexpr uint64_t kShmServerSpinNs = 80000;    // 80 us

// IDROID_GPU_SPIN=0 in the environment turns both spins off (futex waits only), to
// measure what the spin costs in heat against what it saves in delay.
inline bool shm_spin_allowed() {
  static const bool allowed = [] {
    const char* v = getenv("IDROID_GPU_SPIN");
    return !(v && v[0] == '0');
  }();
  return allowed;
}
inline constexpr uint64_t kShmActiveNs = 25000000;     // 25 ms (~40+ fps)
inline constexpr long kShmPeerCheckNs = 200000000;     // 200 ms liveness check on long calls

struct ShmChannel {
  alignas(64) std::atomic<uint32_t> req_seq;
  std::atomic<int32_t> cli_cpu;
  uint32_t version;
  uint32_t req_flags;

  alignas(64) std::atomic<uint32_t> rep_seq;
  std::atomic<int32_t> srv_cpu;

  alignas(64) Request req;
  Reply rep;
  uint8_t payload[kStructMax];
};

static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<int32_t>::is_always_lock_free);

inline uint64_t shm_now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

inline int32_t shm_cur_cpu() {
  const int cpu = sched_getcpu();
  return cpu < 0 ? -1 : static_cast<int32_t>(cpu);
}

inline void shm_cpu_relax() {
#if defined(__aarch64__)
  asm volatile("yield" ::: "memory");
#elif defined(__x86_64__)
  asm volatile("pause" ::: "memory");
#else
  asm volatile("" ::: "memory");
#endif
}

inline int shm_futex_wait(std::atomic<uint32_t>* addr, uint32_t expected, const timespec* timeout) {
  return static_cast<int>(syscall(SYS_futex, addr, FUTEX_WAIT, expected, timeout, nullptr, 0));
}

inline int shm_futex_wake(std::atomic<uint32_t>* addr, int count) {
  return static_cast<int>(syscall(SYS_futex, addr, FUTEX_WAKE, count, nullptr, nullptr, 0));
}

inline bool shm_peer_gone(int fd) {
  pollfd p = {fd, POLLIN | POLLHUP | POLLERR, 0};
  if (poll(&p, 1, 0) <= 0) return false;
  if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) return true;
  char c;
  const ssize_t n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
  return n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR);
}

// A wake alone can arrive between the watcher check and FUTEX_WAIT. Change the
// expected word too, so the server re-arms the wait with a peer-check timeout.
inline void shm_watch_failed(ShmChannel* ch) {
  if (ch->req_seq.fetch_and(~kShmSleepBit, std::memory_order_acq_rel) & kShmSleepBit)
    shm_futex_wake(&ch->req_seq, 1);
}

inline void shm_close(ShmChannel* ch) {
  if (!ch) return;
  ch->req_seq.fetch_or(kShmClosedBit, std::memory_order_acq_rel);
  shm_futex_wake(&ch->req_seq, INT_MAX);
  ch->rep_seq.fetch_or(kShmClosedBit, std::memory_order_acq_rel);
  shm_futex_wake(&ch->rep_seq, INT_MAX);
}

inline ShmChannel* shm_create(int* out_fd) {
  *out_fd = -1;
  const int fd = static_cast<int>(syscall(SYS_memfd_create, "idroid-gpu-link", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  if (fd < 0) return nullptr;
  if (ftruncate(fd, static_cast<off_t>(sizeof(ShmChannel))) != 0 ||
      fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0) {
    ::close(fd);
    return nullptr;
  }
  void* mem = mmap(nullptr, sizeof(ShmChannel), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mem == MAP_FAILED) {
    ::close(fd);
    return nullptr;
  }
  auto* ch = static_cast<ShmChannel*>(mem);
  ch->req_seq.store(0, std::memory_order_relaxed);
  ch->cli_cpu.store(-1, std::memory_order_relaxed);
  ch->version = kShmVersion;
  ch->req_flags = 0;
  ch->rep_seq.store(0, std::memory_order_relaxed);
  ch->srv_cpu.store(-1, std::memory_order_relaxed);
  *out_fd = fd;
  return ch;
}

inline ShmChannel* shm_map(int fd) {
  if (fd < 0) return nullptr;
  void* mem = mmap(nullptr, sizeof(ShmChannel), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mem == MAP_FAILED) return nullptr;
  auto* ch = static_cast<ShmChannel*>(mem);
  if (ch->version != kShmVersion) {
    munmap(ch, sizeof(ShmChannel));
    return nullptr;
  }
  return ch;
}

inline void shm_unmap(ShmChannel* ch) {
  if (ch) munmap(ch, sizeof(ShmChannel));
}

// Client side: send one request and wait for its reply over `ch`.
inline bool shm_call(ShmChannel* ch, int fd, uint32_t& seq, uint64_t frame_ns,
                     const Request& rq, const void* struct_in, bool socket_wake,
                     Reply& rp, std::vector<uint8_t>& struct_out,
                     uint64_t spin_ns = kShmClientSpinNs) {
  if (!ch || rq.struct_in_size > kStructMax) return false;
  const int32_t my_cpu = shm_cur_cpu();
  ch->cli_cpu.store(my_cpu, std::memory_order_relaxed);
  const bool active = !socket_wake && frame_ns && shm_now_ns() - frame_ns <= kShmActiveNs;
  ch->req = rq;
  ch->req_flags = socket_wake ? kShmReqSocketWake : (active ? kShmReqFrame : 0u);
  if (rq.struct_in_size) memcpy(ch->payload, struct_in, rq.struct_in_size);

  const uint32_t next = (seq + kShmSeqStep) & kShmSeqMask;
  uint32_t cur = ch->req_seq.load(std::memory_order_relaxed);
  while (!(cur & kShmClosedBit) &&
         !ch->req_seq.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {}
  if (cur & kShmClosedBit) return false;
  if (cur & kShmSleepBit) shm_futex_wake(&ch->req_seq, 1);

  if (socket_wake) {
    uint8_t wake = 0;
    ssize_t n;
    do n = recv(fd, &wake, 1, 0);
    while (n < 0 && errno == EINTR);
    if (n != 1) return false;
    const uint32_t val = ch->rep_seq.load(std::memory_order_acquire);
    if ((val & kShmClosedBit) || (val & kShmSeqMask) != next) return false;
  } else {
    uint32_t val = ch->rep_seq.load(std::memory_order_acquire);
    const int32_t peer_cpu = ch->srv_cpu.load(std::memory_order_relaxed);
    const bool diff_cpu = my_cpu >= 0 && peer_cpu >= 0 && my_cpu != peer_cpu;
    if (val == seq && spin_ns > 0 && active && diff_cpu && shm_spin_allowed()) {
      const uint64_t limit = shm_now_ns() + spin_ns;
      while ((val = ch->rep_seq.load(std::memory_order_acquire)) == seq) {
        if (shm_now_ns() >= limit) break;
        shm_cpu_relax();
      }
    }
    if (val == seq) {
      uint32_t exp = seq;
      if (ch->rep_seq.compare_exchange_strong(exp, seq | kShmSleepBit,
                                              std::memory_order_acq_rel, std::memory_order_acquire)) {
        const timespec wait_ts = {0, kShmPeerCheckNs};
        while ((val = ch->rep_seq.load(std::memory_order_acquire)) == (seq | kShmSleepBit)) {
          const int r = shm_futex_wait(&ch->rep_seq, seq | kShmSleepBit, &wait_ts);
          if (r < 0 && errno == ETIMEDOUT && shm_peer_gone(fd)) return false;
        }
      } else {
        val = exp;
      }
    }
    if ((val & kShmClosedBit) || (val & kShmSeqMask) != next) return false;
  }

  rp = ch->rep;
  if (rp.scalars_out > kScalars || rp.struct_out_size > kStructMax) return false;
  if (rp.struct_out_size) struct_out.assign(ch->payload, ch->payload + rp.struct_out_size);
  else struct_out.clear();
  seq = next;
  return true;
}

// Server side: wait for the next request on `ch`.
// Returns false on peer close, invalid request, or channel shutdown.
inline bool shm_recv_req(ShmChannel* ch, int fd, uint32_t& seq, uint64_t& last_req_ns,
                         bool spin_next, const std::atomic<bool>* peer_gone_flag,
                         const std::atomic<bool>* peer_fallback_flag,
                         Request& rq, uint32_t& req_flags,
                         uint64_t spin_ns = kShmServerSpinNs) {
  if (!ch) return false;
  uint32_t val = ch->req_seq.load(std::memory_order_acquire);
  if (val == seq) {
    const int32_t my_cpu = shm_cur_cpu();
    ch->srv_cpu.store(my_cpu, std::memory_order_relaxed);
    const uint64_t now = shm_now_ns();
    const bool active = last_req_ns != 0 && now >= last_req_ns && (now - last_req_ns) <= kShmActiveNs;
    const int32_t peer_cpu = ch->cli_cpu.load(std::memory_order_relaxed);
    const bool diff_cpu = my_cpu >= 0 && peer_cpu >= 0 && my_cpu != peer_cpu;
    if (spin_ns > 0 && active && diff_cpu && spin_next && shm_spin_allowed()) {
      const uint64_t limit = now + spin_ns;
      while ((val = ch->req_seq.load(std::memory_order_acquire)) == seq) {
        if (shm_now_ns() >= limit) break;
        shm_cpu_relax();
      }
    }
    while (val == seq) {
      uint32_t exp = seq;
      if (ch->req_seq.compare_exchange_strong(exp, seq | kShmSleepBit,
                                              std::memory_order_acq_rel, std::memory_order_acquire)) {
        const timespec wait_ts = {0, kShmPeerCheckNs};
        while ((val = ch->req_seq.load(std::memory_order_acquire)) == (seq | kShmSleepBit)) {
          const bool watched = peer_gone_flag != nullptr &&
                               (!peer_fallback_flag || !peer_fallback_flag->load(std::memory_order_acquire));
          if (watched && peer_gone_flag->load(std::memory_order_acquire)) return false;
          const int r = shm_futex_wait(&ch->req_seq, seq | kShmSleepBit, watched ? nullptr : &wait_ts);
          if (!watched && r < 0 && errno == ETIMEDOUT && shm_peer_gone(fd)) return false;
        }
      } else {
        val = exp;
      }
    }
  }
  if (val & kShmClosedBit) return false;
  const uint32_t next = (seq + kShmSeqStep) & kShmSeqMask;
  if ((val & kShmSeqMask) != next) return false;
  ch->srv_cpu.store(shm_cur_cpu(), std::memory_order_relaxed);
  last_req_ns = shm_now_ns();
  rq = ch->req;
  req_flags = ch->req_flags;
  if (rq.magic != kMagic || rq.scalars_in > kScalars || rq.scalars_out > kScalars ||
      rq.struct_in_size > kStructMax)
    return false;
  seq = next;
  return true;
}

// Server side: publish reply for sequence `seq` and wake the client if needed.
inline bool shm_send_rep(ShmChannel* ch, int fd, uint32_t seq, uint32_t req_flags,
                         const Reply& rp, const uint8_t* struct_out, size_t struct_out_size,
                         bool& spin_next) {
  if (!ch || struct_out_size > kStructMax) return false;
  ch->rep = rp;
  if (struct_out_size) memcpy(ch->payload, struct_out, struct_out_size);
  ch->srv_cpu.store(shm_cur_cpu(), std::memory_order_relaxed);

  uint32_t cur = ch->rep_seq.load(std::memory_order_relaxed);
  while (!(cur & kShmClosedBit) &&
         !ch->rep_seq.compare_exchange_weak(cur, seq, std::memory_order_acq_rel, std::memory_order_acquire)) {}
  if (cur & kShmClosedBit) return false;
  const bool socket_wake = (req_flags & kShmReqSocketWake) != 0;
  spin_next = (req_flags & kShmReqFrame) && !socket_wake && !(cur & kShmSleepBit);
  if (socket_wake) {
    const uint8_t one = 1;
    ssize_t n;
    do n = send(fd, &one, 1, MSG_NOSIGNAL);
    while (n < 0 && errno == EINTR);
    return n == 1;
  }
  if (cur & kShmSleepBit) shm_futex_wake(&ch->rep_seq, 1);
  return true;
}

}  // namespace idroid::gpulink
