#pragma once
#include <stdint.h>

namespace Bbb {
// Read-only diagnostics in the AM33XX_RT image. Clock calls use KIP as usual.
enum Query { Peaks = 0x22, Gpio_dispatch_ns, Lab_ready, Cpu_lock };
inline uint64_t read(Query query)
{
#if defined(__arm__)
  register unsigned lo asm("r0") = query;
  register unsigned hi asm("r1") = 0;
  asm volatile("mov r5, #1\n\tsvc #0"
               : "+r"(lo), "+r"(hi) : : "r5", "cc", "memory");
  return (uint64_t(hi) << 32) | lo;
#else
  (void)query;
  return 0;
#endif
}
}
