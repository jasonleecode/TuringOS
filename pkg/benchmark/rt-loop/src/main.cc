// One outstanding request, no queue, retry or allocation in the measured loop.
#include "../../bench_runtime.h"
#include "gpio.h"
#include <l4/re/mem_alloc>
#include <l4/sys/rcv_endpoint.h>
#include <l4/sys/thread.h>
#include <cstring>

namespace {
constexpr unsigned Timer_samples = 50, Gpio_samples = 1000;
constexpr unsigned Request = 1, Response = 2;
constexpr unsigned Payload = 64 / sizeof(l4_umword_t);
using Clock = unsigned long long;

void prepare(unsigned priority)
{
  L4Re::Mem_alloc::Stats stats{};
  if (Bench::online_cpus() != 1 || L4Re::Env::env()->mem_alloc()->info(stats)
      || stats.quota != 2 * 1024 * 1024) Bench::fail("resource domain");
  Bench::schedule(pthread_self(), priority, 0);
  volatile char stack[8192];
  for (unsigned i = 0; i < sizeof stack; i += 1024) stack[i] = 0;
  (void)stack[0];
}

int controller(l4_cap_idx_t gate, unsigned count)
{
  prepare(81);
  auto u = l4_utcb();
  if (l4_error(l4_rcv_ep_bind_thread(gate, pthread_l4_cap(pthread_self()), 4)))
    Bench::fail("controller gate");
  for (unsigned seq = 0; seq <= count; ++seq) {
    l4_umword_t label;
    auto t = l4_timeout_from_us(seq <= 1 ? 15000000 : 2000000);
    auto tag = l4_ipc_wait(u, &label, l4_timeout(t, t));
    if (l4_msgtag_has_error(tag) || tag.label() != Request ||
        tag.words() != Payload || l4_utcb_mr_u(u)->mr[0] != seq)
      Bench::fail("control request");
    // Verify the whole request and return the commanded output state.
    auto mr = l4_utcb_mr_u(u)->mr;
    for (unsigned i = 1; i < Payload; ++i)
      if (mr[i] != (seq ^ i)) Bench::fail("payload");
    mr[1] = seq & 1;
    if (l4_msgtag_has_error(l4_ipc_reply(L4_INVALID_CAP, u,
                             l4_msgtag(Response, 2, 0, 0), L4_IPC_BOTH_TIMEOUT_0)))
      Bench::fail("control reply");
  }
  return 0;
}

bool call(l4_cap_idx_t gate, unsigned seq, Clock deadline_us)
{
  auto u = l4_utcb();
  auto mr = l4_utcb_mr_u(u)->mr;
  for (unsigned i = 0; i < Payload; ++i) mr[i] = seq ^ i;
  auto now = Bench::now_ns() / 1000;
  if (now >= deadline_us) return false;
  auto timeout = l4_timeout(l4_timeout_from_us(deadline_us - now),
                            l4_timeout_abs_u(deadline_us, 0, u));
  auto tag = l4_ipc_call(gate, u, l4_msgtag(Request, Payload, 0, 0), timeout);
  return !l4_msgtag_has_error(tag) && tag.label() == Response && tag.words() == 2
         && mr[0] == seq && mr[1] == (seq & 1) && Bench::now_ns() <= deadline_us * 1000;
}

int run(l4_cap_idx_t gate, bool hardware)
{
  prepare(80);
  Gpio gpio;
  if (!call(gate, 0, Bench::now_ns() / 1000 + 2000000)) Bench::fail("warmup");
  unsigned const period = hardware ? 10000 : 50000;
  unsigned const budget = hardware ? 2000 : 40000;
  unsigned const count = hardware ? Gpio_samples : Timer_samples;
  if (hardware) {
    gpio.open();
    puts("GPIO READY input=12 output=13");
    fflush(stdout);
  }

  unsigned completed = 0, worst_seq = 0;
  Clock worst = 0, total_rpc = 0, start = Bench::now_ns() / 1000;
  l4_kernel_clock_t before = 0, after = 0;
  auto thread = pthread_l4_cap(pthread_self());
  bool stats = !l4_error(l4_thread_stats_time(thread, &before));
  for (unsigned seq = 1; seq <= count; ++seq) {
    Clock release = start + seq * period;
    if (hardware) {
      if (!gpio.receive(seq == 1 ? 10000000 : 100000)) break;
      release = Bench::now_ns() / 1000; // IRQ delivery, not the external edge
    } else Bench::sleep_until_us(release);
    Clock send = Bench::now_ns();
    if (!call(gate, seq, release + budget)) break;
    if (hardware) gpio.set(seq & 1);
    Clock finish = Bench::now_ns();
    total_rpc += finish - send;
    Clock elapsed = finish - release * 1000;
    if (elapsed > worst) { worst = elapsed; worst_seq = seq; }
    if (elapsed > budget * 1000ULL) break;
    ++completed;
  }
  if (hardware) gpio.close(); // force low and release on any failure
  stats = stats && !l4_error(l4_thread_stats_time(thread, &after));
  printf("RT_LOOP %s source=%s samples=%u max_ns=%llu worst=%u rpc_ns=%llu cpu_us=%lld\n",
         completed == count ? "PASS" : "FAIL", hardware ? "irq" : "timer",
         completed, worst, worst_seq, total_rpc, stats ? (long long)(after - before) : -1LL);
  return completed == count ? 0 : 1;
}
}

int main(int argc, char **argv)
{
  auto gate = L4Re::Env::env()->get_cap<void>("control");
  if (argc == 2 && !strcmp(argv[1], "load")) {
    prepare(1);
    Clock until = Bench::now_ns() + 4000000000ULL;
    volatile unsigned value = 1;
    do {
      for (unsigned i = 0; i < 1024; ++i) value = value * 1664525u + 1013904223u;
    } while (Bench::now_ns() < until);
    puts("RT_LOAD DONE");
    return 0;
  }
  if (argc != 2 || !gate.is_valid()) Bench::fail("control configuration");
  if (!strcmp(argv[1], "control")) return controller(gate.cap(), Timer_samples);
  if (!strcmp(argv[1], "gpio-control")) return controller(gate.cap(), Gpio_samples);
  if (!strcmp(argv[1], "timer")) return run(gate.cap(), false);
  if (!strcmp(argv[1], "gpio")) return run(gate.cap(), true);
  Bench::fail("unknown mode");
}
