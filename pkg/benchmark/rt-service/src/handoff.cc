// Real pthread waits and kernel reply capabilities against rtmgr-stall.
#include "../../bench_runtime.h"
#include <l4/turingos/rt_policy.h>
#include <l4/turingos/rt_pthread.h>
#include <l4/turingos/rt_trace.h>
#include <atomic>
#include <ctime>

namespace {
using namespace Rt;
constexpr unsigned Rounds = 6;
pthread_mutex_t mutex;
std::atomic<unsigned> start_low{0}, start_high{0}, passed{0}, expired{0};
std::atomic<bool> nested{false}, revoked{false};
std::atomic<bool> depleted{false}, checked{false};
Time worst_wait, nested_id, child_id;

Time limit() { return now_us() + 1500000; }

void check(int rc, char const *where)
{ if (rc) Bench::fail(where, rc); }

template<typename Ready>
void wait_for(Ready ready)
{
  Time end = limit();
  while (!ready()) {
    if (now_us() >= end) Bench::fail("handoff synchronization");
    Bench::sleep_until_us(now_us() + 500);
  }
}

Client bind(char const *name)
{
  auto ep = L4Re::Env::env()->get_cap<void>(name).cap();
  Client client(ep);
  check(client.join(pthread_l4_cap(pthread_self()), limit()), "handoff registration");
  check(bind_pthread(ep), "handoff pthread");
  return client;
}

void done(Client const &client)
{
  check(unbind_pthread(), "handoff unbind");
  check(client.retire(limit()), "handoff retirement");
}

unsigned priority(Client const &client)
{
  Status_info info{};
  check(client.status(info, limit()), "handoff status");
  return info.priority;
}

void *urgent_waiter(void *)
{
  Client c = bind("urgent");
  for (unsigned i = 1; i <= Rounds + 1; ++i) {
    wait_for([&] { return start_high.load() == i; });
    timespec until{};
    check(clock_gettime(CLOCK_REALTIME, &until), "handoff clock");
    until.tv_nsec += 50000000;
    until.tv_sec += until.tv_nsec / 1000000000;
    until.tv_nsec %= 1000000000;
    auto start = now_us();
    int rc = pthread_mutex_timedlock(&mutex, &until);
    auto elapsed = now_us() - start;
    if (rc != ETIMEDOUT || elapsed < 48000 || elapsed >= 90000)
      Bench::fail("handoff deadline", elapsed);
    if (elapsed > worst_wait) worst_wait = elapsed;
    // A new IPC from this very thread overlaps the obsolete reply slot.
    if (priority(c) != 75) Bench::fail("stale handoff reply");
    expired = i;
  }
  wait_for([] { return nested.load(); });
  unsigned answer = 0;
  if (c.send(51, answer, now_us() + 60000) != ETIMEDOUT || answer)
    Bench::fail("nested timeout");
  wait_for([] { return revoked.load(); });
  check(c.send(61, answer, limit()), "nested retry");
  if (answer != 63) Bench::fail("stale nested result");
  done(c);
  return nullptr;
}

void *metered_service(void *)
{
  Client c = bind("meter");
  Kernel_budget k{};
  auto thread = pthread_l4_cap(pthread_self());
  auto until = limit();
  // No calls to the manager between registration and the short request.
  do {
    auto next = now_us() + 500;
    while (now_us() < next) {}
    if (!k.capture(thread) || now_us() >= until) Bench::fail("meter depletion");
  } while (k.priority != 1);
  if (k.stops != 1 || k.grants != 1) Bench::fail("meter counters");
  depleted = true;
  wait_for([] { return checked.load(); });
  do {
    Bench::sleep_until_us(now_us() + 1000);
    if (!k.capture(thread) || now_us() >= until) Bench::fail("meter refill");
  } while (k.grants == 1);
  Message m{};
  check(c.receive(m, until), "meter receive");
  if (m.data != 72 || k.grants != 2) Bench::fail("expired request dispatched");
  check(c.reply(73, until), "meter reply");
  done(c);
  return nullptr;
}

void *next_waiter(void *)
{
  Client c = bind("next");
  for (unsigned i = 1; i <= Rounds; ++i) {
    wait_for([&] { return start_low.load() == i; });
    check(pthread_mutex_lock(&mutex), "next handoff");
    if (priority(c) != 35) Bench::fail("expired waiter still donating");
    check(pthread_mutex_unlock(&mutex), "next release");
    passed = i;
  }
  Message m{};
  check(c.receive(m, limit()), "nested receive");
  if (m.data != 52 || m.priority != 75) Bench::fail("nested inheritance");
  child_id = m.request;
  // Keep this inner transaction alive after its caller's caller timed out.
  // The new outer call is allowed to boost a busy service, so gate it
  // separately until the revocation has been observed.
  wait_for([&] { return priority(c) == 10; });
  Kernel_budget k{};
  if (!k.capture(pthread_l4_cap(pthread_self())) || k.priority != 10)
    Bench::fail("nested kernel revocation");
  check(c.reply(53, limit()), "nested inner reply");
  auto worker = Bench::start(metered_service, nullptr);
  wait_for([] { return depleted.load(); });
  unsigned answer = 0;
  Time start = now_us();
  int rc = c.send(71, answer, start + 25000);
  auto elapsed = now_us() - start;
  if (rc != EAGAIN || answer || elapsed >= 25000) Bench::fail("depleted admission", rc);
  checked = true;
  check(c.send(72, answer, limit()), "admit across replenishment");
  if (answer != 73) Bench::fail("meter stale reply");
  Bench::join(worker);
  printf("RT_ADMISSION PASS depleted=1 rejected=1 served=1 reject_us=%llu\n",
         (unsigned long long)elapsed);
  done(c);
  return nullptr;
}
}

void test_handoff()
{
  // Keep this stress sequence outside the budget benchmark's initial burst.
  Bench::sleep_until_us(now_us() + 650000);
  check(init_robust(&mutex), "handoff init");
  Client owner = bind("holder");
  auto low = Bench::start(next_waiter, nullptr);
  auto high = Bench::start(urgent_waiter, nullptr);
  for (unsigned i = 0; i <= Rounds; ++i) {
    check(pthread_mutex_lock(&mutex), "handoff owner");
    if (i) {
      start_low = i;
      wait_for([&] { return priority(owner) == 35; });
    }
    start_high = i + 1;
    wait_for([&] { return priority(owner) == 75; });
    if (!i) {
      // The owner is still alive. A timeout must only withdraw the boost.
      wait_for([] { return expired.load() == 1; });
      if (priority(owner) != 10) Bench::fail("stalled owner donation");
    }
    check(pthread_mutex_unlock(&mutex), "handoff release");
    wait_for([&] { return passed.load() == i && expired.load() == i + 1; });
    if (priority(owner) != 10) Bench::fail("owner priority leak");
  }
  check(pthread_mutex_destroy(&mutex), "handoff references");
  nested = true;
  Message m{};
  check(owner.receive(m, limit()), "outer receive");
  if (m.data != 51 || m.priority != 75) Bench::fail("outer priority");
  nested_id = m.request;
  unsigned answer = 0;
  check(owner.send(52, answer, limit()), "inner send");
  if (answer != 53 || owner.reply(53, limit()) != ETIMEDOUT) Bench::fail("late outer reply");
  Bench::join(low);
  revoked = true;
  check(owner.receive(m, limit()), "fresh receive");
  if (m.data != 61 || m.request <= child_id) Bench::fail("nested request order");
  check(owner.reply(63, limit()), "fresh response");
  Bench::join(high);
  done(owner);
  printf("RT_HANDOFF PASS rounds=%u stalled_owner=1 restored=10 max_us=%llu\n",
         Rounds, (unsigned long long)worst_wait);
  printf("RT_NESTED PASS outer=%llu inner=%llu fresh=%llu revoked=10 late=1\n",
         (unsigned long long)nested_id, (unsigned long long)child_id, (unsigned long long)m.request);
}
