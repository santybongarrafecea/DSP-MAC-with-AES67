#include "net/local_clock.hpp"

#include <cerrno>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#else
#include <pthread.h>
#include <sched.h>
#include <time.h>
#endif

namespace dspaes::net {

#if defined(__APPLE__)
__extension__ typedef unsigned __int128 u128;

int64_t mach_to_ns(uint64_t mach) {
  static mach_timebase_info_data_t tb = [] {
    mach_timebase_info_data_t t{};
    mach_timebase_info(&t);
    return t;
  }();
  return static_cast<int64_t>((static_cast<u128>(mach) * tb.numer) / tb.denom);
}

int64_t local_now_ns() { return mach_to_ns(mach_absolute_time()); }

namespace {
uint64_t ns_to_mach(int64_t ns) {
  mach_timebase_info_data_t tb{};
  mach_timebase_info(&tb);
  if (ns < 0) ns = 0;
  return static_cast<uint64_t>((static_cast<u128>(ns) * tb.denom) / tb.numer);
}
}  // namespace

void sleep_until_local_ns(int64_t t) { mach_wait_until(ns_to_mach(t)); }

bool make_current_thread_realtime(int64_t period_ns) {
  thread_time_constraint_policy_data_t p{};
  p.period = static_cast<uint32_t>(ns_to_mach(period_ns));
  p.computation = static_cast<uint32_t>(ns_to_mach(period_ns / 2));
  p.constraint = static_cast<uint32_t>(ns_to_mach(period_ns));
  p.preemptible = 1;
  return thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                           reinterpret_cast<thread_policy_t>(&p),
                           THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
}
#else
int64_t local_now_ns() {
  timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

void sleep_until_local_ns(int64_t t) {
  timespec ts{};
  ts.tv_sec = t / 1000000000LL;
  ts.tv_nsec = t % 1000000000LL;
  while (clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
  }
}

bool make_current_thread_realtime(int64_t /*period_ns*/) {
  sched_param sp{};
  sp.sched_priority = 80;
  return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0;
}
#endif

}  // namespace dspaes::net
