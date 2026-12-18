// SPDX-License-Identifier: GPL-3.0-or-later

// Micro-benchmark for memobj::make_entry and memobj::map_entry under realistic
// Preferences-like conditions (1000 VMAs in /proc/self/maps, Linux 6.1 without
// PROCMAP_QUERY, sparse large mappings, and crossing the 1024-entry GC threshold
// with 120 simulated live processes).
//
// Build (NDK 29 arm64 static):
//   clang++ --target=aarch64-linux-android33 -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
//     -ffunction-sections -fdata-sections -pthread -static -Wl,--gc-sections \
//     tests/host/memobjbench.cpp kernel/memobj.cpp kernel/shm.cpp kernel/counter.cpp \
//     -o build/host/memobjbench
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../kernel/commpage.h"
#include "../../kernel/ipc.h"
#include "../../kernel/isa_compat.h"
#include "../../kernel/log.h"
#include "../../kernel/maps_reader.h"
#include "../../kernel/memobj.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {

uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) { (void)fmt; }
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

namespace isa_compat {
void forget(uint64_t, uint64_t) {}
void forget_all() {}
void reset_after_fork() {}
}  // namespace isa_compat

namespace path {
static char g_shm_dir[256];
const char* shm_dir() { return g_shm_dir; }
}  // namespace path

namespace proc {
static int g_fake_proc_count = 1;
int host_pids(int32_t* out, int cap) {
  int n = std::min(cap, g_fake_proc_count);
  pid_t self = getpid();
  for (int i = 0; i < n; ++i) out[i] = static_cast<int32_t>(self);
  return n;
}
}  // namespace proc

namespace ipc {
static constexpr uint32_t kPortCap = 16384;
static uint64_t g_port_entry[kPortCap];
static std::atomic<uint32_t> g_next_port{1};
int current_task() { return 1; }
int32_t pid_of_task(int task) { return task > 0 ? static_cast<int32_t>(getpid()) : -1; }
uint32_t kobject_port(mig::Kobj, uint64_t data) {
  uint32_t p = g_next_port.fetch_add(1, std::memory_order_relaxed);
  if (p >= kPortCap) {
    g_next_port.store(1, std::memory_order_relaxed);
    p = 1;
  }
  g_port_entry[p] = data;
  return p;
}
mig::Kobj kobject_of(uint32_t name, uint64_t* data) {
  if (name == 0 || name >= kPortCap || g_port_entry[name] == 0) return mig::Kobj::kNone;
  if (data) *data = g_port_entry[name];
  return mig::Kobj::kMemEntry;
}
int port_deallocate(uint32_t name) {
  if (name > 0 && name < kPortCap && g_port_entry[name]) {
    uint64_t idx = g_port_entry[name];
    g_port_entry[name] = 0;
    memobj::port_gone(idx);
  }
  return 0;
}
}  // namespace ipc

namespace vm {
bool is_free(uint64_t, uint64_t) { return true; }
bool make_shareable(uint64_t, uint64_t, int) { return false; }
int map_anon(uint64_t* addr, uint64_t len, uint64_t, uint32_t flags, int prot) {
  if (!addr || !*addr || (flags & 1)) return 3;
  uint64_t rlen = round_up(len);
  memobj::on_unmap(*addr, rlen);
  void* r = mmap(reinterpret_cast<void*>(*addr), rlen, prot,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (r == MAP_FAILED) return 3;
  if (prot == (PROT_READ | PROT_WRITE)) memobj::note_anon_rw(*addr, rlen);
  memobj::bump_maps_gen();
  return 0;
}
void mark(uint64_t, uint64_t, bool) {}
void note_ro_cache_write(uint64_t, uint64_t) {}
void release(uint64_t addr, uint64_t len) {
  len = round_up(len);
  memobj::on_unmap(addr, len);
  mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  memobj::bump_maps_gen();
}
bool share_at(uint64_t, uint64_t, uint64_t) { return false; }
bool write_held(uint64_t) { return false; }
}  // namespace vm

}  // namespace idroid

using namespace idroid;

static uint64_t now_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

static void report(const char* name, std::vector<uint64_t>& durs) {
  std::sort(durs.begin(), durs.end());
  uint64_t tot = 0;
  for (uint64_t d : durs) tot += d;
  double mean = static_cast<double>(tot) / static_cast<double>(durs.size()) / 1e3;
  double p50 = static_cast<double>(durs[durs.size() / 2]) / 1e3;
  double p95 = static_cast<double>(durs[durs.size() * 95 / 100]) / 1e3;
  double max = static_cast<double>(durs.back()) / 1e3;
  printf("BENCH %-44s n=%4zu mean=%7.1f us  p50=%7.1f us  p95=%7.1f us  max=%8.1f us\n",
         name, durs.size(), mean, p50, p95, max);
}

int main() {
  const char* base = getenv("TMPDIR");
  if (!base || !*base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/memobjbench.%d", base, getpid());
  mkdir(path::g_shm_dir, 0700);
  // Simulate Android 14 / Linux 6.1 (no PROCMAP_QUERY).
  memobj::procmap_query_enabled().store(false, std::memory_order_relaxed);
  // Warm up one-time counter frequency calibration (done at boot by commpage::init() in ikernel).
  (void)commpage::host_frequency();
  shm::init();
  memobj::init();

  // Populate 1000 distinct VMAs below the test address (like Preferences).
  const uint64_t vma_base = 0x200000000ull;
  for (int i = 0; i < 1000; ++i) {
    uint64_t va = vma_base + static_cast<uint64_t>(i) * 2 * vm::kPage;
    int prot = (i & 1) ? (PROT_READ | PROT_WRITE) : PROT_READ;
    mmap(reinterpret_cast<void*>(va), vm::kPage, prot,
         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  }
  const uint64_t work_va = 0x400000000ull;
  const uint64_t map_va = 0x408000000ull;

  // 1. Fresh 64 KiB private anon RW -> make_entry(share) -> map_entry(shared).
  {
    std::vector<uint64_t> d_make, d_map;
    const uint64_t sz = 4 * vm::kPage;
    for (int i = 0; i < 200; ++i) {
      uint64_t va = work_va;
      vm::map_anon(&va, sz, 0, 0, PROT_READ | PROT_WRITE);
      memset(reinterpret_cast<void*>(va), static_cast<int>(i), sz);
      uint64_t esz = sz;
      uint32_t port = 0;
      uint64_t t0 = now_ns();
      int kr = memobj::make_entry(&esz, va, PROT_READ | PROT_WRITE, 0, &port);
      uint64_t t1 = now_ns();
      if (kr != 0) fatal("bench1 make_entry failed %d", kr);
      d_make.push_back(t1 - t0);

      uint64_t eid = 0;
      ipc::kobject_of(port, &eid);
      uint64_t mva = map_va;
      uint64_t t2 = now_ns();
      kr = memobj::map_entry(eid, &mva, sz, 0, 0, 0, false, PROT_READ | PROT_WRITE);
      uint64_t t3 = now_ns();
      if (kr != 0) fatal("bench1 map_entry failed %d", kr);
      d_map.push_back(t3 - t2);

      vm::release(mva, sz);
      vm::release(va, sz);
      ipc::port_deallocate(port);
    }
    report("make_entry(64K anon share, 1000 VMAs)", d_make);
    report("map_entry(64K shared)", d_map);
  }

  // 2. NAMED_CREATE 64 KiB.
  {
    std::vector<uint64_t> d_named;
    const uint64_t sz = 4 * vm::kPage;
    for (int i = 0; i < 200; ++i) {
      uint64_t esz = sz;
      uint32_t port = 0;
      uint64_t t0 = now_ns();
      int kr = memobj::make_entry(&esz, 0, PROT_READ | PROT_WRITE | 0x020000u, 0, &port);
      uint64_t t1 = now_ns();
      if (kr != 0) fatal("bench2 failed %d", kr);
      d_named.push_back(t1 - t0);
      ipc::port_deallocate(port);
    }
    report("make_entry(64K NAMED_CREATE)", d_named);
  }

  // 3. Large sparse 1 MiB anonymous buffer (only 16 KiB dirty) -> make_entry(share).
  {
    std::vector<uint64_t> d_sparse;
    const uint64_t sz = 1ull << 20;
    for (int i = 0; i < 50; ++i) {
      uint64_t va = work_va;
      vm::map_anon(&va, sz, 0, 0, PROT_READ | PROT_WRITE);
      memset(reinterpret_cast<void*>(va), static_cast<int>(i), vm::kPage);
      uint64_t esz = sz;
      uint32_t port = 0;
      uint64_t t0 = now_ns();
      int kr = memobj::make_entry(&esz, va, PROT_READ | PROT_WRITE, 0, &port);
      uint64_t t1 = now_ns();
      if (kr != 0) fatal("bench3 failed %d", kr);
      d_sparse.push_back(t1 - t0);
      vm::release(va, sz);
      ipc::port_deallocate(port);
    }
    report("make_entry(1M sparse anon, 16K dirty)", d_sparse);
  }

  // 4. Crossing the 1024-entry GC threshold with 120 simulated live processes.
  {
    proc::g_fake_proc_count = 120;
    std::vector<uint64_t> d_gc;
    const uint64_t sz = vm::kPage;
    for (int i = 0; i < 1100; ++i) {
      uint64_t va = work_va;
      vm::map_anon(&va, sz, 0, 0, PROT_READ | PROT_WRITE);
      *reinterpret_cast<volatile uint32_t*>(va) = static_cast<uint32_t>(i);
      uint64_t esz = sz;
      uint32_t port = 0;
      uint64_t t0 = now_ns();
      int kr = memobj::make_entry(&esz, va, PROT_READ | PROT_WRITE, 0, &port);
      uint64_t t1 = now_ns();
      if (kr != 0) fatal("bench4 failed %d", kr);
      d_gc.push_back(t1 - t0);
      vm::release(va, sz);
      ipc::port_deallocate(port);
    }
    memobj::wait_for_collect();
    report("make_entry(1100x across GC, 120 procs)", d_gc);
  }

  rmdir(path::g_shm_dir);
  return 0;
}
