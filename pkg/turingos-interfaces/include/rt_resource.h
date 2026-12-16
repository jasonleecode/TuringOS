#pragma once
#include <stdint.h>
#include <errno.h>

namespace Rt {
// Compact device protocol. A private capability selects the device.
// Session tokens are checked against the broker's authenticated sender ID.
enum class Io : unsigned { Open, Read, Close, Write };
constexpr unsigned command(Io op, unsigned token = 0)
{ return (unsigned(op) << 24) | (token & 0xffffff); }

// One serial dispatcher, fixed storage. Allocate and touch all sessions before
// accepting requests. Tokens never wrap to an earlier session.
template<unsigned Capacity>
class Resource {
  struct Session { unsigned sender, token; };
  Session table[Capacity]{};
  unsigned serial = 0, used = 0, high_water = 0;

public:
  void prepare()
  {
    auto p = reinterpret_cast<volatile unsigned char *>(table);
    for (unsigned i = 0; i < sizeof table; ++i) p[i] = 0;
  }
  unsigned peak() const { return high_water; }
  unsigned active() const { return used; }

  // Roll back precisely the unacknowledged Open. Replaying Read or Close
  // could repeat an operation whose side effects have already occurred.
  template<typename Read, typename Reply>
  int serve(unsigned sender, unsigned word, Read read, Reply reply)
  {
    int value = dispatch(sender, word, read);
    int rc = reply(value);
    if (rc && word == command(Io::Open) && value > 0)
      dispatch(sender, command(Io::Close, value), read);
    return rc;
  }

  template<typename Read>
  int dispatch(unsigned sender, unsigned word, Read read)
  {
    auto op = Io(word >> 24);
    unsigned token = word & 0xffffff;
    if (op == Io::Open) {
      if (token) return -EINVAL;
      if (serial == 0xffffff) return -EOVERFLOW;
      for (auto &s : table)
        if (!s.token) {
          s = {sender, ++serial};
          if (++used > high_water) high_water = used;
          return s.token;
        }
      return -EMFILE;
    }
    for (auto &s : table) {
      if (!token || s.token != token || s.sender != sender) continue;
      switch (op) {
        case Io::Read: return read();
        case Io::Close: s = {}; --used; return 0;
        case Io::Write: return -EROFS;
        default: return -ENOSYS;
      }
    }
    return -EBADF;
  }
};
}
