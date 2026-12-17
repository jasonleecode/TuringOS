// Fixed-priority manager for statically admitted, trusted threads.
// Only the manager has a scheduler ceiling above 1 in this group.
#include "policy.h"
#include <l4/turingos/rt_sched.h>
#include <l4/turingos/rt_policy.h>
#include <l4/turingos/rt_trace.h>
#include <l4/re/util/cap_alloc>
#include <l4/sys/rcv_endpoint.h>
#include <l4/sys/scheduler>
#include <l4/sys/task>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <l4/util/util.h>
#include <utility>
#ifdef TURINGOS_TEST_RECOVERY
#include "observe.h"
#endif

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
unsigned count, cpu, epoch;
constexpr unsigned Heartbeat = 2 * Clients + 1;
constexpr unsigned Beat_protocol = 0x528;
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
  auto &a = policy.actor[i];
  long rc = a.budget.kernel() ? schedule_v1(threads[i].cap(), a.cpu, priority, quantum,
                                             priority > 1 ? a.budget.grant_us() : 0)
                              : schedule(threads[i], priority, a.cpu, quantum);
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
    if (!reschedule(i, a.effective, a.quantum)) return false;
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
    unsigned from = policy.best_sender(i, now);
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
  if (sender == None) {
    auto served = policy.actor[id].served_us;
    mr[8] = uint32_t(served);
    mr[9] = uint32_t(served >> 32);
  } else {
    auto const &a = policy.actor[sender];
    Time queued = now_us() - a.submitted;
    mr[14] = uint32_t(a.order);
    mr[15] = uint32_t(a.order >> 32);
    mr[16] = uint32_t(queued);
    mr[17] = uint32_t(queued >> 32);
  }
  auto tag = l4_msgtag(Protocol, sender == None ? 14 : 18, 0, 0);
  return (deferred ? pending[id] : current).reply(tag, u) == 0;
}

bool deliver(unsigned id, Time deadline)
{
#ifdef TURINGOS_TEST_HANDOFF
  // Only the benchmark's separate rtmgr-stall binary contains this code.
  // The high waiter has been selected, but no reply has been committed.
  if (id == 1 && deadline != UINT64_MAX) {
    auto u = l4_utcb();
    auto t = l4_timeout_abs_u(deadline + 40000, 0, u);
    auto tag = l4_ipc_receive(L4_INVALID_CAP, u, l4_timeout(L4_IPC_TIMEOUT_NEVER, t));
    if (l4_ipc_error(tag, u) != L4_IPC_RETIMEOUT || now_us() < deadline)
      fail("handoff timer");
    puts("RT_INJECT handoff");
  }
#endif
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

// Only devmgr owns this gate. It waits for drvd to reap the old process
// before revoking the slot, and requires an acknowledgement before spawn.
void revoke(unsigned id, l4_msgtag_t tag)
{
  auto mr = l4_utcb_mr_u(l4_utcb())->mr;
  auto &a = policy.actor[id];
  if (!a.supervised || tag.label() != Protocol || tag.words() != 4 || tag.items()
      || mr[0] != Revoke) { respond(id, EPERM); return; }
  Time now = now_us();
  if (now >= (uint32_t(mr[2]) | (Time(mr[3]) << 32))) {
    respond(id, ETIMEDOUT);
    return;
  }
  pending[id].reset();
  if (a.active) policy.abandon(id, now, deliver, reject, true);
  if (threads[id].is_valid()) {
    L4Re::Util::cap_alloc.free(threads[id], L4Re::This_task);
#ifdef TURINGOS_TEST_RECOVERY
    auto test = L4Re::Env::env()->task()->cap_valid(threads[id]);
    if (l4_error(test) || test.label() || pending[id] || policy.busy(id))
      fail("stale supervised slot");
    printf("RT_REVOKE PASS instance=%u cap=0 pending=0 at_us=%llu\n",
           a.generation, (unsigned long long)now_us());
#endif
    threads[id] = L4::Cap<L4::Thread>();
  }
  applied[id] = 0;
  update(now_us());
  respond(id, 0);
}

void dispatch(unsigned id, l4_msgtag_t tag, L4::Cap<L4::Thread> &incoming)
{
  auto mr = l4_utcb_mr_u(l4_utcb())->mr;
  unsigned op = mr[0] & 255, generation = mr[0] >> 8, arg = mr[1];
  Time until = uint32_t(mr[2]) | (Time(mr[3]) << 32);
  bool mapped = tag.items() == 1 && tag.words() == 4
                && L4::Ipc::Snd_fpage(mr[4], mr[5]).cap_received();
  auto &a = policy.actor[id];
  Time now = now_us();
  if (a.active && a.budget.limit && (a.budget.kernel() || op == Checkpoint || op == Status))
    account(id, now);
  if (op == Submit && a.active && generation == a.generation && now < until
      && tag.label() == Protocol && tag.words() == 4 && !tag.items()) {
    unsigned mask = policy.admission_budgets(id, until);
    for (unsigned i = 0; i < count; ++i)
      if (i != id && (mask & (1u << i)) && policy.actor[i].active)
        account(i, now_us());
    now = now_us();
  }
  update(now);
  now = now_us();
  int rc = 0;
  if (tag.label() != Protocol || tag.words() != 4
      || (op == Register ? !mapped : tag.items() != 0)) rc = EPROTO;
  else if (now >= until) rc = ETIMEDOUT;
  else if (op == Register) {
    if (threads[id].is_valid()) {
      // A short registration reply may have been lost. Only the identical
      // thread on this private gate may retrieve its current generation.
      auto same = L4Re::Env::env()->task()->cap_equal(threads[id], incoming);
      if (epoch && a.active && !generation && l4_error(same) >= 0 && same.label() == 1) {
        respond(id, 0, false, a.generation);
        return;
      }
      rc = EALREADY;
    }
    else if (!(rc = a.activate(generation))) {
      threads[id] = incoming;
      incoming = L4Re::Util::cap_alloc.alloc<L4::Thread>();
      if (!incoming.is_valid()) fail("cap slots");
      Time initial;
      if (a.budget.limit) {
        if (consumed(id, initial)) a.budget.start(now, initial);
        else rc = ECONNRESET;
      }
    }
  } else if (generation != a.generation) rc = ESTALE;
  else if (!a.active) rc = EPERM;
  else switch (op) {
    case Status: break;
    case Migrate:
      if (!a.may_migrate(arg)) rc = EPERM;
      else if (a.cpu != arg) {
        a.cpu = arg;
        // Use the normal priority update, with zero fresh execution credit.
        applied[id] = 0;
      }
      break;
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
    case Unlock:
      policy.release(id, arg, now, [id](int error) { return respond(id, error); }, deliver);
      update(now_us());
      return;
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
  bool expired = !rc && (op == Lock || op == Try_lock || op == Begin) && now_us() >= until;
  if ((!respond(id, expired ? ETIMEDOUT : rc, false, op == Register ? a.generation : 0)
       || expired) && !rc) {
    // Registration is one-shot. Never leave a new lock or donation behind
    // when the caller timed out before the acknowledgement.
    if (op == Lock || op == Try_lock) policy.unlock(id, arg, now_us(), deliver);
    if (op == Begin) policy.finish(id);
    if (op == Register && !epoch) {
      reschedule(id, 1);
      a.active = false;
      L4Re::Util::cap_alloc.free(threads[id], L4Re::This_task);
      threads[id] = L4::Cap<L4::Thread>();
      applied[id] = 0;
    }
    update(now_us());
  }
}
}

static int watch(unsigned expected)
{
  auto env = L4Re::Env::env();
  auto ep = env->get_cap<void>("alive");
  if (!ep.is_valid() || schedule(env->main_thread(), 101, 1)) return 2;
  unsigned failures = 0;
  for (;;) {
    auto u = l4_utcb();
    auto t = l4_timeout_abs_u(now_us() + 30000, 2, u);
    auto tag = l4_ipc_call(ep.cap(), u, l4_msgtag(Beat_protocol, 0, 0, 0), l4_timeout(t,t));
    if (!l4_msgtag_has_error(tag) && tag.label() == Beat_protocol && tag.words() == 1
        && l4_utcb_mr_u(u)->mr[0] == expected) failures = 0;
    else if (++failures >= 3) return 75;
    l4_sleep(35);
  }
}

int main(int argc, char **argv)
{
  if (argc == 3 && !strcmp(argv[1], "watch")) return watch(atoi(argv[2]));
#ifdef TURINGOS_TEST_RECOVERY
  Recovery::origin(__builtin_frame_address(0));
#endif
  auto env = L4Re::Env::env();
  auto mask = l4_sched_cpu_set(0, 0, ~0UL);
  if (l4_error(env->scheduler()->info(nullptr, &mask)) || !mask.map) fail("CPU set");
  cpu = __builtin_ctzl(mask.map);
  if (auto rc = schedule(env->main_thread(), Manager_prio, cpu)) fail("manager", rc);
  auto alive = env->get_cap<void>("alive");
  if (alive.is_valid()) {
    if (argc < 3 || argv[1][0] != '@' || argv[1][1] < '0' || argv[1][1] > '3'
        || argv[1][2] || l4_error(l4_rcv_ep_bind_thread(alive.cap(), env->main_thread().cap(),
                                                       Heartbeat << 2))) fail("heartbeat");
    epoch = argv[1][1] - '0';
    ++argv;
    --argc;
  }
  count = argc - 1;
  if (!count || count > Clients) fail("admission size");
  for (unsigned i = 0; i < count; ++i) {
    // One named gate per thread. Target is a one-based index or 0 for none.
    char gate[16];
    auto &a = policy.actor[i];
    auto &b = a.budget;
    a.cpu = cpu;
    if (alive.is_valid()) {
      a.generation = epoch << 10;
      a.generation_limit = a.generation + 1023;
    }
    if (!a.configure(argv[i+1], gate, count) || a.cpu >= sizeof(mask.map)*8
        || !(mask.map & (1UL << a.cpu)) || (a.migration_mask & ~mask.map)
        || (a.migration_mask && !a.may_migrate(a.cpu))
        || a.base < 2 || a.base >= Manager_prio || a.server == i
        || a.locks >= (1u << Locks)
        || (b.limit && (b.limit < Tick_us || b.period < 2 * Tick_us))) fail("policy");
    Kernel_budget probe{};
    if (b.kernel() && !probe.capture(env->main_thread().cap()))
      fail("kernel budget unavailable");
    auto ep = env->get_cap<void>(gate);
    if (!ep.is_valid() || l4_error(l4_rcv_ep_bind_thread(ep.cap(), env->main_thread().cap(),
                                                        (i+1) << 2))) fail("gate");
    char name[24];
    snprintf(name, sizeof(name), "reset_%s", gate);
    auto reset = env->get_cap<void>(name);
    if (reset.is_valid()) {
      // Revoke poisons orphaned locks and cancels delivered messages.
      // The new instance starts with an empty request and budget ledger.
      if (l4_error(l4_rcv_ep_bind_thread(reset.cap(), env->main_thread().cap(),
                                        (Clients+i+1) << 2))) fail("supervisor gate");
      a.supervised = true;
    }
  }
  auto incoming = L4Re::Util::cap_alloc.alloc<L4::Thread>();
  if (!incoming.is_valid()) fail("receive slot");
#ifdef TURINGOS_TEST_RECOVERY
  if (!epoch) Recovery::stack("rtmgr", "startup");
#endif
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
      if (port == Heartbeat && tag.label() == Beat_protocol && !tag.words() && !tag.items()) {
        l4_utcb_mr_u(u)->mr[0] = epoch;
        current.reply(l4_msgtag(Beat_protocol, 1, 0, 0), u);
      } else if (port && port <= count) dispatch(port-1, tag, incoming);
      else if (port > Clients && port <= Clients + count) revoke(port-Clients-1, tag);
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
#ifdef TURINGOS_TEST_RECOVERY
    if (policy.actor[0].generation == 3) Recovery::observe("rtmgr", 60, 150);
    // Only the dedicated recovery executable contains these fault points.
    if (alive.is_valid() && policy.actor[0].generation == 3 && policy.actor[1].order > 170) {
      Recovery::stack("rtmgr", "exit");
      printf("RT_MANAGER inject=exit epoch=0\n");
      fflush(stdout);
      return 82;
    }
    if (epoch == 1 && policy.actor[1].order > 15) {
      Recovery::stack("rtmgr", "stall");
      printf("RT_MANAGER inject=stall epoch=1\n");
      fflush(stdout);
      for (;;) l4_sleep(1000);
    }
#endif
  }
}
