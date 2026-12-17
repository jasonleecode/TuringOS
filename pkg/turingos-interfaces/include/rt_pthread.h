#pragma once
#include <l4/sys/types.h>
#include <pthread.h>

// One private, already registered rtmgr gate per pthread. A process using
// this backend needs its own exclusive group of four managed lock IDs.
namespace Rt {
// Supply Client::instance() for supervised or re-registered participants.
int bind_pthread(l4_cap_idx_t gate, unsigned generation = 0);
int unbind_pthread();
// Private PI mutex. EOWNERDEAD grants ownership. Repair the protected data
// and call consistent() before unlocking or future locks fail permanently.
int init_robust(pthread_mutex_t *mutex);
int consistent(pthread_mutex_t *mutex);
}
