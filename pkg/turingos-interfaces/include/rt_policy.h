#pragma once
#include <errno.h>
#include <stdint.h>
#include <l4/re/env>
#include <l4/sys/kip.h>
#include <l4/sys/ipc.h>
#include <l4/sys/thread.h>

// Trusted static participants only. One private gate per registered thread.
// The server takes priorities, call targets and lock permissions from Ned.
namespace Rt {
enum Op : unsigned { Register, Status, Begin, Finish, Lock, Unlock, Retire, Checkpoint, Submit, Listen, Reply, Try_lock, Abandon, Migrate, Revoke };
constexpr int Protocol = 0x514;
using Time = uint64_t;
inline Time now_us() { return l4_kip_clock_ns(l4re_kip()) / 1000; }

struct Status_info {
  unsigned priority, throttles, renewals;
  Time peak_us, foreground_peak_us, background_us, served_us;
};

struct Message {
  unsigned data, sender;
  Time deadline;
  Time request, queued_us;
  unsigned priority;
};

class Client {
  l4_cap_idx_t gate;
  mutable unsigned generation = 0;
  int request(Op op, unsigned arg, Time until, Status_info *info = nullptr,
              l4_cap_idx_t thread = L4_INVALID_CAP, Message *msg = nullptr) const
  {
    if (until <= now_us()) return ETIMEDOUT;
    auto u = l4_utcb();
    auto mr = l4_utcb_mr_u(u)->mr;
    mr[0] = unsigned(op) | (generation << 8);
    mr[1] = arg;
    mr[2] = uint32_t(until);
    mr[3] = uint32_t(until >> 32);
    auto tag = l4_msgtag(Protocol, 4, 0, 0);
    if (op == Register && l4_sndfpage_add_u(l4_obj_fpage(thread, 0, L4_CAP_FPAGE_RWS),
                                             0, &tag, u))
      return EINVAL;
    auto t = until == UINT64_MAX ? L4_IPC_TIMEOUT_NEVER : l4_timeout_abs_u(until, 2, u);
    tag = l4_ipc_call(gate, u, tag, l4_timeout(t, t));
    if (l4_msgtag_has_error(tag)) {
      auto e = l4_ipc_error(tag, u);
      return e == L4_IPC_SETIMEOUT || e == L4_IPC_RETIMEOUT ? ETIMEDOUT : EIO;
    }
    bool delivered = op == Listen && !mr[0];
    if (tag.label() != Protocol || tag.words() != (delivered ? 18u : 14u) || tag.items()) return EPROTO;
    if (op == Register && !mr[0]) generation = mr[6];
    if (info) *info = {unsigned(mr[1]), unsigned(mr[2]), unsigned(mr[3]),
                       mr[4] | (Time(mr[5]) << 32), mr[10] | (Time(mr[11]) << 32),
                       mr[12] | (Time(mr[13]) << 32), mr[8] | (Time(mr[9]) << 32)};
    if (msg) {
      *msg = {unsigned(mr[6]), unsigned(mr[7]), mr[8] | (Time(mr[9]) << 32), 0, 0, unsigned(mr[1])};
      if (delivered) {
        msg->request = mr[14] | (Time(mr[15]) << 32);
        msg->queued_us = mr[16] | (Time(mr[17]) << 32);
      }
    }
    return int(mr[0]);
  }
public:
  explicit Client(l4_cap_idx_t endpoint, unsigned instance = 0) : gate(endpoint), generation(instance) {}
  unsigned instance() const { return generation; }
  // Accepted only on the supervisor's separate gate after driver teardown.
  int revoke(Time until) const { return request(Revoke, 0, until); }
  int join(l4_cap_idx_t thread, Time until) const
  { return request(Register, 0, until, nullptr, thread); }
  // Re-open only the registration. Never replay a lost data request.
  int rejoin(l4_cap_idx_t thread, Time until) const
  {
    auto previous = generation;
    generation = 0;
    int rc = join(thread, until);
    if (rc) generation = previous;
    return rc;
  }
  int status(Status_info &info, Time until) const
  { return request(Status, 0, until, &info); }
  int retire(Time until) const { return request(Retire, 0, until); }
  int migrate(unsigned cpu, Time until) const { return request(Migrate, cpu, until); }
  int abandon(Time until) const { return request(Abandon, 0, until); }
  // Between work units, voluntarily block if the current budget is exhausted.
  // Never park a lock owner or a server with an outstanding dependency.
  int checkpoint(Time until) const { return request(Checkpoint, 0, until); }
  int send(unsigned word, unsigned &answer, Time until) const
  {
    Message msg{};
    int rc = request(Submit, word, until, nullptr, L4_INVALID_CAP, &msg);
    if (!rc) answer = msg.data;
    return rc;
  }
  int receive(Message &msg, Time until) const
  { return request(Listen, 0, until, nullptr, L4_INVALID_CAP, &msg); }
  int reply(unsigned word, Time until) const { return request(Reply, word, until); }
  int try_lock(unsigned id, Time until) const { return request(Try_lock, id, until); }
  int lock(unsigned id, Time until) const { return request(Lock, id, until); }
  int unlock(unsigned id, Time until) const { return request(Unlock, id, until); }

  // The callback issues the application IPC with the same absolute deadline.
  // It must consume its reply before returning (Finish uses the UTCB).
  template<class Call>
  int invoke_until(Time until, Call call) const
  {
    int rc = request(Begin, 0, until);
    if (rc) return rc;
    if (now_us() >= until) return ETIMEDOUT; // automatic lease expiry
    int result = call(until);
    int end = request(Finish, 0, until);
    return result ? result : end;
  }
};
}
