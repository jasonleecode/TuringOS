// Fixed-priority manager for statically admitted, trusted threads.
// Only the manager has a scheduler ceiling above 1 in this group.
#include "policy.h"
#include <l4/turingos/rt_policy.h>
#include <l4/turingos/rt_trace.h>
#include <l4/re/util/cap_alloc>
#include <l4/sys/rcv_endpoint.h>
#include <l4/sys/scheduler>
#include <l4/sys/task>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace {
using namespace Rt;
constexpr unsigned Manager_prio = 100;
constexpr Time Tick_us = 1000;
constexpr Time Health_us = 10000;

[[noreturn]] void fail(char const *reason, long code = 0)
{
  printf("RTMGR FAIL %s error=%ld\n", reason, code);
  fflush(stdout);
  exit(1);
}

Policy policy;
unsigned count, cpu;
L4::Cap<L4::Thread> threads[Clients];
unsigned applied[Clients];
// Keep the exact one-shot kernel reply capability while a lock is pending.
// A thread cap could accidentally deliver an old handoff to a later call.
L4::Reply_cap current, pending[Clients];

long schedule(L4::Cap<L4::Thread> thread, unsigned priority, unsigned where, unsigned quantum = 0)
{
  auto p = l4_sched_param(priority, quantum);
  p.affinity = l4_sched_cpu_set(where, 0, 1);
  return l4_error(L4Re::Env::env()->scheduler()->run_thread(thread, p));
}

bool respond(unsigned id, int rc, bool deferred = false, unsigned data = 0,
             unsigned sender = None, Time until = 0);
bool deliver(unsigned id, Time deadline);

void reject(unsigned id, int error)
{ respond(id, error, true); }

bool lost(unsigned id, Time now)
{
  auto tag = L4Re::Env::env()->task()->cap_valid(threads[id]);
  if (l4_error(tag) < 0) fail("thread capability");
  if (tag.label() > 0) return false;
  pending[id].reset();
  policy.abandon(id, now, deliver, reject, true);
  applied[id] = 0;
  return true;
}

bool consumed(unsigned id, Time &value)
{
  l4_kernel_clock_t us;
  long rc = l4_error(l4_thread_stats_time(threads[id].cap(), &us));
  if (rc && lost(id, now_us())) return false;
  if (rc) fail("accounting", rc);
  value = us;
  return true;
}

bool reschedule(unsigned i, unsigned priority, unsigned quantum = 0)
{
  long rc = schedule(threads[i], priority, policy.actor[i].cpu, quantum);
  if (rc && lost(i, now_us())) return false;
  if (rc) fail("scheduler", rc);
  applied[i] = priority;
  return true;
}

bool apply_priority(unsigned i)
{
  auto &a = policy.actor[i];
  auto &b = a.budget;
  bool grant = b.refill && a.effective > 1;
  if (a.active && (applied[i] != a.effective || grant)) {
    if (!reschedule(i, a.effective, b.quantum_arg(a.quantum))) return false;
    if (grant) b.granted(now_us());
  }
  return true;
}

bool propagate(Time now)
{
  policy.recompute(now);
  for (unsigned i = 0; i < count; ++i) {
    auto &s = policy.actor[i];
    if (!s.listening) continue;
    unsigned from = policy.best_sender(i);
    if (from == None) continue;
    auto &client = policy.actor[from];
    // A receiver on a different core can run as soon as the reply is sent.
    // Apply the message priority before waking it, including downward changes.
    unsigned previous = s.message_priority, target = client.dependency;
    client.dependency = i;
    s.message_priority = client.priority();
    policy.recompute(now);
    if (!apply_priority(i)) return false;
    now = now_us();
    if (now < client.deadline && now < s.listening
        && respond(i, 0, true, client.payload, from, client.deadline))
      policy.accept(i, from);
    else {
      client.dependency = target;
      s.message_priority = previous;
      if (!pending[i]) s.listening = 0;
    }
    policy.recompute(now);
  }
  for (unsigned i = 0; i < count; ++i) {
    auto const &a = policy.actor[i];
    if (!apply_priority(i)) return false;
    if (pending[i] && a.waiting == Locks && !a.listening && a.state == Actor::Idle) {
      int rc = a.parked_until ? policy.resume(i, now) : ETIMEDOUT;
      if (rc != EINPROGRESS) respond(i, rc, true);
    }
  }
  return true;
}

void update(Time now)
{
  // A failed scheduler invocation can retire one more dead thread. Rebuild
  // from the remaining graph before waking any further receivers.
  for (unsigned n = 0; n <= count; ++n) {
    if (propagate(now)) return;
    now = now_us();
  }
  fail("unstable admission");
}

bool respond(unsigned id, int rc, bool deferred, unsigned data, unsigned sender, Time until)
{
  auto u = l4_utcb();
  auto mr = l4_utcb_mr_u(u)->mr;
  auto const &b = policy.actor[id].budget;
  mr[0] = rc;
  mr[1] = applied[id];
  mr[2] = b.throttles;
  mr[3] = b.renewals;
  mr[4] = uint32_t(b.peak);
  mr[5] = uint32_t(b.peak >> 32);
  mr[6] = data;
  mr[7] = sender;
  mr[8] = uint32_t(until);
  mr[9] = uint32_t(until >> 32);
  mr[10] = uint32_t(b.peak_foreground);
  mr[11] = uint32_t(b.peak_foreground >> 32);
  mr[12] = uint32_t(b.background);
  mr[13] = uint32_t(b.background >> 32);
  auto tag = l4_msgtag(Protocol, 14, 0, 0);
  return (deferred ? pending[id] : current).reply(tag, u) == 0;
}

bool deliver(unsigned id, Time deadline)
{
  return now_us() < deadline && respond(id, 0, true);
}

void account(unsigned id, Time now)
{
  auto &b = policy.actor[id].budget;
  Time cpu_time;
  if (b.kernel()) {
    Kernel_budget k{};
    if (!k.capture(threads[id].cap()) || k.grant != b.limit - b.reserve) {
      if (lost(id, now_us())) return;
      fail("kernel budget");
    }
    if (!consumed(id, cpu_time)) return;
    applied[id] = k.priority;
    if (!b.observe(now, cpu_time, k.used, k.stops, k.peak, k.total))
      fail("budget clock regressed");
  } else if (consumed(id, cpu_time) && !b.sample(now, cpu_time))
    fail("CPU clock regressed");
}

void dispatch(unsigned id, l4_msgtag_t tag, L4::Cap<L4::Thread> &incoming)
{
  auto mr = l4_utcb_mr_u(l4_utcb())->mr;
  unsigned op = mr[0], arg = mr[1];
  Time until = uint32_t(mr[2]) | (Time(mr[3]) << 32);
  bool mapped = tag.items() == 1 && tag.words() == 4
                && L4::Ipc::Snd_fpage(mr[4], mr[5]).cap_received();
  auto &a = policy.actor[id];
  Time now = now_us();
  if (a.active && a.budget.limit && (a.budget.kernel() || op == Checkpoint || op == Status))
    account(id, now);
  update(now);
  int rc = 0;
  if (tag.label() != Protocol || tag.words() != 4
      || (op == Register ? !mapped : tag.items() != 0)) rc = EPROTO;
  else if (now >= until) rc = ETIMEDOUT;
  else if (op == Register) {
    if (threads[id].is_valid()) rc = EALREADY;
    else {
      threads[id] = incoming;
      incoming = L4Re::Util::cap_alloc.alloc<L4::Thread>();
      if (!incoming.is_valid()) fail("cap slots");
      a.active = true;
      Time initial;
      if (a.budget.limit) {
        if (consumed(id, initial)) a.budget.start(now, initial);
        else rc = ECONNRESET;
      }
    }
  } else if (!a.active) rc = EPERM;
  else switch (op) {
    case Status: break;
    case Checkpoint: rc = policy.checkpoint(id, now, until); break;
    case Begin: rc = policy.begin(id, now, until); break;
    case Finish: rc = policy.finish(id); break;
    case Submit: rc = policy.submit(id, arg, now, until); break;
    case Listen: rc = policy.listen(id, until); break;
    case Reply: {
      unsigned to;
      rc = policy.complete(id, to);
      if (!rc && !respond(to, 0, true, arg)) rc = ETIMEDOUT;
      break;
    }
    case Try_lock: rc = policy.lock(id, arg, now, until, true); break;
    case Lock: rc = policy.lock(id, arg, now, until); break;
    case Unlock: rc = policy.unlock(id, arg, now, deliver); break;
    case Abandon:
      policy.abandon(id, now, deliver, reject);
      reschedule(id, 1);
      break;
    case Retire:
      if (policy.busy(id)) rc = EBUSY;
      else {
        reschedule(id, 1);
        a.active = false;
        a.retired = true;
      }
      break;
    default: rc = EINVAL; break;
  }
  if (rc == EINPROGRESS) pending[id] = std::move(current);
  update(now_us());
  if (rc == EINPROGRESS) return;
  if (!respond(id, rc) && !rc) {
    // Registration is one-shot. Never leave a new lock or donation behind
    // when the caller timed out before the acknowledgement.
    if (op == Lock || op == Try_lock) policy.unlock(id, arg, now_us(), deliver);
    if (op == Begin) policy.finish(id);
    if (op == Register) {
      reschedule(id, 1);
      a.active = false;
    }
    update(now_us());
  }
}
}

int main(int argc, char **argv)
{
  auto env = L4Re::Env::env();
  auto mask = l4_sched_cpu_set(0, 0, ~0UL);
  if (l4_error(env->scheduler()->info(nullptr, &mask)) || !mask.map) fail("CPU set");
  cpu = __builtin_ctzl(mask.map);
  if (auto rc = schedule(env->main_thread(), Manager_prio, cpu)) fail("manager", rc);
  count = argc - 1;
  if (!count || count > Clients) fail("admission size");
  for (unsigned i = 0; i < count; ++i) {
    // One named gate per thread. Target is a one-based index or 0 for none.
    char gate[16];
    auto &a = policy.actor[i];
    auto &b = a.budget;
    a.cpu = cpu;
    if (!a.configure(argv[i+1], gate, count) || a.cpu >= sizeof(mask.map)*8
        || !(mask.map & (1UL << a.cpu))
        || a.base < 2 || a.base >= Manager_prio || a.server == i
        || a.locks >= (1u << Locks)
        || (b.limit && (b.limit < Tick_us || b.period < 2 * Tick_us))) fail("policy");
    Kernel_budget probe{};
    if (b.kernel() && !probe.capture(env->main_thread().cap()))
      fail("kernel budget unavailable");
    auto ep = env->get_cap<void>(gate);
    if (!ep.is_valid() || l4_error(l4_rcv_ep_bind_thread(ep.cap(), env->main_thread().cap(),
                                                        (i+1) << 2))) fail("gate");
  }
  auto incoming = L4Re::Util::cap_alloc.alloc<L4::Thread>();
  if (!incoming.is_valid()) fail("receive slot");
  Time tick = now_us() + Tick_us;
  Time health = 0;
  auto u = l4_utcb();
  for (;;) {
    auto br = l4_utcb_br_u(u);
    br->bdr = 0;
    br->br[0] = L4::Ipc::Small_buf(incoming).raw();
    br->br[1] = 0;
    l4_umword_t label = 0;
    Time wake = policy.next_event(tick);
    bool monitor = false;
    for (unsigned i = 0; i < count; ++i)
      if (policy.actor[i].active && policy.busy(i)) { monitor = true; break; }
    if (!monitor) health = 0;
    else {
      if (!health) health = now_us() + Health_us;
      if (!wake || health < wake) wake = health;
    }
    auto t = wake ? l4_timeout_abs_u(wake, 2, u) : L4_IPC_TIMEOUT_NEVER;
    if (!current) current = L4Re::Util::reply_cap_alloc.alloc();
    if (!current) fail("reply slots");
    auto tag = l4_ipc(current.get().cap(), u, L4_SYSF_WAIT, 0, l4_msgtag_t{0},
                      &label, l4_timeout(L4_IPC_TIMEOUT_NEVER, t));
    br->br[0] = 0;
    if (!l4_msgtag_has_error(tag)) {
      unsigned port = label >> 2;
      auto old_slot = incoming.cap();
      if (port && port <= count) dispatch(port-1, tag, incoming);
      else current.reset();
      if (tag.items() && incoming.cap() == old_slot)
        env->task()->release_cap(incoming);
    } else if (l4_ipc_error(tag, u) != L4_IPC_RETIMEOUT) fail("IPC wait");

    Time now = now_us();
    bool changed = l4_msgtag_has_error(tag);
    if (health && now >= health) {
      for (unsigned i = 0; i < count; ++i)
        if (policy.actor[i].active && policy.busy(i) && lost(i, now)) changed = true;
      health = 0;
    }
    for (unsigned i = 0; i < count; ++i) {
      auto &a = policy.actor[i];
      if (a.active && a.budget.limit && a.budget.sample_at(tick, a.parked_until != 0) <= now) {
        account(i, now);
        changed = true;
      }
    }
    if (now >= tick) tick += ((now - tick) / Tick_us + 1) * Tick_us;
    if (changed) update(now);
  }
}
