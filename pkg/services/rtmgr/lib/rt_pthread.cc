#include <l4/turingos/rt_pthread.h>
#include <l4/turingos/rt_policy.h>
#include <pthread.h>
#include <atomic>
#include <ctime>

namespace {
using namespace Rt;
struct Binding {
  std::atomic<l4_utcb_t *> thread{nullptr};
  l4_cap_idx_t gate;
  unsigned owned = 0, generation = 0;
};
Binding bindings[8];
// No queueing for Try_lock. Bound the transport even if the private gate
// still exists but the manager no longer dispatches calls.
constexpr Time Probe_us = 5000;
constexpr Time Release_us = 200000;
enum Health { Ready, Owner_dead, Poisoned };
struct Slot {
  std::atomic<pthread_mutex_t *> mutex{nullptr};
  std::atomic<Health> health{Ready};
  bool robust = false;
};
Slot slots[4];
pthread_once_t once = PTHREAD_ONCE_INIT;
pthread_key_t key;
int key_error;

void departing(void *arg)
{
  auto &b = *static_cast<Binding *>(arg);
  // All lock metadata must be visible before the manager wakes a waiter
  // on another CPU. A non-repairable lock fails closed after owner loss.
  for (unsigned i = 0; i < 4; ++i) {
    if (!(b.owned & (1u << i))) continue;
    auto &s = slots[i];
    if (s.health.load() != Poisoned) s.health.store(s.robust ? Owner_dead : Poisoned);
  }
  // Keep destroy() blocked until the old owner is gone from the broker.
  // An unconfirmed release must not let a new mutex reuse a live lock ID.
  if (!Client(b.gate, b.generation).abandon(now_us() + 2000000))
    for (unsigned i = 0; i < 4; ++i)
      if (b.owned & (1u << i))
        __atomic_sub_fetch(&slots[i].mutex.load()->__m_count, 1, __ATOMIC_ACQ_REL);
  b.owned = 0;
  b.thread.store(nullptr);
}

void create_key() { key_error = pthread_key_create(&key, departing); }

Binding *self()
{
  for (auto &b : bindings)
    if (b.thread.load() == l4_utcb()) return &b;
  return nullptr;
}

int slot(pthread_mutex_t *m)
{
  unsigned i = m->__m_reserved;
  return i < 4 && slots[i].mutex.load() == m ? int(i) : -1;
}
}

int Rt::bind_pthread(l4_cap_idx_t gate, unsigned generation)
{
  if (self()) return EALREADY;
  int rc = pthread_once(&once, create_key);
  if (rc || key_error) return rc ? rc : key_error;
  for (auto &b : bindings) {
    l4_utcb_t *empty = nullptr;
    if (b.thread.compare_exchange_strong(empty, l4_utcb())) {
      b.gate = gate;
      b.generation = generation;
      rc = pthread_setspecific(key, &b);
      if (rc) b.thread.store(nullptr);
      return rc;
    }
  }
  return EAGAIN;
}

int Rt::unbind_pthread()
{
  auto b = self();
  if (!b) return ESRCH;
  if (b->owned) return EBUSY;
  int rc = pthread_setspecific(key, nullptr);
  if (rc) return rc;
  b->thread.store(nullptr);
  return 0;
}

int Rt::init_robust(pthread_mutex_t *m)
{
  pthread_mutexattr_t attr;
  int rc = pthread_mutexattr_init(&attr);
  if (rc) return rc;
  rc = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
  if (!rc) rc = pthread_mutex_init(m, &attr);
  pthread_mutexattr_destroy(&attr);
  if (!rc) slots[m->__m_reserved].robust = true;
  return rc;
}

int Rt::consistent(pthread_mutex_t *m)
{
  int id = slot(m);
  if (id < 0 || !slots[id].robust) return EINVAL;
  auto b = self();
  if (!b || !(b->owned & (1u << id))) return EPERM;
  Health expected = Owner_dead;
  return slots[id].health.compare_exchange_strong(expected, Ready) ? 0 : EINVAL;
}

extern "C" {
int __l4_pi_init(pthread_mutex_t *);
int __l4_pi_destroy(pthread_mutex_t *);
int __l4_pi_lock(pthread_mutex_t *, timespec const *, int);
int __l4_pi_unlock(pthread_mutex_t *);

int __l4_pi_init(pthread_mutex_t *m)
{
  for (unsigned i = 0; i < 4; ++i) {
    pthread_mutex_t *empty = nullptr;
    if (slots[i].mutex.compare_exchange_strong(empty, m)) {
      slots[i].health.store(Ready);
      slots[i].robust = false;
      m->__m_reserved = i;
      return 0;
    }
  }
  return EAGAIN;
}

int __l4_pi_destroy(pthread_mutex_t *m)
{
  int id = slot(m);
  if (id < 0) return EINVAL;
  if (__atomic_load_n(&m->__m_count, __ATOMIC_ACQUIRE)) return EBUSY;
  slots[id].mutex.store(nullptr);
  return 0;
}

int __l4_pi_lock(pthread_mutex_t *m, timespec const *absolute, int attempt)
{
  auto b = self();
  int id = slot(m);
  if (id < 0 || !b) return EINVAL;
  if (slots[id].health.load() == Poisoned) return ENOTRECOVERABLE;
  Client client(b->gate, b->generation);
  Time start = now_us(), end = start + (attempt ? Probe_us : 2000000);
  bool expired = false;
  if (absolute) {
    timespec now;
    if (absolute->tv_nsec < 0 || absolute->tv_nsec >= 1000000000
        || clock_gettime(CLOCK_REALTIME, &now)) return EINVAL;
    expired = absolute->tv_sec < now.tv_sec
              || (absolute->tv_sec == now.tv_sec && absolute->tv_nsec <= now.tv_nsec);
    if (expired) {
      // A free mutex may still be acquired immediately. Never enqueue.
      end = start + Probe_us;
    } else {
      Time seconds = Time(absolute->tv_sec) - Time(now.tv_sec);
      if (seconds >= (UINT64_MAX - start) / 1000000 - 1) return EOVERFLOW;
      end = start + seconds * 1000000
            + (absolute->tv_nsec - now.tv_nsec + 1000000999L) / 1000 - 1000000;
    }
  }
  __atomic_add_fetch(&m->__m_count, 1, __ATOMIC_ACQ_REL);
  // Lock handles the free and contended cases atomically. Send and receive
  // share this absolute deadline, including the very first IPC.
  int rc = attempt || expired ? client.try_lock(id, end) : client.lock(id, end);
  if (expired && rc == EBUSY) rc = ETIMEDOUT;
  if (attempt && rc == ETIMEDOUT) rc = EBUSY;
  if (!rc) {
    Health health = slots[id].health.load();
    if (health != Poisoned) {
      b->owned |= 1u << id;
      return health == Owner_dead ? EOWNERDEAD : 0;
    }
    // The previous owner abandoned the data during handoff. If release
    // cannot be confirmed, retain the reference for TLS cleanup and block
    // destruction/reuse of this slot.
    Time release = end;
    if (client.unlock(id, release)) {
      b->owned |= 1u << id;
      return ENOTRECOVERABLE;
    }
    rc = ENOTRECOVERABLE;
  }
  __atomic_sub_fetch(&m->__m_count, 1, __ATOMIC_ACQ_REL);
  return rc;
}

int __l4_pi_unlock(pthread_mutex_t *m)
{
  auto b = self();
  int id = slot(m);
  if (id < 0 || !b) return EINVAL;
  if (!(b->owned & (1u << id))) return EPERM;
  if (slots[id].health.load() == Owner_dead) slots[id].health.store(Poisoned);
  int rc = Client(b->gate, b->generation).unlock(id, now_us() + Release_us);
  if (!rc) {
    b->owned &= ~(1u << id);
    __atomic_sub_fetch(&m->__m_count, 1, __ATOMIC_ACQ_REL);
  }
  return rc;
}
}
