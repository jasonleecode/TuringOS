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
};
Binding bindings[8];
std::atomic<pthread_mutex_t *> slots[4]{};

Binding *self()
{
  for (auto &b : bindings)
    if (b.thread.load() == l4_utcb()) return &b;
  return nullptr;
}

int slot(pthread_mutex_t *m)
{
  unsigned i = m->__m_reserved;
  return i < 4 && slots[i].load() == m ? int(i) : -1;
}
}

int Rt::bind_pthread(l4_cap_idx_t gate)
{
  if (self()) return EALREADY;
  for (auto &b : bindings) {
    l4_utcb_t *empty = nullptr;
    if (b.thread.compare_exchange_strong(empty, l4_utcb())) {
      b.gate = gate;
      return 0;
    }
  }
  return EAGAIN;
}

int Rt::unbind_pthread()
{
  auto b = self();
  if (!b) return ESRCH;
  b->thread.store(nullptr);
  return 0;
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
    if (slots[i].compare_exchange_strong(empty, m)) {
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
  slots[id].store(nullptr);
  return 0;
}

int __l4_pi_lock(pthread_mutex_t *m, timespec const *absolute, int attempt)
{
  auto b = self();
  int id = slot(m);
  if (id < 0 || !b) return EINVAL;
  Client client(b->gate);
  Time end = UINT64_MAX;
  int rc = 0;
  __atomic_add_fetch(&m->__m_count, 1, __ATOMIC_ACQ_REL);
  if (attempt || absolute) rc = client.try_lock(id, end);
  if (absolute && rc == EBUSY) {
    timespec now;
    auto start = now_us();
    if (absolute->tv_nsec < 0 || absolute->tv_nsec >= 1000000000
        || clock_gettime(CLOCK_REALTIME, &now)) rc = EINVAL;
    else if (absolute->tv_sec < now.tv_sec
             || (absolute->tv_sec == now.tv_sec && absolute->tv_nsec <= now.tv_nsec))
      rc = ETIMEDOUT;
    else {
      Time seconds = Time(absolute->tv_sec) - Time(now.tv_sec);
      if (seconds >= (UINT64_MAX - start) / 1000000 - 1) rc = EOVERFLOW;
      else {
        end = start + seconds * 1000000
              + (absolute->tv_nsec - now.tv_nsec + 1000000999L) / 1000 - 1000000;
        rc = client.lock(id, end);
      }
    }
  } else if (!attempt && !absolute) rc = client.lock(id, end);
  if (rc) __atomic_sub_fetch(&m->__m_count, 1, __ATOMIC_ACQ_REL);
  return rc;
}

int __l4_pi_unlock(pthread_mutex_t *m)
{
  auto b = self();
  int id = slot(m);
  if (id < 0 || !b) return EINVAL;
  int rc = Client(b->gate).unlock(id, UINT64_MAX);
  if (!rc) __atomic_sub_fetch(&m->__m_count, 1, __ATOMIC_ACQ_REL);
  return rc;
}
}
