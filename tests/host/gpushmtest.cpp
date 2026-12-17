// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/gpu_shm.h and kernel/gpu.cpp's shared-memory GPU link path:
// 1. kOpen / kAttach + kEnableShm negotiation and scalar/struct calls up to kStructMax.
// 2. Concurrent client threads sharing one client across multiple SHM connections.
// 3. Blocking WaitCompletions (socket_wake) wakeup on completion, on gpu::close(), and on host exit.
// 4. Blocking vs non-blocking TakeAnswers (socket_wake vs SHM fast path).
// 5. fork() safety: child reset_after_fork() unmaps SHM without disrupting parent's live channel.
// 6. Host death during a non-socket-wake call aborts promptly via 200 ms peer-liveness check.
// 7. PeerWatcher disconnect wakes a server sleeping in shm_recv_req with zero polling.
// 8. Older-host fallback: kEnableShm -> kIOReturnUnsupported stays cleanly on SOCK_SEQPACKET.
// 9. Same-CPU (pinned CPU 0) vs separate-CPU (CPU 0 & CPU 1) correctness.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../../gpu/host/peer_watch.hpp"
#include "../../kernel/gpu.h"
#include "../../kernel/gpu_link.h"
#include "../../kernel/gpu_shm.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/log.h"
#include "../../kernel/memobj.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {

char g_exe_path[1024] = "/usr/libexec/backboardd";

namespace iosurface {
bool pages_for_gpu(uint32_t, uint64_t, uint64_t, uint64_t*, uint64_t*) { return false; }
}  // namespace iosurface

namespace path {
const char* root() { return ""; }
}  // namespace path

namespace vm {
uint64_t allocate(uint64_t, uint64_t, uint64_t) { return 0; }
void release(uint64_t, uint64_t) {}
}  // namespace vm

}  // namespace idroid

using namespace idroid;

namespace {

constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);

constexpr uint32_t kSelEcho = 5;
constexpr uint32_t kSelTakeAnswers = 7;
constexpr uint32_t kSelWaitCompletions = 0x107;
constexpr uint32_t kSelHang = 0x111;

int g_failures = 0;

void expect(const char* label, bool ok) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", label);
  fflush(stdout);
  if (!ok) ++g_failures;
}

struct MockRecord {
  uint32_t magic;
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;
  uint64_t taken;
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};

bool send_pkt(int fd, const gpulink::Reply& rp, const std::vector<uint8_t>& bytes, int pass_fd = -1) {
  iovec iov[2] = {{const_cast<gpulink::Reply*>(&rp), sizeof rp},
                  {const_cast<uint8_t*>(bytes.data()), bytes.size()}};
  msghdr msg{};
  msg.msg_iov = iov;
  msg.msg_iovlen = bytes.empty() ? 1 : 2;
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  if (pass_fd >= 0) {
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
  }
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  return n == static_cast<ssize_t>(sizeof rp + bytes.size());
}

struct MockHost {
  bool enable_shm = true;
  int listener = -1;
  int region_fd = -1;
  std::string sock_name;
  PeerWatcher peers;
  std::mutex lock;
  std::unordered_map<uint64_t, std::pair<const PeerWatcher::Watch*, gpulink::ShmChannel*>> shm_map;
  std::atomic<bool> stop{false};
  std::atomic<int> shm_enabled_count{0};
  std::atomic<int> shm_calls{0};
  std::atomic<int> frame_calls{0};
  std::atomic<int> sock_calls{0};
  std::atomic<int> active_conns{0};
  std::thread accept_thread;

  bool start(const char* tag, bool shm_ok) {
    enable_shm = shm_ok;
    sock_name = std::string("@idroid-gpushmtest-") + std::to_string(getpid()) + "-" + tag;
    region_fd = static_cast<int>(syscall(SYS_memfd_create, "mock-region", MFD_CLOEXEC));
    if (region_fd < 0 || ftruncate(region_fd, 4 << 20) != 0) return false;
    listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listener < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_name.data(), sock_name.size());
    addr.sun_path[0] = 0;
    const socklen_t alen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sock_name.size());
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), alen) != 0 || listen(listener, 16) != 0) return false;
    peers.start([this](uint64_t id) {
      std::lock_guard<std::mutex> hold(lock);
      auto it = shm_map.find(id);
      if (it != shm_map.end()) {
        if (it->second.first && it->second.first->gone.load(std::memory_order_acquire))
          gpulink::shm_close(it->second.second);
        else
          gpulink::shm_watch_failed(it->second.second);
      }
    });
    accept_thread = std::thread([this] { accept_loop(); });
    return true;
  }

  void shutdown_server() {
    stop.store(true);
    if (accept_thread.joinable()) accept_thread.join();
    peers.stop();
    if (listener >= 0) close(listener);
    if (region_fd >= 0) close(region_fd);
  }

  void handle_method(const gpulink::Request& rq, const uint8_t* struct_in, const PeerWatcher::Watch* peer,
                     gpulink::Reply& rp, std::vector<uint8_t>& struct_out, bool& exit_conn) {
    rp.scalars_out = rq.scalars_out;
    if (rq.selector == kSelEcho) {
      for (uint32_t i = 0; i < rq.scalars_out; ++i)
        rp.out[i] = i < rq.scalars_in ? rq.in[i] ^ 0x55aa55aa55aa55aaull : 0;
      if (rq.struct_in_size && rq.struct_out_max) {
        const size_t n = std::min<size_t>(rq.struct_in_size, rq.struct_out_max);
        struct_out.resize(n);
        for (size_t i = 0; i < n; ++i) struct_out[i] = static_cast<uint8_t>(struct_in[i] ^ 0xa5);
      }
      rp.result = 0;
    } else if (rq.selector == kSelWaitCompletions) {
      // Wait for in[1] ms (or 30 ms default), breaking immediately if peer closes.
      const uint64_t wait_ms = rq.scalars_in >= 2 ? rq.in[1] : 30;
      const uint64_t end = gpulink::shm_now_ns() + wait_ms * 1000000ull;
      while (gpulink::shm_now_ns() < end) {
        if (peer && peer->gone.load(std::memory_order_acquire)) {
          exit_conn = true;
          rp.result = kIOReturnAborted;
          return;
        }
        usleep(1000);
      }
      if (rq.scalars_out >= 1) rp.out[0] = rq.in[0] + 1;
      rp.result = 0;
    } else if (rq.selector == kSelTakeAnswers) {
      if (rq.scalars_in >= 1 && rq.in[0] != 0) usleep(15000);
      if (rq.scalars_out >= 1) rp.out[0] = rq.in[0] + 7;
      rp.result = 0;
    } else if (rq.selector == kSelHang) {
      // Simulate a host dying mid-call by dropping the connection without replying.
      exit_conn = true;
    } else {
      rp.result = 0;
    }
  }

  void serve_conn(int fd) {
    active_conns.fetch_add(1);
    auto peer = peers.add(fd);
    std::vector<uint8_t> packet(sizeof(gpulink::Request) + gpulink::kStructMax);
    std::vector<uint8_t> struct_out;
    bool has_client = false;
    for (;;) {
      ssize_t n;
      do n = recv(fd, packet.data(), packet.size(), 0);
      while (n < 0 && errno == EINTR);
      if (n <= 0) break;
      gpulink::Request rq{};
      if (static_cast<size_t>(n) < sizeof rq) break;
      memcpy(&rq, packet.data(), sizeof rq);
      if (rq.magic != gpulink::kMagic || sizeof rq + rq.struct_in_size != static_cast<size_t>(n)) break;
      gpulink::Reply rp{};
      struct_out.clear();
      int pass_fd = -1;
      if (rq.op == gpulink::kHello) {
        MockRecord r{};
        r.magic = 0x56444749;
        r.wire_version = 3;
        r.region_size = 4 << 20;
        r.device_info_size = 64;
        struct_out.resize(sizeof r + 64, 0);
        memcpy(struct_out.data(), &r, sizeof r);
      } else if (rq.op == gpulink::kPresent) {
        rp.result = static_cast<int32_t>(0xE00002D8);  // no display, drop this connection
      } else if (rq.op == gpulink::kOpen) {
        has_client = true;
        rp.client = 1;
        rp.key = 0x123456789abcdef0ull;
        pass_fd = region_fd;
      } else if (rq.op == gpulink::kAttach) {
        has_client = (rq.client == 1 && rq.key == 0x123456789abcdef0ull);
        if (!has_client) rp.result = kIOReturnNotOpen;
      } else if (rq.op == gpulink::kEnableShm) {
        if (!has_client) {
          rp.result = kIOReturnNotOpen;
        } else if (!enable_shm) {
          rp.result = kIOReturnUnsupported;
        } else {
          int shm_fd = -1;
          gpulink::ShmChannel* ch = gpulink::shm_create(&shm_fd);
          if (!ch) {
            rp.result = kIOReturnUnsupported;
          } else {
            rp.scalars_out = 1;
            rp.out[0] = sizeof(gpulink::ShmChannel);
            const bool sent = send_pkt(fd, rp, struct_out, shm_fd);
            close(shm_fd);
            bool dropped = false;
            if (sent) {
              shm_enabled_count.fetch_add(1);
              if (peer) {
                std::lock_guard<std::mutex> hold(lock);
                shm_map[peer->id] = {peer.get(), ch};
                if (peer->gone.load(std::memory_order_acquire)) gpulink::shm_close(ch);
              }
              uint32_t seq = 0;
              uint64_t last_ns = 0;
              bool spin_next = false;
              for (;;) {
                gpulink::Request srq{};
                uint32_t flags = 0;
                if (!gpulink::shm_recv_req(ch, fd, seq, last_ns, spin_next,
                                           peer ? &peer->gone : nullptr,
                                           peer ? &peer->fallback : nullptr, srq, flags))
                  break;
                shm_calls.fetch_add(1);
                if (flags & gpulink::kShmReqFrame) frame_calls.fetch_add(1);
                gpulink::Reply srp{};
                struct_out.clear();
                handle_method(srq, ch->payload, peer.get(), srp, struct_out, dropped);
                if (dropped) break;
                srp.struct_out_size = static_cast<uint32_t>(struct_out.size());
                if (!gpulink::shm_send_rep(ch, fd, seq, flags, srp, struct_out.data(), struct_out.size(),
                                           spin_next))
                  break;
              }
              if (peer) {
                std::lock_guard<std::mutex> hold(lock);
                shm_map.erase(peer->id);
              }
            }
            if (!dropped) gpulink::shm_close(ch);
            gpulink::shm_unmap(ch);
            goto done;
          }
        }
      } else if (rq.op == gpulink::kMethod) {
        sock_calls.fetch_add(1);
        bool exit_conn = false;
        handle_method(rq, packet.data() + sizeof rq, peer.get(), rp, struct_out, exit_conn);
        if (exit_conn) break;
      } else {
        rp.result = kIOReturnUnsupported;
      }
      rp.struct_out_size = static_cast<uint32_t>(struct_out.size());
      if (!send_pkt(fd, rp, struct_out, pass_fd)) break;
    }
  done:
    if (peer) peers.remove(peer->id, fd);
    close(fd);
    active_conns.fetch_sub(1);
  }

  void accept_loop() {
    while (!stop.load()) {
      pollfd p = {listener, POLLIN, 0};
      if (poll(&p, 1, 20) <= 0) continue;
      int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd >= 0) std::thread([this, fd] { serve_conn(fd); }).detach();
    }
  }
};

// Run a test case inside a forked process so kernel/gpu.cpp's static host state starts fresh.
void run_isolated(const char* name, void (*fn)()) {
  fflush(stdout);
  pid_t child = fork();
  if (child == 0) {
    g_failures = 0;
    fn();
    fflush(stdout);
    _exit(g_failures ? 1 : 0);
  }
  int status = 0;
  expect(name, child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void test_shm_end_to_end() {
  MockHost host;
  expect("start SHM mock host", host.start("shm", true));
  expect("gpu::use_host connects", gpu::use_host(host.sock_name.c_str()));
  expect("gpu::open RGFX", gpu::open(gpu::kBundleClient) == 0);

  // 1. Scalar + inline struct echo over SHM (small + 4 KiB + full 64 KiB kStructMax).
  for (size_t sz : {size_t{0}, size_t{64}, size_t{4096}, size_t{gpulink::kStructMax}}) {
    std::string in_s(sz, '\0');
    for (size_t i = 0; i < sz; ++i) in_s[i] = static_cast<char>((i * 37 + 11) & 0xff);
    const uint64_t in_words[3] = {0x1122334455667788ull, sz, 0xdeadbeefull};
    uint64_t out_words[3] = {};
    std::vector<uint8_t> out_bytes;
    int32_t r = gpu::method(gpu::kBundleClient, kSelEcho, in_words, in_s, sz, out_words, out_bytes);
    bool ok = (r == 0 && out_words[0] == (in_words[0] ^ 0x55aa55aa55aa55aaull) &&
               out_words[1] == (in_words[1] ^ 0x55aa55aa55aa55aaull) &&
               out_words[2] == (in_words[2] ^ 0x55aa55aa55aa55aaull) && out_bytes.size() == sz);
    for (size_t i = 0; ok && i < sz; ++i)
      if (out_bytes[i] != static_cast<uint8_t>(static_cast<uint8_t>(in_s[i]) ^ 0xa5)) ok = false;
    expect("SHM echo payload size", ok);
  }
  expect("SHM channel was negotiated", host.shm_enabled_count.load() >= 1);
  expect("calls went over SHM, not socket", host.shm_calls.load() == 4 && host.sock_calls.load() == 0);

  expect("a burst without swaps does not spin", host.frame_calls.load() == 0);
  const auto call = [] {
    std::vector<uint8_t> bytes;
    return gpu::method(gpu::kBundleClient, kSelEcho, {}, {}, 0, {}, bytes) == 0;
  };
  const auto first = gpulink::shm_now_ns();
  gpu::present_surface(1, nullptr, first);
  gpu::present_surface(1, nullptr, first);
  expect("repeating one swap does not start a frame stream", call() && host.frame_calls.load() == 0);
  gpu::present_surface(2, nullptr, gpulink::shm_now_ns());
  expect("two successive swaps enable the spin budget", call() && host.frame_calls.load() == 1);
  usleep(30000);
  expect("idle display expires the budget", call() && host.frame_calls.load() == 1);

  // 2. Concurrent multi-thread calls (opens a second attached SHM connection).
  std::atomic<int> bad{0};
  std::thread workers[4];
  for (int t = 0; t < 4; ++t) {
    workers[t] = std::thread([t, &bad] {
      for (int i = 0; i < 40; ++i) {
        const uint64_t in_w[2] = {static_cast<uint64_t>(t), static_cast<uint64_t>(i)};
        uint64_t out_w[2] = {};
        std::string s(128, static_cast<char>(t + i));
        std::vector<uint8_t> bytes;
        if (gpu::method(gpu::kBundleClient, kSelEcho, in_w, s, 128, out_w, bytes) != 0 ||
            out_w[0] != (in_w[0] ^ 0x55aa55aa55aa55aaull) ||
            out_w[1] != (in_w[1] ^ 0x55aa55aa55aa55aaull) || bytes.size() != 128 ||
            bytes[0] != static_cast<uint8_t>(static_cast<uint8_t>(t + i) ^ 0xa5)) {
          bad.fetch_add(1);
          return;
        }
      }
    });
  }
  for (auto& w : workers) w.join();
  expect("concurrent multi-thread SHM calls", bad.load() == 0);

  // 3. Blocking WaitCompletions (socket_wake) + TakeAnswers (blocking & non-blocking).
  {
    const uint64_t win[2] = {41, 20};
    uint64_t wout[1] = {};
    std::vector<uint8_t> bytes;
    int32_t r = gpu::method(gpu::kBundleClient, kSelWaitCompletions, win, {}, 0, wout, bytes);
    expect("WaitCompletions over SHM+socket_wake", r == 0 && wout[0] == 42);

    const uint64_t tin0[1] = {0};
    uint64_t tout[1] = {};
    r = gpu::method(gpu::kBundleClient, kSelTakeAnswers, tin0, {}, 0, tout, bytes);
    expect("TakeAnswers non-blocking over SHM", r == 0 && tout[0] == 7);

    const uint64_t tin1[1] = {99};
    r = gpu::method(gpu::kBundleClient, kSelTakeAnswers, tin1, {}, 0, tout, bytes);
    expect("TakeAnswers blocking over SHM+socket_wake", r == 0 && tout[0] == 106);
  }

  // 4. fork() safety: child calls reset_after_fork(), parent SHM channel stays alive!
  {
    pid_t child = fork();
    if (child == 0) {
      gpu::reset_after_fork();
      _exit(0);
    }
    int st = 0;
    expect("fork child reset_after_fork exits 0", child > 0 && waitpid(child, &st, 0) == child && st == 0);
    const uint64_t in_w[1] = {0x9999ull};
    uint64_t out_w[1] = {};
    std::vector<uint8_t> bytes;
    int32_t r = gpu::method(gpu::kBundleClient, kSelEcho, in_w, {}, 0, out_w, bytes);
    expect("parent SHM channel survives child reset_after_fork",
           r == 0 && out_w[0] == (0x9999ull ^ 0x55aa55aa55aa55aaull));
  }

  // 5. gpu::close() wakes an in-flight WaitCompletions AND PeerWatcher closes server cleanly.
  {
    std::atomic<int32_t> wait_rc{0};
    std::thread waiter([&] {
      const uint64_t win[2] = {1, 5000};
      uint64_t wout[1] = {};
      std::vector<uint8_t> bytes;
      wait_rc.store(gpu::method(gpu::kBundleClient, kSelWaitCompletions, win, {}, 0, wout, bytes));
    });
    usleep(30000);
    const uint64_t t0 = gpulink::shm_now_ns();
    gpu::close(gpu::kBundleClient);
    waiter.join();
    const uint64_t dt_ms = (gpulink::shm_now_ns() - t0) / 1000000ull;
    expect("gpu::close wakes WaitCompletions immediately", wait_rc.load() == kIOReturnNotOpen && dt_ms < 500);
    // PeerWatcher should wake all sleeping server SHM threads promptly.
    for (int i = 0; i < 100 && host.active_conns.load() > 0; ++i) usleep(10000);
    expect("PeerWatcher closed all idle SHM server threads", host.active_conns.load() == 0);
  }

  host.shutdown_server();
}

void test_host_crash_aborts() {
  MockHost host;
  expect("start crash mock host", host.start("crash", true));
  expect("gpu::use_host connects (crash)", gpu::use_host(host.sock_name.c_str()));
  expect("gpu::open RGFX (crash)", gpu::open(gpu::kBundleClient) == 0);

  // Non-socket-wake call where server drops connection without replying -> 200ms peer check catches it.
  uint64_t out_w[1] = {};
  std::vector<uint8_t> bytes;
  const uint64_t t0 = gpulink::shm_now_ns();
  const int32_t r = gpu::method(gpu::kBundleClient, kSelHang, {}, {}, 0, out_w, bytes);
  const uint64_t dt_ms = (gpulink::shm_now_ns() - t0) / 1000000ull;
  expect("dropped server aborts non-wait SHM call promptly", r == kIOReturnAborted && dt_ms < 1000);
  gpu::close(gpu::kBundleClient);
  host.shutdown_server();
}

void test_legacy_socket_fallback() {
  MockHost host;
  expect("start legacy (no-SHM) mock host", host.start("legacy", false));
  expect("gpu::use_host connects (legacy)", gpu::use_host(host.sock_name.c_str()));
  expect("gpu::open RGFX (legacy)", gpu::open(gpu::kBundleClient) == 0);

  const uint64_t in_w[2] = {7, 13};
  uint64_t out_w[2] = {};
  std::string payload = "fallback-check";
  std::vector<uint8_t> bytes;
  int32_t r = gpu::method(gpu::kBundleClient, kSelEcho, in_w, payload, 64, out_w, bytes);
  expect("legacy fallback succeeds over SOCK_SEQPACKET",
         r == 0 && out_w[0] == (7ull ^ 0x55aa55aa55aa55aaull) &&
             out_w[1] == (13ull ^ 0x55aa55aa55aa55aaull) && bytes.size() == payload.size() &&
             host.shm_enabled_count.load() == 0 && host.sock_calls.load() == 1);
  gpu::close(gpu::kBundleClient);
  host.shutdown_server();
}

void pin_cpu(int cpu) {
  if (cpu < 0) return;
  cpu_set_t mask;
  CPU_ZERO(&mask);
  CPU_SET(cpu, &mask);
  sched_setaffinity(0, sizeof(mask), &mask);
}

void test_watcher_fallback() {
  int fd = -1;
  auto* ch = gpulink::shm_create(&fd);
  expect("create fallback channel", ch != nullptr);
  if (!ch) return;
  ch->req_seq.store(gpulink::kShmSleepBit);
  gpulink::shm_watch_failed(ch);
  const timespec timeout{0, 10000000};
  expect("watch failure just before FUTEX_WAIT prevents indefinite sleep",
         gpulink::shm_futex_wait(&ch->req_seq, gpulink::kShmSleepBit, &timeout) == -1 && errno == EAGAIN);
  int sp[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) != 0) {
    expect("socketpair for watcher fallback", false);
    close(fd);
    gpulink::shm_unmap(ch);
    return;
  }
  std::atomic<bool> gone{false}, fallback{false};
  std::thread server([&] {
    uint32_t seq = 0, flags = 0;
    uint64_t last_ns = 0;
    gpulink::Request rq{};
    if (!gpulink::shm_recv_req(ch, sp[1], seq, last_ns, false, &gone, &fallback, rq, flags)) {
      gpulink::shm_close(ch);
      return;
    }
    gpulink::Reply rp{};
    rp.out[0] = rq.in[0] + 1;
    bool spin_next;
    gpulink::shm_send_rep(ch, sp[1], seq, flags, rp, nullptr, 0, spin_next);
  });
  while (!(ch->req_seq.load() & gpulink::kShmSleepBit)) sched_yield();
  fallback.store(true);
  gpulink::shm_watch_failed(ch);
  uint32_t seq = 0;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kMethod;
  rq.in[0] = 41;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  expect("watcher fallback keeps the live connection usable",
         gpulink::shm_call(ch, sp[0], seq, 0, rq, nullptr, false, rp, bytes) && rp.out[0] == 42);
  server.join();
  expect("peer cannot truncate the channel", ftruncate(fd, 0) == -1 && errno == EPERM);
  close(fd);
  close(sp[0]);
  close(sp[1]);
  gpulink::shm_unmap(ch);
}

void test_same_and_diff_cpu() {
  for (int srv_cpu : {0, 1}) {
    int sp[2];
    expect("socketpair for cpu test", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) == 0);
    int shm_fd = -1;
    gpulink::ShmChannel* ch = gpulink::shm_create(&shm_fd);
    expect("shm_create for cpu test", ch != nullptr && shm_fd >= 0);
    close(shm_fd);

    pid_t pid = fork();
    if (pid == 0) {
      close(sp[0]);
      pin_cpu(srv_cpu);
      uint32_t seq = 0;
      uint64_t last_ns = 0;
      bool spin_next = false;
      for (;;) {
        gpulink::Request rq{};
        uint32_t flags = 0;
        if (!gpulink::shm_recv_req(ch, sp[1], seq, last_ns, spin_next, nullptr, nullptr, rq, flags)) break;
        gpulink::Reply rp{};
        rp.scalars_out = 1;
        rp.out[0] = rq.in[0] + 1;
        if (!gpulink::shm_send_rep(ch, sp[1], seq, flags, rp, nullptr, 0, spin_next)) break;
      }
      _exit(0);
    }
    close(sp[1]);
    pin_cpu(0);
    uint32_t seq = 0;
    std::vector<uint8_t> out_bytes;
    bool all_ok = true;
    const uint64_t t0 = gpulink::shm_now_ns();
    for (uint64_t i = 0; i < 200; ++i) {
      gpulink::Request rq{};
      rq.magic = gpulink::kMagic;
      rq.op = gpulink::kMethod;
      rq.selector = kSelEcho;
      rq.scalars_in = 1;
      rq.scalars_out = 1;
      rq.in[0] = i;
      gpulink::Reply rp{};
      if (!gpulink::shm_call(ch, sp[0], seq, gpulink::shm_now_ns(), rq, nullptr, false, rp, out_bytes) ||
          rp.out[0] != i + 1) {
        all_ok = false;
        break;
      }
    }
    const uint64_t dt_us = (gpulink::shm_now_ns() - t0) / 1000ull;
    gpulink::shm_close(ch);
    close(sp[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    gpulink::shm_unmap(ch);
    expect(srv_cpu == 0 ? "same-CPU (0 vs 0) 200 SHM calls without starvation"
                        : "separate-CPU (0 vs 1) 200 SHM calls",
           all_ok && WIFEXITED(st) && WEXITSTATUS(st) == 0 && dt_us < 200000);
  }
}

}  // namespace

int main() {
  signal(SIGPIPE, SIG_IGN);
  shm::init();
  run_isolated("SHM end-to-end (payloads, threads, WaitCompletions, fork, PeerWatcher)", test_shm_end_to_end);
  run_isolated("SHM host-drop abort", test_host_crash_aborts);
  run_isolated("legacy host SOCK_SEQPACKET fallback", test_legacy_socket_fallback);
  run_isolated("watcher fallback", test_watcher_fallback);
  run_isolated("same-CPU and separate-CPU SHM round-trips", test_same_and_diff_cpu);
  printf("gpushmtest: %s (%d failures)\n", g_failures ? "FAILED" : "done", g_failures);
  return g_failures ? 1 : 0;
}
