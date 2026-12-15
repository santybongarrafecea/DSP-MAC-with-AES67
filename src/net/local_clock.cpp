#include "net/local_clock.hpp"

#if defined(__APPLE__)
#include <mach/mach_time.h>
#else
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
#else
int64_t local_now_ns() {
  timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}
#endif

}  // namespace dspaes::net
