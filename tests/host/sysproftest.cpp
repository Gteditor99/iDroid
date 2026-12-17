// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../kernel/hitch.h"
#include "../../kernel/sysprof.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/log.h"

static std::vector<std::string> lines;

void idroid::logf(const char* fmt, ...) {
  char line[4608];
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(line, sizeof line, fmt, args);
  va_end(args);
  assert(n > 0 && n < static_cast<int>(sizeof line));
  lines.emplace_back(line);
  puts(line);
}

int main() {
  using namespace idroid::sysprof;
  namespace gen = idroid::gen;
  constexpr uint64_t sec = 1000000000, ms = 1000000;
  assert(init());
  submit = [](Call call, uint64_t end, uint64_t elapsed) { record(0, 0, "", call, end, elapsed); };
  swap(0, sec);
  swap(sec, sec + 60 * ms - 1);
  flush(2 * sec);
  assert(lines.empty());

  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    record(42, 900, "/Applications/Preferences", {Kind::Bsd, 3}, 2900 * ms, 20);
    record(42, 900, "/Applications/Preferences", {Kind::Bsd, 3}, 2901 * ms, 30);
    _exit(0);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
  record(42, 901, "Preferences", {Kind::Mach, 47}, 2940 * ms, 100);
  record(42, 901, "Preferences", {Kind::Send, 2865, -11}, 2940 * ms, 70);
  record(42, 901, "Preferences", {Kind::Method, 5, 0, "Framebuffer"}, 2940 * ms, 40);
  record(42, 901, "Preferences", {Kind::NestedFault, 0, 0, "cow"}, 2940 * ms, 10);
  record(51, 902, "Preferences", {Kind::Bsd, 777}, 2600 * ms, 9);
  record(42, 900, "Preferences", {Kind::Bsd, 3}, 3 * sec, 60);
  swap(2990 * ms, 3050 * ms);
  flush(3 * sec);
  assert(lines.size() == 2);
  assert(lines[0].find("Preferences[42] calls=3 ns=150 mach.47.mach_msg2_trap=1/100/100 "
                       "msg.2865@k11.io_connect_method=1/70/70 bsd.3.read=2/50/30 "
                       "io.Framebuffer.5=1/40/40 fault.cow=1/10/10 "
                       "tid=900 calls=2 ns=50 bsd.3.read=2/50/30 tid=901 calls=1 ns=100") != std::string::npos);
  assert(lines[1].find("Preferences[51] calls=1 ns=9 bsd.777=1/9/9") != std::string::npos);

  lines.clear();
  flush(4 * sec);
  assert(lines.size() == 3);
  assert(lines[0] == "sysprof: HITCH end_ns=4000000000 swap_ns=3050000000 gap_ns=60000000");
  assert(lines[1] == "sysprof: end_ns=4000000000 span_ns=1000000000 hitch_ns=3050000000 "
                     "Preferences[42] calls=1 ns=60 bsd.3.read=1/60/60 tid=900");
  assert(lines[2].find("end_ns=3050000000 span_ns=200000000 hitch_ns=3050000000 "
                       "Preferences[42] calls=4 ns=210 bsd.3.read=3/110/60") != std::string::npos);

  lines.clear();
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; ++i) {
    threads.emplace_back([i]() {
      for (int j = 0; j < 10000; ++j)
        record(99, i + 1, "server", {Kind::Bsd, 3}, 4 * sec, 1);
    });
  }
  for (auto& t : threads) t.join();
  for (unsigned i = 1; i <= 12; ++i) record(99, 1, "server", {Kind::Platform, i}, 4 * sec, i);
  flush(5 * sec);
  assert(lines.size() == 1);
  assert(lines[0].find("calls=80012 ns=80078 bsd.3.read=80000/80000/1 platform.12=1/12/12") != std::string::npos);
  assert(lines[0].find("platform.1=") == std::string::npos);
  lines.clear();
  flush(6 * sec);
  assert(lines.empty());
  swap(5 * sec, 5200 * ms);
  record(42, 900, "A", {Kind::Bsd, 3}, 6001 * ms, 40);
  record(42, 900, "B", {Kind::Bsd, 3}, 6002 * ms, 50);
  record(42, 900, "B", {Kind::Send, 500, 7}, 6002 * ms, 20);
  flush(7 * sec);
  assert(lines.size() == 3);
  assert(lines[0] == "sysprof: HITCH end_ns=6000000000 swap_ns=5200000000 gap_ns=200000000 late=1");
  assert(lines[1].find("A[42] calls=1 ns=40") != std::string::npos);
  assert(lines[2].find("B[42] calls=1 ns=50 bsd.3.read=1/50/50 msg.500@7=1/20/20") != std::string::npos);
  lines.clear();
  for (unsigned i = 0; i < 70000; ++i)
    record(42, 900, "Preferences", {Kind::Platform, i}, 7 * sec, 1);
  flush(8 * sec);
  assert(lines.size() == 2);
  unsigned lost, kept;
  assert(sscanf(lines[0].c_str(), "sysprof: end_ns=8000000000 dropped=%u", &lost) == 1);
  assert(sscanf(lines[1].c_str(), "sysprof: end_ns=8000000000 span_ns=1000000000 hitch_ns=0 "
                                  "Preferences[42] calls=%u", &kept) == 1);
  assert(lost > 0 && kept > 0 && kept + lost == 70000);

  auto run_isolated = [](const std::function<void()>& fn) {
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
      lines.clear();
      fn();
      fflush(stdout);
      _exit(0);
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  };

  // HitchBudget: 10 dumps/min max, with at most 2 reserved for pauses >= 250 ms.
  {
    idroid::HitchBudget budget;
    uint64_t t = 100 * sec;
    for (int i = 0; i < 2; ++i) assert(budget.take(t + i * sec, 300 * ms));
    assert(!budget.take(t + 2 * sec, 300 * ms));  // 3rd long pause denied
    for (int i = 0; i < 8; ++i) assert(budget.take(t + (3 + i) * sec, 80 * ms));
    assert(!budget.take(t + 11 * sec, 80 * ms));   // 11th total dump in 60s denied
    assert(budget.take(t + 60 * sec, 300 * ms));   // oldest pause aged out
    assert(budget.take(t + 61 * sec, 80 * ms));    // second oldest aged out
  }

  // Per-thread event ring, [gap start - 100 ms, gap end] window, formatting & waker correlation.
  run_isolated([&]() {
    assert(init());
    submit = [](Call call, uint64_t end, uint64_t elapsed) { record(0, 0, "", call, end, elapsed); };
    // Gap is [2900 ms, 3000 ms]; event window is [2800 ms, 3000 ms].
    // Unselected process populates proc_names for Mach sender attribution, but emits no EVENT lines.
    record(55, 5501, "/System/Library/CoreServices/SpringBoard", {Kind::Bsd, gen::B_read}, 2950 * ms, 2 * ms);

    // Fast non-blocking call in backboardd: must NOT appear in EVENT dump.
    record(39, 1001, "/usr/libexec/backboardd", {Kind::Bsd, gen::B_read}, 2950 * ms, 500, "CA Render\tThread");

    // Window boundary checks:
    // Ended before first (2800 ms): excluded.
    record(39, 1001, "backboardd", {Kind::Bsd, gen::B_madvise}, 2799 * ms, 5 * ms, "CA Render\tThread");
    Call queue{Kind::Bsd, gen::B_kevent64};
    record(39, 1001, "backboardd", queue, 2800 * ms, 100000);
    queue.waited = true;
    record(39, 1001, "backboardd", queue, 2801 * ms, 100000);
    // Started before first (2790 ms) and ended inside window (2810 ms): included.
    record(39, 1001, "backboardd", {Kind::Bsd, gen::B_workq_kernreturn}, 2810 * ms, 20 * ms, "CA Render\tThread");
    // Started inside window (2990 ms) and ended after swap (3010 ms): included.
    record(39, 1001, "backboardd", {Kind::Method, 5, 0, "RgfxAccelerator"}, 3010 * ms, 20 * ms, "CA Render\tThread");
    // Started after swap (3001 ms): excluded.
    record(39, 1001, "backboardd", {Kind::Bsd, gen::B_madvise}, 3005 * ms, 4 * ms, "CA Render\tThread");

    // Mach receive wait delivered from SpringBoard[55] tid=5501 (blocking even though < 1 ms).
    Detail recv_d{};
    recv_d.message = {};
    recv_d.message.recv = true;
    recv_d.message.receive = 0x1203;
    recv_d.message.waited = true;
    recv_d.message.delivered = true;
    recv_d.message.recv_id = 40002;
    recv_d.message.member = 0x1103;
    recv_d.message.reply = 0x4503;
    recv_d.message.sender_pid = 55;
    recv_d.message.sender_tid = 5501;
    recv_d.message.result = 0;
    record(39, 1001, "backboardd", {Kind::Mach, gen::M_mach_msg2_trap, 0, nullptr, &recv_d},
           2850 * ms, 500000, "CA Render\tThread");

    // Mach send+recv timeout to Preferences[207] (not delivered).
    record(207, 2001, "/Applications/Preferences", {Kind::Bsd, gen::B_read}, 2860 * ms, 2 * ms, "main");
    Detail sr_d{};
    sr_d.message = {};
    sr_d.message.send = true;
    sr_d.message.recv = true;
    sr_d.message.send_id = 77;
    sr_d.message.remote = 0x3403;
    sr_d.message.local = 0x4503;
    sr_d.message.send_dest = 207;
    sr_d.message.receive = 0x4503;
    sr_d.message.waited = true;
    sr_d.message.delivered = false;
    sr_d.message.result = 0x10004003;
    record(39, 1002, "backboardd", {Kind::Mach, gen::M_mach_msg2_trap, 0, nullptr, &sr_d},
           2920 * ms, 60 * ms, "hid-rpc");

    // IOKit WaitCompletions (selector 0x107 = 263), recorded even when < 1 ms.
    Detail comp_d{};
    comp_d.completions = {10, 11, 0};
    record(39, 1003, "backboardd", {Kind::Method, 0x107, 0, "RgfxAccelerator", &comp_d},
           2930 * ms, 200000, "RgfxCompletion");

    // The rwlock grant goes directly to one waiter. Mutex grants are counted.
    Detail rw_d{};
    rw_d.futex = {0x1000, 0, false, 1002};
    record(39, 1004, "backboardd", {Kind::Bsd, gen::B_psynch_rw_wrlock, 0, nullptr, &rw_d},
           2940 * ms, 3 * ms, "worker-a");

    // psynch_cvwait with a unique overlapping short (< 1 ms) psynch_cvsignal from tid=1005.
    Detail cv_wait_d{};
    cv_wait_d.futex = {0x2000, 0, false, 0};
    record(39, 1004, "backboardd", {Kind::Bsd, gen::B_psynch_cvwait, 0, nullptr, &cv_wait_d},
           2960 * ms, 15 * ms, "worker-a");
    Detail cv_wake_d{};
    cv_wake_d.futex = {0x2000, 1, true, 0};
    record(39, 1005, "backboardd", {Kind::Bsd, gen::B_psynch_cvsignal, 0, nullptr, &cv_wake_d},
           2959 * ms, 20000, "signaler");

    // ulock_wait with two different overlapping wakers -> ambiguous -> waker=unknown.
    Detail ul_wait_d{};
    ul_wait_d.futex = {0x3000, 0, false, 0};
    record(39, 1006, "backboardd", {Kind::Bsd, gen::B_ulock_wait, 0, nullptr, &ul_wait_d},
           2980 * ms, 10 * ms, "worker-b");
    Detail ul_wake_d{};
    ul_wake_d.futex = {0x3000, 1, true, 0};
    record(39, 1005, "backboardd", {Kind::Bsd, gen::B_ulock_wake, 0, nullptr, &ul_wake_d},
           2975 * ms, 10000, "signaler");
    record(39, 1007, "backboardd", {Kind::Bsd, gen::B_ulock_wake, 0, nullptr, &ul_wake_d},
           2978 * ms, 10000, "signaler-2");

    // EAGAIN fast ulock_wait (< 1 ms) is not blocking and must not be dumped.
    Detail eagain_d{};
    eagain_d.futex = {0x4000, -EAGAIN, false, 0};
    record(39, 1006, "backboardd", {Kind::Bsd, gen::B_ulock_wait, 0, nullptr, &eagain_d},
           2985 * ms, 50000, "worker-b");

    // ETIMEDOUT cvwait IS blocking and has no waker field.
    Detail to_d{};
    to_d.futex = {0x5000, -ETIMEDOUT, false, 0};
    record(39, 1006, "backboardd", {Kind::Bsd, gen::B_psynch_cvwait, 0, nullptr, &to_d},
           2990 * ms, 5 * ms, "worker-b");

    Detail mutex_wait{}, mutex_drop{};
    mutex_wait.futex = {0x6000, 0, false, 0};
    mutex_drop.futex = {0x6000, 1, true, 0};
    record(39, 1006, "backboardd", {Kind::Bsd, gen::B_psynch_mutexwait, 0, nullptr, &mutex_wait},
           2994 * ms, 3 * ms, "worker-b");
    record(39, 1005, "backboardd", {Kind::Bsd, gen::B_psynch_mutexdrop, 0, nullptr, &mutex_drop},
           2993 * ms, 10000, "signaler");

    // Cross-fork ring write from Preferences child.
    pid_t sub = fork();
    assert(sub >= 0);
    if (!sub) {
      record(207, 2002, "/Applications/Preferences", {Kind::Bsd, gen::B_open}, 2995 * ms, 4 * ms, "fork-io");
      _exit(0);
    }
    int sst = 0;
    assert(waitpid(sub, &sst, 0) == sub && WIFEXITED(sst) && sst == 0);

    swap(2900 * ms, 3000 * ms);
    flush(4 * sec);

    std::vector<std::string> evs;
    for (const auto& l : lines)
      if (l.rfind("sysprof: EVENT ", 0) == 0) evs.push_back(l);

    auto find_ev = [&](const std::string& needle) -> std::string {
      for (const auto& e : evs)
        if (e.find(needle) != std::string::npos) return e;
      return {};
    };

    assert(evs.size() == 13);
    assert(find_ev("kevent64").find("end_ns=2801000000") != std::string::npos);
    assert(find_ev("SpringBoard[").empty());
    assert(find_ev("bsd.75.madvise").empty());
    assert(find_ev("futex=0x4000").empty());
    assert(find_ev("psynch_cvsignal").empty());
    assert(find_ev("ulock_wake").empty());

    std::string e_wq = find_ev("workq_kernreturn");
    assert(!e_wq.empty() && e_wq.find("thread=CA_Render_Thread") != std::string::npos);

    std::string e_recv = find_ev("op=recv ");
    assert(e_recv.find("receive=0x1203 waited=1 result=0 recv_id=40002 member=0x1103 reply=0x4503 "
                       "sender=SpringBoard sender_pid=55 sender_tid=5501") != std::string::npos);

    std::string e_sr = find_ev("op=send+recv ");
    assert(e_sr.find("send_id=77 dest=0x3403 local=0x4503 dest_proc=Preferences dest_pid=207 "
                     "receive=0x4503 waited=1 result=0x10004003") != std::string::npos);
    assert(e_sr.find("sender=") == std::string::npos);

    std::string e_comp = find_ev("io.RgfxAccelerator.263");
    assert(e_comp.find("thread=RgfxCompletion") != std::string::npos);
    assert(e_comp.find("wakes_in=10 wakes_out=11 result=0") != std::string::npos);

    std::string e_rw = find_ev("futex=0x1000");
    assert(e_rw.find("futex_result=0 grant_tid=1002") != std::string::npos);

    assert(find_ev("psynch_mutexwait").find("futex_result=0 possible_waker_tid=1005") != std::string::npos);

    std::string e_cv = find_ev("futex=0x2000");
    assert(e_cv.find("futex_result=0 possible_waker_tid=1005") != std::string::npos);

    std::string e_ul = find_ev("futex=0x3000");
    assert(e_ul.find("futex_result=0 waker=unknown") != std::string::npos);
    assert(e_ul.find("possible_waker_tid=") == std::string::npos);

    std::string e_to = find_ev("futex=0x5000");
    assert(e_to.find("futex_result=-" + std::to_string(ETIMEDOUT)) != std::string::npos);
    assert(e_to.find("waker") == std::string::npos);

    std::string e_fork = find_ev("thread=fork-io");
    assert(e_fork.find("Preferences[207] tid=2002") != std::string::npos);

    std::string e_tail = find_ev("io.RgfxAccelerator.5");
    assert(e_tail.find("start_ns=2990000000 end_ns=3010000000") != std::string::npos);
  });

  // Ring wraparound, 200-line cap, longest-kept + end_ns ordering, and custom process filter.
  run_isolated([&]() {
    assert(init("CustomApp"));
    submit = [](Call call, uint64_t end, uint64_t elapsed) { record(0, 0, "", call, end, elapsed); };
    // Unselected default process is ignored when custom list is given.
    record(39, 1001, "backboardd", {Kind::Bsd, gen::B_read}, 2950 * ms, 5 * ms, "ignored");
    // 600 events on tid=3001 (wraps 512-slot ring); 50 longer events on tid=3002.
    for (uint64_t i = 0; i < 600; ++i)
      record(80, 3001, "CustomApp", {Kind::Bsd, gen::B_read}, 2810 * ms + i * 200000, 1 * ms + i * 1000, "fast-loop");
    for (uint64_t i = 0; i < 50; ++i)
      record(80, 3002, "CustomApp", {Kind::Bsd, gen::B_write}, 2810 * ms + i * 100000, 10 * ms + i * 1000, "slow-loop");
    swap(2900 * ms, 3000 * ms);
    flush(4 * sec);

    bool saw_limit = false;
    std::vector<std::string> evs;
    for (const auto& l : lines) {
      if (l.rfind("sysprof: LIMIT ", 0) == 0) {
        assert(l == "sysprof: LIMIT swap_ns=3000000000 events=562 wrapped=1 busy=0");
        saw_limit = true;
      } else if (l.rfind("sysprof: EVENT ", 0) == 0) {
        evs.push_back(l);
      }
    }
    assert(saw_limit);
    assert(evs.size() == 200);
    // All 50 slow-loop events must survive the 200-line duration cap, and output is sorted by end_ns.
    size_t slow_count = 0;
    uint64_t prev_end = 0;
    for (const auto& e : evs) {
      assert(e.find("backboardd") == std::string::npos);
      if (e.find("thread=slow-loop") != std::string::npos) ++slow_count;
      size_t pos = e.find("end_ns=");
      assert(pos != std::string::npos);
      uint64_t end_ns = std::stoull(e.substr(pos + 7));
      assert(end_ns >= prev_end);
      prev_end = end_ns;
    }
    assert(slow_count == 50);
  });

  // All gaps in a second get events, even though only the longest gets a summary.
  run_isolated([&]() {
    assert(init());
    for (uint64_t i = 0; i < 11; ++i) {
      uint64_t queued = 100 * sec + (100 + i * 80) * ms;
      record(39, 101, "backboardd", {Kind::Bsd, gen::B_read}, queued, ms, "worker");
      swap(queued - 60 * ms, queued);
    }
    flush(101 * sec);
    std::vector<std::string> swaps;
    for (const auto& line : lines) {
      if (!line.starts_with("sysprof: EVENT ")) continue;
      auto stamp = line.substr(0, line.find(" gap_ns="));
      if (swaps.empty() || swaps.back() != stamp) swaps.push_back(stamp);
    }
    assert(swaps.size() == 10);
    assert(swaps.front() == "sysprof: EVENT swap_ns=100100000000");
    assert(swaps.back() == "sysprof: EVENT swap_ns=100820000000");
  });

  // Wildcard "*" process selector.
  run_isolated([&]() {
    assert(init("*"));
    submit = [](Call call, uint64_t end, uint64_t elapsed) { record(0, 0, "", call, end, elapsed); };
    record(91, 4001, "AnyDaemon", {Kind::Bsd, gen::B_read}, 2950 * ms, 2 * ms, "main");
    swap(2900 * ms, 3000 * ms);
    flush(4 * sec);
    bool found = false;
    for (const auto& l : lines)
      if (l.find("sysprof: EVENT ") == 0 && l.find("AnyDaemon[91]") != std::string::npos) found = true;
    assert(found);
  });

  puts("sysproftest: done");
}
