#pragma once
#include <errno.h>
#include <limits.h>
#include <stdint.h>

// One serial dispatcher owns all state. No allocation or unbounded walk in
// the dependency graph. A client can be blocked on at most one other client.
namespace Rt {
using Time = uint64_t;
constexpr unsigned Clients = 8, Locks = 4, None = Clients;

struct Budget {
  unsigned limit = 0, period = 0;
  Time next = 0, baseline = 0, peak = 0, last = 0;
  Time foreground = 0, background = 0, peak_foreground = 0;
  enum { Fixed, Sporadic, Kernel };
  unsigned throttles = 0, renewals = 0, mode = Fixed, reserve = 0;
  bool refill = false;
  // Charge at observation time. Merging at the later instant can delay
  // replenishment but cannot grant execution credit early.
  struct Credit { Time due = 0, amount = 0; };
  static constexpr unsigned Capacity = 16;
  Credit credits[Capacity]{};
  unsigned head = 0, size = 0;
  Time debt = 0, observed = 0;
  // A separate request ledger reserves service WCET at submission.
  // Grant accounting remains local to the thread which executed the work.
  Time delegated = 0;
  unsigned spent = 0;
  bool fits(Time cost) const
  {
    return !kernel() || (!low && cost + spent + delegated <= limit - reserve);
  }
  void reset_instance()
  {
    Budget clean{};
    clean.limit = limit;
    clean.period = period;
    clean.reserve = reserve;
    clean.mode = mode;
    *this = clean;
  }
  bool low = false, project = true;

  bool kernel() const { return mode == Kernel; }

  bool valid(unsigned quantum) const
  {
    if (limit > period || (!limit != !period)) return false;
    if (kernel())
      return limit && reserve < limit && limit <= 1000000
             && quantum <= 1000000;
    return !reserve && (mode == Fixed || (mode == Sporadic && limit))
           && (quantum >> 24) != 0xb7;
  }

  unsigned grant_us() const { return kernel() && refill ? limit - reserve : 0; }

  void granted(Time now)
  {
    refill = false;
    spent = 0;
    delegated = 0;
    next = now + period;
  }

  void start(Time now, Time consumed)
  {
    refill = kernel();
    observed = now;
    next = now + period;
    baseline = last = consumed;
  }

  // Even a continuously running thread cannot consume the remaining credit
  // before this instant. A preempted thread is charged only for CPU time.
  Time sample_at(Time tick, bool parked) const
  {
    if (kernel() && refill) return UINT64_MAX;
    if (kernel() || parked) return next;
    if (next < tick) tick = next;
    if (!low && project) {
      Time exhausted = observed + (limit - (mode == Sporadic ? debt : foreground));
      if (exhausted < tick) tick = exhausted;
    }
    return tick;
  }

  // The kernel owns depletion. Never issue catch-up grants or award extra
  // credit on a priority change, a wakeup or a status request.
  bool observe(Time now, Time consumed, unsigned used, unsigned stops,
               unsigned high_water, Time total)
  {
    if (!kernel() || consumed < last || now < observed || total < foreground) return false;
    observed = now;
    last = consumed;
    foreground = total;
    peak_foreground = peak = high_water;
    throttles = stops;
    background = consumed - baseline > total ? consumed - baseline - total : 0;
    // A low-priority message may also run at one with credit remaining.
    spent = used;
    low = !refill && used >= limit - reserve;
    if (!refill && now >= next) {
      refill = true;
      low = false;
      ++renewals;
    }
    return true;
  }

  // Budget limits *elevated priority* execution. Account all CPU work,
  // including execution at background priority after exhaustion.
  bool sample(Time now, Time consumed)
  {
    if (kernel() || !limit || consumed < last || now < observed) return false;
    observed = now;
    Time delta = consumed - last;
    // A short remaining credit can expire in wall time before the client
    // even runs. After a zero-charge observation, wait for the regular tick
    // or a checkpoint instead of starving the client with repeated timers.
    project = delta != 0 || low;
    (low ? background : foreground) += delta;
    last = consumed;
    if (foreground > peak_foreground) peak_foreground = foreground;
    Time used = consumed - baseline;
    if (used > peak) peak = used;
    if (mode == Sporadic) {
      while (size && credits[head].due <= now) {
        debt -= credits[head].amount;
        head = (head + 1) % Capacity;
        --size;
      }
      if (!low && delta) {
        if (size < Capacity) {
          credits[(head + size) % Capacity] = {};
          ++size;
        }
        auto &tail = credits[(head + size - 1) % Capacity];
        tail.due = now + period;
        tail.amount += delta;
        debt += delta;
      }
      bool depleted = debt >= limit;
      if (!low && depleted) ++throttles;
      if (low && !depleted) {
        ++renewals;
        foreground = 0;
        baseline = consumed;
      }
      low = depleted;
      next = size ? credits[head].due : now + period;
    } else if (now >= next) {
      next += ((now - next) / period + 1) * period;
      baseline = consumed;
      if (low) ++renewals;
      foreground = 0;
      low = false;
    } else if (!low && foreground >= limit) {
      low = true;
      ++throttles;
    }
    return true;
  }
};

struct Actor {
  unsigned base = 0, effective = 0, server = None, locks = 0;
  unsigned cpu = 0, quantum = 0, pool = 0, migration_mask = 0;
  // One outstanding request per private gate. Keep an expired server slot
  // until its matching reply so late replies cannot hit a newer request.
  enum State { Idle, Queued, Selected } state = Idle;
  unsigned serving = None, message_priority = 0, payload = 0;
  Time listening = 0;
  bool active = false, retired = false;
  bool supervised = false;
  unsigned generation = 0, generation_limit = 0xfff;
  unsigned wcet = 0, blocking = 0, reserved = 0;
  Time service_start = 0, served_us = 0;
  Budget budget{};
  unsigned dependency = None, waiting = Locks;
  Time deadline = 0, order = 0, parked_until = 0, submitted = 0;

  unsigned priority() const
  { return budget.low ? 1 : (message_priority ? message_priority : base); }

  // Parse complete fields only. A truncated budget declaration must not
  // silently fall back to the shorter, unbudgeted admission format.
  bool configure(char const *s, char (&gate)[16], unsigned count)
  {
    unsigned n = 0;
    while (*s && *s != ':') {
      if (n >= sizeof(gate) - 1) return false;
      gate[n++] = *s++;
    }
    if (!n) return false;
    gate[n] = 0;
    unsigned target = 0;
    unsigned *fields[] = {&base, &target, &locks, &budget.limit, &budget.period,
                          &cpu, &quantum, &budget.mode, &budget.reserve, &pool, &migration_mask,
                          &wcet, &blocking};
    n = 0;
    for (auto field : fields) {
      if (!*s) break;
      if (*s++ != ':' || *s < '0' || *s > '9') return false;
      unsigned value = 0;
      do {
        unsigned digit = *s++ - '0';
        if (value > (UINT_MAX - digit) / 10) return false;
        value = value * 10 + digit;
      } while (*s >= '0' && *s <= '9');
      *field = value;
      ++n;
    }
    if (*s || (n != 5 && n < 8) || (budget.kernel() && n < 9)) return false;
    if (wcet && (!budget.kernel() || wcet > budget.limit - budget.reserve)) return false;
    if ((blocking && !wcet) || n == 12) return false;
    if (target > count || pool > Clients || !budget.valid(quantum)) return false;
    server = target ? target - 1 : None;
    return true;
  }

  bool may_migrate(unsigned target) const
  { return target < sizeof(migration_mask) * CHAR_BIT && (migration_mask & (1u << target)); }

  int activate(unsigned previous)
  {
    if (active) return EALREADY;
    if (previous) return ESTALE;
    if (supervised) {
      if (generation >= generation_limit) return EOVERFLOW;
      budget.reset_instance();
      service_start = served_us = 0;
      ++generation;
    } else if (retired) return ECONNRESET;
    active = true;
    retired = false;
    return 0;
  }

  void cancel()
  {
    state = Idle;
    dependency = None;
    waiting = Locks;
    deadline = 0;
    reserved = 0;
  }
};

class Policy {
  unsigned owner[Locks];
  bool poisoned[Locks]{};
  Time ticket = 0;

  bool cycle(unsigned id, unsigned target) const
  {
    for (unsigned depth = 0; target != None; ++depth) {
      if (id == target || depth >= Clients) return true;
      target = actor[target].dependency;
    }
    return false;
  }

  bool member(unsigned target, unsigned i) const
  {
    return target == i || (actor[target].pool && actor[target].pool == actor[i].pool);
  }

  // An inherited boost cannot restore a depleted budget, even when the
  // receiver itself is runnable only after an upstream lock is released.
  bool blocked_until_grant(unsigned id, Time until) const
  {
    for (unsigned depth = 0; id != None && depth < Clients; ++depth) {
      auto const &a = actor[id];
      if (a.budget.kernel() && a.budget.low && a.budget.next >= until) return true;
      // The intermediate wait can expire independently of the owner.
      if (a.deadline < until) break;
      id = a.dependency;
    }
    return false;
  }

  // Only brokered messages may move to another worker. Explicit Begin
  // still names the exact receiver of the application's own IPC.
  bool feasible(unsigned from, unsigned target, Time now, Time until, bool reserved) const
  {
    auto const &s = actor[target];
    auto const &payer = actor[from];
    if (!s.wcet) return !reserved || !payer.reserved;
    if (until <= now || (reserved && payer.reserved < s.wcet)) return false;
    if (!reserved && !payer.budget.fits(s.wcet)) return false;
    // Include unfinished service and all requests already ahead. Under
    // overload reject rather than relying on an optimistic replenishment.
    Time demand = s.wcet;
    if (s.serving != None) demand += s.wcet;
    for (unsigned i = 0; i < Clients; ++i)
      if (i != from && actor[i].dependency == target && actor[i].state == Actor::Queued
          && (!reserved || actor[i].order < payer.order))
        demand += s.wcet;
    // Blocking is a bound on total non-executing time from submission,
    // including the queue. Do not charge the same wait again at delivery.
    Time waited = reserved && now > payer.submitted ? now - payer.submitted : 0;
    Time remaining = waited >= s.blocking ? 0 : s.blocking - waited;
    return demand + remaining <= until - now && s.budget.fits(demand);
  }

  int route(unsigned id, unsigned &best, Time until, Time now = 0, bool reserved = false) const
  {
    unsigned target = actor[id].server;
    if (target == None) return EPERM;
    best = None;
    bool unavailable = false, cyclic = false;
    unsigned cost = ~0u;
    for (unsigned i = 0; i < Clients; ++i) {
      if (!member(target, i)) continue;
      auto const &s = actor[i];
      if (!s.active) {
        unavailable |= !s.retired;
        continue;
      }
      if (cycle(id, i)) { cyclic = true; continue; }
      // Do not accept a deadline that already precedes the next grant
      // of a known depleted receiver. A different pool member may qualify.
      if (!feasible(id, i, now, until, reserved) || blocked_until_grant(i, until)) {
        unavailable = true;
        continue;
      }
      unsigned rank = s.listening ? 0 : 1;
      if (s.serving != None || s.dependency != None || s.parked_until) ++rank;
      for (auto const &peer : actor)
        if (peer.state == Actor::Queued && peer.dependency == i) ++rank;
      if (rank < cost) {
        cost = rank;
        best = i;
      }
    }
    if (best != None) return 0;
    return cyclic ? EDEADLK : (unavailable ? EAGAIN : ECONNRESET);
  }

  int wait(unsigned id, unsigned target, unsigned lock, Time now, Time until)
  {
    if (until <= now) return ETIMEDOUT;
    if (lock == Locks && until - now > 2000000) return EINVAL;
    if (actor[id].dependency != None) return EBUSY;
    if (target >= Clients) return EAGAIN;
    if (actor[target].retired) return ECONNRESET;
    if (!actor[target].active) return EAGAIN;
    if (cycle(id, target)) return EDEADLK;
    auto &a = actor[id];
    a.dependency = target;
    a.deadline = until;
    a.waiting = lock;
    a.order = ++ticket;
    return 0;
  }

public:
  Actor actor[Clients]{};
  Policy() { for (auto &id : owner) id = None; }

  // The kernel can demote a running worker between manager calls. Refresh
  // only candidates and the dependencies which can block this submission.
  unsigned admission_budgets(unsigned id, Time until) const
  {
    unsigned target = actor[id].server, mask = 0;
    if (target == None) return 0;
    for (unsigned i = 0; i < Clients; ++i) {
      if (!member(target, i) || !actor[i].active) continue;
      unsigned peer = i;
      for (unsigned depth = 0; peer != None && depth < Clients; ++depth) {
        auto const &a = actor[peer];
        if (a.budget.kernel() && (a.wcet || a.budget.next >= until)) mask |= 1u << peer;
        if (a.deadline < until) break;
        peer = a.dependency;
      }
    }
    return mask;
  }

  // Zero means wait indefinitely for IPC. Only budgeted, active clients
  // require regular sampling. Parked clients cannot consume CPU until reply.
  Time next_event(Time tick) const
  {
    Time next = 0;
    auto consider = [&](Time t) { if (t && t != UINT64_MAX && (!next || t < next)) next = t; };
    for (auto const &a : actor) {
      if (!a.active) continue;
      consider(a.deadline);
      consider(a.listening);
      consider(a.parked_until);
      if (a.budget.limit)
        consider(a.budget.sample_at(tick, a.parked_until != 0));
    }
    return next;
  }

  void recompute(Time now)
  {
    for (auto &a : actor) {
      if (a.dependency != None && now >= a.deadline) a.cancel();
      if (a.listening && now >= a.listening) a.listening = 0;
    }
    for (unsigned i = 0; i < Clients; ++i) {
      auto &a = actor[i];
      // Keep the reply slot occupied for a late reply, but revoke an
      // expired/dead caller's priority as soon as its dependency is gone.
      if (a.serving != None && (actor[a.serving].state != Actor::Selected
          || actor[a.serving].dependency != i))
        a.message_priority = 0;
    }
    for (unsigned i = 0; i < Clients; ++i) {
      auto &a = actor[i];
      // A nested send carries the sender's current message priority. If
      // an outer call expired, its old value must not remain copied into
      // downstream receivers. Follow only live, delivered messages, never
      // temporary boosts from queued callers or lock waiters.
      unsigned source = i;
      for (unsigned depth = 0; depth < Clients; ++depth) {
        unsigned from = actor[source].serving;
        if (from == None || actor[from].state != Actor::Selected
            || actor[from].dependency != source) break;
        source = from;
        if (actor[source].budget.low) break;
      }
      if (source != i) a.message_priority = actor[source].priority();
      a.effective = a.priority();
    }
    // Always rebuild from the base. This also revokes transitive boosts on
    // timeout, unlock and reply. An exhausted actor cannot borrow a boost.
    for (unsigned pass = 1; pass < Clients; ++pass) {
      bool changed = false;
      for (auto const &a : actor) {
        if (a.dependency == None) continue;
        auto &owner = actor[a.dependency];
        if (!owner.budget.low && owner.effective < a.effective) {
          owner.effective = a.effective;
          changed = true;
        }
      }
      if (!changed) break;
    }
  }

  bool busy(unsigned id) const
  {
    if (actor[id].serving != None || actor[id].listening) return true;
    if (actor[id].dependency != None || actor[id].parked_until) return true;
    for (auto slot : owner) if (slot == id) return true;
    for (auto const &a : actor) if (a.dependency == id) return true;
    return false;
  }

  int checkpoint(unsigned id, Time now, Time until)
  {
    auto &a = actor[id];
    if (!a.budget.limit) return EPERM;
    if (busy(id)) return EBUSY;
    if (now >= until) return ETIMEDOUT;
    if (!a.budget.low) return 0;
    a.parked_until = until;
    return EINPROGRESS;
  }

  int resume(unsigned id, Time now)
  {
    auto &a = actor[id];
    bool expired = now >= a.parked_until;
    if (!expired && a.budget.low) return EINPROGRESS;
    a.parked_until = 0;
    return expired ? ETIMEDOUT : 0;
  }

  int begin(unsigned id, Time now, Time until)
  {
    if (actor[id].server == None) return EPERM;
    return wait(id, actor[id].server, Locks, now, until);
  }

  int submit(unsigned id, unsigned data, Time now, Time until)
  {
    if (until <= now) return ETIMEDOUT;
    unsigned target;
    int rc = route(id, target, until, now);
    if (rc) return rc;
    rc = wait(id, target, Locks, now, until);
    if (rc) return rc;
    actor[id].reserved = actor[target].wcet;
    if (actor[id].budget.kernel()) actor[id].budget.delegated += actor[id].reserved;
    actor[id].state = Actor::Queued;
    actor[id].submitted = now;
    actor[id].payload = data;
    return EINPROGRESS;
  }

  int listen(unsigned id, Time until)
  {
    if (actor[id].serving != None || actor[id].dependency != None) return EBUSY;
    actor[id].listening = until;
    return EINPROGRESS;
  }

  unsigned best_sender(unsigned server, Time now = 0) const
  {
    unsigned best = None;
    for (unsigned i = 0; i < Clients; ++i) {
      auto const &a = actor[i];
      if (a.state != Actor::Queued || !member(a.server, server) || cycle(i, server)) continue;
      if (!feasible(i, server, now, a.deadline, true) || blocked_until_grant(server, a.deadline)) continue;
      if (best == None || a.effective > actor[best].effective
          || (a.effective == actor[best].effective && a.order < actor[best].order))
        best = i;
    }
    return best;
  }

  void accept(unsigned server, unsigned id)
  {
    auto &s = actor[server];
    s.listening = 0;
    s.serving = id;
    s.service_start = s.budget.foreground;
    // Temporary donations propagate through the graph and can be revoked
    // independently of the priority carried by this message.
    s.message_priority = actor[id].priority();
    actor[id].dependency = server;
    actor[id].state = Actor::Selected;
  }

  int complete(unsigned server, unsigned &id)
  {
    auto &s = actor[server];
    if (s.serving == None) return EINVAL;
    id = s.serving;
    s.serving = None;
    if (actor[id].state != Actor::Selected || actor[id].dependency != server)
      return ETIMEDOUT;
    auto &client = actor[id];
    if (client.reserved && s.budget.foreground >= s.service_start) {
      Time cost = s.budget.foreground - s.service_start;
      client.served_us += cost;
      if (client.budget.kernel() && cost > client.reserved)
        client.budget.delegated += cost - client.reserved;
    }
    client.cancel();
    return 0;
  }

  int finish(unsigned id)
  {
    if (actor[id].waiting != Locks) return EBUSY;
    actor[id].cancel();
    return 0;
  }

  int lock(unsigned id, unsigned m, Time now, Time until, bool attempt = false)
  {
    if (m >= Locks || !(actor[id].locks & (1u << m))) return EPERM;
    if (poisoned[m]) return ENOTRECOVERABLE;
    if (until <= now) return ETIMEDOUT;
    if (actor[id].dependency != None) return EBUSY;
    if (owner[m] == None) {
      owner[m] = id;
      return 0;
    }
    if (attempt) return EBUSY;
    int rc = wait(id, owner[m], m, now, until);
    return rc ? rc : EINPROGRESS;
  }

  // Transfer only after the pending IPC has actually accepted the reply.
  // If its receiver already timed out, try the next eligible waiter.
  template<class Deliver>
  int unlock(unsigned id, unsigned m, Time now, Deliver deliver)
  {
    if (m >= Locks || owner[m] != id) return EPERM;
    for (unsigned i = 0; i < Clients; ++i) {
      recompute(now);
      unsigned best = None;
      for (unsigned j = 0; j < Clients; ++j) {
        auto const &a = actor[j];
        if (a.waiting != m) continue;
        if (best == None || a.effective > actor[best].effective
            || (a.effective == actor[best].effective && a.order < actor[best].order))
          best = j;
      }
      if (best == None) break;
      Time deadline = actor[best].deadline;
      actor[best].cancel();
      if (!deliver(best, deadline)) continue;
      owner[m] = best;
      for (auto &a : actor)
        if (a.waiting == m) a.dependency = best;
      return 0;
    }
    owner[m] = None;
    return 0;
  }

  // The single dispatcher processes no further commands between the
  // acknowledgment and the handoff. Losing the acknowledgment must leave
  // the caller as owner, otherwise its TLS cleanup could poison a new owner.
  template<class Ack, class Deliver>
  void release(unsigned id, unsigned m, Time now, Ack ack, Deliver deliver)
  {
    if (m >= Locks || owner[m] != id) { ack(EPERM); return; }
    if (ack(0)) unlock(id, m, now, deliver);
  }

  // A departing server must never leave a queued sender or a lock owner
  // behind. The pthread backend publishes recovery state before this call.
  template<class Deliver, class Reject>
  void abandon(unsigned id, Time now, Deliver deliver, Reject reject, bool lost = false)
  {
    auto &a = actor[id];
    a.cancel();
    a.listening = a.parked_until = 0;
    a.serving = None;
    a.message_priority = 0;
    a.active = false;
    a.retired = true;
    for (unsigned i = 0; i < Clients; ++i) {
      auto &peer = actor[i];
      if (peer.dependency != id || peer.waiting != Locks) continue;
      unsigned target;
      if (peer.state == Actor::Queued && peer.deadline > now && !route(i, target, peer.deadline, now, true)) {
        peer.dependency = target;
        continue;
      }
      bool pending = peer.state != Actor::Idle;
      peer.cancel();
      if (pending) reject(i, ECONNRESET);
    }
    for (unsigned m = 0; m < Locks; ++m) {
      if (owner[m] != id) continue;
      if (!lost) {
        unlock(id, m, now, deliver);
        continue;
      }
      // No TLS destructor published the health of the protected data.
      // Never hand an unverified critical section to another thread.
      owner[m] = None;
      poisoned[m] = true;
      for (unsigned i = 0; i < Clients; ++i)
        if (actor[i].waiting == m) {
          actor[i].cancel();
          reject(i, ENOTRECOVERABLE);
        }
    }
    recompute(now);
  }
};
}
