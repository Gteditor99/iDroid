// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the frame hint's timing, thread selection and fallback on service refusal.
//   scripts/test-host.sh
#include <pthread.h>

#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

#include "../../gpu/host/frame_hint.hpp"

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

namespace {

// What the test's hint service is: its cap, the sessions it takes, and this process's threads.
struct Fake {
  std::vector<int32_t> threads;
  std::vector<int32_t> workers;  // the library's background threads among them
  std::vector<int32_t> window;   // the library's window thread among them
  std::vector<int32_t> frame;    // the core translation/display threads among them
  std::vector<int32_t> vgpu;     // the frame-critical vGPU control/queue/lane/surface threads
  int32_t self = 0;
  int64_t now = 0;
  int cap = 0;                                        // 0: no advertised limit
  int64_t rate = 16666666;                            // the preferred update rate (-1: no HAL)
  size_t refuse_above = static_cast<size_t>(-1);      // sessions over more threads are refused
  int32_t refuse_tid = 0;                             // if present in tids, refuse create/setThreads
  bool drop_refused_tid_on_next_scan = false;         // remove refuse_tid after first refusal
  int creates = 0, sets = 0, closes = 0, scans = 0;
  std::vector<int64_t> targets, reports;
  struct WorkloadIncrease {
    bool cpu;
    bool gpu;
    std::string name;
  };
  std::vector<WorkloadIncrease> workload_increases;
  std::vector<size_t> asked;                        // each session's threads, as asked for
  std::vector<std::vector<int32_t>> made;           // each create attempt
  std::vector<std::vector<int32_t>> set_to;         // each setThreads'
  std::vector<std::string> log;
};

Fake* g;

std::vector<int32_t> seam_threads() { ++g->scans; return g->threads; }
int64_t seam_now() { return g->now; }
int32_t seam_self() { return g->self; }
FrameHint::ThreadKind seam_thread_kind(int32_t tid) {
  for (int32_t window : g->window)
    if (window == tid) return FrameHint::ThreadKind::kWindow;
  for (int32_t frame : g->frame)
    if (frame == tid) return FrameHint::ThreadKind::kFrame;
  for (int32_t vgpu : g->vgpu)
    if (vgpu == tid) return FrameHint::ThreadKind::kVgpu;
  for (int32_t worker : g->workers)
    if (worker == tid) return FrameHint::ThreadKind::kLibrary;
  return FrameHint::ThreadKind::kHost;
}
bool has_refused_tid(const int32_t* tids, size_t size) {
  if (!g->refuse_tid) return false;
  for (size_t i = 0; i < size; ++i)
    if (tids[i] == g->refuse_tid) return true;
  return false;
}
void* seam_create(void*, const int32_t* tids, size_t size, int64_t) {
  ++g->creates;
  g->asked.push_back(size);
  g->made.emplace_back(tids, tids + size);
  if (has_refused_tid(tids, size)) {
    if (g->drop_refused_tid_on_next_scan) {
      g->threads.erase(std::remove(g->threads.begin(), g->threads.end(), g->refuse_tid),
                       g->threads.end());
      g->drop_refused_tid_on_next_scan = false;
    }
    return nullptr;
  }
  return size > g->refuse_above ? nullptr : static_cast<void*>(g);
}
int seam_update_target(void*, int64_t target) { g->targets.push_back(target); return 0; }
int seam_report(void*, int64_t actual) { g->reports.push_back(actual); return 0; }
void seam_close(void*) { ++g->closes; }
int seam_set_threads(void*, const pid_t* tids, size_t size) {
  ++g->sets;
  g->set_to.emplace_back(tids, tids + size);
  if (has_refused_tid(tids, size)) {
    if (g->drop_refused_tid_on_next_scan) {
      g->threads.erase(std::remove(g->threads.begin(), g->threads.end(), g->refuse_tid),
                       g->threads.end());
      g->drop_refused_tid_on_next_scan = false;
    }
    return -1;
  }
  return size > g->refuse_above ? -1 : 0;
}
int seam_max_threads(void*) { return g->cap; }
int seam_notify_workload_increase(void*, bool cpu, bool gpu, const char* name) {
  g->workload_increases.push_back({cpu, gpu, name ? name : ""});
  return 0;
}
int64_t seam_preferred_rate(void*) { return g->rate; }

void seam_say(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  g->log.push_back(line);
}

FrameHint::Seams test_seams() {
  FrameHint::Seams seams;
  seams.threads = seam_threads;
  seams.now = seam_now;
  seams.self = seam_self;
  seams.thread_kind = seam_thread_kind;
  seams.create = seam_create;
  seams.update_target = seam_update_target;
  seams.report = seam_report;
  seams.close = seam_close;
  seams.set_threads = seam_set_threads;
  seams.max_threads = seam_max_threads;
  seams.notify_workload_increase = seam_notify_workload_increase;
  seams.preferred_rate = seam_preferred_rate;
  return seams;
}

size_t logged(const char* text) {
  size_t n = 0;
  for (const std::string& line : g->log)
    if (line.find(text) != std::string::npos) ++n;
  return n;
}

// A second of a frame stream: a 5 ms frame against 120 Hz's target.
void second(FrameHint& hint) {
  g->now += 1000000000;
  hint.report(5000000, 8333333);
}

void test_frame_policy() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102, 103};
  fake.cap = 1;
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(5000000, 8000000);
  check(fake.asked == std::vector<size_t>({3}), "ordinary session takes all threads despite a smaller graphics cap");
  fake.now = 250000000;
  hint.report(4000000, 8000000);
  fake.now += 250000001;
  hint.report(3000000, 8000000);
  fake.now += 10000000;
  hint.report(3000000, 16000000);
  check(fake.targets == std::vector<int64_t>({6000000, 12000000}), "target follows 75% of the frame period");
  check(fake.reports == std::vector<int64_t>({5000000, 4000000, 12000000, 3000000}),
        "only the first frame after more than 250 ms idle gets a boost");
  fake.now = 1999999999;
  hint.report(5000000, 16000000);
  check(fake.scans == 1 && logged("longest 5.0") == 1, "scan immediately and log measured frame times");
  fake.now++;
  hint.report(5000000, 16000000);
  check(fake.scans == 2 && fake.sets == 0, "refresh at two seconds with no change to the session");
}

void test_cap_after_refusal() {
  Fake fake;
  g = &fake;
  fake.self = 130;
  fake.cap = 5;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 146; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({32, 5}),
        "try the advertised five after 32 of the 46 were refused");
  check(fake.made.size() == 2 && fake.made[1].size() == 5 && fake.made[1][0] == 130,
        "and takes the thread reporting the frame first");
  check(logged("refused") == 0, "no final refusal");
}

void test_thread_cap() {
  Fake fake;
  g = &fake;
  fake.self = 130;
  for (int32_t tid = 101; tid <= 145; ++tid) fake.threads.push_back(tid);  // 45 threads, none refused
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({32}), "never more than 32 ids are handed over");
  check(fake.made[0].size() == 32 && fake.made[0][0] == 130 && fake.made[0].back() == 132,
        "over the cap, the preferred threads truncated: the reporter's first, then the host's in order");
  check(logged("takes 32 of the 45 threads") == 1, "one line for the truncated session");
  for (int32_t tid = 146; tid <= 150; ++tid) fake.threads.push_back(tid);
  second(hint);
  second(hint);
  check(fake.sets == 0, "new background workers outside the cap do not renew the session");
  fake.window.push_back(150);
  fake.threads.push_back(151);
  second(hint);
  second(hint);
  check(fake.sets == 1 && fake.set_to[0].size() == 32 && fake.set_to[0][1] == 150,
        "a new window thread enters the capped session");
}

void test_placement_snapshot() {
  Fake fake;
  g = &fake;
  fake.self = 10;
  fake.threads = {10, 11};
  FrameHint hint(seam_say, test_seams(), &fake);
  auto frame = [&] { hint.report(4000000, 8000000, true, true); };
  frame();
  fake.now += 1000000000;
  hint.offer_threads({{12, "worker"}, {10, "reporter"}});
  fake.now += 1100000000;
  frame();
  check(fake.scans == 1 && fake.sets == 0 && fake.reports.size() == 2,
        "resume reports immediately without a stale snapshot or a second scan");
  std::vector<FrameHint::Thread> workers;
  for (int tid = 50; tid >= 10; --tid)
    workers.push_back({tid, tid == 49 ? "reims-vgpu.wind" : "host"});
  hint.offer_threads(workers);
  frame();
  check(fake.scans == 1 && fake.sets == 1 && fake.set_to[0].size() == 32 &&
        fake.set_to[0][0] == 10 && fake.set_to[0][1] == 49 && fake.set_to[0][2] == 11,
        "a placement snapshot supplies the names and sorted IDs while keeping the reporter first");
  hint.offer_threads({{10, "reporter"}});
  frame();
  check(fake.sets == 1, "a new scan does not shorten the two second refresh interval");
  fake.now += 2000000000;
  hint.offer_threads({{10, "reporter"}, {70, "rvg-compile-1"}});
  frame();
  check(fake.scans == 1 && fake.sets == 2 && fake.set_to.back() == std::vector<int32_t>{10},
        "a fresh snapshot retires workers without re-reading proc");
}

void test_refused_then_smaller() {
  Fake fake;
  g = &fake;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  auto seams = test_seams();
  seams.max_threads = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({10, 5}), "10 threads were refused and 5 taken");
  check(fake.made.size() == 2 && fake.made[1] == std::vector<int32_t>({101, 102, 103, 104, 105}),
        "the session's 5 are the first of the set");
  check(logged("was refused") == 0, "a refusal that was recovered from is not a line of its own");
  check(logged("takes 5 of the 10 threads") == 1, "one line for the session that was taken");
}

void test_no_retry_while_threads_stand() {
  Fake fake;
  g = &fake;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  const int creates = fake.creates;
  for (int i = 0; i < 20; ++i) second(hint);
  check(fake.creates == creates && fake.sets == 0, "the session is not asked for again");
  check(logged("takes 5 of the 10 threads") == 1, "and no line is written again");
}

void test_all_refused_is_not_retried() {
  Fake fake;
  g = &fake;
  fake.refuse_above = 0;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({10, 5, 3, 2, 1}), "down to one thread, then nothing");
  for (int i = 0; i < 20; ++i) second(hint);
  check(fake.creates == 5, "no session is asked for again while the threads stand");
  check(logged("was refused") == 1, "one refusal line");
  fake.threads.push_back(111);
  second(hint);
  check(fake.scans == 12 && fake.creates == 5, "a refusal also respects the two-second scan interval");
  second(hint);
  check(fake.creates == 10 && fake.asked.size() == 10 && fake.asked[5] == 11,
        "a changed set asks once more, from its size down");
  check(logged("was refused") == 1, "still one refusal line");
}

// A Galaxy S21 Ultra's service: no HAL, every session refused.
void test_no_hal_is_not_retried() {
  Fake fake;
  g = &fake;
  fake.rate = -1;
  fake.refuse_above = 0;
  for (int32_t tid = 101; tid <= 140; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({32, 16, 8, 4, 2, 1}), "without a HAL, down to one thread once");
  check(logged("has no hint sessions") == 1 && logged("was refused") == 0, "one line naming the HAL");
  fake.threads.push_back(141);
  for (int i = 0; i < 10; ++i) second(hint);
  check(fake.creates == 6 && fake.scans == 2 && fake.reports.empty(),
        "and nothing more: no scan, no session, no report, even when the threads change");
}

// A negative rate alone does not stop a service that takes the session.
void test_no_rate_but_session_taken() {
  Fake fake;
  g = &fake;
  fake.rate = -1;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  auto seams = test_seams();
  seams.max_threads = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({10, 5}) && fake.reports.size() == 1,
        "a negative rate still halves a refusal, and the smaller session is used");
  check(logged("has no hint sessions") == 0, "with no line naming the HAL");
  Fake taken;
  g = &taken;
  taken.rate = -1;
  for (int32_t tid = 101; tid <= 103; ++tid) taken.threads.push_back(tid);
  FrameHint other(seam_say, test_seams(), &taken);
  second(other);
  check(taken.creates == 1 && taken.reports.size() == 1 && logged("has no hint sessions") == 0,
        "a session taken despite a negative rate is used as usual");
}

void test_growth_after_a_session() {
  Fake fake;
  g = &fake;
  fake.cap = 5;
  fake.refuse_above = 5;
  fake.workers = {201, 202, 203, 301};
  fake.threads = {101, 102, 103, 201, 202, 203, 301};
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.made.size() == 1 && fake.made[0] == std::vector<int32_t>({101, 102, 103}),
        "library workers are excluded even when total threads are under the cap");
  fake.threads = {101, 102, 103, 104, 105, 106, 201, 202, 203, 301};
  second(hint);
  second(hint);
  check(fake.creates == 1 && fake.closes == 0, "the session is changed in place");
  check(fake.sets == 2 && fake.set_to[0] == std::vector<int32_t>({101, 102, 103, 104, 105, 106}) &&
            fake.set_to[1] == std::vector<int32_t>({101, 102, 103, 104, 105}),
        "and grows in place with non-library threads while respecting the cap");
  fake.refuse_above = 10;
  fake.threads.push_back(107);
  second(hint);
  second(hint);
  check(fake.sets == 3 &&
            fake.set_to.back() == std::vector<int32_t>({101, 102, 103, 104, 105, 106, 107}),
        "a changed set can grow past the old fallback without adding workers");
}

void test_recreate_without_set_threads() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102, 103, 104, 105, 106};
  fake.cap = 4;
  fake.refuse_above = 2;
  auto seams = test_seams();
  seams.set_threads = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({6, 4, 2}), "keep shrinking if the advertised count also fails");
  fake.threads.push_back(107);
  fake.refuse_above = 7;
  second(hint);
  second(hint);
  check(fake.closes == 1 && fake.sets == 0 && fake.made.back() == fake.threads,
        "without setThreads, recreate with the new full set");
}

void test_frame_threads_prioritized() {
  Fake fake;
  g = &fake;
  fake.self = 950;
  fake.cap = 5;
  fake.refuse_above = 5;
  fake.workers = {901, 902, 903, 904};  // the library's background (compile) threads
  fake.window = {915};                  // reims-vgpu.wind, last in TID order
  fake.frame = {911, 912, 913, 914};    // m2v-submit, m2v-complete, gpu-service, display-link
  fake.vgpu = {50, 51, 52};             // early-TID rvg-control, rvg-queue-, rvg-lane- threads
  fake.threads = {50, 51, 52, 950, 901, 911, 101, 902, 912, 102, 903, 913, 103, 904, 914, 104, 105, 915, 106};
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({15, 5}),
        "a capped hint session excludes kLibrary workers first and falls back to five threads");
  check(fake.made.size() == 2 &&
            fake.made[1] == std::vector<int32_t>({950, 915, 911, 912, 913}),
        "the window thread is taken ahead of core frame threads, and early vGPU threads do not displace kFrame");
}

void test_vgpu_threads_above_host_and_workers() {
  Fake fake;
  g = &fake;
  fake.self = 950;
  fake.cap = 6;
  fake.refuse_above = 6;
  fake.workers = {901, 902};
  fake.window = {915};
  fake.frame = {911, 912};
  fake.vgpu = {801, 802, 803};
  fake.threads = {101, 102, 801, 802, 803, 901, 902, 911, 912, 915, 950};
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.made.size() == 2 &&
            fake.made[1] == std::vector<int32_t>({950, 915, 911, 912, 801, 802}),
        "kVgpu threads sit below kFrame and ahead of host and background library threads");
}

void test_sparse_resume() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  FrameHint hint(seam_say, test_seams(), &fake);
  auto frame = [&](int gap_ms, int work_ms = 3) {
    fake.now += gap_ms * 1000000LL;
    hint.report(work_ms * 1000000LL, 8000000);
  };
  frame(0);
  for (int gap : {82, 115, 99, 99, 82}) frame(gap);
  check(fake.workload_increases.empty() && fake.reports.back() == 3000000,
        "idle Home Screen updates keep their measured duration");
  frame(33);
  check(fake.workload_increases.size() == 1 && fake.reports.back() == 12000000,
        "the first animation frame after sparse updates gets the resume hint");
  frame(16);
  frame(8);
  check(fake.workload_increases.size() == 1 && fake.reports.back() == 3000000,
        "ongoing animation does not repeat the hint");
  for (int i = 0; i < 4; ++i) frame(90, 80);
  frame(16);
  check(fake.workload_increases.size() == 1, "expensive frames do not count as idle time");
  frame(100);
  frame(100);
  frame(16);
  check(fake.workload_increases.size() == 1, "a short slowdown does not count as idle");
  for (int i = 0; i < 4; ++i) frame(100);
  frame(300);
  frame(16);
  check(fake.workload_increases.size() == 2, "a full idle gap consumes the sparse run");
}

void test_workload_increase_on_idle_resume() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(4000000, 8000000);
  fake.now += 250000000;
  hint.report(4000000, 8000000);
  check(fake.workload_increases.empty(), "no workload increase notification at or under idle gap threshold");
  fake.now += 250000001;
  hint.report(3000000, 8000000);
  check(fake.workload_increases.size() == 1 && fake.workload_increases[0].cpu &&
            fake.workload_increases[0].gpu,
        "idle resume notifies CPU and GPU workload increase");
  fake.now += 10000000;
  hint.report(3000000, 8000000);
  check(fake.workload_increases.size() == 1, "active follow-up frames do not repeat workload increase");

  Fake legacy;
  g = &legacy;
  legacy.threads = {101, 102};
  auto seams = test_seams();
  seams.notify_workload_increase = nullptr;
  FrameHint legacy_hint(seam_say, seams, &legacy);
  legacy_hint.report(4000000, 8000000);
  legacy.now += 250000001;
  legacy_hint.report(3000000, 8000000);
  check(legacy.reports == std::vector<int64_t>({4000000, 12000000}),
        "without API 36 workload increase, idle resume still keeps boosted duration fallback");
}

// Exercise the real /proc name reader. An ordinary host thread precedes the
// decoder helper in the list, but only one slot is left after the reporting thread.
void test_decoder_name() {
  Fake fake;
  g = &fake;
  const auto decoder = static_cast<int32_t>(syscall(SYS_gettid));
  fake.self = 10000001;
  fake.threads = {fake.self, 10000002, decoder};
  fake.refuse_above = 2;
  auto seams = test_seams();
  seams.thread_kind = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  char saved[16] = {};
  pthread_getname_np(pthread_self(), saved, sizeof saved);
  pthread_setname_np(pthread_self(), "rvg-helper");
  second(hint);
  pthread_setname_np(pthread_self(), saved);
  check(fake.made.size() == 2 && fake.made.back() == std::vector<int32_t>({fake.self, decoder}),
        "a command buffer decoder helper precedes ordinary host threads");
}

void test_timeout_samples() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  fake.now = 5000000000;
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(5000000, 8000000);
  fake.now += 50000000;
  hint.report(50000000, 8000000, false);
  check(fake.reports == std::vector<int64_t>({5000000, 50000000}),
        "a timed-out present still reports its elapsed time to the hint service");
  fake.now += 950000000;
  hint.report(6000000, 8000000);
  check(logged("2 frames in") == 1 && logged("longest 6.0") == 1 && logged("longest 50.0") == 0,
        "only confirmed draws enter swap-to-picture median and longest times");
  check(logged("1 presents timed out") == 1,
        "timed-out presents are counted separately");

  Fake only_timeouts;
  g = &only_timeouts;
  only_timeouts.threads = {101};
  only_timeouts.now = 1000000000;
  FrameHint timeout_hint(seam_say, test_seams(), &only_timeouts);
  timeout_hint.report(50000000, 8000000, false);
  only_timeouts.now += 1000000000;
  timeout_hint.report(50000000, 8000000, false);
  check(only_timeouts.reports.size() == 2 && logged("0 frames drawn") == 1 &&
            logged("2 presents timed out") == 1,
        "a second of only timeouts logs them without a swap-to-picture sample");
}

// A 60 Hz beat: the period is said once, and the per-second line names the target as 3/4 of it.
void test_period_line() {
  Fake fake;
  g = &fake;
  fake.threads = {101};
  fake.now = 1000000000;
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(5000000, 16666666);
  fake.now += 500000000;
  hint.report(5000000, 16666666);
  fake.now += 600000000;
  hint.report(5000000, 16666666);
  check(logged("a frame every 16.67 ms (60.0 Hz") == 1, "the period is logged once while it holds");
  check(logged("against a 12.50 ms target (a 16.67 ms frame)") == 1, "the summary names the target and its frame");
  hint.report(5000000, 8333333);
  check(logged("a frame every 8.33 ms (120.0 Hz") == 1, "a new period is logged again");
}

void test_library_threads_excluded_at_all_counts() {
  // <= 32 total threads: kLibrary workers never enter the session, and worker churn does not call setThreads.
  {
    Fake fake;
    g = &fake;
    fake.window = {101};
    fake.frame = {102, 103};
    fake.vgpu = {104};
    fake.workers = {201, 202, 203, 204};
    fake.threads = {101, 102, 103, 104, 201, 202, 203};
    FrameHint hint(seam_say, test_seams(), &fake);
    second(hint);
    check(fake.made.size() == 1 && fake.made[0] == std::vector<int32_t>({101, 102, 103, 104}),
          "kLibrary workers are excluded when total threads <= 32");
    fake.threads.push_back(204);
    second(hint);
    second(hint);
    check(fake.sets == 0, "spawning a kLibrary worker does not churn the ADPF session");
  }
  // > 32 total threads: kLibrary workers are excluded and 32-thread ceiling is preserved.
  {
    Fake fake;
    g = &fake;
    fake.self = 500;
    for (int32_t tid = 101; tid <= 135; ++tid) fake.threads.push_back(tid);
    for (int32_t tid = 201; tid <= 208; ++tid) {
      fake.workers.push_back(tid);
      fake.threads.push_back(tid);
    }
    fake.threads.push_back(500);
    FrameHint hint(seam_say, test_seams(), &fake);
    second(hint);
    bool has_worker = false;
    if (!fake.made.empty()) {
      for (int32_t tid : fake.made[0])
        if (tid >= 201 && tid <= 208) has_worker = true;
    }
    check(fake.made.size() == 1 && fake.made[0].size() == 32 && !has_worker,
          "over 32 threads, session preserves the 32-thread cap and excludes all kLibrary workers");
  }
}

void test_live_tid_retry_on_transient_exit() {
  // On create: a transient exited TID causes EINVAL, live refresh drops it and succeeds without shrinking.
  {
    Fake fake;
    g = &fake;
    fake.cap = 5;
    fake.refuse_tid = 999;
    fake.drop_refused_tid_on_next_scan = true;
    fake.threads = {101, 102, 103, 104, 105, 106, 107, 108, 109, 999};
    FrameHint hint(seam_say, test_seams(), &fake);
    second(hint);
    check(fake.asked == std::vector<size_t>({10, 9}),
          "transient exited TID triggers one live-TID refresh and retries without shrinking");
    check(fake.made.size() == 2 &&
              fake.made[1] == std::vector<int32_t>({101, 102, 103, 104, 105, 106, 107, 108, 109}),
          "retried session keeps all nine live threads");
    check(logged("was refused") == 0, "recovered transient-TID refusal is not logged as a refusal");
  }
  // On setThreads: same recovery without shrinking an existing session.
  {
    Fake fake;
    g = &fake;
    fake.cap = 5;
    fake.threads = {101, 102, 103, 104, 105, 106};
    FrameHint hint(seam_say, test_seams(), &fake);
    second(hint);
    fake.refuse_tid = 888;
    fake.drop_refused_tid_on_next_scan = true;
    fake.threads = {101, 102, 103, 104, 105, 106, 107, 888};
    second(hint);
    second(hint);
    check(fake.sets == 2 &&
              fake.set_to.back() == std::vector<int32_t>({101, 102, 103, 104, 105, 106, 107}),
          "setThreads failure from a transient exited TID recovers via live-TID retry without shrinking");
  }
}

void test_concurrent_rename_during_adpf_selection() {
  static int calls = 0;
  calls = 0;
  Fake fake;
  g = &fake;
  // 33 threads initially qualify (> kMaxSessionThreads = 32), triggering preferred() ranking.
  // If thread_kind were called twice, threads 1001..1005 would flip to kLibrary on the second pass
  // and shrink ranked below 32. Single-pass classification keeps 32 valid entries.
  for (int i = 0; i < 33; ++i) fake.threads.push_back(1000 + i);
  auto seams = test_seams();
  seams.thread_kind = [](int32_t tid) {
    ++calls;
    if (calls > 33 && tid >= 1001 && tid <= 1005) return FrameHint::ThreadKind::kLibrary;
    return FrameHint::ThreadKind::kHost;
  };
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(calls == 33, "thread_kind is queried once per thread per scan");
  check(fake.asked.size() == 1 && fake.asked[0] == 32 && fake.made[0].size() == 32,
        "ADPF session count matches ranked threads with no out-of-bounds read");
}

}  // namespace

int main() {
  test_frame_policy();
  test_timeout_samples();
  test_period_line();
  test_thread_cap();
  test_placement_snapshot();
  test_cap_after_refusal();
  test_refused_then_smaller();
  test_no_retry_while_threads_stand();
  test_all_refused_is_not_retried();
  test_no_hal_is_not_retried();
  test_no_rate_but_session_taken();
  test_growth_after_a_session();
  test_recreate_without_set_threads();
  test_frame_threads_prioritized();
  test_workload_increase_on_idle_resume();
  test_sparse_resume();
  test_vgpu_threads_above_host_and_workers();
  test_decoder_name();
  test_library_threads_excluded_at_all_counts();
  test_live_tid_retry_on_transient_exit();
  test_concurrent_rename_during_adpf_selection();
  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
