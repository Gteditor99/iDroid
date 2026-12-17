// SPDX-License-Identifier: GPL-3.0-or-later

// gpu-host's start-up line of what earlier runs left in the library's caches, under `.cache` in
// HOME (reims-vgpu-vulkan's os::user_cache_directory; the app sets HOME to files/gpu): the
// runtime's pipeline cache blobs, `pipelines-<header>` in reims-vgpu-rt (metal2vulkan-runtime's
// cache.rs), which the device's reaper reads at its start, and the pipeline answers' files in
// reims-vgpu-pipeline-answers (reims-vgpu's graphics/answers.rs), whose answers the host hands
// the bundle as `pipeline answers: N from earlier runs`. A boot whose line shows none of either
// after an earlier run compiled pipelines lost them between the runs.
#pragma once
#include <dirent.h>
#include <sys/stat.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

struct CacheFiles {
  uint64_t files = 0, bytes = 0;
};

// The regular files directly in `dir` whose names start with `prefix` ("" for all).
inline CacheFiles cache_files(const std::string& dir, const char* prefix) {
  CacheFiles out;
  DIR* d = opendir(dir.c_str());
  if (!d) return out;
  const size_t n = strlen(prefix);
  while (dirent* e = readdir(d)) {
    if (strncmp(e->d_name, prefix, n) != 0) continue;
    struct stat st;
    if (lstat((dir + "/" + e->d_name).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
    out.files++;
    out.bytes += static_cast<uint64_t>(st.st_size);
  }
  closedir(d);
  return out;
}

// The line's text, for HOME `home` (null where it is not set).
inline std::string cache_census(const char* home) {
  if (!home || !*home) return "caches: none, HOME is not set: nothing is kept past this run";
  const std::string root = std::string(home) + "/.cache";
  const CacheFiles blobs = cache_files(root + "/reims-vgpu-rt", "pipelines-");
  const CacheFiles answers = cache_files(root + "/reims-vgpu-pipeline-answers", "");
  char line[512];
  snprintf(line, sizeof line,
           "caches in %s: pipeline cache blobs %llu (%llu bytes), pipeline answers' files %llu "
           "(%llu bytes)",
           root.c_str(), static_cast<unsigned long long>(blobs.files),
           static_cast<unsigned long long>(blobs.bytes),
           static_cast<unsigned long long>(answers.files),
           static_cast<unsigned long long>(answers.bytes));
  return line;
}
