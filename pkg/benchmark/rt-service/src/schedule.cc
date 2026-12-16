#include "schedule.h"
#include "../../bench_runtime.h"
#include <l4/turingos/rt_policy.h>
#include <atomic>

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
  auto start = Bench::now_ns();
  auto target = start / 1000 + 250;
  auto wake = Bench::sleep_until_us(target);
  if (wake < target * 1000) Bench::fail("early wake");
  printf("RT_SCHED PASS cpu=1 fifo=%u rr=%u timer_late_ns=%llu\n",
         fifo, rr, wake - target * 1000);
}
