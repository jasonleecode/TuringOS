// One outstanding request, no queue, retry or allocation in the measured loop.
#include "../../bench_runtime.h"
#include "gpio.h"
#include "board.h"
#include <l4/re/mem_alloc>
#include <l4/re/rm>
#include <l4/sys/rcv_endpoint.h>
#include <l4/sys/thread.h>
#include <l4/turingos/rt_status.h>
#include <l4/turingos/rt_policy.h>
#include <l4/turingos/rt_resource.h>
#include <l4/turingos/rt_sensor.h>
#include <cstring>
#ifdef TURINGOS_TEST_RECOVERY
#include "observe.h"
#endif

namespace {
constexpr unsigned Timer_samples = 50, Gpio_samples = 1000;
constexpr unsigned Request = 1, Response = 2;
constexpr unsigned Payload = 64 / sizeof(l4_umword_t);
using Clock = unsigned long long;

// A missing or expired sensor sample suppresses this cycle's output. Only
// the next release may reopen a stale handle. Never replay a failed request.
class Sensor {
  Rt::Client client{L4Re::Env::env()->get_cap<void>("rt_sensor").cap()};
  unsigned token = 0;
  Clock unavailable_since = 0;
  bool reconnect = false;

  void stale(int rc, Rt_status::Sample &s)
  {
    if (rc != ESTALE) return;
    if (token) ++s.stale_handles;
    token = 0;
    reconnect = true;
  }

  unsigned read(Clock until, Rt_status::Sample &s)
  {
    if (reconnect) {
      int rc = client.rejoin(pthread_l4_cap(pthread_self()), until);
      if (!rc) {
        reconnect = false;
        printf("RT_MANAGER input epoch=%u\n", client.instance() >> 10);
      }
      return 0;
    }
    unsigned value = 0;
    if (!token) {
      int rc = client.send(Rt::command(Rt::Io::Open), value, until);
      if (rc) { stale(rc, s); return 0; }
      if (!value || value > 0xffffff || !(value >> 12)) return 0;
      token = value;
    }
    int rc = client.send(Rt::command(Rt::Io::Read, token), value, until);
    if (rc) {
      stale(rc, s);
#ifdef TURINGOS_TEST_RECOVERY
      if (rc == ETIMEDOUT || rc == ECONNRESET)
        printf("RT_READ_LOST instance=%u rc=%d at_us=%llu\n", token >> 12, rc,
               (unsigned long long)Rt::now_us());
#endif
      return 0;
    }
    if (int(value) == -EBADF) {
      token = 0;
      ++s.stale_handles;
      return 0;
    }
    return value;
  }

public:
  void join()
  {
    if (client.join(pthread_l4_cap(pthread_self()), Rt::now_us() + 2000000))
      Bench::fail("sensor admission");
  }

  unsigned sample(Clock release, Rt_status::Sample &s)
  {
    Clock start = Rt::now_us();
    Clock until = release + Rt::Sensor::Deadline_us;
    unsigned data = start < until ? read(until, s) : 0;
    auto finish = Rt::now_us();
    if (finish - start > s.device_max_us) s.device_max_us = finish - start;
    if (!Rt::Sensor::valid(data) || finish >= until) {
      ++s.unavailable;
      if (!unavailable_since) unavailable_since = start;
      return 0;
    }
    ++s.device_reads;
    if (s.instance && s.instance != (token >> 12) && unavailable_since) {
      Clock elapsed = finish - unavailable_since;
      s.recovery_us = elapsed > UINT32_MAX ? UINT32_MAX : elapsed;
#ifdef TURINGOS_TEST_RECOVERY
      printf("RT_RESUME instance=%u stale=%u gap_us=%u at_us=%llu\n",
             token >> 12, s.stale_handles, s.recovery_us, finish);
#endif
    }
    unavailable_since = 0;
    s.instance = token >> 12;
    s.device_priority = Rt::Sensor::priority(data);
    return Rt::Sensor::value(data);
  }
};

unsigned prepare(unsigned priority, bool check_isolation = false)
{
  auto env = L4Re::Env::env();
  L4Re::Mem_alloc::Stats stats{};
  auto allowed = Bench::online_cpus();
  if (!allowed || (allowed & (allowed - 1)) || env->mem_alloc()->info(stats)
      || stats.quota != 2 * 1024 * 1024) Bench::fail("resource domain");
  unsigned const cpu = __builtin_ctzl(allowed);
  if (check_isolation) {
    auto outside = l4_sched_param(priority);
    outside.affinity = l4_sched_cpu_set(cpu ^ 1u, 0, 1);
    if (cpu > 1 || l4_error(env->scheduler()->run_thread(env->main_thread(), outside)) != -L4_EINVAL
        || env->get_cap<void>("netd").is_valid() || env->get_cap<void>("ext4").is_valid()
        || env->get_cap<void>("spawnd").is_valid() || env->get_cap<void>("vbus").is_valid())
      Bench::fail("control isolation");
  }
  Bench::schedule(pthread_self(), priority, cpu);
  volatile char stack[8192];
  for (unsigned i = 0; i < sizeof stack; i += 1024) stack[i] = 0;
  (void)stack[0];
  return cpu;
}

// A zero count selects continuous operation on the configured CPU.
int controller(l4_cap_idx_t gate, unsigned count)
{
#ifdef TURINGOS_TEST_RECOVERY
  Recovery::origin(__builtin_frame_address(0));
#endif
  auto cpu = prepare(81, count == 0);
  auto self = pthread_l4_cap(pthread_self());
  auto u = l4_utcb();
  if (l4_error(l4_rcv_ep_bind_thread(gate, pthread_l4_cap(pthread_self()), 4)))
    Bench::fail("controller gate");
#ifdef TURINGOS_BBB
  unsigned initial = 0;
#endif
  for (unsigned seq = 0; ; ++seq) {
    // Dedicated, trusted controller. Arm before blocking, once per
    // request. No scheduling RPC is needed between delivery and reply.
    if ((!count || count == Gpio_samples) && Rt::schedule_v1(self, cpu, 45, 2000, 4000, false, 80))
      Bench::fail("controller grant");
    l4_umword_t label;
    auto t = l4_timeout_from_us(seq <= 1 ? 15000000 : 2000000);
    auto tag = l4_ipc_wait(u, &label, l4_timeout(t, t));
    if (l4_msgtag_has_error(tag) || label != 4 || tag.label() != Request ||
        tag.words() != Payload || l4_utcb_mr_u(u)->mr[0] != seq)
      Bench::fail("control request");
    // Verify the whole request and return the commanded output state.
    auto mr = l4_utcb_mr_u(u)->mr;
    unsigned sample = count ? 1 : mr[1];
    if (!count && sample && (sample < 2450 || sample > 2550)) Bench::fail("sensor payload");
    for (unsigned i = count ? 1 : 2; i < Payload; ++i)
      if (mr[i] != (seq ^ i)) Bench::fail("payload");
    if ((!count || count == Gpio_samples) && !seq) {
      Rt::Kernel_budget k{};
      if (!k.capture(self) || k.priority != 80 || k.grant != 4000)
        Bench::fail("native priority inheritance", k.priority);
      printf("RT_NATIVE receiver=45 inherited=%u grant=%u\n", k.priority, k.grant);
      mr[0] = seq;
    }
    mr[1] = sample ? seq & 1 : 0;
    if (l4_msgtag_has_error(l4_ipc_reply(L4_INVALID_CAP, u,
                             l4_msgtag(Response, 2, 0, 0), L4_IPC_BOTH_TIMEOUT_0)))
      Bench::fail("control reply");
#ifdef TURINGOS_TEST_RECOVERY
    if (!count && !seq) Recovery::stack("control", "startup");
    if (!count) Recovery::observe("control", 85, 115);
#endif
#ifdef TURINGOS_BBB
    if (count == Gpio_samples && !seq) initial = Board::faults();
#endif
    if (count && seq == count) break;
  }
#ifdef TURINGOS_BBB
  if (count == Gpio_samples) {
    if (Board::faults() != initial) Bench::fail("controller pager");
    puts("BBB_CONTROLLER faults=0");
  }
#endif
  return 0;
}

bool call(l4_cap_idx_t gate, unsigned seq, Clock deadline_us, unsigned sample = ~0u)
{
  auto u = l4_utcb();
  auto mr = l4_utcb_mr_u(u)->mr;
  for (unsigned i = 0; i < Payload; ++i) mr[i] = seq ^ i;
  if (sample != ~0u) mr[1] = sample;
  auto now = Bench::now_ns() / 1000;
  if (now >= deadline_us) return false;
  auto timeout = l4_timeout(l4_timeout_from_us(deadline_us - now),
                            l4_timeout_abs_u(deadline_us, 0, u));
  auto tag = l4_ipc_call(gate, u, l4_msgtag(Request, Payload, 0, 0), timeout);
  return !l4_msgtag_has_error(tag) && tag.label() == Response && tag.words() == 2
         && mr[0] == seq && mr[1] == (sample ? seq & 1 : 0)
         && Bench::now_ns() <= deadline_us * 1000;
}

Rt_status::Page *status_page()
{
  auto env = L4Re::Env::env();
  auto ds = env->get_cap<L4Re::Dataspace>("rt_status");
  using F = L4Re::Rm::F;
  Rt_status::Page *page = nullptr;
  if (!ds.is_valid() || env->rm()->attach(&page, L4_PAGESIZE,
      F::Search_addr | F::RW | F::Eager_map, L4::Ipc::make_cap_rw(ds)))
    Bench::fail("map status page");
  return page;
}

int run(l4_cap_idx_t gate, bool hardware, Rt_status::Page *page = nullptr)
{
#ifdef TURINGOS_TEST_RECOVERY
  Recovery::origin(__builtin_frame_address(0));
#endif
#ifndef TURINGOS_BBB
  if (hardware) Bench::fail("BBB GPIO requires the AM335x image");
#endif
  unsigned const cpu = prepare(80, page != nullptr);
  Gpio gpio;
  Board::Run board;
  Sensor sensor;
  Rt_status::Sample status{};
  Rt_status::Control control;
  status.cpu = cpu;
  auto publish = [&] {
    status.updated_ns = Bench::now_ns();
    page->publish(status);
  };
  if (page) {
    publish();
    sensor.join();
  }
  if (!call(gate, 0, Bench::now_ns() / 1000 + 2000000, page ? 0u : ~0u))
    Bench::fail("warmup");
  unsigned const period = hardware ? 10000 : Rt_status::Period_us;
  unsigned const budget = hardware ? 2000 : Rt_status::Deadline_us;
  unsigned const count = hardware ? Gpio_samples : Timer_samples;
  if (hardware) {
    // Touch each sample page before the steady-state fault baseline.
    for (auto &sample : Board::samples)
      *static_cast<volatile unsigned *>(&sample.delivery) = 0;
    board.health = L4Re::Env::env()->get_cap<void>("health");
    Board::budget_probe(cpu);
    if (!board.report(0)) Bench::fail("BBB lab startup");
    gpio.open();
    printf("BBB_RUN %llu\n", Bench::now_ns());
    puts("GPIO READY input=12 output=13");
    fflush(stdout);
  }

  unsigned completed = 0, worst_seq = 0;
  Clock worst = 0, total_rpc = 0;
  l4_kernel_clock_t before = 0, after = 0;
  auto thread = pthread_l4_cap(pthread_self());
  bool stats = !l4_error(l4_thread_stats_time(thread, &before));
  if (page) {
    status.phase = Rt_status::Phase::Wait_device;
    publish();
    Clock until = Rt::now_us() + Rt_status::Control::Startup_us;
    // The warm-up exchange has confirmed the controller. Probe the device
    // separately so boot latency cannot hide missed samples in normal operation.
    for (;;) {
      auto now = Rt::now_us();
      if (now >= until) {
        status.stop(Bench::now_ns());
        page->publish(status);
        Bench::fail("device readiness");
      }
      ++status.startup;
      unsigned valid = sensor.sample(now, status);
      status.device_reads = status.unavailable = 0;
      status.device_max_us = 0;
      if (valid) {
        control.last_device = status.instance;
        control.streak = 1;
        status.phase = Rt_status::Phase::Ready;
#ifdef TURINGOS_TEST_RECOVERY
        Recovery::stack("input", "startup");
#endif
        publish();
        break;
      }
      publish();
      Bench::sleep_until_us(now + 20000);
    }
  }
  if (hardware) board.initial = Board::faults();
  Clock release = Bench::now_ns() / 1000;
  for (unsigned seq = 1; page || seq <= count; ++seq) {
    release += period;
    if (hardware) {
      if (Rt::schedule_v1(thread, cpu, 80, 2000, 4000)
          || !gpio.receive(seq == 1 ? 10000000 : 100000)) break;

    } else Bench::sleep_until_us(release);
    Clock send = Bench::now_ns();
    Clock until = release + budget;
    if (hardware) {
      if (!board.deadline.arm(Bbb::read(Bbb::Gpio_dispatch_ns), board.last, send)) break;
      release = board.deadline.dispatch / 1000;
      until = board.deadline.rpc_us();
    }
    unsigned sample = page ? sensor.sample(release, status) : ~0u;
    if (page && !control.enable(status, sample != 0, Bench::now_ns())) {
      ++status.suppressed;
      sample = 0;
      if (status.failed) break;
    }
    if (!call(gate, seq, until, sample)) break;
    Clock reply = hardware ? Bench::now_ns() : 0;
    if (hardware && !board.deadline.commit(Bench::now_ns(), [&] { gpio.set(seq & 1); })) break;
    Clock finish = Bench::now_ns();
    total_rpc += finish - send;
    Clock elapsed = finish - release * 1000;
    if (elapsed > worst) { worst = elapsed; worst_seq = seq; }
    if (elapsed > budget * 1000ULL || (hardware && !board.record(seq, send, reply, finish))) break;
    ++completed;
    if (page) {
      status.completed = completed;
      // call() has checked the controller's actual reply against this state.
      status.temperature_c100 = sample;
      status.sample_valid = sample != 0;
      status.output = sample ? seq & 1 : 0;
      status.last_ns = elapsed;
      status.max_ns = worst;
      status.sum_ns += elapsed;
      status.updated_ns = finish;
      page->publish(status);
#ifdef TURINGOS_TEST_RECOVERY
      Recovery::observe("input", 85, 115);
      if (status.instance >= 1024 && status.sample_valid && status.recovery_us) {
        static unsigned observed;
        if (observed != status.instance) {
          observed = status.instance;
          Recovery::stack("input", status.instance == 1025 ? "exit" : "stall");
          printf("RT_MANAGER resumed instance=%u output=%u seq=%u\n", observed, status.output, seq);
        }
      }
      if (seq == 125)
        printf("RT_RECOVERY samples=%u reads=%u fallback=%u stale=%u instance=%u max_ns=%u\n",
               completed, status.device_reads, status.unavailable, status.stale_handles,
               status.instance, status.max_ns);
#endif
    }
  }
  // The continuous demo exits only on failure. Never replay a late action.
  if (page) {
    status.stop(Bench::now_ns());
    page->publish(status);
    printf("RT_STOP samples=%u missing=%u consecutive=%u age_us=%llu\n", completed,
           status.unavailable, status.consecutive, Bench::now_ns()/1000 - release);
    Bench::fail("control deadline or RPC");
  }
  if (hardware) {
    gpio.close();
    board.finish(completed);
  }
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
  if (!strcmp(argv[1], "control-stream")) return controller(gate.cap(), 0);
  if (!strcmp(argv[1], "timer-stream")) return run(gate.cap(), false, status_page());
  if (!strcmp(argv[1], "gpio-control")) return controller(gate.cap(), Gpio_samples);
  if (!strcmp(argv[1], "timer")) return run(gate.cap(), false);
  if (!strcmp(argv[1], "gpio")) return run(gate.cap(), true);
  Bench::fail("unknown mode");
}
