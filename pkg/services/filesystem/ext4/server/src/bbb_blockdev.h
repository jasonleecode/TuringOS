#pragma once

#include "bbb_volume.h"
#include <cstdio>
extern "C" {
#include <ext4_blockdev.h>
#include <ext4_errno.h>
}

namespace Bbb_mmc {
// Keep all lwext4 offsets partition-relative, including byte I/O via ph_bbuf.
template<class Device>
class Blockdev
{
  ext4_blockdev_iface iface{};
  ext4_blockdev dev{};
  uint8_t scratch[512]{};

  static Volume<Device> *volume(ext4_blockdev *d)
  { return static_cast<Volume<Device> *>(d->bdif->p_user); }

public:
  Blockdev(Blockdev const &) = delete;
  Blockdev &operator=(Blockdev const &) = delete;

  explicit Blockdev(Volume<Device> &data)
  {
    iface.p_user = &data;
    iface.open = iface.close = [](ext4_blockdev *) -> int { return EOK; };
    iface.bread = [](ext4_blockdev *d, void *dst, uint64_t pos, uint32_t count) -> int {
      return volume(d)->read(pos, count, static_cast<uint8_t *>(dst)) ? EOK : EIO;
    };
    iface.bwrite = [](ext4_blockdev *d, const void *src, uint64_t pos, uint32_t count) -> int {
      return volume(d)->write(pos, count, static_cast<const uint8_t *>(src)) ? EOK : EIO;
    };
    iface.ph_bsize = 512;
    iface.ph_bcnt = data.range().count;
    iface.ph_bbuf = scratch;
    dev.bdif = &iface;
    dev.part_size = uint64_t(data.range().count) * 512;
  }

  ext4_blockdev *get() { return &dev; }
};
}

ext4_blockdev *bbb_blockdev(bool sd);
