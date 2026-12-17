#pragma once
#include <l4/sys/scheduler>
#include <l4/re/env>

namespace Rt {
inline long schedule_v1(l4_cap_idx_t thread, unsigned cpu, unsigned priority,
                        unsigned quantum_us, unsigned grant_us,
                        bool clear = false, unsigned inherit_ceiling = 0)
{
  l4_sched_rt_v1_t p{l4_sched_cpu_set(cpu, 0, 1), -3, sizeof(l4_sched_rt_v1_t),
                     priority, quantum_us, grant_us, clear, inherit_ceiling};
  return l4_error(L4Re::Env::env()->scheduler()->run_rt(L4::Cap<L4::Thread>(thread), p));
}
}
