#pragma once

#include <l4/sys/ipc.h>

// A bound gate alone does not imply that the server has entered its dispatch
// loop. Any reply to Meta::num_interfaces(), even an error, proves it has.
inline bool service_responding(l4_cap_idx_t gate, l4_timeout_t timeout)
{
  auto u = l4_utcb();
  l4_utcb_mr_u(u)->mr[0] = 0;
  auto tag = l4_ipc_call(gate, u, l4_msgtag(L4_PROTO_META, 1, 0, 0), timeout);
  return !l4_msgtag_has_error(tag);
}
