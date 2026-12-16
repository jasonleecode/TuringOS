#pragma once
#include <errno.h>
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
  unsigned throttles = 0, renewals = 0, sporadic = 0;
  // Charge at observation time. Merging at the later instant can delay
  // replenishment but cannot grant execution credit early.
  struct Credit { Time due = 0, amount = 0; };
  static constexpr unsigned Capacity = 16;
  Credit credits[Capacity]{};
  unsigned head = 0, size = 0;
  Time debt = 0, observed = 0;
  bool low = false, project = true;

  void start(Time now, Time consumed)
  {
    observed = now;
    next = now + period;
    baseline = last = consumed;
  }

  // Even a continuously running thread cannot consume the remaining credit
  // before this instant. A preempted thread is charged only for CPU time.
  Time sample_at(Time tick, bool parked) const
  {
    if (parked) return next;
    if (next < tick) tick = next;
    if (!low && project) {
      Time exhausted = observed + (limit - (sporadic ? debt : foreground));
      if (exhausted < tick) tick = exhausted;
    }
    return tick;
  }

  // Budget limits *elevated priority* execution. Account all CPU work,
  // including execution at background priority after exhaustion.
  bool sample(Time now, Time consumed)
  {
    if (!limit || consumed < last || now < observed) return false;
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
    if (sporadic) {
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
  unsigned cpu = 0, quantum = 0;
  // One outstanding request per private gate. Keep an expired server slot
  // until its matching reply so late replies cannot hit a newer request.
  enum State { Idle, Queued, Selected } state = Idle;
  unsigned serving = None, message_priority = 0, payload = 0;
  Time listening = 0;
  bool active = false, retired = false;
  Budget budget{};
  unsigned dependency = None, waiting = Locks;
  Time deadline = 0, order = 0, parked_until = 0;

  void cancel()
  {
    state = Idle;
    dependency = None;
    waiting = Locks;
    deadline = 0;
  }
};

class Policy {
  unsigned owner[Locks];
  Time ticket = 0;

  int wait(unsigned id, unsigned target, unsigned lock, Time now, Time until)
  {
    if (until <= now) return ETIMEDOUT;
    if (lock == Locks && until - now > 2000000) return EINVAL;
    if (actor[id].dependency != None) return EBUSY;
    if (target >= Clients) return EAGAIN;
    if (actor[target].retired) return ECONNRESET;
    if (!actor[target].active) return EAGAIN;
    unsigned n = target;
    for (unsigned depth = 0; n != None; ++depth) {
      if (id == n || depth >= Clients) return EDEADLK;
      n = actor[n].dependency;
    }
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
      a.effective = a.budget.low ? 1 : (a.message_priority ? a.message_priority : a.base);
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
    int rc = begin(id, now, until);
    if (rc) return rc;
    actor[id].state = Actor::Queued;
    actor[id].payload = data;
    return EINPROGRESS;
  }

  int listen(unsigned id, Time until)
  {
    if (actor[id].serving != None || actor[id].dependency != None) return EBUSY;
    actor[id].listening = until;
    return EINPROGRESS;
  }

  unsigned best_sender(unsigned server) const
  {
    unsigned best = None;
    for (unsigned i = 0; i < Clients; ++i) {
      auto const &a = actor[i];
      if (a.state != Actor::Queued || a.dependency != server) continue;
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
    s.message_priority = actor[id].effective;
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
    actor[id].cancel();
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

  // A departing server must never leave a queued sender or a lock owner
  // behind. The pthread backend publishes recovery state before this call.
  template<class Deliver, class Reject>
  void abandon(unsigned id, Time now, Deliver deliver, Reject reject)
  {
    auto &a = actor[id];
    a.cancel();
    a.listening = a.parked_until = 0;
    a.serving = None;
    a.active = false;
    a.retired = true;
    for (unsigned i = 0; i < Clients; ++i) {
      auto &peer = actor[i];
      if (peer.dependency != id || peer.waiting != Locks) continue;
      bool pending = peer.state != Actor::Idle;
      peer.cancel();
      if (pending) reject(i);
    }
    for (unsigned m = 0; m < Locks; ++m)
      if (owner[m] == id) unlock(id, m, now, deliver);
    recompute(now);
  }
};
}
