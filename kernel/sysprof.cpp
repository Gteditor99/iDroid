// SPDX-License-Identifier: GPL-3.0-or-later

#include "sysprof.h"

#include <sys/mman.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <string>
#include <type_traits>
#include <vector>

#include "gen/mig_names.inc"
#include "gen/trap_names.inc"
#include "hitch.h"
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

constexpr unsigned kThreads = 512, kEvents = 512, kLines = 200;
constexpr unsigned kCopying = 1u << 31;  // Linux TIDs fit in 22 bits.
constexpr uint64_t kSlow = 1000000;

struct Event {
  uint64_t start, end;
  Kind kind;
  uint32_t number;
  int destination;
  char service[32];
  bool detailed;
  Detail detail;
};

struct Ring {
  int pid;
  char program[32], thread[64];
  uint64_t next;
  Event events[kEvents];
};
static_assert(std::is_trivially_default_constructible_v<Ring>);

const char* selected;
bool matches(const char* program) {
  if (!selected || !*selected) return false;
  if (!strcmp(selected, "*")) return true;
  size_t len = strlen(program);
  for (auto p = selected; *p;) {
    size_t n = strcspn(p, ",");
    if (n == len && !memcmp(p, program, n)) return true;
    p += n + (p[n] != 0);
  }
  return false;
}

// Empty, owned by one writer or the reader, or published with a hash. Skip
// occupied slots instead of waiting, even if a guest dies during an update.
constexpr unsigned kEmpty = 0, kBusy = 1;
struct Table {
  std::atomic<unsigned> state[kSlots];
  std::atomic<unsigned> dropped;
  Row rows[kSlots];
  std::atomic<unsigned> owners[kThreads];
  std::atomic<unsigned> missed;
  Ring rings[kThreads];
};
static_assert(std::atomic<unsigned>::is_always_lock_free);
Table* table;

std::string label(const auto& r) {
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

bool blocking(Call call) {
  using namespace gen;
  if (call.kind == Kind::Mach) {
    if (call.detail) return call.detail->message.waited;
    return (call.number >= M_semaphore_wait_trap && call.number <= M_semaphore_timedwait_signal_trap) ||
           call.number == M_mach_wait_until_trap;
  }
  if (call.kind == Kind::Method) return call.detail != nullptr;
  if (call.kind != Kind::Bsd) return false;
  if (call.detail) {
    const auto& f = call.detail->futex;
    return f.wake ? f.result > 0 : f.result == 0 || f.result == -ETIMEDOUT || f.result == -EINTR;
  }
  return call.number == B___semwait_signal || call.number == B___semwait_signal_nocancel ||
         call.number == B_mach_eventlink_wait_until || call.number == B_mach_eventlink_signal_wait_until;
}

void remember(int pid, unsigned tid, const char* program, const char* thread, Call call,
              uint64_t end, uint64_t elapsed) {
  if (!tid || (tid & kCopying) || !matches(program)) return;
  // Look past reclaimed slots before claiming one. A concurrent dump may own
  // this thread's ring briefly. Drop the sample rather than split the history.
  unsigned slot = kThreads;
  for (unsigned i = 0; i < 32; ++i) {
    unsigned index = (tid + i) % kThreads;
    unsigned owner = table->owners[index].load(std::memory_order_relaxed);
    if ((owner & ~kCopying) == tid) {
      slot = index;
      break;
    }
    if (!owner && slot == kThreads) slot = index;
  }
  if (slot != kThreads) {
    auto& state = table->owners[slot];
    unsigned owner = state.load(std::memory_order_relaxed);
    if ((!owner || owner == tid) && state.compare_exchange_strong(owner, tid | kCopying, std::memory_order_acquire)) {
      auto& r = table->rings[slot];
      if (!owner || r.pid != pid || strncmp(r.program, program, sizeof r.program - 1)) {
        r.pid = pid;
        r.next = 0;
        strncpy(r.program, program, sizeof r.program - 1);
        r.program[sizeof r.program - 1] = 0;
        r.thread[0] = 0;
      }
      if (thread && *thread) {
        strncpy(r.thread, thread, sizeof r.thread - 1);
        r.thread[sizeof r.thread - 1] = 0;
      }
#ifdef __linux__
      if (!r.thread[0]) {
        int saved = errno;
        prctl(PR_GET_NAME, r.thread, 0, 0, 0);
        r.thread[15] = 0;
        errno = saved;
      }
#endif
      auto& e = r.events[r.next++ % kEvents];
      uint64_t start = end >= elapsed ? end - elapsed : 0;
      e = {start, end, call.kind, call.number, call.destination, {}, call.detail != nullptr, {}};
      if (call.service) {
        strncpy(e.service, call.service, sizeof e.service - 1);
        e.service[sizeof e.service - 1] = 0;
      }
      if (call.detail) e.detail = *call.detail;
      state.store(tid, std::memory_order_release);
      return;
    }
  }
  table->missed.fetch_add(1, std::memory_order_relaxed);
}

struct Sample {
  Event event;
  int pid;
  unsigned tid;
  char program[32], thread[64];
};

void sanitize_name(const char* src, char* dst, size_t cap) {
  if (!src || !*src) {
    dst[0] = '?';
    dst[1] = 0;
    return;
  }
  size_t i = 0;
  for (; i + 1 < cap && src[i]; ++i) {
    unsigned char ch = static_cast<unsigned char>(src[i]);
    dst[i] = (ch <= ' ' || ch >= 0x7f) ? '_' : static_cast<char>(ch);
  }
  dst[i] = 0;
}

void dump(uint64_t swap, uint64_t gap, const std::map<int, std::string>& proc_names) {
  static HitchBudget budget;
  if (!budget.take(swap, gap)) return;
  const uint64_t first = swap > gap && swap - gap > 100000000 ? swap - gap - 100000000 : 0;
  std::vector<Sample> samples;
  unsigned wrapped = 0, busy = 0;
  for (unsigned slot = 0; slot < kThreads; ++slot) {
    auto& state = table->owners[slot];
    unsigned tid = state.load(std::memory_order_relaxed);
    if (!tid) continue;
    // Growing the vector while copying would exclude this writer during allocation.
    if (samples.capacity() - samples.size() < kEvents)
      samples.reserve(std::max(samples.size() + kEvents, 2 * samples.capacity()));
    if ((tid & kCopying) || !state.compare_exchange_strong(tid, tid | kCopying, std::memory_order_acquire)) {
      ++busy;
      continue;
    }
    const auto& r = table->rings[slot];
    if (r.next > kEvents && r.events[r.next % kEvents].end >= first) ++wrapped;
    for (uint64_t i = 0; i < r.next && i < kEvents; ++i) {
      const auto& e = r.events[(r.next - 1 - i) % kEvents];
      if (e.end < first) break;
      if (e.start > swap) continue;
      auto& sample = samples.emplace_back();
      sample.event = e;
      sample.pid = r.pid;
      sample.tid = tid;
      memcpy(sample.program, r.program, sizeof r.program);
      memcpy(sample.thread, r.thread, sizeof r.thread);
    }
    state.store(tid, std::memory_order_release);
  }
  auto lookup_proc = [&](int pid) -> const char* {
    if (pid == 0) return "kernel";
    if (auto it = proc_names.find(pid); it != proc_names.end()) return it->second.c_str();
    for (const auto& s : samples)
      if (s.pid == pid && s.program[0]) return s.program;
    return "?";
  };
  // Short wakes only support correlation. FUTEX_WAKE returns a count, not the waiter.
  std::vector<const Sample*> events;
  for (auto& s : samples) {
    const auto& e = s.event;
    if (e.kind == Kind::Bsd && e.detailed && e.detail.futex.wake && e.end - e.start < kSlow) continue;
    events.push_back(&s);
  }
  if (events.size() > kLines || wrapped || busy)
    logf("sysprof: LIMIT swap_ns=%" PRIu64 " events=%zu wrapped=%u busy=%u", swap, events.size(), wrapped, busy);
  if (events.size() > kLines) {
    std::partial_sort(events.begin(), events.begin() + kLines, events.end(), [](auto a, auto b) {
      return a->event.end - a->event.start > b->event.end - b->event.start;
    });
    events.resize(kLines);
  }
  std::sort(events.begin(), events.end(), [](auto a, auto b) { return a->event.end < b->event.end; });
  for (auto* s : events) {
    const auto& e = s->event;
    char info[384]{};
    size_t at = 0;
    auto append = [&](const char* fmt, auto... args) {
      if (at >= sizeof info) return;
      int n = snprintf(info + at, sizeof info - at, fmt, args...);
      if (n > 0) at += std::min(static_cast<size_t>(n), sizeof info - at - 1);
    };
    if (e.detailed && (e.kind == Kind::Mach || e.kind == Kind::Send)) {
      const auto& m = e.detail.message;
      const char* op = m.send ? (m.recv ? "send+recv" : "send") : (m.recv ? "recv" : "none");
      append(" op=%s", op);
      if (m.send) {
        append(" send_id=%u dest=%#x local=%#x", m.send_id, m.remote, m.local);
        if (m.send_dest < 0) {
          append(" dest_kobj=%d", -m.send_dest);
        } else if (m.send_dest > 0) {
          const char* dest_proc = lookup_proc(m.send_dest);
          if (dest_proc[0] != '?') append(" dest_proc=%s", dest_proc);
          append(" dest_pid=%d", m.send_dest);
        }
      }
      if (m.recv) append(" receive=%#x waited=%d", m.receive, m.waited ? 1 : 0);
      if (e.kind == Kind::Mach) append(" result=%#x", m.result);
      if (m.delivered) {
        append(" recv_id=%u member=%#x reply=%#x sender=%s sender_pid=%d sender_tid=%d",
               m.recv_id, m.member, m.reply, lookup_proc(m.sender_pid), m.sender_pid, m.sender_tid);
      }
    } else if (e.detailed && e.kind == Kind::Method) {
      const auto& c = e.detail.completions;
      append(" wakes_in=%" PRIu64 " wakes_out=%" PRIu64 " result=%#x",
             c.before, c.after, static_cast<unsigned>(c.result));
    } else if (e.detailed && e.kind == Kind::Bsd) {
      const auto& f = e.detail.futex;
      if (f.wake) {
        append(" futex=%#" PRIx64 " wake_count=%d", f.address, f.result);
      } else {
        unsigned candidate = 0;
        if (!f.result && !f.grant_tid) {
          for (auto& other : samples) {
            const auto& w = other.event;
            if (other.pid != s->pid || other.tid == s->tid || w.kind != Kind::Bsd || !w.detailed ||
                w.start > e.end || w.end < e.start) continue;
            const auto& wake = w.detail.futex;
            if (!wake.wake || wake.address != f.address || wake.result <= 0) continue;
            if (candidate && candidate != other.tid) { candidate = 0; break; }
            candidate = other.tid;
          }
        }
        append(" futex=%#" PRIx64 " futex_result=%d", f.address, f.result);
        if (f.grant_tid > 0) append(" grant_tid=%d", f.grant_tid);
        else if (candidate) append(" possible_waker_tid=%u", candidate);
        else if (!f.result) append(" %s", "waker=unknown");
      }
    }
    char thread_label[64];
    sanitize_name(s->thread, thread_label, sizeof thread_label);
    logf("sysprof: EVENT swap_ns=%" PRIu64 " gap_ns=%" PRIu64 " %s[%d] tid=%u thread=%s call=%s "
         "start_ns=%" PRIu64 " end_ns=%" PRIu64 "%s", swap, gap, s->program, s->pid, s->tid,
         thread_label, label(e).c_str(), e.start, e.end, info);
  }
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

bool init(const char* programs) {
  selected = programs ? programs : "backboardd,Preferences";
  void* mem = mmap(nullptr, sizeof(Table), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return false;
  table = new (mem) Table;  // Leave unused event pages untouched.
  return true;
}

void record(int pid, int tid, const char* path, Call call, uint64_t end, uint64_t elapsed,
            const char* thread) {
  uint64_t bucket = call.kind == Kind::Gap ? end : end / kBucket * kBucket;
  unsigned hash = (tid * 2654435761u) ^ (call.number * 2246822519u) ^
                  (static_cast<unsigned>(call.kind) * 3266489917u) ^ (bucket / kBucket * 668265263u);
  hash ^= static_cast<unsigned>(call.destination) * 374761393u;
  hash ^= hash >> 16;
  if (hash <= kBusy) hash += 2;
  const char* slash = strrchr(path, '/');
  const char* program = slash ? slash + 1 : path;
  if (elapsed >= kSlow || call.waited || blocking(call))
    remember(pid, tid, program, thread, call, end, elapsed);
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
  std::vector<std::pair<uint64_t, uint64_t>> gaps;
  std::map<int, std::string> proc_names;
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
    if (copy.kind == Kind::Gap) gaps.emplace_back(copy.bucket, copy.stats.max);
    if (copy.bucket < end - kSecond) {
      if (copy.kind == Kind::Gap) {
        logf("sysprof: HITCH end_ns=%" PRIu64 " swap_ns=%" PRIu64 " gap_ns=%" PRIu64 " late=1",
             (copy.bucket / kSecond + 1) * kSecond, copy.bucket, copy.stats.max);
      } else {
        if (copy.pid > 0 && copy.program[0]) proc_names[copy.pid] = copy.program;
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
  std::sort(gaps.begin(), gaps.end());
  if (!gaps.empty()) {
    for (const auto& r : rows)
      if (r.pid > 0 && r.program[0]) proc_names[r.pid] = r.program;
    for (auto [time, duration] : gaps) dump(time, duration, proc_names);
  }
  for (unsigned slot = 0; slot < kThreads; ++slot) {
    auto& state = table->owners[slot];
    unsigned tid = state.load(std::memory_order_relaxed);
    if (!tid || (tid & kCopying) ||
        !state.compare_exchange_strong(tid, tid | kCopying, std::memory_order_acquire)) continue;
    const auto& r = table->rings[slot];
    uint64_t last = r.next ? r.events[(r.next - 1) % kEvents].end : 0;
    state.store(last + 2 * kSecond < end ? 0 : tid, std::memory_order_release);
  }
  if (unsigned missed = table->missed.exchange(0))
    logf("sysprof: end_ns=%" PRIu64 " events_dropped=%u", end, missed);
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
