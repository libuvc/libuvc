#include <inttypes.h>
#include <stdio.h>
#include "time_mac.h"

int main(void)
{
  // Exercise both timebases independently of the Mac running the test.
  const mach_timebase_info_data_t apple_silicon = {125, 3};
  const mach_timebase_info_data_t intel = {1, 1};
  const uint64_t boundary = UINT64_C(1) << 32;
  const uint64_t ticks[] = {
      0, 23, 24, 999, 1000,
      boundary - 1, boundary, boundary + 1,
      2 * boundary - 1, 2 * boundary, 2 * boundary + 1,
      INT64_MAX, // Multiplying by 125 overflows 64 bits.
  };

  for (size_t i = 0; i < sizeof(ticks) / sizeof(ticks[0]); ++i)
  {
    // At 125/3 ns per tick, exactly 24 ticks make one microsecond.
    if (mach_ticks_to_us(ticks[i], apple_silicon) != ticks[i] / 24 ||
        mach_ticks_to_us(ticks[i], intel) != ticks[i] / 1000)
    {
      fprintf(stderr, "Incorrect conversion at %" PRIu64 " Mach ticks\n", ticks[i]);
      return 1;
    }
  }
  return 0;
}
