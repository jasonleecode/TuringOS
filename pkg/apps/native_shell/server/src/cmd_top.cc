// Interactive monitor for the TuringOS serial and remote consoles.
#include "commands.h"
#include "termbox2.h"

#include <l4/turingos/memory_stats.h>
#include <l4/turingos/spawn_ipc.h>
#include <l4/sys/ipc.h>
#include <l4/sys/thread.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>

namespace {
using Cpu_times = L4Re::System_stats::Cpu_times;
constexpr int Max_slots = 32;  // spawnd slots, plus the local boot shell
constexpr unsigned Refresh_us = 800000;
constexpr uintattr_t Label = TB_CYAN | TB_BOLD;
constexpr uintattr_t Bright = TB_WHITE | TB_BOLD;

struct Task {
    unsigned handle, state;
    l4_uint64_t time;
    double cpu;
    char name[64];
};

enum Sort { Cpu, Time, Handle, Name, Sort_count };
const char *const sort_names[] = {"CPU", "Time", "Handle", "Name"};

struct Monitor {
    L4::Cap<Spawn_svr> spawnd;
    Task tasks[Max_slots + 1]{};
    Task *rows[Max_slots + 1]{};
    int live = 0, exited = 0, count = 0;
    int selected = 0, first = 0, page = 1;
    Sort sort = Cpu;
    bool reverse = false, per_cpu = true, mib = false, help = false, editing = false;
    char filter[32]{};

    Cpu_times last{};
    l4_uint64_t last_us = 0;
    double busy[Cpu_times::Max_cpus]{}, mean = -1, avg[3]{};
    bool have_avg = false;
    Memory_stats ram{};
    L4Re::Mem_alloc::Stats domain{};
    bool have_ram = false, have_domain = false;

    void sample();
    void draw();
    void draw_tasks(int y);
    bool key(int ch);
};

void Monitor::sample()
{
    Cpu_times current{};
    auto stats = system_stats();
    if (!stats.is_valid() || stats->cpu_times(current)) current = {};
    auto now = l4_kip_clock(l4re_kip());
    auto elapsed = last_us && now > last_us ? now - last_us : 0;
    last_us = now;

    unsigned measured = 0;
    double sum = 0;
    for (unsigned i = 0; i < Cpu_times::Max_cpus; ++i) {
        busy[i] = -1;
        if (!elapsed || !(current.online & last.online & (1U << i))
            || current.idle_us[i] < last.idle_us[i]) continue;
        auto idle = current.idle_us[i] - last.idle_us[i];
        busy[i] = idle >= elapsed ? 0 : 100.0 * (elapsed - idle) / elapsed;
        sum += busy[i];
        ++measured;
    }
    last = current;
    mean = measured ? sum / measured : -1;
    if (measured) {
        // Smoothed CPU utilisation while the monitor is open. Fiasco does
        // not export a count of runnable and uninterruptible threads.
        constexpr int minutes[] = {1, 5, 15};
        for (unsigned i = 0; i < 3; ++i) {
            double weight = elapsed / (minutes[i] * 60000000.0 + elapsed);
            avg[i] = have_avg ? avg[i] + weight * (mean - avg[i]) : mean;
        }
        have_avg = true;
    }

    have_ram = ram.read();
    auto alloc = L4Re::Env::env()->mem_alloc();
    have_domain = alloc.is_valid() && !alloc->info(domain);

    live = exited = 0;
    for (int i = 0; i <= Max_slots; ++i) {
        Task &t = tasks[i];
        l4_uint32_t handle = 0, state = 0;
        l4_uint64_t cpu = 0;
        if (i == Max_slots) {
            // The boot shell is created by Ned. Remote shells already
            // have a spawnd slot and must not be counted twice.
            if (getenv("SPAWND_HANDLE")) continue;
            l4_kernel_clock_t us = 0;
            if (!l4_error(l4_thread_stats_time(L4Re::Env::env()->main_thread().cap(), &us))) {
                cpu = us;
                state = 1;
            }
        } else if (spawnd.is_valid() && spawnd->task_stat(i, cpu, state, handle) < 0)
            state = 0;

        if (!state) {
            t.state = 0;
            continue;
        }
        bool same = t.state && handle == t.handle;
        t.cpu = same && elapsed && cpu >= t.time
                ? std::min(100.0, 100.0 * (cpu - t.time) / elapsed) : -1;
        t.time = cpu;
        t.state = state;
        t.handle = handle;
        if (!handle) strcpy(t.name, "native_shell");
        else if (!task_name_by_handle(handle, t.name, sizeof(t.name)))
            snprintf(t.name, sizeof(t.name), "[%u]", handle);
        if (state == 1) ++live;
        else ++exited;
    }
}

// Keep the numeric readout visible even for a full bar on an 80-column tty.
void meter(int x, int y, int width, const char *label, double pct,
           const char *value, double reserved = 0)
{
    tb_printf(x, y, Label, TB_DEFAULT, "%-5s", label);
    x += 5;
    width -= 7;
    tb_set_cell(x++, y, '[', TB_WHITE, TB_DEFAULT);
    tb_set_cell(x + width, y, ']', TB_WHITE, TB_DEFAULT);
    int text_x = width - (int)strlen(value);
    int bar = text_x - 1;
    int fill = (int)(pct * bar / 100 + 0.5);
    int boot = (int)(reserved * bar / 100 + 0.5);
    uintattr_t color = pct >= 90 ? TB_RED : pct >= 75 && !boot ? TB_YELLOW : TB_GREEN;
    for (int i = 0; i < fill; ++i)
        tb_set_cell(x + i, y, '|', (i < boot ? TB_YELLOW : color) | TB_BOLD, TB_DEFAULT);
    tb_print(x + text_x, y, pct < 0 ? TB_DEFAULT : Bright, TB_DEFAULT, value);
}

void cpu_meter(int x, int y, int width, int cpu, double pct)
{
    char label[12] = "CPU", value[16] = "--";
    if (cpu >= 0) snprintf(label, sizeof(label), "CPU%d", cpu);
    if (pct >= 0) snprintf(value, sizeof(value), "%5.1f%%", pct);
    meter(x, y, width, label, pct, value);
}

void fill_line(int y, uintattr_t bg)
{
    for (int x = 0; x < tb_width(); ++x) tb_set_cell(x, y, ' ', TB_BLACK, bg);
}

void Monitor::draw()
{
    tb_clear();
    const int half = tb_width() / 2;
    const int right = half + 1;
    const int cores = __builtin_popcountll(last.online);
    time_t now = time(nullptr);
    char clock[12] = "--:--:--";
    if (auto tm = localtime(&now)) strftime(clock, sizeof(clock), "%H:%M:%S", tm);
    unsigned up = last_us / 1000000;
    tb_printf(1, 0, Label, TB_DEFAULT, "TuringOS htop   User: %.15s", shell_user());
    tb_printf(right, 0, Bright, TB_DEFAULT, "Uptime: %02u:%02u:%02u   %s",
              up / 3600, up / 60 % 60, up % 60, clock);

    int y = 1;
    if (per_cpu && cores > 1) {
        int n = 0;
        for (int i = 0; i < Cpu_times::Max_cpus; ++i) {
            if (!(last.online & (1U << i))) continue;
            cpu_meter(1 + (n % 2) * half, y + n / 2, half - 2, i, busy[i]);
            ++n;
        }
        y += (n + 1) / 2;
    } else {
        cpu_meter(1, y++, tb_width() - 2, -1, mean);
    }

    char value[48] = "unavailable";
    if (have_ram) {
        if (mib)
            snprintf(value, sizeof(value), "%.1f/%.1f MiB",
                     ram.used_kib() / 1024.0, ram.total_kib / 1024.0);
        else
            snprintf(value, sizeof(value), "%lu/%lu KiB", ram.used_kib(), ram.total_kib);
    }
    double used = have_ram ? 100.0 * ram.used_kib() / ram.total_kib : -1;
    double boot = have_ram ? 100.0 * ram.reserved_kib / ram.total_kib : 0;
    meter(1, y, half - 2, "Mem", used, value, boot);
    meter(1, y + 1, half - 2, "Swp", -1, "disabled");
    if (have_ram) {
        tb_printf(1, y + 2, TB_DEFAULT, TB_DEFAULT,
                  "RAM  %.1f%% used   %lu KiB free", used, ram.free_kib);
        tb_printf(1, y + 3, TB_YELLOW, TB_DEFAULT,
                  "Boot %lu KiB reserved (in use)", ram.reserved_kib);
    }
    tb_printf(right, y, Label, TB_DEFAULT, "Tasks: %d total, %d live, %d exited",
              live + exited, live, exited);
    if (mean >= 0) {
        tb_printf(right, y + 1, TB_DEFAULT, TB_DEFAULT,
                  "%d CPU%s: %.1f%% busy, %.1f%% idle", cores, cores == 1 ? "" : "s",
                  mean, 100 - mean);
        tb_printf(right, y + 2, TB_DEFAULT, TB_DEFAULT,
                  "Avg CPU 1/5/15m: %.1f  %.1f  %.1f%%", avg[0], avg[1], avg[2]);
    } else
        tb_print(right, y + 1, TB_YELLOW, TB_DEFAULT, "CPU usage unavailable");
    if (have_domain)
        tb_printf(right, y + 3, TB_DEFAULT, TB_DEFAULT, "Domain used: %lu/%lu KiB",
                  (unsigned long)(domain.mem_used / 1024), (unsigned long)(domain.mem_limit / 1024));
    else
        tb_print(right, y + 3, TB_YELLOW, TB_DEFAULT, "Domain unavailable");

    y += 5;
    if (help) {
        y = std::min(y, tb_height() - 11);
        const char *lines[] = {
            "TuringOS htop    |    Keys and counters",
            "Up/Down or j/k  Move     PgUp/PgDn  Scroll     Home/End  First/last",
            "F6/s  Cycle sort     P  CPU     T  CPU time     N  Handle     I  Reverse",
            "F4 or /  Filter by command     Enter  Apply     Esc  Clear",
            "1  Per-CPU / average     E  Mem units     Ctrl-L  Redraw     q  Quit",
            "Mem = physical RAM in use / total. Yellow includes kernel and boot images.",
            "Domain = this allocator's usage / limit. Swap is disabled.",
            "CPU meters use idle time. Averages cover this session (1, 5, 15 min).",
            "Tasks = shell and spawnd jobs. Live includes waiting jobs.",
            "CPU% and TIME+ measure each task's main thread. A dash means no sample."
        };
        for (auto line : lines)
            tb_print(1, y++, TB_DEFAULT, TB_DEFAULT, line);
    } else draw_tasks(y);

    int bottom = tb_height() - 1;
    if (editing || *filter) {
        fill_line(bottom, TB_CYAN);
        tb_printf(0, bottom, TB_BLACK, TB_CYAN, " Filter: %s%s   %d match%s   Esc Clear",
                  filter, editing ? "_" : "", count, count == 1 ? "" : "es");
    } else {
        int x = 0;
        auto button = [&](const char *key, const char *action) {
            tb_print(x, bottom, Bright, TB_DEFAULT, key);
            x += strlen(key);
            tb_print(x, bottom, TB_BLACK, TB_CYAN, action);
            x += strlen(action);
        };
        button("F1", help ? " Back  " : " Help  ");
        button("F4", " Filter  ");
        button("F6", " Sort  ");
        button("1", " CPUs  ");
        button("E", " Unit  ");
        button("I", " Reverse  ");
        button("F10", " Quit (q) ");
    }
    tb_present();
}

void Monitor::draw_tasks(int y)
{
    count = 0;
    for (auto &t : tasks)
        if (t.state && (!*filter || strcasestr(t.name, filter)))
            rows[count++] = &t;
    std::sort(rows, rows + count, [this](Task *a, Task *b) {
        if (reverse) std::swap(a, b);
        if (sort == Cpu) {
            if (a->cpu > b->cpu) return true;
            if (a->cpu < b->cpu) return false;
        }
        if (sort == Time && a->time != b->time) return a->time > b->time;
        if (sort == Name && strcmp(a->name, b->name)) return strcmp(a->name, b->name) < 0;
        return a->handle < b->handle;
    });
    fill_line(y, TB_GREEN);
    tb_print(0, y, TB_BLACK, TB_GREEN, "    HDL  STATE       CPU%       TIME+  Command");
    tb_printf(tb_width() - 18, y++, TB_BLACK, TB_GREEN, "Sort: %s %c", sort_names[sort],
              (sort == Cpu || sort == Time) != reverse ? 'v' : '^');

    page = std::max(1, tb_height() - 1 - y);
    selected = std::max(0, std::min(selected, count - 1));
    first = std::max(0, std::min(first, count - page));
    first = std::min(selected, std::max(first, selected - page + 1));
    if (!count) tb_print(2, y, TB_YELLOW, TB_DEFAULT, "No matching tasks");
    for (int i = first; i < count && i < first + page; ++i, ++y) {
        const auto &t = *rows[i];
        bool active = i == selected;
        uintattr_t bg = active ? TB_CYAN : TB_DEFAULT;
        uintattr_t fg = active ? TB_BLACK : TB_DEFAULT;
        if (active) fill_line(y, bg);
        if (t.handle) tb_printf(0, y, fg, bg, "%7u", t.handle);
        else tb_print(3, y, fg, bg, "self");
        tb_print(9, y, active ? fg : t.state == 1 ? TB_GREEN : TB_YELLOW, bg,
                 t.state == 1 ? "live" : "exited");
        if (t.cpu >= 0)
            tb_printf(19, y, !active && t.cpu >= 75 ? TB_RED | TB_BOLD : fg, bg, "%6.1f", t.cpu);
        else tb_print(24, y, fg, bg, "-");
        unsigned long cs = t.time / 10000;
        tb_printf(26, y, fg, bg, "%5lu:%02lu.%02lu  %.40s", cs / 6000,
                  cs / 100 % 60, cs % 100, t.name);
    }
}

// Vcon delivers one byte at a time. Keep incomplete ANSI sequences between
// polls so a split arrow key cannot become a command or filter text.
enum Key { Up = 256, Down, Home, End, PgUp, PgDown, F1, F4, F6, F10 };
struct Keys {
    char seq[12]{};
    unsigned len = 0;
    l4_uint64_t started = 0;

    int read()
    {
        int c;
        while ((c = kbd_try_pop()) >= 0) {
            if (!len) {
                if (c != TB_KEY_ESC) return c;
                started = l4_kip_clock(l4re_kip());
            }
            if (len == sizeof(seq) - 1) { len = 0; continue; }
            seq[len++] = c;
            if (len == 1 || (len == 2 && (c == '[' || c == 'O'))) continue;
            if (c < 0x40 || c > 0x7e) continue;
            seq[len] = 0;
            len = 0;
            static const struct { const char *seq; int code; } codes[] = {
                {"[A", Up}, {"OA", Up}, {"[B", Down}, {"OB", Down},
                {"[H", Home}, {"OH", Home}, {"[1~", Home},
                {"[F", End}, {"OF", End}, {"[4~", End},
                {"[5~", PgUp}, {"[6~", PgDown}, {"OP", F1}, {"[11~", F1},
                {"OS", F4}, {"[14~", F4}, {"[17~", F6}, {"[21~", F10}
            };
            for (auto &k : codes) if (!strcmp(seq + 1, k.seq)) return k.code;
        }
        if (len && l4_kip_clock(l4re_kip()) - started >= 100000) {
            len = 0;
            return TB_KEY_ESC;
        }
        return -1;
    }
};

bool Monitor::key(int ch)
{
    if (ch == F10 || ch == TB_KEY_CTRL_C) return false;
    if (editing) {
        size_t len = strlen(filter);
        if (ch == TB_KEY_ESC) { filter[0] = 0; editing = false; }
        else if (ch == '\r' || ch == '\n') editing = false;
        else if ((ch == 8 || ch == 127) && len) filter[len - 1] = 0;
        else if (ch >= 32 && ch <= 126 && len + 1 < sizeof(filter)) {
            filter[len] = ch;
            filter[len + 1] = 0;
        }
        selected = 0;
        return true;
    }
    if (ch == 'q' || ch == 'Q') return false;
    if (help) { help = false; return true; }
    switch (ch) {
    case F1: case 'h': case '?': help = true; break;
    case F4: case '/': editing = true; break;
    case TB_KEY_ESC: filter[0] = 0; break;
    case F6: case 's': sort = Sort((sort + 1) % Sort_count); break;
    case 'P': sort = Cpu; break;
    case 'T': sort = Time; break;
    case 'N': sort = Handle; break;
    case 'I': case 'i': reverse = !reverse; break;
    case '1': per_cpu = !per_cpu; break;
    case 'E': case 'e': mib = !mib; break;
    case Up: case 'k': --selected; break;
    case Down: case 'j': ++selected; break;
    case PgUp: selected -= page; break;
    case PgDown: selected += page; break;
    case Home: selected = 0; break;
    case End: selected = count - 1; break;
    }
    return true;
}
} // namespace

void cmd_top(int, char **)
{
    Monitor monitor;
    monitor.spawnd = L4Re::Env::env()->get_cap<Spawn_svr>("spawnd");
    Keys keys;
    tb_init();
    monitor.sample();
    auto next = monitor.last_us + 200000; // short first interval for a live first frame
    while (!g_shell_interrupt) {
        bool redraw = false;
        int ch;
        while ((ch = keys.read()) >= 0) {
            if (!monitor.key(ch)) goto done;
            redraw = true;
        }
        if (redraw) tb_invalidate(); // repair local vcon echo, including cursor escapes
        if (l4_kip_clock(l4re_kip()) >= next) {
            monitor.sample();
            next = monitor.last_us + Refresh_us;
            redraw = true;
        }
        if (redraw) monitor.draw();
        l4_ipc_sleep(l4_timeout(L4_IPC_TIMEOUT_0, l4_timeout_from_us(40000)));
    }
done:
    tb_shutdown();
    g_shell_interrupt = 0;
}
