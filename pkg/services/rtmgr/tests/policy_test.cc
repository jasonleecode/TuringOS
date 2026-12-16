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
  assert(p.submit(2, 127, 22, 30) == EINPROGRESS);
  assert(p.complete(1, to) == ETIMEDOUT);
  assert(p.best_sender(1) == 2 && p.actor[2].payload == 127);
  p.accept(1, 2);
  assert(!p.complete(1, to) && to == 2);
}

static void sporadic()
{
  Budget b;
  b.sporadic = 1;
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
  auto fail = [&](unsigned i) { rejected |= 1u << i; };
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
  messages();
  sporadic();
  resources();
  chain();
  handoff();
  budget();
}
