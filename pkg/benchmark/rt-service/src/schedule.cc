#include "schedule.h"
#include "../../bench_runtime.h"
#include <l4/turingos/rt_policy.h>
#include <atomic>
#include <l4/turingos/rt_sched.h>
#include <l4/turingos/rt_trace.h>

namespace {
using namespace Rt;
std::atomic<unsigned> last, segments;
struct Job {
  unsigned id, quantum;
  Time release;
};

void *compete(void *arg)
{
  auto const &job = *static_cast<Job *>(arg);
  auto p = l4_sched_param(40, job.quantum);
  p.affinity = l4_sched_cpu_set(1, 0, 1);
  auto thread = L4::Cap<L4::Thread>(pthread_l4_cap(pthread_self()));
  if (l4_error(L4Re::Env::env()->scheduler()->run_thread(thread, p)))
    Bench::fail("policy setup");
  Bench::sleep_until_us(job.release);
  auto until = now_us() + 45000;
  do {
    if (last.exchange(job.id) != job.id) ++segments;
  } while (now_us() < until);
  return nullptr;
}

std::atomic<bool> pi_ready, downstream_ready;
pthread_t downstream;

void *native_downstream(void *)
{
  auto self = pthread_l4_cap(pthread_self());
  if (schedule_v1(self, 1, 15, 2000, 0, false, 75)) Bench::fail("nested configuration");
  downstream_ready = true;
  auto u = l4_utcb();
  l4_umword_t label;
  auto tag = l4_ipc_wait(u, &label, L4_IPC_NEVER);
  Kernel_budget b{};
  if (l4_msgtag_has_error(tag) || !b.capture(self) || b.priority != 70)
    Bench::fail("nested donation", b.priority);
  // The middle thread waits up to 250 ms. The outer caller's 50 ms
  // lease must nevertheless expire while the inner call is still live.
  auto limit = now_us() + 150000;
  while (b.priority == 70 && now_us() < limit)
    if (!b.capture(self)) Bench::fail("nested expiry stats");
  if (b.priority != 15 || l4_msgtag_has_error(l4_ipc_reply(
        L4_INVALID_CAP, u, l4_msgtag(0,0,0,0), L4_IPC_BOTH_TIMEOUT_0)))
    Bench::fail("nested revocation", b.priority);
  return nullptr;
}

void *native_server(void *)
{
  auto self = pthread_l4_cap(pthread_self());
  if (schedule_v1(self, 1, 25, 2000, 0, false, 70)) Bench::fail("native configuration");
  pi_ready = true;
  for (unsigned n = 0; n < 3; ++n) {
    auto u = l4_utcb();
    l4_umword_t label;
    auto tag = l4_ipc_wait(u, &label, L4_IPC_NEVER);
    Kernel_budget b{};
    if (l4_msgtag_has_error(tag) || !b.capture(self) || b.priority != 70)
      Bench::fail("native donation", b.priority);
    if (!n) {
      if (l4_msgtag_has_error(l4_ipc_reply(L4_INVALID_CAP, u, l4_msgtag(0,0,0,0),
                                           L4_IPC_BOTH_TIMEOUT_0))) Bench::fail("native reply");
    } else if (n == 1) {
      auto end = now_us() + 150000;
      while (b.priority == 70 && now_us() < end)
        if (!b.capture(self)) Bench::fail("native expiry stats");
    } else {
      auto t = l4_timeout_abs_u(now_us() + 250000, 0, u);
      if (l4_msgtag_has_error(l4_ipc_call(pthread_l4_cap(downstream), u,
                                         l4_msgtag(7,0,0,0), l4_timeout(t,t))))
        Bench::fail("nested call");
    }
    if (!b.capture(self) || b.priority != 25) Bench::fail("native restore", b.priority);
  }
  return nullptr;
}

void native_test()
{
  downstream = Bench::start(native_downstream, nullptr);
  while (!downstream_ready) Bench::sleep_until_us(now_us() + 2000);
  auto server = Bench::start(native_server, nullptr);
  while (!pi_ready) Bench::sleep_until_us(now_us() + 2000);
  for (unsigned n = 0; n < 3; ++n) {
    auto u = l4_utcb();
    auto t = l4_timeout_abs_u(now_us() + 50000, 0, u);
    auto tag = l4_ipc_call(pthread_l4_cap(server), u, l4_msgtag(7,0,0,0), l4_timeout(t,t));
    if ((!n && l4_msgtag_has_error(tag)) || (n && l4_ipc_error(tag,u) != L4_IPC_RETIMEOUT))
      Bench::fail("native call");
  }
  Bench::join(server);
  Bench::join(downstream);
  puts("RT_NATIVE_NESTED PASS inherited=70 restored=15");
  puts("RT_NATIVE PASS base=25 caller=85 ceiling=70 reply=25 expiry=25");
}

unsigned exercise(unsigned quantum)
{
  last = 0;
  segments = 0;
  auto release = now_us() + 80000;
  Job a{1, quantum, release}, b{2, quantum, release};
  auto first = Bench::start(compete, &a);
  auto second = Bench::start(compete, &b);
  Bench::join(first);
  Bench::join(second);
  return segments.load();
}
}

void test_scheduling()
{
  if (Bench::online_cpus() != 2) Bench::fail("scheduler mask");
  Bench::schedule(pthread_self(), 85, 1);
  Bench::sleep_until_us(now_us() + 900000);
  unsigned fifo = exercise(0xffffffffU);
  unsigned rr = exercise(2000);
  if (fifo != 2 || rr < 4) Bench::fail("peer rotation", fifo * 1000 + rr);
  native_test();
  auto start = Bench::now_ns();
  auto target = start / 1000 + 250;
  auto wake = Bench::sleep_until_us(target);
  if (wake < target * 1000) Bench::fail("early wake");
  printf("RT_SCHED PASS cpu=1 fifo=%u rr=%u timer_late_ns=%llu\n",
         fifo, rr, wake - target * 1000);
}
