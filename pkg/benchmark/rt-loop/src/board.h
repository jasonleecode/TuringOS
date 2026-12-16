#pragma once
#include "../../bench_runtime.h"
#include <l4/turingos/bbb_time.h>
#include <l4/turingos/rt_trace.h>

namespace Board {
inline unsigned faults()
{
  Rt::Trace trace{};
  if (!trace.capture(pthread_l4_cap(pthread_self()))) Bench::fail("BBB pager stats");
  return trace.pager_faults;
}

inline void budget_probe(unsigned cpu)
{
  // Before arming GPIO, exercise an actual CPU-time expiry on this thread.
  auto thread = pthread_l4_cap(pthread_self());
  auto p = l4_sched_param(80, 0xb7140000u | 500);
  p.affinity = l4_sched_cpu_set(cpu, 0, 1);
  if (l4_error(L4Re::Env::env()->scheduler()->run_thread(L4::Cap<L4::Thread>(thread), p)))
    Bench::fail("BBB grant");
  auto start = Bench::now_ns();
  while (Bench::now_ns() - start < 3000000) {}
  Rt::Kernel_budget b{};
  if (!b.capture(thread) || b.grant != 500 || b.priority != 1 || !b.interrupts
      || b.used < b.grant || b.used > 1000) Bench::fail("BBB expiry", b.used);
  Bench::schedule(pthread_self(), 80, cpu);
  printf("BBB_BUDGET grant_us=500 used_us=%u irq=%u\n", b.used, b.interrupts);
}

// Keep every sample in eagerly mapped memory until GPIO is released. Query
// the dispatch timestamp after the pin write so tracing cannot delay the edge.
struct Sample { unsigned delivery, control, output; };
inline Sample samples[1000];

struct Run {
  L4::Cap<void> health;
  uint64_t last = 0;
  unsigned initial = 0;
  bool report(unsigned seq)
  {
    if (!health.is_valid()) return true;
    auto u = l4_utcb();
    auto mr = l4_utcb_mr_u(u)->mr;
    mr[0] = seq;
    auto t = l4_timeout_from_us(seq ? 5000 : 3000000);
    auto tag = l4_ipc_call(health.cap(), u, l4_msgtag(7, 1, 0, 0), l4_timeout(t, t));
    return !l4_msgtag_has_error(tag) && tag.label() == 8 && tag.words() == 1 && mr[0] == seq;
  }
  bool record(unsigned seq, uint64_t wake, uint64_t reply, uint64_t finish)
  {
    auto irq = Bbb::read(Bbb::Gpio_dispatch_ns);
    if (irq <= last || irq > wake || wake > reply || reply > finish
        || finish - irq > 2000000) return false;
    samples[seq-1] = {unsigned(wake-irq), unsigned(reply-wake), unsigned(finish-reply)};
    last = irq;
    return (seq != 1 && seq % 32 && seq != 1000) || report(seq);
  }
  void finish(unsigned count)
  {
    unsigned delta = faults() - initial;
    auto locks = Bbb::read(Bbb::Cpu_lock);
    auto peaks = Bbb::read(Bbb::Peaks);
    printf("BBB_LOCK max_ticks=%u samples=%u\n", unsigned(locks), unsigned(locks >> 32));
    printf("BBB_TIMING masked_ticks=%u late_ticks=%u faults=%u stress=%u\n",
           unsigned(peaks), unsigned(peaks >> 32), delta, unsigned(health.is_valid()));
    if (delta || !unsigned(peaks) || !unsigned(locks) || !(locks >> 32)) Bench::fail("BBB steady state");
    for (unsigned i = 0; i < count; ++i) {
      auto &s = samples[i];
      printf("BBB_EDGE %u %u %u %u\n", i+1, s.delivery, s.control, s.output);
    }
  }
};
}
