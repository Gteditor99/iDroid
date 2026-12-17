// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of gpu-host's cache census: the start-up line of what earlier runs left in the
// library's caches under HOME.
//   scripts/test-host.sh
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <string>

#include "../../gpu/host/cache_census.hpp"

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

void write(const std::string& path, size_t bytes) {
  FILE* f = fopen(path.c_str(), "wb");
  for (size_t i = 0; i < bytes; i++) fputc('x', f);
  fclose(f);
}

// A new directory in the host's temporary one.
std::string temporary() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  std::string dir = std::string(tmp) + "/cachecensus.XXXXXX";
  return mkdtemp(dir.data()) ? dir : "";
}

void test_no_home() {
  check(cache_census(nullptr) == "caches: none, HOME is not set: nothing is kept past this run",
        "a host with no HOME says nothing is kept");
}

void test_empty_home() {
  const std::string home = temporary();
  if (home.empty()) return check(false, "a temporary HOME");
  check(cache_census(home.c_str()) == "caches in " + home +
                                 "/.cache: pipeline cache blobs 0 (0 bytes), pipeline answers' "
                                 "files 0 (0 bytes)",
        "a first boot's HOME has no caches");
  rmdir(home.c_str());
}

void test_kept_caches() {
  const std::string home = temporary();
  if (home.empty()) return check(false, "a temporary HOME");
  const std::string cache = home + "/.cache", rt = cache + "/reims-vgpu-rt",
                    answers = cache + "/reims-vgpu-pipeline-answers";
  mkdir(cache.c_str(), 0700);
  mkdir(rt.c_str(), 0700);
  mkdir(answers.c_str(), 0700);
  mkdir((rt + "/g1").c_str(), 0700);
  write(rt + "/pipelines-00ab", 100);
  write(rt + "/pipelines-00cd", 20);
  write(rt + "/state", 40);
  write(rt + "/g1/lowered", 7);
  write(answers + "/0123", 300);
  check(cache_census(home.c_str()) == "caches in " + cache +
                                 ": pipeline cache blobs 2 (120 bytes), pipeline answers' files 1 "
                                 "(300 bytes)",
        "an earlier run's blobs and answers are counted, and nothing else of the directories");
  for (const char* f : {"/pipelines-00ab", "/pipelines-00cd", "/state", "/g1/lowered"})
    unlink((rt + f).c_str());
  unlink((answers + "/0123").c_str());
  rmdir((rt + "/g1").c_str());
  rmdir(rt.c_str());
  rmdir(answers.c_str());
  rmdir(cache.c_str());
  rmdir(home.c_str());
}

}  // namespace

int main() {
  test_no_home();
  test_empty_home();
  test_kept_caches();
  printf("%s\n", failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
