// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstring>

namespace idroid::memobj {

// Mark the backing files in one process's maps. Only EOF makes it safe to use the marks.
template <size_t N, typename Read>
bool mark_mapped_entries(bool (&mapped)[N], Read read) {
  constexpr char prefix[] = "/.ikernel-shm/mem-";
  constexpr size_t overlap = sizeof prefix - 1 + 10;  // file_of prints an int in decimal
  constexpr size_t block = 64 << 10;
  static thread_local char chunk[block + overlap + 1];
  size_t kept = 0;
  for (;;) {
    const auto got = read(chunk + kept, block);
    if (got < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    const size_t n = kept + static_cast<size_t>(got);
    chunk[n] = 0;
    const char* p = chunk;
    while ((p = strstr(p, prefix))) {
      p += sizeof prefix - 1;
      unsigned id;
      const auto result = std::from_chars(p, chunk + n, id);
      if (result.ptr == chunk + n && got) break;  // more digits may follow
      if (result.ec == std::errc{} && id > 0 && id < N) mapped[id] = true;
      p = result.ptr;
    }
    if (!got) return true;
    // A read may split the prefix or the id. Marking a complete name twice is harmless.
    kept = std::min(n, overlap);
    memmove(chunk, chunk + n - kept, kept);
  }
}

namespace detail {

inline bool parse_hex_field(const char*& p, const char* e, uint64_t* out) {
  const char* s = p;
  uint64_t v = 0;
  for (; p < e; ++p) {
    unsigned char c = static_cast<unsigned char>(*p);
    if (c >= '0' && c <= '9') v = (v << 4) | static_cast<uint64_t>(c - '0');
    else if (c >= 'a' && c <= 'f') v = (v << 4) | static_cast<uint64_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v = (v << 4) | static_cast<uint64_t>(c - 'A' + 10);
    else break;
  }
  if (p == s) return false;
  *out = v;
  return true;
}

inline bool parse_dec_field(const char*& p, const char* e, uint64_t* out) {
  const char* s = p;
  uint64_t v = 0;
  for (; p < e; ++p) {
    unsigned char c = static_cast<unsigned char>(*p);
    if (c >= '0' && c <= '9') v = v * 10 + static_cast<uint64_t>(c - '0');
    else break;
  }
  if (p == s) return false;
  *out = v;
  return true;
}

// Parses one `/proc/<pid>/maps` line `[p, e)` for a `/memfd:ikernel-memobj` mapping.
// If `want_ino != 0`, only matches lines whose inode equals `want_ino`.
inline bool parse_arena_maps_line(const char* p, const char* e, uint64_t want_ino,
                                  uint64_t* file_lo_out, uint64_t* file_hi_out) {
  while (e > p && (e[-1] == '\r' || e[-1] == '\n')) --e;
  uint64_t lo = 0, hi = 0, off = 0, ino = 0;
  if (!parse_hex_field(p, e, &lo) || p >= e || *p++ != '-') return false;
  if (!parse_hex_field(p, e, &hi) || p >= e || *p++ != ' ' || hi <= lo) return false;
  // Skip perms ("rw-s ").
  while (p < e && *p != ' ') ++p;
  if (p >= e) return false;
  ++p;
  if (!parse_hex_field(p, e, &off)) return false;
  // Skip dev ("00:01").
  while (p < e && *p == ' ') ++p;
  while (p < e && *p != ' ' && *p != '\t') ++p;
  while (p < e && (*p == ' ' || *p == '\t')) ++p;
  if (!parse_dec_field(p, e, &ino)) return false;
  if (want_ino != 0 && ino != want_ino) return false;
  while (p < e && (*p == ' ' || *p == '\t')) ++p;
  constexpr char kPrefix[] = "/memfd:ikernel-memobj";
  constexpr size_t kPrefixLen = sizeof(kPrefix) - 1;
  if (static_cast<size_t>(e - p) < kPrefixLen || memcmp(p, kPrefix, kPrefixLen) != 0) return false;
  const uint64_t len = hi - lo;
  if (off > UINT64_MAX - len) return false;
  *file_lo_out = off;
  *file_hi_out = off + len;
  return true;
}

}  // namespace detail

// Scans one process's `/proc/<pid>/maps` for both file-backed `/.ikernel-shm/mem-<id>` entries
// and shared-arena `/memfd:ikernel-memobj` mappings, invoking `on_arena(file_lo, file_hi)` for
// each matching arena VMA. Only EOF makes it safe to act on the marks.
template <size_t N, typename Read, typename OnArena>
bool mark_mapped_entries_ex(bool (&mapped)[N], uint64_t arena_ino, Read read, OnArena&& on_arena) {
  constexpr char file_prefix[] = "/.ikernel-shm/mem-";
  constexpr char arena_prefix[] = "/memfd:ikernel-memobj";
  constexpr size_t block = 64 << 10;
  constexpr size_t line_cap = 4160;
  static thread_local char chunk[block + 1];
  static thread_local char line[line_cap];
  size_t carried = 0;

  auto handle_line = [&](const char* p, const char* e) {
    // Fast-path: check for either marker before doing any hex/decimal parsing.
    const size_t n = static_cast<size_t>(e - p);
    if (n >= sizeof(arena_prefix) - 1 &&
        memmem(p, n, arena_prefix, sizeof(arena_prefix) - 1) != nullptr) {
      uint64_t flo = 0, fhi = 0;
      if (detail::parse_arena_maps_line(p, e, arena_ino, &flo, &fhi)) on_arena(flo, fhi);
      return;
    }
    if (n >= sizeof(file_prefix) - 1) {
      const char* m = static_cast<const char*>(memmem(p, n, file_prefix, sizeof(file_prefix) - 1));
      if (m) {
        m += sizeof(file_prefix) - 1;
        unsigned id = 0;
        const auto res = std::from_chars(m, e, id);
        if (res.ec == std::errc{} && id > 0 && id < N) mapped[id] = true;
      }
    }
  };

  for (;;) {
    const auto got = read(chunk, block);
    if (got < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (got == 0) {
      if (carried) handle_line(line, line + carried);
      return true;
    }
    const char* cur = chunk;
    const char* end = chunk + static_cast<size_t>(got);
    if (carried) {
      const char* nl = static_cast<const char*>(memchr(cur, '\n', static_cast<size_t>(end - cur)));
      const size_t piece = nl ? static_cast<size_t>(nl - cur) : static_cast<size_t>(end - cur);
      const size_t room = line_cap - carried;
      const size_t copy = std::min(piece, room);
      if (copy) {
        memcpy(line + carried, cur, copy);
        carried += copy;
      }
      if (!nl) continue;
      handle_line(line, line + carried);
      carried = 0;
      cur = nl + 1;
    }
    while (cur < end) {
      const char* nl = static_cast<const char*>(memchr(cur, '\n', static_cast<size_t>(end - cur)));
      if (!nl) {
        const size_t rem = static_cast<size_t>(end - cur);
        const size_t copy = std::min(rem, line_cap);
        memcpy(line, cur, copy);
        carried = copy;
        break;
      }
      handle_line(cur, nl);
      cur = nl + 1;
    }
  }
}

}  // namespace idroid::memobj
