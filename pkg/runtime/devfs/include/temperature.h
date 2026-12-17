#pragma once

#include <l4/devfs/devfs.h>
#include <l4/turingos/rt_status.h>
#include <l4/sys/kip.h>
#include <l4/re/env>
#include <l4/util/util.h>
#include <atomic>
#include <cerrno>
#include <pthread.h>
#include <sys/ioctl.h>

namespace Devfs {
// Read-only observer. Clients never take a session or lock on the RT path.
// One mapping and notifier per process, with a cursor per file description.
class Temperature final : public Device_file
{
  inline static Rt_status::Page const *page;
  std::atomic<unsigned> cursor{0};
  int flags = O_RDONLY;
  unsigned instance = 0;

  static bool stale(Rt_status::Sample const &s)
  {
    auto now = l4_kip_clock_ns(l4re_kip());
    return now < s.updated_ns || now - s.updated_ns > 3000ULL * Rt_status::Period_us;
  }

  static void *notify(void *)
  {
    uint64_t previous = 0;
    bool lost = false;
    for (;;) {
      Rt_status::Sample s{};
      if (page->read(s) && (s.updated_ns != previous || lost != stale(s))) {
        previous = s.updated_ns;
        lost = stale(s);
        l4re_vfs_select_poll_notify();
      }
      l4_sleep(2);
    }
  }

  int peek(Rt_status::Sample &s, unsigned last) const
  {
    if (!page->read(s)) return -EAGAIN;
    if (s.instance != instance) return -ESTALE;
    if (s.failed || stale(s)) return -EIO;
    if (s.completed == last || !s.sample_valid || s.phase != Rt_status::Phase::Running)
      return -EAGAIN;
    return 0;
  }

  static int create(int flags, cxx::Ref_ptr<L4Re::Vfs::File> *out)
  {
    if ((flags & O_ACCMODE) != O_RDONLY || flags & O_TRUNC) return -EROFS;
    Rt_status::Sample s{};
    if (!page->read(s) || !s.instance) return -EAGAIN;
    if (s.failed || stale(s)) return -EIO;
    auto f = cxx::make_ref_obj<Temperature>();
    if (!f) return -ENOMEM;
    f->instance = s.instance;
    f->flags = flags & O_NONBLOCK;
    *out = f;
    return 0;
  }

public:
  // Call once after devfs init. The page must stay mapped for process lifetime.
  static int install(Rt_status::Page const *source)
  {
    if (!source || page) return -EINVAL;
    page = source;
    int rc = register_factory("temp0", create);
    if (rc) { page = nullptr; return rc; }
    pthread_t thread;
    rc = pthread_create(&thread, nullptr, notify, nullptr);
    if (rc) {
      unregister_device("temp0");
      page = nullptr;
      return -rc;
    }
    pthread_detach(thread);
    return 0;
  }

  struct Reading { uint32_t sequence, instance, celsius_x100, skipped; };

  int get_status_flags() const noexcept override { return flags | O_RDONLY; }
  int fstat(struct stat64 *st) const noexcept override
  {
    Device_file::fstat(st);
    st->st_mode = S_IFCHR | 0444;
    return 0;
  }
  bool check_ready(Ready_type what) noexcept override
  {
    Rt_status::Sample s{};
    int rc = peek(s, cursor.load());
    return what == Read ? !rc : what == Exception && rc && rc != -EAGAIN;
  }

  int ioctl(unsigned long op, va_list args) noexcept override
  {
    if (op != FIONREAD) return -ENOTTY;
    auto bytes = va_arg(args, int *);
    if (!bytes) return -EFAULT;
    Rt_status::Sample s{};
    int rc = peek(s, cursor.load());
    if (rc && rc != -EAGAIN) return rc;
    *bytes = rc ? 0 : sizeof(Reading);
    return 0;
  }

  ssize_t readv(iovec const *v, int count) noexcept override
  {
    size_t need = sizeof(Reading);
    for (int i = 0; i < count && need; ++i)
      need = v[i].iov_len < need ? need - v[i].iov_len : 0;
    if (need == sizeof(Reading)) return 0;
    if (need) return -EINVAL;

    Rt_status::Sample s{};
    unsigned last;
    for (;;) {
      last = cursor.load();
      int rc = peek(s, last);
      if (!rc && cursor.compare_exchange_strong(last, s.completed)) break;
      if (rc && (rc != -EAGAIN || flags & O_NONBLOCK)) return rc;
      if (flags & O_NONBLOCK) return -EAGAIN;
      l4_sleep(2);
    }
    Reading data{s.completed, instance, s.temperature_c100, last ? s.completed - last - 1 : 0};
    size_t copied = 0;
    for (int i = 0; i < count && copied < sizeof data; ++i) {
      auto n = v[i].iov_len;
      if (n > sizeof data - copied) n = sizeof data - copied;
      if (n) memcpy(v[i].iov_base, reinterpret_cast<char *>(&data) + copied, n);
      copied += n;
    }
    return copied;
  }
  ssize_t writev(iovec const *, int) noexcept override { return -EROFS; }
};
}
