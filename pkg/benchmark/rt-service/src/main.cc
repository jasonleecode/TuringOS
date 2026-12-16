#include "../../bench_runtime.h"
#include "schedule.h"
#include <l4/turingos/rt_policy.h>
#include <l4/turingos/rt_pthread.h>
#include <l4/turingos/rt_resource.h>
#include <l4/turingos/rt_trace.h>
#include <l4/sys/rcv_endpoint.h>
#include <l4/re/mem_alloc>
#include <atomic>
#include <cstring>

namespace {
using namespace Rt;
pthread_mutex_t lock;
std::atomic<bool> locked{false}, waiting{false};

Time end() { return now_us() + 2000000; }
l4_cap_idx_t self() { return pthread_l4_cap(pthread_self()); }
l4_cap_idx_t gate(char const *name)
{ return L4Re::Env::env()->get_cap<void>(name).cap(); }

void check(int rc, char const *where)
{
  if (rc) Bench::fail(where, rc);
}

Status_info status(Client const &c)
{
  Status_info info{};
  check(c.status(info, end()), "status");
  return info;
}

void capture(Trace &t, unsigned cpu, unsigned priority)
{
  if (!t.capture(self())) Bench::fail("kernel trace");
  unsigned inputs = 0, outputs = 0, calls = 0;
  for (unsigned i = 0; i < t.count; ++i) {
    auto const &e = t.events[i];
    if (e.kind == Trace::In && e.cpu == cpu && e.priority == priority) ++inputs;
    if (e.kind == Trace::Out) ++outputs;
    if (e.kind == Trace::Call) ++calls;
  }
  if (!inputs || !outputs || !calls) Bench::fail("trace events", t.sequence);
}

void report(Trace const &t, unsigned cpu)
{
  printf("RT_TRACE PASS cpu=%u priority=80 records=%u overwritten=%u\n",
         cpu, t.count, t.overwritten_since(0));
}

void prefault()
{
  volatile unsigned char stack[8192];
  for (unsigned i = 0; i < sizeof(stack); i += 1024) stack[i] = 0;
  (void)stack[0];
}

unsigned sample(Time until)
{
  auto u = l4_utcb();
  auto t = l4_timeout_abs_u(until, 2, u);
  auto tag = l4_ipc_call(gate("sample"), u, l4_msgtag(1, 0, 0, 0), l4_timeout(t, t));
  if (l4_msgtag_has_error(tag) || tag.label() != 2 || tag.words() != 1)
    Bench::fail("sample IPC");
  return l4_utcb_mr_u(u)->mr[0];
}

void *owner(void *)
{
  prefault();
  Client c(gate("owner"));
  check(c.join(self(), end()), "owner admission");
  check(bind_pthread(gate("owner")), "owner binding");
  check(pthread_mutex_lock(&lock), "owner lock");
  locked = true;
  Time limit = now_us() + 4000000;
  while (!waiting || status(c).priority != 15) {
    if (now_us() > limit) Bench::fail("low donation");
    Bench::sleep_until_us(now_us() + 500);
  }
  // Let the high client issue its request only once the low client's real
  // pthread lock request has reached the manager and propagated to this CPU.
  check(l4_error(l4_rcv_ep_bind_thread(gate("start"), self(), 4)), "start gate");
  l4_umword_t label;
  auto t = l4_timeout_from_us(3000000);
  auto tag = l4_ipc_wait(l4_utcb(), &label, l4_timeout(t, t));
  if (l4_msgtag_has_error(tag) || label != 4) Bench::fail("start request");
  if (l4_msgtag_has_error(l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(0, 0, 0, 0),
                                       L4_IPC_BOTH_TIMEOUT_0))) Bench::fail("start reply");
  while (status(c).priority != 80) {
    if (now_us() > limit) Bench::fail("busy boost");
    Bench::sleep_until_us(now_us() + 500);
  }
  Trace t0{};
  capture(t0, 0, 80);
  check(pthread_mutex_unlock(&lock), "release");
  if (status(c).priority != 10) Bench::fail("owner priority");
  check(unbind_pthread(), "owner unbind");
  check(c.retire(end()), "owner exit");
  report(t0, 0);
  return nullptr;
}

void device(Client const &c)
{
  prefault();
  L4Re::Mem_alloc::Stats stats{};
  if (L4Re::Env::env()->mem_alloc()->info(stats) || stats.quota != 2 * 1024 * 1024)
    Bench::fail("device memory quota");
  Trace t1{};
  Resource<2> sessions;
  sessions.prepare();
  pthread_mutexattr_t attr;
  check(pthread_mutexattr_init(&attr), "attr");
  check(pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT), "inherit");
  int protocol;
  check(pthread_mutexattr_getprotocol(&attr, &protocol), "protocol");
  if (protocol != PTHREAD_PRIO_INHERIT) Bench::fail("protocol readback");
  check(pthread_mutex_init(&lock, &attr), "mutex init");
  check(pthread_mutexattr_destroy(&attr), "attr release");
  auto thread = Bench::start(owner, nullptr);
  Time limit = end();
  while (!locked) {
    if (now_us() >= limit) Bench::fail("owner startup");
    Bench::sleep_until_us(now_us() + 500);
  }
  check(c.join(self(), end()), "service admission");
  check(bind_pthread(gate("policy")), "service binding");
  unsigned reads = 0, seconds = 0;
  for (unsigned n = 0; n < 6; ++n) {
    Message m{};
    check(c.receive(m, end()), "receive");
    auto before = status(c).priority;
    if (n == 0 && before != 15) Bench::fail("lower server priority", before);
    int value = sessions.dispatch(m.sender, m.data, [&]() {
      if (!reads) {
        if (pthread_mutex_trylock(&lock) != EBUSY) Bench::fail("trylock");
        timespec timeout;
        check(clock_gettime(CLOCK_REALTIME, &timeout), "clock");
        timeout.tv_nsec += 5000000;
        if (timeout.tv_nsec >= 1000000000) {
          timeout.tv_nsec -= 1000000000;
          ++timeout.tv_sec;
        }
        if (pthread_mutex_timedlock(&lock, &timeout) != ETIMEDOUT)
          Bench::fail("timed mutex");
        waiting = true;
      }
      check(pthread_mutex_lock(&lock), "read mutex");
      if (!reads++) {
        if (status(c).priority != 80) Bench::fail("busy service donation");
        capture(t1, 1, 80);
      }
      check(pthread_mutex_unlock(&lock), "unlock");
      // Do not hold the mutex across a device wait. Share one hardware sample
      // across the two sessions so CI can compare both reads against the IRQ.
      if (reads == 1) seconds = sample(m.deadline);
      return int(seconds);
    });
    if (now_us() >= m.deadline) Bench::fail("stale read");
    check(c.reply(unsigned(value), end()), "reply");
  }
  Bench::join(thread);
  report(t1, 1);
  check(pthread_mutex_destroy(&lock), "destroy");
  check(unbind_pthread(), "unbind");
  if (sessions.peak() != 2 || sessions.active() || reads != 2) Bench::fail("session pool");
  puts("RT_DEVICE PASS requests=6 peak=2 active=0 pi=15-80-10 timedout=1");
}

void reader(Client const &c, bool high)
{
  if (high) {
    auto t = l4_timeout_from_us(4000000);
    auto tag = l4_ipc_call(gate("start"), l4_utcb(), l4_msgtag(0, 0, 0, 0), l4_timeout(t, t));
    if (l4_msgtag_has_error(tag)) Bench::fail("start synchronization");
  }
  unsigned token = 0, data = 0;
  auto until = end();
  int rc;
  while ((rc = c.send(command(Io::Open), token, until)) == EAGAIN)
    Bench::sleep_until_us(now_us() + 1000);
  check(rc, "open");
  if (!token || token > 2) Bench::fail("session");
  check(c.send(command(Io::Read, token), data, until), "read");
  if (data >= 86400) Bench::fail("value", data);
  unsigned seconds = data;
  check(c.send(command(Io::Close, token), data, until), "close");
  if (data) Bench::fail("release session");
  printf("RT_READER PASS priority=%u seconds=%u\n", high ? 80u : 15u, seconds);
}

void burn(Client const &c)
{
  auto until = now_us() + 500000;
  while (now_us() < until) {
    check(c.checkpoint(end()), "replenishment");
    auto next = now_us() + 500;
    while (now_us() < next) {}
  }
  auto info = status(c);
  if (!info.throttles || !info.renewals || !info.foreground_peak_us)
    Bench::fail("sporadic accounting");
  printf("RT_SPORADIC PASS throttles=%u renewals=%u foreground_us=%llu background_us=%llu\n",
         info.throttles, info.renewals, (unsigned long long)info.foreground_peak_us,
         (unsigned long long)info.background_us);
}
}

int main(int argc, char **argv)
{
  if (argc != 2) Bench::fail("role");
  auto role = argv[1];
  if (!strcmp(role, "sched")) { test_scheduling(); return 0; }
  Client c(gate("policy"));
  if (!strcmp(role, "device")) device(c);
  else {
    check(c.join(self(), end()), "client admission");
    if (!strcmp(role, "burn")) burn(c);
    else reader(c, !strcmp(role, "high"));
  }
  check(c.retire(end()), "exit");
  return 0;
}
