#include "../server/policy.h"
#include "../../../turingos-interfaces/include/rt_resource.h"
#include <cassert>

using namespace Rt;

static Policy group()
{
  Policy p;
  for (unsigned i = 0; i < Clients; ++i) {
    auto &a = p.actor[i];
    a.active = true;
    a.base = 10 + i * 10;
    a.server = i ? i - 1 : None;
    a.locks = 1;
  }
  p.recompute(0);
  return p;
}

static void chain()
{
  auto p = group();
  assert(!p.next_event(10));
  assert(p.begin(0, 1, 20) == EPERM);
  assert(p.lock(0, 1, 1, 20) == EPERM);
  assert(p.lock(0, 0, 1, 1) == ETIMEDOUT);
  assert(p.lock(0, 0, 1, 20) == 0);
  assert(p.lock(0, 0, 1, 20) == EDEADLK);
  assert(p.lock(1, 0, 1, 20) == EINPROGRESS);
  assert(p.finish(1) == EBUSY);
  for (unsigned i = 2; i < Clients; ++i) assert(p.begin(i, 1, 15) == 0);
  p.actor[0].server = 7;
  assert(p.begin(0, 1, 20) == EDEADLK);
  assert(p.next_event(10) == 15);
  p.recompute(2);
  for (auto &a : p.actor) assert(a.effective == 80);
  assert(p.finish(7) == 0);
  p.recompute(3);
  assert(p.actor[0].effective == 70);
  p.recompute(15);
  assert(p.actor[0].effective == 20);
  p.recompute(20);
  assert(!p.next_event(21));
  assert(p.actor[0].effective == 10 && p.busy(0) && !p.busy(1));
  p.actor[0].active = false;
  assert(p.begin(1, 20, 30) == EAGAIN);
}

static void handoff()
{
  auto p = group();
  p.actor[1].base = 30;
  assert(!p.lock(0, 0, 1, 20));
  assert(p.lock(2, 0, 1, 20) == EINPROGRESS);
  assert(p.lock(1, 0, 2, 20) == EINPROGRESS);
  assert(p.lock(3, 0, 3, 20) == EINPROGRESS);
  assert(p.lock(4, 0, 4, 20) == EINPROGRESS);
  assert(p.lock(5, 0, 5, 6) == EINPROGRESS);
  unsigned calls = 0;
  auto deliver = [&](unsigned id, Time deadline) {
    unsigned order[] = {4, 3, 2, 1};
    assert(calls < 4 && order[calls] == id && deadline == 20);
    ++calls;
    return id != 4; // IPC timed out between selection and delivery
  };
  assert(p.unlock(1, 0, 7, deliver) == EPERM && !calls);
  assert(!p.unlock(0, 0, 7, deliver) && calls == 2);
  assert(p.actor[1].dependency == 3 && p.actor[2].dependency == 3);
  assert(!p.busy(4) && !p.busy(5));
  assert(!p.unlock(3, 0, 8, deliver));
  assert(!p.unlock(2, 0, 9, deliver));
  assert(!p.unlock(1, 0, 10, deliver) && calls == 4);
  for (unsigned i = 0; i < Clients; ++i) assert(!p.busy(i));
}

static void budget()
{
  auto p = group();
  auto &b = p.actor[0].budget;
  b.limit = 10;
  b.period = 100;
  b.start(5, 100);
  assert(p.next_event(6) == 6);
  assert(!p.begin(1, 6, 500));
  assert(b.sample(30, 109) && !b.low);
  assert(b.sample_at(40, false) == 31);
  assert(b.sample(31, 109) && b.sample_at(40, false) == 40);
  assert(b.sample(50, 110) && b.low);
  p.recompute(50);
  assert(p.actor[0].effective == 1);
  assert(p.checkpoint(0, 50, 120) == EBUSY);
  assert(p.checkpoint(2, 50, 120) == EPERM);
  assert(!p.finish(1));
  assert(p.checkpoint(0, 50, 60) == EINPROGRESS && p.busy(0));
  assert(p.next_event(51) == 60);
  assert(p.resume(0, 59) == EINPROGRESS);
  assert(p.resume(0, 60) == ETIMEDOUT && !p.busy(0));
  assert(p.checkpoint(0, 60, 115) == EINPROGRESS);
  assert(p.next_event(61) == 105);
  assert(p.next_event(106) == 105);
  assert(b.sample(80, 120) && b.throttles == 1);
  assert(b.sample(105, 125) && !b.low && b.peak == 25 && b.renewals == 1);
  assert(p.resume(0, 105) == 0 && !p.busy(0));
  assert(p.checkpoint(0, 105, 115) == 0);
  assert(!p.begin(1, 105, 500));
  p.recompute(105);
  assert(p.actor[0].effective == 20);
  assert(b.sample(410, 128) && b.next == 505);
  assert(!b.sample(420, 120));
}

static void kernel_budget()
{
  char gate[16];
  Actor worker;
  assert(worker.configure("first:20:0:8:10000:500000:1:2000:2:400:1", gate, Clients));
  assert(worker.pool == 1 && worker.budget.kernel() && worker.budget.reserve == 400);
  assert(Actor{}.configure("old:20:0:0:0:0", gate, Clients));
  assert(Actor{}.configure("fifo:20:0:0:0:0:0:4294967295:0", gate, Clients));
  assert(!Actor{}.configure("bad:20:0:0:0:0:0:4294967296:0", gate, Clients));
  assert(!Actor{}.configure("bad:20:0:0:0:0:garbage", gate, Clients));
  assert(!Actor{}.configure("bad:20:0:0:5000:50000:0:2000:2", gate, Clients));
  assert(!Actor{}.configure("bad:20:0:0:5000:50000:0:2000:2:-1", gate, Clients));
  assert(!Actor{}.configure("bad:20:0:0:5000:50000:0:2000:2:400:1:", gate, Clients));
  auto p = group();
  auto &b = p.actor[0].budget;
  b.mode = Budget::Kernel;
  assert(!b.valid(2000));
  b.limit = 5000;
  b.period = 50000;
  b.reserve = 5000;
  assert(!b.valid(2000));
  b.reserve = 400;
  assert(b.valid(2000) && !b.valid(25501) && !b.valid(1999));
  b.start(1, 100);
  assert(b.refill && b.quantum_arg(2000) == (0xb7140000u | 4600));
  b.granted(5);
  assert(!b.refill && b.quantum_arg(2000) == 0xb7140000u);
  assert(p.next_event(1000) == 50005 && !b.sample(6, 101));
  assert(!p.begin(1, 10, 500000));
  assert(b.observe(5010, 5000, 4680, 1, 4680, 4680));
  p.recompute(5010);
  assert(p.actor[0].effective == 1 && b.throttles == 1 && b.background == 220);
  assert(!b.refill && b.peak_foreground == 4680);
  assert(!b.observe(5009, 5000, 4680, 1, 4680, 4680));
  assert(!b.observe(5011, 5000, 4680, 1, 4680, 4679));
  assert(b.observe(160000, 60000, 4680, 1, 4680, 4680));
  assert(!b.low && b.refill && b.renewals == 1);
  p.recompute(160000);
  assert(p.actor[0].effective == 20);
  b.granted(160100);
  assert(p.next_event(160101) == 210100 && !b.refill);
  assert(b.observe(160102, 60002, 2, 1, 4680, 4682) && !b.refill);
  assert(b.observe(210101, 70000, 4620, 2, 4680, 9300) && b.refill);
  assert(b.sample_at(210102, false) == UINT64_MAX);
  assert(b.observe(210103, 70000, 4620, 2, 4680, 9300) && !b.low && b.refill);
}

static void messages()
{
  auto p = group();
  p.actor[1].base = 30;
  p.actor[2].base = 15;
  p.actor[7].server = p.actor[6].server = 1;
  p.actor[6].base = 80;
  assert(!p.lock(0, 0, 0, 10));
  assert(p.submit(2, 123, 1, 50) == EINPROGRESS);
  assert(p.listen(1, 10) == EINPROGRESS);
  p.recompute(1);
  assert(p.best_sender(1) == 2);
  p.accept(1, 2);
  assert(p.lock(1, 0, 2, 15, true) == EBUSY);
  assert(p.lock(1, 0, 2, 15) == EINPROGRESS);
  p.recompute(2);
  assert(p.actor[1].effective == 15 && p.actor[0].effective == 15);
  assert(p.submit(7, 124, 3, 12) == EINPROGRESS);
  assert(p.submit(6, 125, 4, 20) == EINPROGRESS);
  p.recompute(4);
  assert(p.best_sender(1) == 7 && p.actor[0].effective == 80);
  p.recompute(12);
  assert(p.best_sender(1) == 6 && p.actor[0].effective == 80);
  p.recompute(20);
  assert(p.actor[1].effective == 15 && p.actor[0].effective == 10);
  unsigned to;
  assert(!p.complete(1, to) && to == 2);
  p.recompute(21);
  assert(p.actor[1].effective == 15); // reply keeps the last message priority
  assert(p.submit(2, 126, 21, 22) == EINPROGRESS);
  p.accept(1, 2);
  p.recompute(22);
  assert(p.actor[1].effective == 30); // revoke on expiry, even before a late reply
  assert(p.submit(2, 127, 22, 30) == EINPROGRESS);
  assert(p.complete(1, to) == ETIMEDOUT);
  assert(p.best_sender(1) == 2 && p.actor[2].payload == 127);
  p.accept(1, 2);
  assert(!p.complete(1, to) && to == 2);
}

static void sporadic()
{
  Budget b;
  b.mode = Budget::Sporadic;
  b.limit = 20;
  b.period = 100;
  b.start(0, 10);
  for (unsigned t = 1; t <= 20; ++t) assert(b.sample(t, 10+t));
  assert(b.low && b.debt == 20 && b.size == Budget::Capacity);
  assert(b.sample(100, 31) && b.low && b.background == 1);
  assert(b.sample(101, 31) && !b.low && b.debt == 19);
  assert(b.sample_at(110, false) == 102);
  assert(!b.sample(100, 31));
  assert(b.sample(102, 33) && b.low && b.debt == 20);
  assert(b.sample(119, 33) && b.debt == 7); // merged credits delayed until 120
  assert(b.sample(120, 33) && b.debt == 2);
  assert(b.sample(202, 33) && !b.debt && !b.size);
  assert(!b.sample(203, 32));
}

static void departure()
{
  auto p = group();
  p.actor[4].server = 0;
  assert(!p.lock(0, 0, 0, 50));
  assert(p.lock(2, 0, 1, 50) == EINPROGRESS);
  assert(p.lock(3, 0, 1, 50) == EINPROGRESS);
  assert(p.submit(1, 11, 1, 20) == EINPROGRESS);
  p.accept(0, 1);
  assert(p.submit(4, 99, 2, 20) == EINPROGRESS);
  unsigned rejected = 0;
  auto fail = [&](unsigned i, int rc) { assert(rc == ECONNRESET); rejected |= 1u << i; };
  auto give = [](unsigned id, Time until) {
    assert(id == 2 && until == 50);
    return true;
  };
  p.abandon(3, 3, give, fail);
  assert(!p.busy(3) && !rejected);
  p.abandon(0, 4, give, fail);
  assert(rejected == ((1u << 1) | (1u << 4)));
  assert(!p.busy(0) && !p.busy(1) && !p.busy(4));
  assert(p.actor[2].effective == 30 && p.busy(2));
  assert(!p.unlock(2, 0, 5, give));
  assert(p.submit(1, 22, 5, 20) == ECONNRESET);
}

static void workers()
{
  auto p = group();
  p.actor[0].pool = p.actor[1].pool = 1;
  for (unsigned i = 2; i <= 6; ++i) p.actor[i].server = 0;
  assert(p.listen(1, 100) == EINPROGRESS);
  assert(p.submit(2, 11, 1, 100) == EINPROGRESS && p.actor[2].dependency == 1);
  p.accept(1, 2);
  assert(p.submit(3, 12, 2, 100) == EINPROGRESS && p.actor[3].dependency == 0);
  p.accept(0, 3);
  assert(p.submit(4, 13, 3, 100) == EINPROGRESS);
  assert(p.submit(5, 14, 4, 100) == EINPROGRESS);
  p.recompute(4);
  assert(p.actor[0].effective == 50 && p.actor[1].effective == 60);
  assert(p.best_sender(0) == 5 && p.best_sender(1) == 5 && p.best_sender(7) == None);
  assert(!p.lock(0, 0, 5, 100));
  assert(p.lock(6, 0, 5, 100) == EINPROGRESS);
  unsigned rejected = 0;
  auto reject = [&](unsigned i, int rc) {
    assert((i == 3 && rc == ECONNRESET) || (i == 6 && rc == ENOTRECOVERABLE));
    rejected |= 1u << i;
  };
  auto give = [](unsigned, Time) { assert(false); return false; };
  p.abandon(0, 6, give, reject, true);
  assert(rejected == ((1u << 3) | (1u << 6)));
  assert(p.actor[4].dependency == 1 && p.actor[4].payload == 13);
  assert(p.actor[1].effective == 60 && p.lock(1, 0, 6, 100) == ENOTRECOVERABLE);
  assert(p.begin(3, 7, 100) == ECONNRESET); // direct IPC cannot be rerouted
  assert(p.submit(3, 15, 7, 100) == EINPROGRESS && p.actor[3].dependency == 1);
  unsigned to;
  assert(!p.complete(1, to) && to == 2);
  p.accept(1, p.best_sender(1));
  p.abandon(5, 8, give, reject, true);
  assert(p.complete(1, to) == ETIMEDOUT && p.best_sender(1) == 4);
  assert(p.actor[1].effective == 50);

  auto nested = group();
  assert(!nested.begin(2, 1, 5));
  nested.recompute(1);
  assert(nested.submit(1, 11, 2, 10) == EINPROGRESS);
  nested.accept(0, 1);
  nested.recompute(2);
  assert(nested.actor[0].effective == 30);
  nested.recompute(5);
  assert(nested.actor[0].effective == 20); // nested transient boost revoked
  nested.recompute(10);
  assert(nested.actor[0].effective == 10);
}

static void resources()
{
  Resource<2> r;
  r.prepare();
  auto read = [] { return 12; };
  auto op = [&](unsigned sender, Io io, unsigned token = 0) {
    return r.dispatch(sender, command(io, token), read);
  };
  int a = op(0, Io::Open), b = op(1, Io::Open);
  assert(a > 0 && b > 0 && a != b);
  assert(op(2, Io::Open) == -EMFILE);
  assert(op(1, Io::Read, a) == -EBADF);
  assert(op(0, Io::Write, a) == -EROFS);
  assert(op(0, Io::Read, a) == 12);
  assert(!op(0, Io::Close, a));
  assert(r.serve(1, command(Io::Open), read, [](int token) {
    assert(token > 0);
    return ETIMEDOUT;
  }) == ETIMEDOUT);
  assert(r.active() == 1 && op(1, Io::Read, b) == 12);
  assert(op(0, Io::Open) > b && op(0, Io::Read, a) == -EBADF);
  assert(r.peak() == 2);
}

int main()
{
  departure();
  workers();
  messages();
  sporadic();
  resources();
  chain();
  handoff();
  budget();
  kernel_budget();
}
