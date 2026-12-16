#pragma once
#include <l4/sys/types.h>

// One private, already registered rtmgr gate per pthread. A process using
// this backend needs its own exclusive group of four managed lock IDs.
namespace Rt {
int bind_pthread(l4_cap_idx_t gate);
int unbind_pthread();
}
