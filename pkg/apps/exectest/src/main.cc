/*
 * exectest — demonstrates spawnd exec (replace-behind-handle) semantics.
 * Copyright (c) 2026 Jason Lee <jasonlee@turingos.org>
 * License: MIT
 *
 * Spawned via `run exectest`.  Prints a marker, then calls Spawn_svr::exec to
 * replace its own program image with rom/hello — under the SAME spawnd handle.
 * If exec works, this process becomes hello (which prints its own output and
 * exits), and the shell's wait on the handle returns hello's exit code.
 * exec only returns on failure.
 */

#include <l4/re/env>
#include <l4/re/mem_alloc>
#include <l4/re/util/unique_cap>
#include <l4/sys/factory>
#include <l4/sys/scheduler>
#include <l4/sys/kip.h>
#include <l4/sys/thread.h>
#include <unistd.h>
#include <l4/turingos/spawn_ipc.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

// Exercise real spawnd write/read RPCs, one frame in flight. Time excludes
// shell launch and serial output. CPU accounting covers the client only.
static int pipe_bench()
{
    int fd[2];
    if (pipe(fd)) return 1;
    using Time = unsigned long long;
    Time worst = 0;
    l4_kernel_clock_t before = 0, after = 0;
    auto thread = L4Re::Env::env()->main_thread().cap();
    bool stats = !l4_error(l4_thread_stats_time(thread, &before));
    Time start = l4_kip_clock_ns(l4re_kip());
    for (unsigned i = 0; i < 512; ++i) {
        char out[128], in[128];
        memset(out, i, sizeof out);
        Time sent = l4_kip_clock_ns(l4re_kip());
        if (write(fd[1], out, sizeof out) != sizeof out
            || read(fd[0], in, sizeof in) != sizeof in || memcmp(in, out, sizeof out))
            return 1;
        Time elapsed = l4_kip_clock_ns(l4re_kip()) - sent;
        if (elapsed > worst) worst = elapsed;
    }
    Time elapsed = l4_kip_clock_ns(l4re_kip()) - start;
    stats = stats && !l4_error(l4_thread_stats_time(thread, &after));
    if (close(fd[0]) || close(fd[1]) || !elapsed) return 1;
    printf("PIPE PASS bytes=65536 Bps=%llu max_ns=%llu cpu_us=%lld\n",
           65536ULL * 1000000000 / elapsed, worst, stats ? (long long)(after - before) : -1LL);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--pipe-bench")) return pipe_bench();
    if (argc == 2 && !strcmp(argv[1], "--cpu-load")) {
        auto env = L4Re::Env::env();
        auto cpus = l4_sched_cpu_set(0, 0, ~0UL);
        if (l4_error(env->scheduler()->info(nullptr, &cpus)) || cpus.map != 1
            || env->get_cap<void>("control").is_valid()
            || env->get_cap<void>("rt_status").is_valid())
            return 1;
        volatile unsigned value = 1;
        auto end = l4_kip_clock_ns(l4re_kip()) + 2000000000ULL;
        do {
            for (unsigned i = 0; i < 1024; ++i) value = value * 1664525u + 1013904223u;
        } while (l4_kip_clock_ns(l4re_kip()) < end);
        puts("LOAD PASS cpu=0 duration_ms=2000");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--limits")) {
        auto env = L4Re::Env::env();
        auto cpus = l4_sched_cpu_set(0, 0, ~0UL);
        L4Re::Mem_alloc::Stats stats{};
        auto child = L4Re::Util::make_unique_del_cap<L4::Factory>();
        auto ds = L4Re::Util::make_unique_cap<L4Re::Dataspace>();
        if (!child.is_valid() || !ds.is_valid()) return 1;
        long sched = l4_error(env->scheduler()->info(nullptr, &cpus));
        auto outside = l4_sched_param(2);
        outside.affinity = l4_sched_cpu_set(1, 0, 1);
        long migration = l4_error(env->scheduler()->run_thread(env->main_thread(), outside));
        long info = env->mem_alloc()->info(stats);
        long memory = env->mem_alloc()->alloc(13 * 1024 * 1024, ds.get(),
                                              L4Re::Mem_alloc::Pinned);
        long kernel = l4_error(l4_factory_create_factory(env->factory().cap(), child.cap(),
                                                        1024 * 1024));
        printf("limits sched=%ld mask=%lx info=%ld quota=%lu memory=%ld kernel=%ld\n",
               sched, cpus.map, info, (unsigned long)stats.quota, memory, kernel);
        if (sched || cpus.map != 1 || info || stats.quota != 12 * 1024 * 1024
            || migration != -L4_EINVAL || memory != -L4_ENOMEM || kernel != -L4_ENOMEM)
            return 1;
        puts("LIMITS PASS cpu=0 memory=12MiB oversized=denied");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--caps")) {
        auto env = L4Re::Env::env();
        for (auto name : {"netd", "data", "ext4", "tmp", "authd", "rt_status", "control",
                          "rt_temp", "rt_sensor", "reset_temp"})
            printf("%s=%d ",name,env->get_cap<void>(name).is_valid());
        puts("");
        if (argc == 3) {
            FILE *f = fopen(argv[2],"wb");
            if (!f) return 1;
            bool ok = fputs("application data\n",f) >= 0;
            return fclose(f) || !ok;
        }
        return 0;
    }
    const char *h_str  = getenv("SPAWND_HANDLE");
    unsigned    handle = h_str ? (unsigned)atoi(h_str) : 0;

    printf("exectest: before exec (handle=%u)\n", handle);
    fflush(stdout);

    auto spawnd = L4Re::Env::env()->get_cap<Spawn_svr>("spawnd");
    if (!spawnd.is_valid()) {
        printf("exectest: no 'spawnd' cap — cannot exec\n");
        return 1;
    }
    if (!h_str) {
        printf("exectest: no SPAWND_HANDLE — cannot exec\n");
        return 1;
    }

    /* Replace ourselves with rom/hello.  argv packed NUL-separated as spawn(). */
    static const char new_path[] = "rom/hello";
    static const char new_args[] = "hello";
    long r = spawnd->exec(handle,
                          L4::Ipc::Array<char const>(sizeof(new_path), new_path),
                          L4::Ipc::Array<char const>(sizeof(new_args), new_args));

    /* On success exec does not return — this task is destroyed. */
    printf("exectest: exec failed (%ld)\n", r);
    return 1;
}
