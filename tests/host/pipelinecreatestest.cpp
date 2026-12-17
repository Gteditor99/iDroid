// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of gpu-host's PipelineCreates: the `calls:` line's part that tells pipeline creates
// answered at once from those the process waited for.
//   scripts/test-host.sh
#include <cstdio>
#include <string>

#include "../../gpu/host/pipeline_creates.hpp"

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

void test_no_creates_no_text() {
  PipelineCreates p;
  check(p.take_text().empty(), "a second with no pipeline create adds nothing to the line");
}

void test_at_once_and_waited() {
  PipelineCreates p;
  p.at_once(/*kept_answer=*/false, /*of_earlier_run=*/false);
  p.at_once(/*kept_answer=*/true, /*of_earlier_run=*/true);
  p.at_once(/*kept_answer=*/true, /*of_earlier_run=*/false);
  p.waited_for(12500, /*asked_at_once=*/false);
  p.waited_for(3000, /*asked_at_once=*/true);
  const std::string text = p.take_text();
  check(text ==
            "; pipeline creates: 3 at once (1 known, 2 kept, 1 of an earlier run), 2 waited 15.5 ms "
            "(longest 12.5, 1 found no slot)",
        "creates answered at once and waited for are told apart");
  check(p.take_text().empty(), "the counts start again after the line takes them");
}

void test_waited_alone() {
  PipelineCreates p;
  p.waited_for(68000, /*asked_at_once=*/false);
  check(p.take_text() ==
            "; pipeline creates: 0 at once (0 known, 0 kept, 0 of an earlier run), 1 waited 68.0 ms "
            "(longest 68.0, 0 found no slot)",
        "a second of waits alone says none was answered at once");
}

}  // namespace

int main() {
  test_no_creates_no_text();
  test_at_once_and_waited();
  test_waited_alone();
  printf("%s\n", failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
