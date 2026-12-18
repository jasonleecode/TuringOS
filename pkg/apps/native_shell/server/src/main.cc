#include <cerrno>
#include <dirent.h>
#include <sys/stat.h>
#include <initializer_list>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <setjmp.h>
#include <termios.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <readline/readline.h>
#include <readline/history.h>
#include <l4/devfs/devfs.h>
#include <l4/re/env>
#include <l4/re/l4aux.h>
#include <l4/sys/kip.h>
#include <l4/sys/vcon.h>
#include <l4/sys/semaphore>
#include <l4/turingos/auth_ipc.h>
#include <l4/turingos/service_probe.h>
#include "commands.h"
#include "shell_exec.h"
#include "log.h"

l4re_aux_t const *l4re_aux = nullptr;

extern void setup_devices();

static constexpr int MAX_ARGS = 64;
static constexpr int MAX_LINE = 4096;

volatile sig_atomic_t g_shell_interrupt = 0;
static volatile bool  g_cmd_running     = false;
bool                  g_run_background  = false;

/* ---- Keyboard ring buffer shared with the console reader ---- */
static char            g_kbd_buf[256];
static unsigned        g_kbd_head = 0; /* write index */
static unsigned        g_kbd_tail = 0; /* read  index */
static pthread_mutex_t g_kbd_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_kbd_cv   = PTHREAD_COND_INITIALIZER;

static void kbd_push(char c)
{
    pthread_mutex_lock(&g_kbd_mtx);
    unsigned next = (g_kbd_head + 1) % sizeof(g_kbd_buf);
    if (next != g_kbd_tail) {           /* drop if full */
        g_kbd_buf[g_kbd_head] = c;
        g_kbd_head = next;
        pthread_cond_signal(&g_kbd_cv);
    }
    pthread_mutex_unlock(&g_kbd_mtx);
}

static int kbd_pop()
{
    pthread_mutex_lock(&g_kbd_mtx);
    while (g_kbd_head == g_kbd_tail)
        pthread_cond_wait(&g_kbd_cv, &g_kbd_mtx);
    char c = g_kbd_buf[g_kbd_tail];
    g_kbd_tail = (g_kbd_tail + 1) % sizeof(g_kbd_buf);
    pthread_mutex_unlock(&g_kbd_mtx);
    return (unsigned char)c;
}

/* Non-blocking variant: returns -1 immediately if buffer is empty. */
int kbd_try_pop()
{
    pthread_mutex_lock(&g_kbd_mtx);
    if (g_kbd_head == g_kbd_tail) {
        pthread_mutex_unlock(&g_kbd_mtx);
        return -1;
    }
    char c = g_kbd_buf[g_kbd_tail];
    g_kbd_tail = (g_kbd_tail + 1) % sizeof(g_kbd_buf);
    pthread_mutex_unlock(&g_kbd_mtx);
    return (unsigned char)c;
}

/* readline getc hook — reads from ring buffer instead of stdin */
static int rl_getc_buf(FILE *) { return kbd_pop(); }

/* ---- stdin monitor thread ---- */
static void *stdin_monitor(void *arg)
{
    const bool remote = *static_cast<bool *>(arg);
    char c;
    l4_uint64_t cr_deadline = 0;
    for (;;) {
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            // A remote console reports a hangup even when the main thread is
            // waiting for login input or a foreground command.
            if (remote && n < 0 && errno == ENODEV) _exit(0);
            break;
        }
        // Accept CR, LF and CRLF, including a pair split across reads.
        bool skip = c == '\n' && cr_deadline && l4_kip_clock(l4re_kip()) < cr_deadline;
        cr_deadline = 0;
        if (skip) continue;
        if (c == '\r') {
            cr_deadline = l4_kip_clock(l4re_kip()) + 20000;
            c = '\n';
        }
        if ((unsigned char)c == 3) {
            g_shell_interrupt = 1;
            if (!g_cmd_running)
                kbd_push(c); /* at readline prompt: let readline raise SIGINT */
        } else {
            kbd_push(c);
        }
    }
    return nullptr;
}

/* ---- SIGINT handler ---- */
static sigjmp_buf            g_shell_jmp;
static volatile sig_atomic_t g_shell_jmp_active = 0;

static void handle_sigint(int)
{
    g_shell_interrupt = 1;
    if (g_shell_jmp_active)
        siglongjmp(g_shell_jmp, 1);
}

/* ---- Login ---- */
/* Credentials are no longer compiled into the shell: native_shell asks the
 * authd server (Auth_svr) to verify them over IPC.  The shell binary holds no
 * password and never compares one itself (decompose-native_shell step ②). */
static constexpr int MAX_LOGIN_ATTEMPTS = 3;

static void wait_for_service(char const *name, l4_uint64_t deadline)
{
    if (l4_kip_clock(l4re_kip()) >= deadline) return;
    auto service = L4Re::Env::env()->get_cap<void>(name);
    if (!service.is_valid()) return;
    auto until = l4_timeout_abs(deadline, 2);
    if (!service_responding(service.cap(), l4_timeout(until, until)))
        klog_warn(KLOG_SHELL, "%s startup not confirmed", name);
}

// The boot console shares its serial line with service logs. Use one deadline
// for the whole startup handshake so a failed service cannot block the prompt.
static void announce_shell(bool remote)
{
    constexpr l4_uint64_t boot_timeout_us = 1000000;
    auto deadline = l4_kip_clock(l4re_kip()) + boot_timeout_us;
    if (!remote) {
        auto ready = L4Re::Env::env()->get_cap<L4::Semaphore>("drivers_ready");
        if (ready.is_valid() &&
            l4_error(ready->down(l4_timeout(L4_IPC_TIMEOUT_0, l4_timeout_abs(deadline, 2)))) < 0)
            klog_warn(KLOG_SHELL, "driver startup not confirmed");
        wait_for_service("authd", deadline);
        wait_for_service("spawnd", deadline);
    }
    klog_info(KLOG_KERN, "shell ready");
    klog_flush();
    // syslogd accepts send-only log messages. A reply from its single server
    // loop orders the prompt after the last accepted write and ext4 close.
    if (!remote) wait_for_service("syslogd", deadline);
}

/* Ask authd whether (user, pass) is valid.  Fail closed: if authd is
 * unavailable, deny — the shell has no fallback credential of its own. */
static bool auth_check(const char *user, const char *pass)
{
    static L4::Cap<Auth_svr> authd;
    if (!authd.is_valid())
        authd = L4Re::Env::env()->get_cap<Auth_svr>("authd");
    if (!authd.is_valid()) {
        klog_err(KLOG_KERN, "login: authd unavailable — denying");
        return false;
    }
    long r = authd->authenticate(
        L4::Ipc::Array<char const>(strlen(user), user),
        L4::Ipc::Array<char const>(strlen(pass), pass));
    return r == L4_EOK;
}

// Disable kernel echo before accepting input. Readline and the login editor
// own the display. Use the Vcon API directly, without the libc TCSETS stub.
static bool setup_serial_input()
{
    auto log = L4Re::Env::env()->log();
    l4_vcon_attr_t attr{};
    if (!log.is_valid() || l4_error(l4_vcon_get_attr(log.cap(), &attr)) < 0)
        return false;
    attr.l_flags &= ~L4_VCON_ECHO;
    attr.i_flags &= ~(L4_VCON_ICRNL | L4_VCON_INLCR | L4_VCON_IGNCR);
    return l4_error(l4_vcon_set_attr(log.cap(), &attr)) >= 0;
}

static void read_login_line(char *buf, int maxlen, bool show_star, bool local_echo)
{
    int i = 0;
    for (;;) {
        int c = kbd_pop();
        if (c == '\n' || c == '\r') {
            if (show_star || local_echo) { putchar('\n'); fflush(stdout); }
            break;
        } else if ((c == '\b' || c == 127) && i > 0) {
            i--;
            // vcon already echoed \b (cursor moved back over the last char/*)
            fputs(local_echo ? "\b \b" : " \b", stdout); fflush(stdout);
        } else if (i < maxlen - 1 && c >= 0x20) {
            buf[i++] = (char)c;
            if (local_echo) {
                putchar(show_star ? '*' : c);
                fflush(stdout);
            } else if (show_star) {
                // vcon echoed the real char; overwrite it with * via \b
                printf("\b*"); fflush(stdout);
            }
        }
    }
    buf[i] = '\0';
}

/* Username of the successfully-authenticated session (filled by do_login). */
static char g_login_user[64] = "";

const char *shell_user() { return g_login_user; }

static bool do_login(bool local_echo)
{
    char user[64], pass[64];
    for (int attempt = 0; attempt < MAX_LOGIN_ATTEMPTS; attempt++) {
        printf("login: "); fflush(stdout);
        read_login_line(user, sizeof(user), false, local_echo);
        /* A bare Enter re-prompts without consuming a login attempt. */
        if (user[0] == '\0') { attempt--; continue; }
        printf("Password: "); fflush(stdout);
        read_login_line(pass, sizeof(pass), true, local_echo);
        if (auth_check(user, pass)) {
            snprintf(g_login_user, sizeof(g_login_user), "%s", user);
            return true;
        }
        printf("Login incorrect\n\n");
    }
    return false;
}

static char hostname[64] = "turingos";

static void start_session()
{
    // Diskless boards have private RAM mounts. Create no accounts or
    // credentials here; authentication remains the responsibility of authd.
    if (!L4Re::Env::env()->get_cap<void>("ext4").is_valid()) {
        for (auto dir : {"/etc/network", "/opt/apps", "/var/cache", "/var/lib", "/var/log"})
            mkdir(dir, 0755);
        if (FILE *f = fopen("/etc/hostname", "w")) {
            fputs("turingos\n", f);
            fclose(f);
        }
    }
    const char valid[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_";
    if (FILE *f = fopen("/etc/hostname", "r")) {
        char line[sizeof(hostname) + 2];
        if (fgets(line, sizeof(line), f)) {
            size_t n = strcspn(line, "\r\n");
            if (n && n < sizeof(hostname) && strspn(line, valid) == n) {
                line[n] = 0;
                strcpy(hostname, line);
            }
        }
        fclose(f);
    }

    char home[80] = "/root";
    if (strcmp(g_login_user, "root")) {
        strcpy(home, "/home");
        if (*g_login_user && *g_login_user != '.' && !g_login_user[strspn(g_login_user, valid)]) {
            snprintf(home, sizeof(home), "/home/%s", g_login_user);
            if (mkdir(home, 0700) && errno != EEXIST) strcpy(home, "/home");
        }
    }
    struct stat st;
    if (stat(home, &st) || !S_ISDIR(st.st_mode) || chdir(home)) {
        printf("shell: cannot enter %s, using /\n", home);
        strcpy(home, "/");
        chdir(home);
    }
    setenv("USER", g_login_user, 1);
    setenv("HOME", home, 1);
    setenv("PWD", home, 1);
    setenv("PATH", "/bin:/rom", 1);
}

static const char *session_prompt()
{
    static char prompt[440];
    char cwd[256];
    if (!getcwd(cwd, sizeof(cwd))) strcpy(cwd, "?");
    const char *home = getenv("HOME");
    size_t n = home ? strlen(home) : 0;
    bool local = n > 1 && !strncmp(home, cwd, n) && (!cwd[n] || cwd[n] == '/');
    snprintf(prompt, sizeof(prompt), "%s@%s:%s%s%c ", g_login_user, hostname,
             local ? "~" : "", local ? cwd + n : cwd, !strcmp(g_login_user, "root") ? '#' : '$');
    for (char *p = prompt; *p; ++p)
        if ((unsigned char)*p < 32 || *p == 127) *p = '?';
    return prompt;
}

/* ---- Parse line into argv ---- */
static int parse_line(char *line, char **argv, bool *operators, int max_args)
{
    static char buf[MAX_LINE + 128];
    if (strlen(line) >= MAX_LINE) { puts("shell: line too long"); return 0; }
    char *out = buf;
    char *p   = line;
    int   argc = 0;

    auto space = [](char c) { return c == ' ' || c == '\t'; };
    auto separator = [&](char c) { return !c || space(c) || strchr("|&<>", c); };
    auto append = [&](const char *data, size_t n) {
        if (n > sizeof(buf) - size_t(out - buf)) return false;
        memcpy(out, data, n);
        out += n;
        return true;
    };
    while (*p && argc < max_args - 1) {
        while (space(*p)) ++p;
        if (!*p) break;
        operators[argc] = strchr("|&<>", *p) != nullptr;
        argv[argc++] = out;
        if (operators[argc - 1]) {
            size_t n = *p == '>' && p[1] == '>' ? 2 : 1;
            if (!append(p, n)) goto overflow;
            p += n;
        } else {
            if (*p == '~' && (p[1] == '/' || separator(p[1]))) {
                auto home = getenv("HOME");
                if (home && !append(home, strlen(home))) goto overflow;
                ++p;
            }
            char quote = 0;
            while (*p && (quote || !separator(*p))) {
                if (quote && *p == quote) { quote = 0; ++p; continue; }
                if (!quote && (*p == '\'' || *p == '"')) { quote = *p++; continue; }
                if (quote != '\'' && *p == '$') {
                    size_t n = strspn(p + 1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
                    if (n) {
                        char saved = p[n + 1];
                        p[n + 1] = 0;
                        auto value = getenv(p + 1);
                        p[n + 1] = saved;
                        if (value && !append(value, strlen(value))) goto overflow;
                        p += n + 1;
                        continue;
                    }
                }
                if (quote != '\'' && *p == '\\' && p[1]) ++p;
                if (!append(p++, 1)) goto overflow;
            }
        }
        if (!append("", 1)) goto overflow;
    }
    if (*p) { puts("shell: too many arguments"); return 0; }
    argv[argc] = nullptr;
    return argc;
overflow:
    puts("shell: expanded line too long");
    return 0;
}

// Enumerate the binaries in this image for both help and readline completion.
char *next_rom_program(const char *prefix, bool first)
{
    static DIR *dir;
    if (first) {
        if (dir) closedir(dir);
        dir = L4Re::Env::env()->get_cap<void>("spawnd").is_valid() ? opendir("/bin") : nullptr;
    }
    if (!dir) return nullptr;
    size_t length = strlen(prefix);
    while (auto entry = readdir(dir)) {
        const char *name = entry->d_name;
        if (name[0] == '.' || strncmp(name, prefix, length)) continue;
        return strdup(name);
    }
    closedir(dir);
    dir = nullptr;
    return nullptr;
}

static char *command_generator(const char *text, int state)
{
    static int idx;
    static bool first_rom;
    if (!state) { idx = 0; first_rom = true; }
    while (idx < num_commands) {
        const char *name = commands[idx++].name;
        if (strncmp(name, text, strlen(text)) == 0) return strdup(name);
    }
    char *name = next_rom_program(text, first_rom);
    first_rom = false;
    return name;
}

static char **shell_completion(const char *text, int start, int end)
{
    (void)end;
    if (start == 0) {
        rl_attempted_completion_over = 1;
        return rl_completion_matches(text, command_generator);
    }
    return nullptr;
}

int main(int argc, char const* const* argv)
{
    // Parse the AUX vector (follows envp in the startup stack) to get l4re_aux.
    auto auxp = &argv[argc] + 1;
    while (*auxp) ++auxp;   // skip past envp
    ++auxp;                  // skip past envp's NULL
    auto *sentinel = reinterpret_cast<char const*>(0xf0);
    while (*auxp) {
        if (*auxp == sentinel)
            l4re_aux = reinterpret_cast<l4re_aux_t const*>(auxp[1]);
        auxp += 2;
    }

    /* Start stdin monitor thread (detached, runs for shell lifetime) */
    pthread_t mon;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    bool remote = argc == 2 && strcmp(argv[1], "--no-console-echo") == 0;
    bool local_echo = remote || setup_serial_input();
    if (pthread_create(&mon, &attr, stdin_monitor, &remote))
        return 1;
    pthread_attr_destroy(&attr);

    klog_init(KLOG_FILE_PATH);
    klog_dbg(KLOG_SHELL, "native_shell starting");

    int r = Devfs::init();
    if (r < 0)
        klog_err(KLOG_KERN, "devfs: mount failed (%d)", r);
    else
        klog_info(KLOG_FS, "mounted devfs at /dev");
    setup_devices();

    /* Networking is no longer in the shell: the netd server owns the NIC + the
     * TCP/IP stack, and net commands are standalone tools (run rom/<tool>).
     * native_shell links no lwIP and holds no sigma0. */

    // Initialize shell-exec: set up programs library
    auto* env = L4Re::Env::env();
    auto programs_ns = env->get_cap<L4Re::Namespace>("programs");
    if (programs_ns.is_valid()) {
        File_resolver::set_programs_library(programs_ns);
        klog_info(KLOG_KERN, "shell-exec: programs library ready");
    } else {
        klog_dbg(KLOG_SHELL, "optional programs namespace absent, using ROM");
    }

    signal(SIGINT, handle_sigint);
    rl_catch_signals             = 1;
    rl_getc_function             = rl_getc_buf;
    rl_attempted_completion_function = shell_completion;
    /* L4Re vcon TCSETS ioctl is a stub that corrupts uclibc's malloc heap.
     * Disable readline's terminal prep entirely — raw chars arrive via our
     * kbd ring buffer, so cooked-mode terminal setup is neither needed nor safe. */
    rl_prep_term_function        = nullptr;
    rl_deprep_term_function      = nullptr;
    // Redraw the edited line and clear any deleted suffix.
    rl_redisplay_function = []() {
        const char *prompt = rl_display_prompt ? rl_display_prompt : "";
        write(STDOUT_FILENO, "\r", 1);
        write(STDOUT_FILENO, prompt, strlen(prompt));
        write(STDOUT_FILENO, rl_line_buffer, rl_end);
        write(STDOUT_FILENO, "\033[K", 3);          // erase to end of line
        for (int i = rl_point; i < rl_end; i++)    // reposition cursor
            write(STDOUT_FILENO, "\b", 1);
    };

    announce_shell(remote);

    printf("\nTuringOS 1.0 (ttyS0)\n\n");
    for (;;) {
        if (do_login(local_echo)) break;
        printf("Too many login failures. Try again.\n\n");
    }
    start_session();
    klog_info(KLOG_SHELL, "login ok");
    klog_flush();
    printf("\nWelcome, %s!\n", g_login_user);
    printf("Type 'help' for available commands.\n\n");

    /* Heap probe: if this crashes, the heap is corrupted before readline. */
    { void *p = malloc(128); if (p) { memset(p, 0, 128); free(p); } }
    if (l4_boot_verbose()) { printf("[heap probe OK]\n"); fflush(stdout); }

    char  *line = nullptr;
    char  *cmd_argv[MAX_ARGS];
    int    cmd_argc;
    bool operators[MAX_ARGS];

    for (;;) {
        g_shell_interrupt  = 0;
        g_cmd_running      = false;
        g_shell_jmp_active = 1;

        if (sigsetjmp(g_shell_jmp, 1) != 0) {
            if (line) { free(line); line = nullptr; }
            rl_free_line_state();
            rl_cleanup_after_signal();
            putchar('\n');
            fflush(stdout);
            g_shell_interrupt  = 0;
            g_shell_jmp_active = 0;
            continue;
        }

        line = readline(session_prompt());
        g_shell_jmp_active = 0;

        if (!line) {
            printf("\nGoodbye.\n");
            break;
        }

        if (local_echo) {
            putchar('\n');
            fflush(stdout);
        }
        if (*line)
            add_history(line);

        cmd_argc = parse_line(line, cmd_argv, operators, MAX_ARGS);
        if (cmd_argc == 0) {
            free(line); line = nullptr;
            continue;
        }

        g_cmd_running = true;
        if (shell_pipeline(cmd_argc,cmd_argv,operators)) {
            g_cmd_running = false; free(line); line=nullptr; continue;
        }
        // Detect '&'  (background) and '>' / '>>' (redirection), strip from argv
        const char *redir_path = nullptr;
        bool redir_append = false;
        bool background = false;
        int new_argc = 0;
        for (int i = 0; i < cmd_argc; i++) {
            if (operators[i] && (strcmp(cmd_argv[i], ">") == 0 || strcmp(cmd_argv[i], ">>") == 0)
                && i + 1 < cmd_argc) {
                redir_path   = cmd_argv[i + 1];
                redir_append = (cmd_argv[i][1] == '>');   // ">>" => append
                i++;
            } else if (operators[i] && strcmp(cmd_argv[i], "&") == 0) {
                background = true;
            } else {
                cmd_argv[new_argc++] = cmd_argv[i];
            }
        }
        cmd_argv[new_argc] = nullptr;
        cmd_argc = new_argc;
        if (!cmd_argc) {
            puts("shell: missing command");
            g_cmd_running = false;
            free(line);
            line = nullptr;
            continue;
        }
        g_run_background = background;

        // Set up redirection: open file, save old stdout fd, dup2
        int saved_stdout = -1;
        int redir_fd     = -1;
        if (redir_path) {
            fflush(stdout);
            int oflags = O_WRONLY | O_CREAT
                       | (redir_append ? O_APPEND : O_TRUNC);
            redir_fd = open(redir_path, oflags, 0644);
            if (redir_fd >= 0) saved_stdout = dup(STDOUT_FILENO);
            if (redir_fd < 0 || saved_stdout < 0 || dup2(redir_fd, STDOUT_FILENO) < 0) {
                perror(redir_path);
                if (redir_fd >= 0) close(redir_fd);
                if (saved_stdout >= 0) close(saved_stdout);
                g_cmd_running = false;
                free(line);
                line = nullptr;
                continue;
            }
        }

        g_shell_interrupt = 0;
        g_cmd_running     = true;

        bool found = false;
        for (int i = 0; i < num_commands; i++) {
            if (strcmp(cmd_argv[0], commands[i].name) == 0) {
                commands[i].func(cmd_argc, cmd_argv);
                found = true;
                break;
            }
        }
        if (!found) {
            /* Not a builtin — try to run it as a program (rom/<cmd>), so the
             * migrated net tools etc. work by name (ifconfig == run rom/ifconfig). */
            if (!shell_try_exec(cmd_argc, cmd_argv)) {
                klog_warn(KLOG_SHELL, "command not found: %s", cmd_argv[0]);
                printf("%s: command not found\n", cmd_argv[0]);
            }
        }

        g_cmd_running = false;

        // Restore stdout after redirection
        if (redir_path && saved_stdout >= 0) {
            fflush(stdout);
            dup2(saved_stdout, STDOUT_FILENO);
            close(saved_stdout);
        }
        if (redir_fd >= 0)
            close(redir_fd);

        if (g_shell_interrupt) {
            putchar('\n');
            fflush(stdout);
        }

        free(line);
        line = nullptr;
    }

    return 0;
}

