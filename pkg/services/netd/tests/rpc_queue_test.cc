#include "../server/rpc_queue.h"
#include <cassert>
int main()
{
  Net::Handles<2> handles;
  auto a = handles.add(3, 1), b = handles.add(9, 1);
  assert(a % Net::Tcp_workers == 1 && b != a && !handles.add(7, 1));
  assert(handles.get(a, true) == 3 && handles.get(a) == -1);
  assert(handles.add(3, 1) != a && handles.get(a) == -1);
  Net::Queue<unsigned, 5, 1> reserved;
  for (unsigned j = 0; j < 4; ++j) assert(reserved.reserve());
  assert(!reserved.reserve() && reserved.reserve(true) && !reserved.reserve(true));
  Net::Queue<unsigned, 4> q;
  for (unsigned i = 0; i < 10000; ++i) {
    for (unsigned n = 0; n < 4; ++n) *q.reserve() = i+n;
    assert(!q.reserve());
    for (unsigned n = 0; n < 4; ++n) {
      assert(*q.front() == i+n);
      q.finish();
    }
    assert(!q.front());
  }
}
