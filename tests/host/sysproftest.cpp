// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../kernel/sysprof.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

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
  puts("sysproftest: done");
}
