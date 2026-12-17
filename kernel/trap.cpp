// SPDX-License-Identifier: GPL-3.0-or-later

#include "trap.h"

#include <atomic>
#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "commpage.h"
#include "darwin.h"
#include "gen/trap_names.inc"
#include "log.h"
#include "sysprof.h"
#include "signals.h"
#include "proc.h"
#include "vm.h"

namespace idroid::trap {
namespace {

// The guest's return addresses: lr, then the frame-pointer chain (frames are in guest
// memory, which is this process's memory).
void log_frames(int tid, const ucontext_t* uc) {
  char buf[1024];
  int n = snprintf(buf, sizeof buf, "[%d]   from %#llx lr %#llx", tid, (unsigned long long)uc->uc_mcontext.pc,
                   (unsigned long long)uc->uc_mcontext.regs[30]);
  uint64_t fp = uc->uc_mcontext.regs[29];
  for (int i = 0; i < 24 && !(fp & 7) && vm::range_in_guest(fp, 16); ++i) {
    uint64_t f[2];
    memcpy(f, reinterpret_cast<void*>(fp), 16);
    if (f[1] == 0) break;
    n += snprintf(buf + n, sizeof buf - n, " %#llx", (unsigned long long)(f[1] & 0xffffffffffull));
    if (n >= static_cast<int>(sizeof buf) - 24 || f[0] <= fp) break;
    fp = f[0];
  }
  logf("%s", buf);
}

}  // namespace

const char* bsd_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kBsd / sizeof gen::kBsd[0]) && gen::kBsd[n].name)
    return gen::kBsd[n].name;
  return "?";
}
const char* mach_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kMach / sizeof gen::kMach[0]) && gen::kMach[n].name)
    return gen::kMach[n].name;
  return "?";
}

static void call(ucontext_t* uc) {
  // Probes go in once the program is past its start (dyld maps over the cache's pages).
  probe_tick();
  Ctx c{uc, current_thread()};
  // Looking at the clock costs a third of the shortest traps: each thread does it at its first
  // one and then at every 16th.
  if (c.th && (c.th->traps++ & 15) == 0) commpage::quiescent_tick();
  uint64_t* x = c.x();
  uint64_t num = x[16];
  // The ARM time traps use a 32-bit call number in w16. The guest never sleeps.
  // XNU osfmk/mach/arm/traps.h: MACH_ARM_TRAP_ABSTIME and MACH_ARM_TRAP_CONTTIME.
  constexpr int32_t kArmAbsTime = -3, kArmContTime = -4;
  if (static_cast<int32_t>(num) == kArmAbsTime || static_cast<int32_t>(num) == kArmContTime) {
    sysprof::Scope profile{{sysprof::Kind::Mach, 0u - static_cast<uint32_t>(num)}};
    x[0] = commpage::absolute_time();
    return;
  }
  if (num == 0x80000000ull) {  // platform call
    sysprof::Scope profile{{sysprof::Kind::Platform, static_cast<uint32_t>(x[3])}};
    switch (static_cast<uint32_t>(x[3])) {
      case 2:  // set cthread: the guest's TPIDRRO_EL0, which its code reads from x18
        if (c.th) c.th->tsd = x[0];
        x[18] = x[0];
        break;
      case 3:
        x[0] = c.th ? c.th->tsd : x[18];
        break;
      default:
        ILOG(kMissing, "platform call %llu", (unsigned long long)x[3]);
        break;
    }
    return;
  }
  if (static_cast<int64_t>(num) < 0) {
    int n = static_cast<int>(-static_cast<int64_t>(num));
    uint64_t a[9];
    for (int i = 0; i < 9; ++i) a[i] = x[i];
    ILOG(kEnter, "[%d] > mach %s(%#llx, %#llx, %#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, mach_name(n),
         (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
         (unsigned long long)x[3], (unsigned long long)x[4], (unsigned long long)x[5]);
    if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(c.th ? c.th->host_tid : 0, uc);
    sysprof::Detail detail;
    sysprof::Scope profile{{sysprof::Kind::Mach, static_cast<uint32_t>(n)}};
    if (profile.start &&
        (n == gen::M_mach_msg_trap || n == gen::M_mach_msg_overwrite_trap || n == gen::M_mach_msg2_trap)) {
      detail.message = {};
      profile.call.detail = c.profile = &detail;
    }
    uint64_t kr = mach(c, n, a);
    if (c.profile) detail.message.result = static_cast<uint32_t>(kr);
    ILOG(kTrap, "[%d] mach %s(%#llx, %#llx, %#llx, %#llx) = %#llx", c.th ? c.th->host_tid : 0,
         mach_name(n), (unsigned long long)a[0], (unsigned long long)a[1],
         (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)kr);
    x[0] = kr;
    return;
  }
  int n = static_cast<int>(num);
  const uint64_t orig_x0 = x[0];
  const uint64_t orig_x16 = x[16];
  const uint64_t orig_pstate = uc->uc_mcontext.pstate;
  uint64_t a[9];
  if (n == 0) {
    n = static_cast<int>(x[0]);
    for (int i = 0; i < 8; ++i) a[i] = x[i + 1];
    a[8] = 0;
  } else {
    for (int i = 0; i < 9; ++i) a[i] = x[i];
  }
  ILOG(kEnter, "[%d] > %s(%#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, bsd_name(n),
       (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3]);
  if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(c.th ? c.th->host_tid : 0, uc);
  sysprof::Detail detail;
  sysprof::Scope profile{{sysprof::Kind::Bsd, static_cast<uint32_t>(n)}};
  if (profile.start) {
    detail.futex = {};
    c.profile = &detail;
  }
  if (__builtin_expect(n == gen::B_sigreturn, 0)) {
    int err = 0;
    if (guest_sigreturn(c.th, uc, a[0], static_cast<int>(a[1]), &err)) {
      ILOG(kTrap, "[%d] sigreturn(%#llx, %#llx) -> pc %#llx", c.th ? c.th->host_tid : 0,
           (unsigned long long)a[0], (unsigned long long)a[1],
           (unsigned long long)uc->uc_mcontext.pc);
      return;
    }
    constexpr uint64_t kCarry = 1ull << 29;
    if (err) {
      x[0] = static_cast<uint64_t>(err);
      uc->uc_mcontext.pstate |= kCarry;
    } else {
      x[0] = 0;
      x[1] = 0;
      uc->uc_mcontext.pstate &= ~kCarry;
    }
    return;
  }
  Sys r = bsd(c, n, a);
  profile.call.waited = c.waited;
  if (c.profile && detail.futex.address) profile.call.detail = &detail;
  ILOG(kTrap, "[%d] %s(%#llx, %#llx, %#llx, %#llx) = %s%#llx", c.th ? c.th->host_tid : 0,
       bsd_name(n), (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
       (unsigned long long)a[3], r.err ? "errno " : "",
       (unsigned long long)(r.err ? static_cast<uint64_t>(r.err) : r.v0));
  constexpr uint64_t kCarry = 1ull << 29;
  if (__builtin_expect(r.err != 0, 0)) {
    if (__builtin_expect(r.err == darwin::EINTR_ && c.th != nullptr, 0)) {
      switch (n) {
        case gen::B_read: case gen::B_read_nocancel:
        case gen::B_write: case gen::B_write_nocancel:
        case gen::B_pread: case gen::B_pread_nocancel:
        case gen::B_pwrite: case gen::B_pwrite_nocancel:
        case gen::B_readv: case gen::B_readv_nocancel:
        case gen::B_writev: case gen::B_writev_nocancel:
        case gen::B_wait4: case gen::B_wait4_nocancel:
        case gen::B_accept: case gen::B_accept_nocancel:
        case gen::B_recvfrom: case gen::B_recvfrom_nocancel:
        case gen::B_recvmsg: case gen::B_recvmsg_nocancel:
        case gen::B_sendto: case gen::B_sendto_nocancel:
        case gen::B_sendmsg: case gen::B_sendmsg_nocancel:
        case gen::B_flock:
          c.th->restart_pc = uc->uc_mcontext.pc - 4;
          c.th->restart_x0 = orig_x0;
          c.th->restart_x16 = orig_x16;
          c.th->restart_pstate = orig_pstate;
          c.th->can_restart = 1;
          break;
        default:
          break;
      }
    }
    x[0] = static_cast<uint64_t>(r.err);
    uc->uc_mcontext.pstate |= kCarry;
  } else {
    x[0] = r.v0;
    x[1] = r.v1;
    uc->uc_mcontext.pstate &= ~kCarry;
  }
}

// Every system call of the guest. A thread of a process that ends, by another one's doing, neither
// begins one nor gets back from it.
void dispatch(ucontext_t* uc) {
  proc::stay_if_ending();
  call(uc);
  proc::stay_if_ending();
}

void guest_crashed(int sig) {
  logf("ikernel: guest process ends on signal %d", sig);
  proc::on_exit(proc::linux_signal_to_darwin(sig));
  signal(sig, SIG_DFL);
  raise(sig);  // the parent's wait sees the signal
  _exit(128 + sig);
}

}  // namespace idroid::trap
