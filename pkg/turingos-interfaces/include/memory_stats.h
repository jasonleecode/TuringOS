#pragma once

#include <l4/re/env>
#include <l4/re/system_stats.h>
#include <l4/sys/kip>

inline L4::Cap<L4Re::System_stats> system_stats()
{
  return L4::Cap<L4Re::System_stats>(L4Re::Env::env()->mem_alloc().cap());
}

// System-wide physical RAM in KiB. Boot reservations (kernel, ROM, etc.)
// are already inside the physical ranges and count towards used RAM.
struct Memory_stats
{
  unsigned long total_kib;
  unsigned long free_kib;
  unsigned long reserved_kib;

  unsigned long used_kib() const { return total_kib - free_kib; }

  bool read()
  {
    using Desc = L4::Kip::Mem_desc;
    unsigned long total = 0;
    for (auto const &md : Desc::all(l4re_kip()))
      if (!md.is_virtual() && md.type() == Desc::Conventional && md.end() >= md.start())
        // KIP endpoints are inclusive and describe whole KiB. Shift first
        // so a physical range ending at the address-space limit also works.
        total += (md.end() >> 10) - (md.start() >> 10) + 1;

    l4_size_t initial, available;
    auto stats = system_stats();
    if (!total || !stats.is_valid() || stats->pool_info(initial, available) != 0
        || available > initial || initial / 1024 > total)
      return false;

    total_kib = total;
    free_kib = available / 1024;
    reserved_kib = total - initial / 1024;
    return true;
  }
};
