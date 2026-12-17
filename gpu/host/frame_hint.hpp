// SPDX-License-Identifier: GPL-3.0-or-later

// The host's part of each frame, timed against the panel's refresh for Android's performance
// hints (APerformanceHint, API 33).
//
// A frame of the compositor's crosses this process in stages: its command buffers, which the
// library takes from the guest, turns into Vulkan work and submits; their completion, which
// the guest's swap waits for; and the swap's present, whose surface the window draws. Each stage
// is short, and each runs on a thread of this process that wakes for it, on a CPU the kernel's
// governor keeps slow while each thread's load looks light. The compositor draws into two
// surfaces, and starts a frame only once the frame two before is off its surface: where the
// stages add up to more than a refresh, the next frame starts a refresh late.
//
// So this process keeps one hint session of its threads, the way a game's renderer does, and
// reports each present to it: for a frame the window drew, how long it took from the compositor's
// swap (ikernel's SwapEnd) to the window's picture of it; for a present whose wait timed out, the
// elapsed time until that timeout, which still tells ADPF that the frame stalled. Only confirmed
// draws enter the logged swap-to-picture times. The target is three quarters of the
// refresh period. After an idle gap the first report requests extra headroom (and notifies API
// 36+ PowerHAL of both CPU and GPU workload increases via APerformanceHint_notifyWorkloadIncrease),
// while the log keeps the measured time. A Pixel 11 Pro (PowerVR CXTP-48-1536) dragging its Home Screen
// at 120 Hz showed 83 to 93 frames a second
// with no session (--no-frame-hint) and 100 to 109 with one over this process's threads
// (**measured** 2026-12-11, docs/gpu/powervr.md); one over a single stage's threads did little,
// one of no thread of this process's (the GPU's headroom alone) nothing, and one over the
// compositor's threads in the guest no more than this one.
//
// This is an ordinary session. Try every thread first, even on devices that advertise a
// smaller limit for graphics pipeline sessions. Some devices refuse the full set (47 threads
// on a OnePlus CPH2651) but accept the advertised count (5). After a refusal, try that count if
// smaller, then halve down to one. Prefer the thread reporting the frame, then the window and
// core translation/display threads (`reims-vgpu.wind`, `m2v-submit`, `m2v-complete`,
// `gpu-service`, `display-link`), then frame-critical vGPU control/queue/lane/helper/surface
// threads (`rvg-control`, `rvg-refresh`, `rvg-ring0-*`, `rvg-queue-*`, `rvg-lane-*`,
// `rvg-helper`, `rvg-surfaces-*`),
// then the host's own threads, then the library's background workers (its shader compile pool and
// age timers): under a cap of five neither early-TID vGPU threads nor workers displace core frame
// threads.
//
// Never hand over more than 32 ids, however many threads there are: a refusal is recoverable,
// but one vendor's powerhal copies the ids into a 128-byte field (32 ids) without checking the
// count first, and a session of 45 overflowed it into a host kernel panic (#983). Over 32 the
// preferred order is tried truncated, and a refusal still falls back as below.
//
// Guest processes come and go with their threads. Scan at most once every two seconds and
// retry only when the full set changes, including after a refusal. API 34 can update a live
// session with setThreads. API 33 needs a new session.
//
// Some phones' power HALs have no hint sessions at all. Their service reports a preferred
// update rate of -1 and refuses every session from every process, the foreground app's
// included (a Galaxy S21 Ultra, SM-G998B, Android 15: `dumpsys performance_hint` shows
// `HAL Support: false`; **measured** 2026-12-14). When a session is refused and that rate is
// negative, log the reason once and stop. The check runs only after even a single thread is
// refused. Do not scan threads again or ask for another session.
#pragma once
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

class FrameHint {
  using GetManager = void* (*)();
  using CreateSession = void* (*)(void* manager, const int32_t* tids, size_t size, int64_t target_ns);
  using UpdateTarget = int (*)(void* session, int64_t target_ns);
  using ReportActual = int (*)(void* session, int64_t actual_ns);
  using CloseSession = void (*)(void* session);
  using SetThreads = int (*)(void* session, const pid_t* tids, size_t size);
  using MaxThreads = int (*)(void* manager);
  using NotifyWorkloadIncrease = int (*)(void* session, bool cpu, bool gpu, const char* debug_name);
  using PreferredRate = int64_t (*)(void* manager);

 public:
  // What a thread is, for the fallback ranking: the window that draws the frame, a core
  // translation/display thread, a frame-critical vGPU control/queue/lane/surface thread, the
  // host's other threads, and the library's background workers.
  enum class ThreadKind { kWindow, kFrame, kVgpu, kHost, kLibrary };

  struct Thread {
    int32_t tid = 0;
    std::string comm;
  };

  // Includes 30 Hz animation and excludes the idle Home Screen's ~100 ms updates.
  static bool active_interval(int64_t gap_ns) { return gap_ns > 0 && gap_ns <= 50000000; }

  // At low frame rates distinguish a busy renderer from a cheap idle update.
  // Ignore stalls of a second or more, just as report() does.
  static bool busy_frame(int64_t gap_ns, int64_t actual_ns) {
    return actual_ns > gap_ns / 2 && actual_ns < kSecondNs;
  }

  // Accept numbered workers and the unnumbered names proposed in #1802.
  static ThreadKind classify_comm(const char* comm) {
    const auto matches_worker = [comm](const char* prefix, size_t length) {
      return strncmp(comm, prefix, length) == 0 &&
             (comm[length] == '-' || comm[length] == '\n' || comm[length] == '\0');
    };
    if (strncmp(comm, "reims-vgpu.wind", 15) == 0) return ThreadKind::kWindow;
    if (strncmp(comm, "m2v-submit", 10) == 0 || strncmp(comm, "m2v-complete", 12) == 0 ||
        strncmp(comm, "gpu-service", 11) == 0 || strncmp(comm, "display-link", 12) == 0)
      return ThreadKind::kFrame;
    if (strncmp(comm, "rvg-control", 11) == 0 || strncmp(comm, "rvg-refresh", 11) == 0 ||
        strncmp(comm, "rvg-ring0-", 10) == 0 || matches_worker("rvg-queue", 9) ||
        matches_worker("rvg-lane", 8) || matches_worker("rvg-helper", 10) ||
        strncmp(comm, "rvg-surfaces-", 13) == 0)
      return ThreadKind::kVgpu;
    if (strncmp(comm, "reims-vgpu", 10) == 0 || strncmp(comm, "rvg-", 4) == 0)
      return ThreadKind::kLibrary;
    return ThreadKind::kHost;
  }

  // The hint service's functions, this process's threads and clock, and what each of those
  // threads is: the platform's below, a test's where it gives them.
  struct Seams {
    std::vector<int32_t> (*threads)() = nullptr;
    int64_t (*now)() = nullptr;
    int32_t (*self)() = nullptr;
    ThreadKind (*thread_kind)(int32_t tid) = nullptr;
    CreateSession create = nullptr;
    UpdateTarget update_target = nullptr;
    ReportActual report = nullptr;
    CloseSession close = nullptr;
    SetThreads set_threads = nullptr;
    MaxThreads max_threads = nullptr;
    NotifyWorkloadIncrease notify_workload_increase = nullptr;
    PreferredRate preferred_rate = nullptr;  // negative where the power HAL has no sessions
  };

  // `say` writes a line of the host's log.
  explicit FrameHint(void (*say)(const char* fmt, ...)) : say_(say) { defaults(); }

  // A test's: the service and the process as `seams` gives them, with `manager` its own.
  FrameHint(void (*say)(const char* fmt, ...), const Seams& seams, void* manager)
      : say_(say), seams_(seams), manager_(manager) {
    defaults();
    loaded_ = true;
  }

  // The placement scan has already read every comm. Pass its result to the
  // reporting thread, which owns the session and knows its own priority in it.
  // Queue creation must not wait for an Android hint call.
  void offer_threads(std::vector<Thread> threads) {
    if (threads.empty()) return;
    std::sort(threads.begin(), threads.end(), [](const Thread& a, const Thread& b) { return a.tid < b.tid; });
    std::unique_lock<std::mutex> hold(lock_, std::try_to_lock);
    if (!hold) return;
    pending_at_ = seams_.now();
    pending_.swap(threads);
  }

  // A present against a refresh of `period_ns`: `actual_ns` after the compositor's swap for a
  // frame the window drew (`drawn`), or the elapsed time until the present wait timed out. Both
  // durations reach the hint service; only confirmed draws are logged as swap-to-picture times.
  // Nothing for a time of none, or one a second or more (a guest that stood still, not a frame).
  void report(int64_t actual_ns, int64_t period_ns, bool drawn = true, bool placement_scans = false) {
    if (actual_ns <= 0 || period_ns <= 0 || actual_ns >= kSecondNs) return;
    std::lock_guard<std::mutex> hold(lock_);
    if (unsupported_ || !load()) return;
    const int64_t now = seams_.now();
    if (threads_at_ < 0 || now - threads_at_ >= kThreadRefreshNs) {
      // Start with a live scan. After idle, keep reporting on the old session
      // until a new placement scan arrives instead of walking /proc at resume.
      if (!placement_scans || threads_at_ < 0)
        update_threads(now, seams_.threads(), nullptr);
      else if (pending_at_ > threads_at_ && now - pending_at_ <= 500000000) {
        std::vector<int32_t> ids;
        ids.reserve(pending_.size());
        for (const Thread& t : pending_) ids.push_back(t.tid);
        update_threads(now, std::move(ids), pending_.data());
      }
    }
    if (!session_) return;
    if (period_ns != period_ns_) {
      period_ns_ = period_ns;
      say_("the frame hint: a frame every %.2f ms (%.1f Hz: iOS's beat, or the panel's where slower); "
           "target 3/4 of it",
           period_ns / 1e6, 1e9 / static_cast<double>(period_ns));
    }
    const int64_t effective_target = (period_ns * 3) / 4;
    if (effective_target != target_ns_ && seams_.update_target(session_, effective_target) == 0)
      target_ns_ = effective_target;
    int64_t reported_ns = actual_ns;
    // The Home Screen can keep sending small updates at 10 Hz. No single gap
    // reaches the idle threshold there. Request headroom once when the cadence
    // picks up, never for the idle updates themselves. A slow frame that spent
    // most of the interval drawing is still work, so it breaks the idle run.
    const int64_t gap = last_report_at_ < 0 ? 0 : now - last_report_at_;
    const bool active = active_interval(gap);
    const bool resume = gap > kIdleGapNs ||
        (active && sparse_since_ >= 0 && last_report_at_ - sparse_since_ > kIdleGapNs);
    if (gap <= 0 || active || gap > kIdleGapNs || busy_frame(gap, actual_ns))
      sparse_since_ = -1;
    else if (sparse_since_ < 0)
      sparse_since_ = last_report_at_;
    if (resume) {
      reported_ns = std::max(actual_ns, effective_target * 2);
      if (seams_.notify_workload_increase)
        seams_.notify_workload_increase(session_, true, true, "idroid-resume");
    }
    last_report_at_ = now;
    seams_.report(session_, reported_ns);
    note(now, actual_ns, drawn);
  }

 private:
  static constexpr int64_t kSecondNs = 1000000000;
  static constexpr int64_t kThreadRefreshNs = 2 * kSecondNs;
  static constexpr int64_t kIdleGapNs = 250000000;
  static constexpr size_t kTimes = 256;  // the frames of a second the summary's median is of
  // The most ids a session is ever handed (see the header): a vendor field of 128 bytes.
  static constexpr size_t kMaxSessionThreads = 32;

  // What a test leaves out: the platform's own.
  void defaults() {
    if (!seams_.threads) seams_.threads = &FrameHint::process_threads;
    if (!seams_.now) seams_.now = &FrameHint::now_ns;
    if (!seams_.self) seams_.self = &FrameHint::self_tid;
    if (!seams_.thread_kind) seams_.thread_kind = &FrameHint::thread_kind;
  }

  static int64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * kSecondNs + ts.tv_nsec;
  }

  static int32_t self_tid() { return static_cast<int32_t>(syscall(SYS_gettid)); }

  static bool thread_comm(int32_t tid, char (&comm)[64]) {
    char path[48];
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const ssize_t n = read(fd, comm, sizeof comm - 1);
    close(fd);
    return n > 0;
  }

  // What `tid` is, from one comm read: `reims-vgpu.wind` draws the window; the translator's
  // submit and completion threads and this host's service and display threads carry the frame;
  // `reims-vgpu.graphics-*` control, refresh, ring0, queue, lane, and surface threads (shortened
  // on Linux to `rvg-*` inside `thread_times.rs`) form their own tier below core frame threads so
  // early TIDs cannot evict them on capped devices; the rest of the library's `rvg-*` /
  // `reims-vgpu*` threads are background workers.
  static ThreadKind thread_kind(int32_t tid) {
    char comm[64] = {};
    if (!thread_comm(tid, comm)) return ThreadKind::kHost;
    return classify_comm(comm);
  }

  // Whether the hint service's functions and manager are here: looked up once.
  bool load() {
    if (loaded_) return manager_ != nullptr;
    loaded_ = true;
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (!lib) return false;
    auto get_manager = reinterpret_cast<GetManager>(dlsym(lib, "APerformanceHint_getManager"));
    seams_.create = reinterpret_cast<CreateSession>(dlsym(lib, "APerformanceHint_createSession"));
    seams_.update_target = reinterpret_cast<UpdateTarget>(dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
    seams_.report = reinterpret_cast<ReportActual>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
    seams_.close = reinterpret_cast<CloseSession>(dlsym(lib, "APerformanceHint_closeSession"));
    seams_.set_threads = reinterpret_cast<SetThreads>(dlsym(lib, "APerformanceHint_setThreads"));
    seams_.preferred_rate =
        reinterpret_cast<PreferredRate>(dlsym(lib, "APerformanceHint_getPreferredUpdateRateNanos"));
    // Introduced in API 36.
    seams_.max_threads =
        reinterpret_cast<MaxThreads>(dlsym(lib, "APerformanceHint_getMaxGraphicsPipelineThreadsCount"));
    seams_.notify_workload_increase = reinterpret_cast<NotifyWorkloadIncrease>(
        dlsym(lib, "APerformanceHint_notifyWorkloadIncrease"));
    if (!get_manager || !seams_.create || !seams_.update_target || !seams_.report || !seams_.close) {
      say_("the frame hint: this Android has no performance hints");
      return false;
    }
    manager_ = get_manager();
    if (!manager_) {
      say_("the frame hint: no performance hint manager");
      return false;
    }
    return true;
  }

  // An optional fallback size for a refused session.
  size_t platform_limit() {
    if (!seams_.max_threads || !manager_) return 0;
    const int max = seams_.max_threads(manager_);
    return max > 0 ? static_cast<size_t>(max) : 0;
  }

  // This process's threads, in order.
  static std::vector<int32_t> process_threads() {
    std::vector<int32_t> tids;
    DIR* dir = opendir("/proc/self/task");
    if (!dir) return tids;
    while (dirent* e = readdir(dir))
      if (e->d_name[0] >= '0' && e->d_name[0] <= '9') tids.push_back(atoi(e->d_name));
    closedir(dir);
    std::sort(tids.begin(), tids.end());
    return tids;
  }

  struct ClassifiedThread {
    int32_t tid;
    ThreadKind kind;
    bool is_self;
  };

  // Eligible threads for an ADPF session: classifies each TID once per scan and excludes
  // ThreadKind::kLibrary background workers (shader compile pool, age timers).
  std::vector<ClassifiedThread> classify_eligible(const std::vector<int32_t>& source,
                                                   const Thread* snapshot = nullptr) const {
    std::vector<ClassifiedThread> eligible;
    eligible.reserve(source.size());
    const int32_t self = seams_.self();
    for (size_t i = 0; i < source.size(); ++i) {
      const int32_t tid = source[i];
      if (tid == self) {
        eligible.push_back({tid, ThreadKind::kWindow, true});
        continue;
      }
      const ThreadKind kind = snapshot ? classify_comm(snapshot[i].comm.c_str()) : seams_.thread_kind(tid);
      if (kind != ThreadKind::kLibrary) eligible.push_back({tid, kind, false});
    }
    return eligible;
  }

  static std::vector<int32_t> extract_tids(const std::vector<ClassifiedThread>& classified) {
    std::vector<int32_t> tids;
    tids.reserve(classified.size());
    for (const ClassifiedThread& entry : classified) tids.push_back(entry.tid);
    return tids;
  }

  // Rank eligible threads (excluding kLibrary) using the already-captured classification: the
  // thread reporting the frame, the window thread that draws it, the core translation/display
  // threads, the frame-critical vGPU threads, then the host's other threads. Within each group
  // keep current members ahead of new arrivals, so a new thread of a tier can replace a lower
  // tier without displacing a peer.
  std::vector<int32_t> preferred(const std::vector<ClassifiedThread>& classified) const {
    std::vector<int32_t> held_window, fresh_window, held_frame, fresh_frame, held_vgpu,
        fresh_vgpu, held_host, fresh_host;
    std::vector<int32_t> chosen;
    for (const ClassifiedThread& entry : classified) {
      if (entry.is_self) {
        chosen.push_back(entry.tid);
        continue;
      }
      const bool held = std::binary_search(tids_.begin(), tids_.end(), entry.tid);
      std::vector<int32_t>* list = nullptr;
      switch (entry.kind) {
        case ThreadKind::kWindow:
          list = held ? &held_window : &fresh_window;
          break;
        case ThreadKind::kFrame:
          list = held ? &held_frame : &fresh_frame;
          break;
        case ThreadKind::kVgpu:
          list = held ? &held_vgpu : &fresh_vgpu;
          break;
        case ThreadKind::kLibrary:
          continue;
        case ThreadKind::kHost:
          list = held ? &held_host : &fresh_host;
          break;
      }
      list->push_back(entry.tid);
    }
    for (const auto* list : {&held_window, &fresh_window, &held_frame, &fresh_frame, &held_vgpu,
                             &fresh_vgpu, &held_host, &fresh_host})
      chosen.insert(chosen.end(), list->begin(), list->end());
    return chosen;
  }

  // A refused setThreads leaves the previous session in place.
  bool try_threads(const std::vector<int32_t>& want, size_t count) {
    count = std::min(count, want.size());
    if (count == 0) return false;
    if (session_) {
      if (seams_.set_threads(session_, want.data(), count) != 0) return false;
    } else {
      session_ = seams_.create(manager_, want.data(), count, target_ns_ ? target_ns_ : kSecondNs / 60);
      if (!session_) return false;
    }
    tids_.assign(want.begin(), want.begin() + count);
    std::sort(tids_.begin(), tids_.end());
    refused_ = false;
    if (count < want.size()) say_("the frame hint: the session takes %zu of the %zu threads", count, want.size());
    return true;
  }

  bool matches_current_session(const std::vector<int32_t>& eligible) const {
    if (!session_) return false;
    std::vector<int32_t> sorted = eligible;
    std::sort(sorted.begin(), sorted.end());
    return sorted == tids_;
  }

  void update_threads(int64_t now, std::vector<int32_t> all, const Thread* snapshot) {
    threads_at_ = now;
    if (all.empty() || all == all_) return;
    all_ = std::move(all);
    std::vector<ClassifiedThread> classified = classify_eligible(all_, snapshot);
    if (classified.empty()) return;
    std::vector<int32_t> eligible = extract_tids(classified);
    if (matches_current_session(eligible)) return;
    if (session_ && eligible.size() > kMaxSessionThreads && tids_.size() == kMaxSessionThreads) {
      // Skip a Binder update or API 33 rebuild when only workers outside the cap changed.
      auto selected = preferred(classified);
      selected.resize(kMaxSessionThreads);
      if (matches_current_session(selected)) return;
    }
    if (session_ && !seams_.set_threads) {
      seams_.close(session_);
      session_ = nullptr;
    }

    auto try_initial = [&](const std::vector<ClassifiedThread>& src_classified,
                           const std::vector<int32_t>& src, std::vector<int32_t>& ranked,
                           size_t& n) -> bool {
      ranked.clear();
      if (src.size() > kMaxSessionThreads) {
        ranked = preferred(src_classified);
        n = std::min(ranked.size(), kMaxSessionThreads);
        return try_threads(ranked, n);
      }
      n = src.size();
      return try_threads(src, n);
    };

    size_t n = 0;
    std::vector<int32_t> ranked;
    if (try_initial(classified, eligible, ranked, n)) return;

    // A transient thread exit between /proc/self/task scan and create/setThreads can cause
    // EINVAL. Re-read live TIDs once and retry the filtered set before shrinking the session.
    auto fresh = seams_.threads();
    if (!fresh.empty() && fresh != all_) {
      all_ = std::move(fresh);
      classified = classify_eligible(all_);
      if (classified.empty()) return;
      eligible = extract_tids(classified);
      if (matches_current_session(eligible)) return;
      if (try_initial(classified, eligible, ranked, n)) return;
    }

    const size_t first = n;  // the largest count actually handed over, for the refusal line
    if (n > 1) {
      if (ranked.empty()) ranked = preferred(classified);
      if (!ranked.empty()) {
        n = std::min(n, ranked.size());
        const size_t cap = platform_limit();
        while (n > 1) {
          n = cap && cap < n ? cap : (n + 1) / 2;
          if (try_threads(ranked, std::min(n, ranked.size()))) return;
        }
      }
    }
    if (!session_) tids_.clear();
    if (!session_ && hal_unsupported()) return;
    refused(first);
  }

  // Whether the refusal is the service's for every session (its HAL has none): then say so
  // once, and the frame hint is over for this process.
  bool hal_unsupported() {
    if (!seams_.preferred_rate || !manager_) return false;
    const int64_t rate = seams_.preferred_rate(manager_);
    if (rate >= 0) return false;
    unsupported_ = true;
    tids_.clear();
    say_("the frame hint: the power HAL has no hint sessions (preferred rate %lld); none is asked for again",
         static_cast<long long>(rate));
    return true;
  }

  // The log's one line for a refused session, for as long as none is taken.
  void refused(size_t asked) {
    if (refused_) return;
    refused_ = true;
    say_("the frame hint: the session of %zu threads was refused", asked);
  }

  // Once a second while presents are reported: the confirmed draws' median and longest time from
  // swap to picture, the target, and how many presents timed out without a draw.
  void note(int64_t now, int64_t actual_ns, bool drawn) {
    if (drawn) {
      if (times_.size() < kTimes) times_.push_back(actual_ns);
    } else {
      ++timed_out_;
    }
    if (!since_) since_ = now;
    if (now - since_ < kSecondNs) return;
    const double seconds = (now - since_) / 1e9;
    if (!times_.empty()) {
      std::sort(times_.begin(), times_.end());
      say_("the frame hint: %zu frames in %.2f s took %.1f ms from swap to picture at the median (longest %.1f) "
           "against a %.2f ms target (a %.2f ms frame); %zu threads",
           times_.size(), seconds, times_[times_.size() / 2] / 1e6, times_.back() / 1e6,
           target_ns_ / 1e6, period_ns_ / 1e6, tids_.size());
    } else {
      say_("the frame hint: 0 frames drawn in %.2f s against a %.2f ms target (a %.2f ms frame); %zu threads",
           seconds, target_ns_ / 1e6, period_ns_ / 1e6, tids_.size());
    }
    if (timed_out_)
      say_("the frame hint: %zu presents timed out waiting for the window's draw in %.2f s",
           timed_out_, seconds);
    times_.clear();
    timed_out_ = 0;
    since_ = now;
  }

  void (*say_)(const char* fmt, ...);
  std::mutex lock_;  // all below
  Seams seams_;
  bool loaded_ = false, refused_ = false;
  bool unsupported_ = false;  // the power HAL has no hint sessions: nothing more is tried
  void* manager_ = nullptr;
  void* session_ = nullptr;
  std::vector<int32_t> tids_;  // the session's, sorted
  std::vector<int32_t> all_;   // this process's, as last read
  std::vector<Thread> pending_;
  int64_t pending_at_ = -1;
  int64_t threads_at_ = -1;     // when they were last read
  int64_t last_report_at_ = -1;
  int64_t sparse_since_ = -1;
  int64_t target_ns_ = 0;
  int64_t period_ns_ = 0;  // the refresh period the target was last worked out from
  int64_t since_ = 0;
  std::vector<int64_t> times_;
  size_t timed_out_ = 0;
};
