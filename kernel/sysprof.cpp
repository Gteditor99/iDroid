// SPDX-License-Identifier: GPL-3.0-or-later

#include "sysprof.h"

#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstring>
#include <map>
#include <new>
#include <string>
#include <vector>

#include "gen/mig_names.inc"
#include "gen/trap_names.inc"
#include "log.h"

namespace idroid::sysprof {
namespace {

constexpr uint64_t kSecond = 1000000000, kBucket = 50000000;
constexpr unsigned kSlots = 65536;

struct Stats {
  uint64_t count = 0, ns = 0, max = 0;
  void add(Stats s) {
    count += s.count;
    ns += s.ns;
    max = std::max(max, s.max);
  }
};

struct Row {
  uint64_t bucket;
  int pid, tid;
  Kind kind;
  uint32_t number;
  int destination;
  char program[32], service[32];
  Stats stats;
};

// Empty, owned by one writer or the reader, or published with a hash. Skip
// occupied slots instead of waiting, even if a guest dies during an update.
constexpr unsigned kEmpty = 0, kBusy = 1;
struct Table {
  std::atomic<unsigned> state[kSlots];
  std::atomic<unsigned> dropped;
  Row rows[kSlots];
};
static_assert(std::atomic<unsigned>::is_always_lock_free);
Table* table;

std::string label(const Row& r) {
  auto n = r.number;
  auto result = std::to_string(n);
  const char* name = nullptr;
  switch (r.kind) {
    case Kind::Bsd:
      if (n < std::size(gen::kBsd)) name = gen::kBsd[n].name;
      result = "bsd." + result;
      break;
    case Kind::Mach:
      if (n < std::size(gen::kMach)) name = gen::kMach[n].name;
      if (n == 3) name = "mach_absolute_time";
      if (n == 4) name = "mach_continuous_time";
      result = "mach." + result;
      break;
    case Kind::Platform: return "platform." + result;
    case Kind::NestedFault:
    case Kind::Fault: return "fault." + std::string(r.service);
    case Kind::Send:
      result = "msg." + result;
      if (r.destination < 0) {
        result += "@k" + std::to_string(-r.destination);
        for (auto& m : gen::kMigNames)
          if (m.id == n) { name = m.name; break; }
      } else if (r.destination) {
        result += "@" + std::to_string(r.destination);
      }
      break;
    case Kind::IoTrap: return "iotrap." + std::string(r.service) + "." + result;
    case Kind::Method: return "io." + std::string(r.service) + "." + result;
    case Kind::Gap: return {};
  }
  if (name) result += "." + std::string(name);
  return result;
}

struct Summary {
  Stats total;
  std::map<std::string, Stats> calls;

  void append(std::string& line, size_t limit) const {
    std::vector<std::pair<std::string, Stats>> top(calls.begin(), calls.end());
    limit = std::min(limit, top.size());
    std::partial_sort(top.begin(), top.begin() + limit, top.end(), [](const auto& a, const auto& b) {
      return a.second.ns != b.second.ns ? a.second.ns > b.second.ns : a.first < b.first;
    });
    for (size_t i = 0; i < limit; ++i) {
      auto& [name, v] = top[i];
      line += " " + name + "=" + std::to_string(v.count) + "/" + std::to_string(v.ns) + "/" + std::to_string(v.max);
    }
  }
};

struct Process {
  Summary all;
  std::map<int, Summary> threads;
};

void print(const std::vector<Row>& rows, uint64_t end, uint64_t span, uint64_t hitch) {
  std::map<std::pair<int, std::string>, Process> by_process;
  for (const auto& r : rows) {
    if (r.bucket + span < end || r.bucket >= end) continue;
    auto& s = by_process[{r.pid, r.program}];
    auto& thread = s.threads[r.tid];
    auto name = label(r);
    s.all.calls[name].add(r.stats);
    thread.calls[name].add(r.stats);
    if (r.kind == Kind::Send || r.kind == Kind::Method || r.kind == Kind::IoTrap || r.kind == Kind::NestedFault)
      continue;
    s.all.total.add(r.stats);
    thread.total.add(r.stats);
  }
  for (auto& [process, s] : by_process) {
    std::string line;
    s.all.append(line, 12);
    if (s.threads.size() > 1) {
      // A single long wait can dominate elapsed time. Rank threads by call volume.
      std::vector<int> tids;
      for (auto& [tid, thread] : s.threads) tids.push_back(tid);
      std::stable_sort(tids.begin(), tids.end(), [&](int a, int b) {
        return s.threads.at(a).total.count > s.threads.at(b).total.count;
      });
      for (size_t i = 0; i < tids.size() && i < 6; ++i) {
        auto& thread = s.threads.at(tids[i]);
        line += " tid=" + std::to_string(tids[i]) + " calls=" + std::to_string(thread.total.count) +
                " ns=" + std::to_string(thread.total.ns);
        thread.append(line, 2);
      }
    } else {
      line += " tid=" + std::to_string(s.threads.begin()->first);
    }
    logf("sysprof: end_ns=%" PRIu64 " span_ns=%" PRIu64 " hitch_ns=%" PRIu64
         " %s[%d] calls=%" PRIu64 " ns=%" PRIu64 "%s",
         end, span, hitch, process.second.c_str(), process.first, s.all.total.count, s.all.total.ns, line.c_str());
  }
}

}  // namespace

bool init() {
  void* mem = mmap(nullptr, sizeof(Table), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return false;
  table = new (mem) Table{};
  return true;
}

void record(int pid, int tid, const char* path, Call call, uint64_t end, uint64_t elapsed) {
  uint64_t bucket = call.kind == Kind::Gap ? end : end / kBucket * kBucket;
  unsigned hash = (tid * 2654435761u) ^ (call.number * 2246822519u) ^
                  (static_cast<unsigned>(call.kind) * 3266489917u) ^ (bucket / kBucket * 668265263u);
  hash ^= static_cast<unsigned>(call.destination) * 374761393u;
  hash ^= hash >> 16;
  if (hash <= kBusy) hash += 2;
  const char* slash = strrchr(path, '/');
  const char* program = slash ? slash + 1 : path;
  const char* service = call.service ? call.service : "";
  for (unsigned i = 0; i < 32; ++i) {
    unsigned slot = (hash + i) % kSlots;
    auto& state = table->state[slot];
    unsigned old = state.load(std::memory_order_relaxed);
    if (old != kEmpty && old != hash) continue;
    if (!state.compare_exchange_strong(old, kBusy, std::memory_order_acquire)) continue;
    Row& r = table->rows[slot];
    if (old == kEmpty) {
      r = {bucket, pid, tid, call.kind, call.number, call.destination, {}, {}, {}};
      strncpy(r.program, program, sizeof r.program - 1);
      strncpy(r.service, service, sizeof r.service - 1);
    } else if (r.pid != pid || r.tid != tid || r.bucket != bucket || r.kind != call.kind ||
               r.number != call.number || r.destination != call.destination ||
               strncmp(r.program, program, sizeof r.program - 1) ||
               strncmp(r.service, service, sizeof r.service - 1)) {
      state.store(hash, std::memory_order_release);
      continue;
    }
    r.stats.add({1, elapsed, elapsed});
    state.store(hash, std::memory_order_release);
    return;
  }
  table->dropped.fetch_add(1, std::memory_order_relaxed);
}

void flush(uint64_t end) {
  // Keep the preceding four buckets for a gap early in the next second.
  static std::vector<Row> rows;
  std::erase_if(rows, [end](auto& r) { return r.bucket + kSecond + 4 * kBucket < end; });
  uint64_t gap = 0, swap = 0;
  unsigned late = 0;
  for (unsigned i = 0; i < kSlots; ++i) {
    auto& state = table->state[i];
    unsigned hash = state.load(std::memory_order_relaxed);
    if (hash <= kBusy || !state.compare_exchange_strong(hash, kBusy, std::memory_order_acquire)) continue;
    Row& r = table->rows[i];
    if (r.bucket >= end) {
      state.store(hash, std::memory_order_release);
      continue;
    }
    Row copy = r;
    state.store(kEmpty, std::memory_order_release);
    if (copy.bucket < end - kSecond) {
      if (copy.kind == Kind::Gap) {
        logf("sysprof: HITCH end_ns=%" PRIu64 " swap_ns=%" PRIu64 " gap_ns=%" PRIu64 " late=1",
             (copy.bucket / kSecond + 1) * kSecond, copy.bucket, copy.stats.max);
      } else {
        late += copy.stats.count;
      }
    } else if (copy.kind != Kind::Gap) {
      rows.push_back(copy);
    } else if (copy.stats.max > gap) {
      gap = copy.stats.max;
      swap = copy.bucket;
    }
  }
  if (unsigned lost = late + table->dropped.exchange(0))
    logf("sysprof: end_ns=%" PRIu64 " dropped=%u", end, lost);
  if (gap) logf("sysprof: HITCH end_ns=%" PRIu64 " swap_ns=%" PRIu64 " gap_ns=%" PRIu64, end, swap, gap);
  print(rows, end, kSecond, swap);
  if (gap) print(rows, (swap + kBucket / 2) / kBucket * kBucket, 4 * kBucket, swap);
}

void* report(void*) {
  uint64_t end = (now_ns() / kSecond + 1) * kSecond;
  for (;;) {
    // Allow the display worker to publish a SwapEnd near the boundary.
    uint64_t now = now_ns();
    if (end + 100000000 > now) {
      uint64_t delay = end + 100000000 - now;
      timespec wait{static_cast<time_t>(delay / kSecond), static_cast<long>(delay % kSecond)};
      while (nanosleep(&wait, &wait) && errno == EINTR) {}
    }
    flush(end);
    end += kSecond;
  }
}

}  // namespace idroid::sysprof
