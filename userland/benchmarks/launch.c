/*
 * bench_launch — AvoryOS process-launch benchmark.
 *
 * Breaks "how long does it take to start a program" into the pieces that
 * add up to a desktop session start (Cinnamon: Xorg, cinnamon-session, the
 * csd-* daemons, muffin/cinnamon, cjs and python helpers):
 *
 *   kernel   fork/vfork/posix_spawn, execve of a tiny static ELF, shebang,
 *            big environments, fork of a large parent, and the syscalls the
 *            dynamic loader issues (ENOENT path probes, open/stat/pread,
 *            ld.so-style segment mapping, file/COW/anon page faults, mprotect,
 *            mmap with many VMAs, getdents, readlink /proc/self/exe).
 *   ldso     dynamic exec to main(); per real binary: ld.so map-only
 *            (LD_TRACE_LOADED_OBJECTS), full dependency load+relocate in a
 *            fresh process, and glibc's own LD_DEBUG=statistics breakdown.
 *   dlopen   fresh-process dlopen(RTLD_NOW) of each big desktop library,
 *            plus dlsym hit/miss and dlopen refcount fast path.
 *   apps     end-to-end spawn→exit of real commands (true, sh, python3,
 *            python3+Gtk, cjs, gsettings, fc-match, cinnamon/muffin/nemo/
 *            cinnamon-session/csd/Xorg --version).
 *   parallel the same launches done W at a time, like a session start.
 *
 * Output is line-oriented and greppable: LATENCY (same format as
 * bench_desktop), COLD, LDSO, INFO, RESULT ... status=SKIP|ERROR|WARN, then a
 * human summary table. scripts/bench/compare-launch.py diffs two logs (e.g.
 * AvoryOS vs. the same binary on a Linux host).
 *
 * Usage:
 *   bench_launch [all|kernel|ldso|dlopen|apps|parallel ...] [-n N] [--quick]
 *                [--cold] [--raw]
 *   bench_launch cmd [-n N] [--cold] -- /path/to/prog args...
 *
 *   -n N     samples for app / ldso / dlopen tests (default 10)
 *   --quick  fewer samples everywhere (smoke run)
 *   --cold   sync + drop_caches before each app/library's first run and
 *            report it as a COLD line (needs root; boot is mostly cold)
 *   --raw    also print every sample (SAMPLE lines)
 *   BENCH_LAUNCH_LIBS=a:b:c   override the dlopen library list
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <inttypes.h>
#include <limits.h>
#include <link.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __x86_64__
#include <x86intrin.h>
#endif

extern char **environ;

#define PAGE 4096UL
#define APP_TIMEOUT_S 60
#define MAX_NEEDED 64
#define MAX_SUMMARY 512

static unsigned n_apps = 10, n_spawn = 300, n_micro = 2000;
static int opt_cold, opt_raw;
static int errors, warnings;
static unsigned workers = 4;
static int devnull = -1;
static char self_path[PATH_MAX], tiny_path[PATH_MAX], script_path[PATH_MAX];
static double tsc_per_ns;

/* ------------------------------------------------------------------------
 * Timing, reporting
 * --------------------------------------------------------------------- */
static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

struct summary {
    char name[96];
    size_t n;
    double p50, mean, p90;
    double cold; /* <0 when not measured */
};
static struct summary sums[MAX_SUMMARY];
static size_t nsums;

static struct summary *summary_for(const char *name)
{
    for (size_t i = 0; i < nsums; i++)
        if (!strcmp(sums[i].name, name))
            return &sums[i];
    if (nsums == MAX_SUMMARY)
        return NULL;
    struct summary *s = &sums[nsums++];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->cold = -1;
    return s;
}

static void fail(const char *name, const char *what)
{
    printf("RESULT name=%s status=ERROR errno=%d message=%s%s%s\n", name, errno,
           strerror(errno), what ? " detail=" : "", what ? what : "");
    errors++;
}

static void skip(const char *name, const char *reason)
{
    printf("RESULT name=%s status=SKIP reason=%s\n", name, reason);
}

static void info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("INFO ", stdout);
    vprintf(fmt, ap);
    fputc('\n', stdout);
    va_end(ap);
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static size_t pct(size_t n, unsigned p) { return (n * p + 99) / 100 - 1; }

/* v is in nanoseconds; sorted in place. Returns p50 in ns. */
static uint64_t stats(const char *name, uint64_t *v, size_t n)
{
    if (!n) {
        skip(name, "no_samples");
        return 0;
    }
    long double sum = 0;
    for (size_t i = 0; i < n; i++) {
        sum += v[i];
        if (opt_raw)
            printf("SAMPLE name=%s index=%zu ns=%" PRIu64 "\n", name, i, v[i]);
    }
    qsort(v, n, sizeof(*v), cmp_u64);
    double mean = (double)(sum / n);
    printf("LATENCY name=%s unit=us count=%zu min=%.3f mean=%.3f p50=%.3f "
           "p90=%.3f p95=%.3f p99=%.3f max=%.3f\n",
           name, n, v[0] / 1e3, mean / 1e3, v[pct(n, 50)] / 1e3,
           v[pct(n, 90)] / 1e3, v[pct(n, 95)] / 1e3, v[pct(n, 99)] / 1e3,
           v[n - 1] / 1e3);
    fflush(stdout);
    struct summary *s = summary_for(name);
    if (s) {
        s->n = n;
        s->p50 = v[pct(n, 50)] / 1e3;
        s->mean = mean / 1e3;
        s->p90 = v[pct(n, 90)] / 1e3;
    }
    return v[pct(n, 50)];
}

static void cold_result(const char *name, uint64_t ns)
{
    printf("COLD name=%s unit=us value=%.3f\n", name, ns / 1e3);
    struct summary *s = summary_for(name);
    if (s)
        s->cold = ns / 1e3;
}

static uint64_t *samples(size_t n)
{
    uint64_t *v = calloc(n ? n : 1, sizeof(*v));
    if (!v) {
        perror("calloc");
        exit(1);
    }
    return v;
}

static void section(const char *name)
{
    printf("\nSECTION name=%s\n", name);
    fflush(stdout);
}

static int drop_caches(void)
{
    static int warned;
    sync();
    int fd = open("/proc/sys/vm/drop_caches", O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, "3", 1) != 1) {
        if (!warned++)
            info("cold_mode=unavailable errno=%d (%s) — need root and "
                 "/proc/sys/vm/drop_caches; cold numbers are really warm",
                 errno, strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

/* ------------------------------------------------------------------------
 * Process spawning / reaping with timeout and child rusage
 * --------------------------------------------------------------------- */
static volatile sig_atomic_t alarmed;
static void on_alarm(int sig) { (void)sig; alarmed = 1; }

struct run {
    uint64_t ns;      /* spawn call → reaped */
    uint64_t main_ns; /* spawn call → child's main(), if reported */
    long minflt, majflt;
    int status;
    int timed_out;
};

static int reap(pid_t pid, struct run *r, unsigned timeout_s)
{
    /* zeroed: a kernel that ignores wait4's rusage must read as 0, not as
     * stack garbage */
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    int st = 0, killed = 0;
    alarmed = 0;
    if (timeout_s)
        alarm(timeout_s);
    for (;;) {
        pid_t p = wait4(pid, &st, 0, &ru);
        if (p == pid)
            break;
        if (p < 0 && errno == EINTR) {
            if (alarmed && !killed) {
                kill(pid, SIGKILL);
                killed = 1;
            }
            continue;
        }
        alarm(0);
        return -1;
    }
    alarm(0);
    if (r) {
        r->status = st;
        r->minflt = ru.ru_minflt;
        r->majflt = ru.ru_majflt;
        r->timed_out = killed;
    }
    return killed ? -2 : 0;
}

enum spawn_mode { SP_FORK, SP_VFORK, SP_SPAWN };

/* Spawns argv, waits for it. quiet: stdout+stderr → /dev/null. ts_fd >= 0:
 * read one uint64 CLOCK_MONOTONIC stamp the child writes into it. */
static int run_once(enum spawn_mode mode, char *const argv[], char *const envp[],
                    int quiet, int ts_rd, int ts_wr, unsigned timeout_s,
                    struct run *r)
{
    memset(r, 0, sizeof(*r));
    pid_t pid = -1;
    fflush(NULL);
    uint64_t t0 = now_ns();
    if (mode == SP_SPAWN) {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        if (quiet) {
            posix_spawn_file_actions_adddup2(&fa, devnull, 1);
            posix_spawn_file_actions_adddup2(&fa, devnull, 2);
        }
        if (ts_rd >= 0)
            posix_spawn_file_actions_addclose(&fa, ts_rd);
        int e = posix_spawn(&pid, argv[0], &fa, NULL, argv, envp);
        posix_spawn_file_actions_destroy(&fa);
        if (e) {
            errno = e;
            return -1;
        }
    } else {
        pid = mode == SP_VFORK ? vfork() : fork();
        if (pid < 0)
            return -1;
        if (!pid) {
            if (quiet) {
                dup2(devnull, 1);
                dup2(devnull, 2);
            }
            if (!argv)
                _exit(0);
            execve(argv[0], argv, envp);
            _exit(127);
        }
    }
    if (ts_wr >= 0)
        close(ts_wr);
    int rc = reap(pid, r, timeout_s);
    r->ns = now_ns() - t0;
    if (ts_rd >= 0) {
        uint64_t t = 0;
        if (read(ts_rd, &t, sizeof(t)) == sizeof(t) && t >= t0)
            r->main_ns = t - t0;
        close(ts_rd);
    }
    return rc;
}

static int exited_ok(const struct run *r)
{
    return WIFEXITED(r->status) && WEXITSTATUS(r->status) == 0;
}

/* Runs fn in a fresh forked child that reports three numbers back. */
typedef int (*child_fn)(void *arg, uint64_t out[3]);
static int fresh_child(child_fn fn, void *arg, uint64_t out[3])
{
    int p[2];
    if (pipe2(p, O_CLOEXEC))
        return -1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (!pid) {
        close(p[0]);
        uint64_t o[3] = {0, 0, 0};
        int rc = fn(arg, o);
        fflush(stdout);
        if (!rc && write(p[1], o, sizeof(o)) != sizeof(o))
            rc = 3;
        _exit(rc ? 2 : 0);
    }
    close(p[1]);
    ssize_t got = read(p[0], out, 3 * sizeof(uint64_t));
    close(p[0]);
    struct run r;
    if (reap(pid, &r, APP_TIMEOUT_S) || !exited_ok(&r) ||
        got != 3 * sizeof(uint64_t)) {
        errno = r.timed_out ? ETIMEDOUT : ECHILD;
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * Helpers: tiny static ELF, env, files, ELF dynamic section parsing
 * --------------------------------------------------------------------- */
static int write_tiny_elf(const char *dir)
{
    /* _start: mov eax,60; xor edi,edi; syscall */
    static const unsigned char code[] = {0xb8, 0x3c, 0, 0, 0, 0x31,
                                         0xff, 0x0f, 0x05};
    unsigned char img[sizeof(Elf64_Ehdr) + sizeof(Elf64_Phdr) + sizeof(code)];
    memset(img, 0, sizeof(img));
    Elf64_Ehdr *eh = (Elf64_Ehdr *)img;
    Elf64_Phdr *ph = (Elf64_Phdr *)(img + sizeof(*eh));
    const uint64_t base = 0x400000;
    memcpy(eh->e_ident, ELFMAG, SELFMAG);
    eh->e_ident[EI_CLASS] = ELFCLASS64;
    eh->e_ident[EI_DATA] = ELFDATA2LSB;
    eh->e_ident[EI_VERSION] = EV_CURRENT;
    eh->e_type = ET_EXEC;
    eh->e_machine = EM_X86_64;
    eh->e_version = EV_CURRENT;
    eh->e_entry = base + sizeof(*eh) + sizeof(*ph);
    eh->e_phoff = sizeof(*eh);
    eh->e_ehsize = sizeof(*eh);
    eh->e_phentsize = sizeof(*ph);
    eh->e_phnum = 1;
    ph->p_type = PT_LOAD;
    ph->p_flags = PF_R | PF_X;
    ph->p_vaddr = ph->p_paddr = base;
    ph->p_filesz = ph->p_memsz = sizeof(img);
    ph->p_align = PAGE;
    memcpy(img + sizeof(*eh) + sizeof(*ph), code, sizeof(code));

    snprintf(tiny_path, sizeof(tiny_path), "%s/bench-launch-tiny-XXXXXX", dir);
    int fd = mkstemp(tiny_path);
    if (fd < 0)
        return -1;
    int ok = write(fd, img, sizeof(img)) == (ssize_t)sizeof(img) &&
             !fchmod(fd, 0755);
    close(fd);
    if (!ok)
        return -1;

    snprintf(script_path, sizeof(script_path), "%s/bench-launch-sh-XXXXXX", dir);
    fd = mkstemp(script_path);
    if (fd < 0)
        return -1;
    char line[PATH_MAX + 8];
    int len = snprintf(line, sizeof(line), "#!%s\n", tiny_path);
    ok = write(fd, line, len) == len && !fchmod(fd, 0755);
    close(fd);
    return ok ? 0 : -1;
}

static void cleanup_files(void)
{
    if (tiny_path[0])
        unlink(tiny_path);
    if (script_path[0])
        unlink(script_path);
}

/* environ + extra entries (NULL-terminated, caller frees array only). */
static char **env_with(const char *const *extra, size_t n_extra)
{
    size_t n = 0;
    while (environ && environ[n])
        n++;
    char **e = calloc(n + n_extra + 1, sizeof(*e));
    if (!e)
        exit(1);
    size_t k = 0;
    for (size_t i = 0; i < n_extra; i++)
        e[k++] = (char *)extra[i];
    for (size_t i = 0; i < n; i++)
        e[k++] = environ[i];
    return e;
}

static const char *const lib_dirs[] = {
    "/usr/lib", "/usr/lib64", "/lib", "/lib64", "/usr/lib/x86_64-linux-gnu",
    "/usr/lib/muffin", "/usr/lib/cinnamon", NULL};

/* Resolves a library spec: absolute path, "glob:<pattern>", or soname
 * searched in lib_dirs. Returns 0 with out filled. */
static int find_lib(const char *spec, char *out, size_t len)
{
    if (!strncmp(spec, "glob:", 5)) {
        glob_t g;
        int ok = !glob(spec + 5, 0, NULL, &g) && g.gl_pathc;
        if (ok)
            snprintf(out, len, "%s", g.gl_pathv[0]);
        globfree(&g);
        return ok ? 0 : -1;
    }
    if (spec[0] == '/') {
        snprintf(out, len, "%s", spec);
        return access(out, R_OK);
    }
    for (int i = 0; lib_dirs[i]; i++) {
        snprintf(out, len, "%s/%s", lib_dirs[i], spec);
        if (!access(out, R_OK))
            return 0;
    }
    return -1;
}

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* Clean a name for use in a result key: [A-Za-z0-9_.-] only. */
static void key_of(const char *in, char *out, size_t len)
{
    size_t k = 0;
    for (; *in && k + 1 < len; in++) {
        char c = *in;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        out[k++] = ok ? c : '_';
    }
    out[k] = 0;
}

struct elf_map {
    void *base;
    size_t size;
};

static int map_file(const char *path, struct elf_map *m)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        close(fd);
        errno = ENOEXEC;
        return -1;
    }
    m->size = st.st_size;
    m->base = mmap(NULL, m->size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m->base == MAP_FAILED)
        return -1;
    const Elf64_Ehdr *eh = m->base;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > m->size) {
        munmap(m->base, m->size);
        errno = ENOEXEC;
        return -1;
    }
    return 0;
}

static const Elf64_Phdr *phdrs(const struct elf_map *m)
{
    return (const Elf64_Phdr *)((char *)m->base +
                                ((const Elf64_Ehdr *)m->base)->e_phoff);
}

static int vaddr_to_off(const struct elf_map *m, uint64_t va, uint64_t *off)
{
    const Elf64_Ehdr *eh = m->base;
    const Elf64_Phdr *ph = phdrs(m);
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && va >= ph[i].p_vaddr &&
            va < ph[i].p_vaddr + ph[i].p_filesz) {
            *off = va - ph[i].p_vaddr + ph[i].p_offset;
            return *off < m->size ? 0 : -1;
        }
    return -1;
}

/* DT_NEEDED of an ELF, resolved through its DT_RUNPATH/DT_RPATH ($ORIGIN
 * expanded) when the file is there, else left as a bare soname. */
static int elf_needed(const char *path, char out[][PATH_MAX], int max)
{
    struct elf_map m;
    if (map_file(path, &m))
        return -1;
    const Elf64_Ehdr *eh = m.base;
    const Elf64_Phdr *ph = phdrs(&m);
    const Elf64_Dyn *dyn = NULL;
    size_t ndyn = 0;
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == PT_DYNAMIC &&
            ph[i].p_offset + ph[i].p_filesz <= m.size) {
            dyn = (const Elf64_Dyn *)((char *)m.base + ph[i].p_offset);
            ndyn = ph[i].p_filesz / sizeof(*dyn);
        }
    uint64_t strtab_va = 0, strtab_off = 0, rp = (uint64_t)-1;
    for (size_t i = 0; dyn && i < ndyn && dyn[i].d_tag != DT_NULL; i++) {
        if (dyn[i].d_tag == DT_STRTAB)
            strtab_va = dyn[i].d_un.d_ptr;
        if (dyn[i].d_tag == DT_RUNPATH ||
            (dyn[i].d_tag == DT_RPATH && rp == (uint64_t)-1))
            rp = dyn[i].d_un.d_val;
    }
    int n = 0;
    if (!dyn || !strtab_va || vaddr_to_off(&m, strtab_va, &strtab_off)) {
        munmap(m.base, m.size);
        return 0; /* static or unparsable: no deps */
    }
    const char *strtab = (const char *)m.base + strtab_off;
    char origin[PATH_MAX], runpath[2048] = "";
    snprintf(origin, sizeof(origin), "%s", path);
    char *slash = strrchr(origin, '/');
    if (slash)
        *slash = 0;
    if (rp != (uint64_t)-1 && strtab_off + rp < m.size)
        snprintf(runpath, sizeof(runpath), "%s", strtab + rp);
    for (size_t i = 0; i < ndyn && dyn[i].d_tag != DT_NULL && n < max; i++) {
        if (dyn[i].d_tag != DT_NEEDED || strtab_off + dyn[i].d_un.d_val >= m.size)
            continue;
        const char *name = strtab + dyn[i].d_un.d_val;
        snprintf(out[n], PATH_MAX, "%s", name);
        char rpcopy[sizeof(runpath)], *save = NULL;
        snprintf(rpcopy, sizeof(rpcopy), "%s", runpath);
        for (char *d = strtok_r(rpcopy, ":", &save); d;
             d = strtok_r(NULL, ":", &save)) {
            char dir[PATH_MAX], cand[PATH_MAX];
            if (!strncmp(d, "$ORIGIN", 7))
                snprintf(dir, sizeof(dir), "%s%s", origin, d + 7);
            else
                snprintf(dir, sizeof(dir), "%s", d);
            if (snprintf(cand, sizeof(cand), "%s/%s", dir, name) <
                    (int)sizeof(cand) &&
                !access(cand, R_OK)) {
                snprintf(out[n], PATH_MAX, "%s", cand);
                break;
            }
        }
        n++;
    }
    munmap(m.base, m.size);
    return n;
}

static int count_objects_cb(struct dl_phdr_info *i, size_t s, void *d)
{
    (void)i;
    (void)s;
    ++*(int *)d;
    return 0;
}
static int count_objects(void)
{
    int n = 0;
    dl_iterate_phdr(count_objects_cb, &n);
    return n;
}

/* ------------------------------------------------------------------------
 * Targets: real programs on the Cinnamon session's start path
 * --------------------------------------------------------------------- */
struct target {
    const char *name;
    const char *argv[8];
    int ldso; /* also analyse its dynamic loading in the ldso section */
};

static const struct target targets[] = {
    {"true", {"/usr/bin/true"}, 0},
    {"sh_c_true", {"/bin/sh", "-c", "true"}, 0},
    {"bash_c_true", {"/usr/bin/bash", "-c", "true"}, 0},
    {"python3", {"/usr/bin/python3", "-c", "pass"}, 1},
    {"python3_import_gi", {"/usr/bin/python3", "-c", "import gi"}, 0},
    {"python3_gtk",
     {"/usr/bin/python3", "-c",
      "import gi; gi.require_version('Gtk', '3.0'); from gi.repository import Gtk"},
     0},
    {"cjs", {"/usr/bin/cjs", "-c", "0"}, 1},
    {"cjs_gtk",
     {"/usr/bin/cjs", "-c", "imports.gi.versions.Gtk = '3.0'; imports.gi.Gtk;"},
     0},
    {"gsettings_get",
     {"/usr/bin/gsettings", "get", "org.cinnamon.desktop.interface", "gtk-theme"},
     1},
    {"fc_match", {"/usr/bin/fc-match", "sans"}, 1},
    {"xorg_version", {"/usr/lib/Xorg", "-version"}, 1},
    /* /usr/bin/cinnamon-session is a sh wrapper around the binary */
    {"cinnamon_session_version", {"/usr/bin/cinnamon-session", "--version"}, 0},
    {"cinnamon_session_binary_version",
     {"/usr/lib/cinnamon-session/cinnamon-session-binary", "--version"}, 1},
    /* runs on every session start; probes GL (needs $DISPLAY) */
    {"cinnamon_session_check_accelerated",
     {"/usr/lib/cinnamon-session/cinnamon-session-check-accelerated"}, 1},
    {"csd_xsettings_help",
     {"/usr/lib/cinnamon-settings-daemon/csd-xsettings", "--help"}, 1},
    {"muffin_version", {"/usr/bin/muffin", "--version"}, 1},
    {"cinnamon_version", {"/usr/bin/cinnamon", "--version"}, 1},
    {"nemo_version", {"/usr/bin/nemo", "--version"}, 1},
};
#define N_TARGETS (sizeof(targets) / sizeof(targets[0]))

static int target_present(const struct target *t)
{
    return !access(t->argv[0], X_OK);
}

/* Libraries the session maps, roughly in dependency order. */
static const char *const default_libs[] = {
    "libglib-2.0.so.0",
    "libgobject-2.0.so.0",
    "libgio-2.0.so.0",
    "libgirepository-2.0.so.0",
    "libX11.so.6",
    "libfreetype.so.6",
    "libfontconfig.so.1",
    "libharfbuzz.so.0",
    "libcairo.so.2",
    "libpango-1.0.so.0",
    "libpangocairo-1.0.so.0",
    "libgdk_pixbuf-2.0.so.0",
    "libgtk-3.so.0",
    "libxapp.so.1",
    "libGL.so.1",
    "libEGL.so.1",
    "libGLX_mesa.so.0",
    "libEGL_mesa.so.0",
    "glob:/usr/lib/libgallium-*.so",
    "glob:/usr/lib/libLLVM-[0-9]*.so",
    "glob:/usr/lib/libpython3.[0-9]*.so.1.0",
    "libcjs.so.0",
    "/usr/lib/muffin/libmuffin-cogl-0.so.0",
    "/usr/lib/muffin/libmuffin-clutter-0.so.0",
    "libmuffin.so.0",
    "/usr/lib/cinnamon/libst.so",
    "/usr/lib/cinnamon/libcinnamon.so",
};

/* ------------------------------------------------------------------------
 * Section: kernel
 * --------------------------------------------------------------------- */
static void bench_spawn(const char *name, enum spawn_mode mode,
                        char *const argv[], char *const envp[], unsigned n)
{
    uint64_t *v = samples(n);
    struct run r;
    run_once(mode, argv, envp, 1, -1, -1, 10, &r); /* warm-up */
    for (unsigned i = 0; i < n; i++) {
        if (run_once(mode, argv, envp, 1, -1, -1, 10, &r) || !exited_ok(&r)) {
            fail(name, argv ? argv[0] : "exit");
            free(v);
            return;
        }
        v[i] = r.ns;
    }
    stats(name, v, n);
    free(v);
}

/* Per-op cost for cheap syscalls: time batches, report ns/op per batch. */
#define BATCH 32
#define MICRO(name, setup, op, teardown)                                       \
    do {                                                                       \
        uint64_t *v_ = samples(n_micro);                                       \
        int bad_ = 0;                                                          \
        setup;                                                                 \
        for (unsigned s_ = 0; s_ < n_micro && !bad_; s_++) {                   \
            uint64_t t_ = now_ns();                                            \
            for (unsigned b_ = 0; b_ < BATCH; b_++) {                          \
                op;                                                            \
            }                                                                  \
            v_[s_] = (now_ns() - t_) / BATCH;                                  \
        }                                                                      \
        teardown;                                                              \
        if (bad_)                                                              \
            fail(name, NULL);                                                  \
        else                                                                   \
            stats(name, v_, n_micro);                                          \
        free(v_);                                                              \
    } while (0)

struct seg {
    uint64_t off, va, filesz, memsz;
    int prot;
};
struct lib_layout {
    char path[PATH_MAX];
    struct seg seg[8];
    int nseg;
    uint64_t span, relro_va, relro_len, file_size;
};

static int lib_layout(const char *path, struct lib_layout *L)
{
    struct elf_map m;
    if (map_file(path, &m))
        return -1;
    memset(L, 0, sizeof(*L));
    snprintf(L->path, sizeof(L->path), "%s", path);
    L->file_size = m.size;
    const Elf64_Ehdr *eh = m.base;
    const Elf64_Phdr *ph = phdrs(&m);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_GNU_RELRO) {
            L->relro_va = ph[i].p_vaddr & ~(PAGE - 1);
            L->relro_len =
                ((ph[i].p_vaddr + ph[i].p_memsz) & ~(PAGE - 1)) - L->relro_va;
        }
        if (ph[i].p_type != PT_LOAD || L->nseg == 8)
            continue;
        struct seg *s = &L->seg[L->nseg++];
        s->off = ph[i].p_offset;
        s->va = ph[i].p_vaddr;
        s->filesz = ph[i].p_filesz;
        s->memsz = ph[i].p_memsz;
        s->prot = (ph[i].p_flags & PF_R ? PROT_READ : 0) |
                  (ph[i].p_flags & PF_W ? PROT_WRITE : 0) |
                  (ph[i].p_flags & PF_X ? PROT_EXEC : 0);
    }
    munmap(m.base, m.size);
    if (!L->nseg) {
        errno = ENOEXEC;
        return -1;
    }
    struct seg *last = &L->seg[L->nseg - 1];
    L->span = ((last->va + last->memsz + PAGE - 1) & ~(PAGE - 1)) -
              (L->seg[0].va & ~(PAGE - 1));
    return 0;
}

/* What _dl_map_object does for one library, minus relocation. Returns the
 * mapping base (caller munmaps span) or MAP_FAILED. */
static char *ldso_map(const struct lib_layout *L, int fd)
{
    const struct seg *s0 = &L->seg[0];
    uint64_t lo = s0->va & ~(PAGE - 1);
    char *base = mmap(NULL, L->span, s0->prot, MAP_PRIVATE, fd,
                      s0->off & ~(PAGE - 1));
    if (base == MAP_FAILED)
        return base;
    char *load = base - lo;
    for (int i = 1; i < L->nseg; i++) {
        const struct seg *s = &L->seg[i];
        uint64_t start = s->va & ~(PAGE - 1);
        uint64_t fend = (s->va + s->filesz + PAGE - 1) & ~(PAGE - 1);
        uint64_t mend = (s->va + s->memsz + PAGE - 1) & ~(PAGE - 1);
        if (fend > start &&
            mmap(load + start, fend - start, s->prot, MAP_PRIVATE | MAP_FIXED,
                 fd, s->off & ~(PAGE - 1)) == MAP_FAILED)
            goto bad;
        if ((s->prot & PROT_WRITE) && s->memsz > s->filesz) {
            /* zero the tail of the last file page (touches it: real ld.so
             * does too), then anonymous bss */
            uint64_t zs = s->va + s->filesz;
            uint64_t zpage = (zs + PAGE - 1) & ~(PAGE - 1);
            if (zpage > zs && zs < fend)
                memset(load + zs, 0, zpage - zs);
            if (mend > fend &&
                mmap(load + fend, mend - fend, s->prot,
                     MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1,
                     0) == MAP_FAILED)
                goto bad;
        }
    }
    if (L->relro_len && mprotect(load + L->relro_va, L->relro_len, PROT_READ))
        goto bad;
    return base;
bad:
    munmap(base, L->span);
    return MAP_FAILED;
}

static void bench_ldso_map_and_faults(const char *lib_spec, unsigned n)
{
    char path[PATH_MAX], name[160], key[96];
    if (find_lib(lib_spec, path, sizeof(path))) {
        snprintf(name, sizeof(name), "kernel.ldso_map.%s", base_name(lib_spec));
        skip(name, "library_not_found");
        return;
    }
    key_of(base_name(path), key, sizeof(key));
    struct lib_layout L;
    if (lib_layout(path, &L)) {
        snprintf(name, sizeof(name), "kernel.ldso_map.%s", key);
        fail(name, path);
        return;
    }
    info("lib=%s file_kib=%" PRIu64 " span_kib=%" PRIu64 " segments=%d "
         "relro_kib=%" PRIu64,
         path, L.file_size / 1024, L.span / 1024, L.nseg, L.relro_len / 1024);

    uint64_t *map_v = samples(n), *open_v = samples(n), *rd_v = samples(n),
             *cow_v = samples(n), *rdpage = samples(n), *cowpage = samples(n);
    uint64_t rx_pages = 0, rw_pages = 0;
    int bad = 0;
    for (unsigned i = 0; i < n && !bad; i++) {
        /* open + ELF header read + fstat, as ld.so does per object */
        uint64_t t = now_ns();
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        char hdr[832];
        struct stat st;
        if (fd < 0 || pread(fd, hdr, sizeof(hdr), 0) != sizeof(hdr) ||
            fstat(fd, &st)) {
            bad = 1;
            break;
        }
        uint64_t t1 = now_ns();
        char *base = ldso_map(&L, fd);
        uint64_t t2 = now_ns();
        close(fd);
        if (base == MAP_FAILED) {
            bad = 1;
            break;
        }
        open_v[i] = t1 - t;
        map_v[i] = t2 - t1;
        /* fault in every page: read for non-writable segments (text, rodata
         * — what executing code does), write for writable ones (what
         * relocation does: COW of .data/.got/.data.rel.ro). */
        volatile char *load = base - (L.seg[0].va & ~(PAGE - 1));
        char sink = 0;
        uint64_t rdt = 0, cowt = 0, rp = 0, wp = 0;
        for (int s = 0; s < L.nseg; s++) {
            const struct seg *sg = &L.seg[s];
            uint64_t a = sg->va & ~(PAGE - 1);
            uint64_t e = (sg->va + sg->filesz + PAGE - 1) & ~(PAGE - 1);
            int w = (sg->prot & PROT_WRITE) != 0;
            if (w && L.relro_len && a >= L.relro_va &&
                a < L.relro_va + L.relro_len) {
                /* relro already read-only: make writable again like ld.so
                 * does before it relocates (it maps RW then mprotects) */
                mprotect((char *)load + L.relro_va, L.relro_len,
                         PROT_READ | PROT_WRITE);
            }
            uint64_t ts = now_ns();
            for (uint64_t p = a; p < e; p += PAGE) {
                if (w)
                    load[p] = load[p];
                else
                    sink += load[p];
            }
            uint64_t d = now_ns() - ts;
            if (w) {
                cowt += d;
                wp += (e - a) / PAGE;
            } else {
                rdt += d;
                rp += (e - a) / PAGE;
            }
        }
        __asm__ volatile("" : : "r"(sink));
        munmap(base, L.span);
        rd_v[i] = rdt;
        cow_v[i] = cowt;
        rdpage[i] = rp ? rdt / rp : 0;
        cowpage[i] = wp ? cowt / wp : 0;
        rx_pages = rp;
        rw_pages = wp;
    }
    if (bad) {
        snprintf(name, sizeof(name), "kernel.ldso_map.%s", key);
        fail(name, path);
    } else {
        snprintf(name, sizeof(name), "kernel.ldso_open_pread_fstat.%s", key);
        stats(name, open_v, n);
        snprintf(name, sizeof(name), "kernel.ldso_map.%s", key);
        stats(name, map_v, n);
        snprintf(name, sizeof(name), "kernel.fault_file_read_all.%s", key);
        stats(name, rd_v, n);
        snprintf(name, sizeof(name), "kernel.fault_file_read_per_page.%s", key);
        stats(name, rdpage, n);
        snprintf(name, sizeof(name), "kernel.fault_file_cow_all.%s", key);
        stats(name, cow_v, n);
        snprintf(name, sizeof(name), "kernel.fault_file_cow_per_page.%s", key);
        stats(name, cowpage, n);
        info("lib=%s read_pages=%" PRIu64 " cow_pages=%" PRIu64, key, rx_pages,
             rw_pages);
    }
    free(map_v);
    free(open_v);
    free(rd_v);
    free(cow_v);
    free(rdpage);
    free(cowpage);
}

static void bench_anon_faults(unsigned n)
{
    const size_t len = 4u << 20;
    uint64_t *v = samples(n);
    for (unsigned i = 0; i < n; i++) {
        char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            fail("kernel.fault_anon_per_page", NULL);
            free(v);
            return;
        }
        madvise(p, len, MADV_NOHUGEPAGE);
        uint64_t t = now_ns();
        for (size_t o = 0; o < len; o += PAGE)
            p[o] = 1;
        v[i] = (now_ns() - t) / (len / PAGE);
        munmap(p, len);
    }
    stats("kernel.fault_anon_per_page", v, n);
    free(v);
}

static void bench_fork_big(unsigned n)
{
    const size_t len = 64u << 20;
    char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        fail("kernel.fork_exit_wait_64M", NULL);
        return;
    }
    for (size_t o = 0; o < len; o += PAGE)
        p[o] = 1;
    bench_spawn("kernel.fork_exit_wait_64M", SP_FORK, NULL, NULL, n);
    char *argv[] = {tiny_path, NULL};
    bench_spawn("kernel.posix_spawn_tiny_from_64M", SP_SPAWN, argv, environ, n);
    munmap(p, len);
}

static void bench_vma_scaling(void)
{
    MICRO("kernel.mmap_munmap_4k", , {
        void *m = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { bad_ = 1; break; }
        munmap(m, PAGE);
    }, );
    /* A desktop process has thousands of VMAs (Cinnamon ~3000). Build a
     * fragmented address space with non-mergeable neighbours. */
    enum { NV = 3000 };
    void **maps = calloc(NV, sizeof(*maps));
    int made = 0;
    for (; maps && made < NV; made++) {
        maps[made] = mmap(NULL, PAGE, (made & 1) ? PROT_READ : PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (maps[made] == MAP_FAILED)
            break;
    }
    info("vma_scaling extra_vmas=%d", made);
    MICRO("kernel.mmap_munmap_4k_3000vmas", , {
        void *m = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { bad_ = 1; break; }
        munmap(m, PAGE);
    }, );
    MICRO("kernel.mmap_fault_munmap_4k_3000vmas", , {
        char *m = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { bad_ = 1; break; }
        m[0] = 1;
        munmap(m, PAGE);
    }, );
    bench_spawn("kernel.fork_exit_wait_3000vmas", SP_FORK, NULL, NULL,
                n_spawn / 3 ? n_spawn / 3 : 1);
    for (int i = 0; i < made; i++)
        munmap(maps[i], PAGE);
    free(maps);
}

static void bench_dir(const char *name, const char *dir, unsigned n)
{
    uint64_t *v = samples(n);
    long entries = 0;
    for (unsigned i = 0; i < n; i++) {
        uint64_t t = now_ns();
        DIR *d = opendir(dir);
        if (!d) {
            skip(name, "no_directory");
            free(v);
            return;
        }
        long c = 0;
        while (readdir(d))
            c++;
        closedir(d);
        v[i] = now_ns() - t;
        entries = c;
    }
    stats(name, v, n);
    info("dir=%s entries=%ld", dir, entries);
    free(v);
}

static void section_kernel(void)
{
    section("kernel");
    char *tiny[] = {tiny_path, NULL};
    char *script[] = {script_path, NULL};

    MICRO("kernel.syscall_getppid", , syscall(SYS_getppid), );
    MICRO("kernel.clock_gettime", struct timespec ts_, clock_gettime(CLOCK_MONOTONIC, &ts_), );

    bench_spawn("kernel.fork_exit_wait", SP_FORK, NULL, NULL, n_spawn);
    bench_spawn("kernel.vfork_exit_wait", SP_VFORK, NULL, NULL, n_spawn);
    bench_spawn("kernel.fork_exec_tiny", SP_FORK, tiny, environ, n_spawn);
    bench_spawn("kernel.vfork_exec_tiny", SP_VFORK, tiny, environ, n_spawn);
    bench_spawn("kernel.posix_spawn_tiny", SP_SPAWN, tiny, environ, n_spawn);
    bench_spawn("kernel.posix_spawn_shebang_tiny", SP_SPAWN, script, environ,
                n_spawn);

    /* A session environment is large (XDG_*, DBUS_*, DISPLAY, PATH ...);
     * plus a long argv. The kernel copies all of it onto the new stack. */
    enum { NENV = 160 };
    static char envbuf[NENV][96];
    const char *extra[NENV];
    for (int i = 0; i < NENV; i++) {
        snprintf(envbuf[i], sizeof(envbuf[i]),
                 "BENCH_LAUNCH_VAR_%03d=/usr/share/some/long/xdg/path/value/%03d", i, i);
        extra[i] = envbuf[i];
    }
    char **bigenv = env_with(extra, NENV);
    char *bigargv[66];
    bigargv[0] = tiny_path;
    for (int i = 1; i < 65; i++)
        bigargv[i] = "--some-long-command-line-option=value";
    bigargv[65] = NULL;
    bench_spawn("kernel.posix_spawn_tiny_bigenv", SP_SPAWN, bigargv, bigenv,
                n_spawn);
    free(bigenv);

    bench_fork_big(n_spawn / 3 ? n_spawn / 3 : 1);

    /* ld.so's search: every miss in glibc-hwcaps/x86-64-v{2,3,4} and the
     * RUNPATH dirs is an ENOENT openat. Big programs do hundreds. */
    MICRO("kernel.openat_enoent_hwcaps", , {
        int fd = open("/usr/lib/glibc-hwcaps/x86-64-v3/libbench-missing.so.0",
                      O_RDONLY | O_CLOEXEC);
        if (fd >= 0) close(fd);
    }, );
    MICRO("kernel.openat_enoent_deep", , {
        int fd = open("/usr/lib/muffin/../cinnamon/libbench-missing.so.0",
                      O_RDONLY | O_CLOEXEC);
        if (fd >= 0) close(fd);
    }, );
    char gtk[PATH_MAX];
    if (find_lib("libgtk-3.so.0", gtk, sizeof(gtk)) &&
        find_lib("libc.so.6", gtk, sizeof(gtk)))
        snprintf(gtk, sizeof(gtk), "%s", self_path);
    MICRO("kernel.open_close_lib", , {
        int fd = open(gtk, O_RDONLY | O_CLOEXEC);
        if (fd < 0) { bad_ = 1; break; }
        close(fd);
    }, );
    MICRO("kernel.stat_lib", struct stat st_, {
        if (stat(gtk, &st_)) { bad_ = 1; break; }
    }, );
    MICRO("kernel.access_enoent_ld_so_preload", , access("/etc/ld.so.preload", R_OK), );
    MICRO("kernel.readlink_proc_self_exe", char lb_[PATH_MAX], {
        if (readlink("/proc/self/exe", lb_, sizeof(lb_)) < 0) { bad_ = 1; break; }
    }, );
    int pfd = open(gtk, O_RDONLY | O_CLOEXEC);
    MICRO("kernel.pread_elf_header_832", char hb_[832], {
        if (pread(pfd, hb_, sizeof(hb_), 0) != (ssize_t)sizeof(hb_)) { bad_ = 1; break; }
    }, );
    if (pfd >= 0)
        close(pfd);
    MICRO("kernel.mprotect_4k_toggle", char *mp_ = mmap(NULL, PAGE * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), {
        if (mprotect(mp_, PAGE, PROT_READ) || mprotect(mp_, PAGE, PROT_READ | PROT_WRITE)) { bad_ = 1; break; }
    }, munmap(mp_, PAGE * 2));

    unsigned nmap = n_spawn;
    bench_ldso_map_and_faults("libc.so.6", nmap);
    bench_ldso_map_and_faults("libgtk-3.so.0", nmap);
    bench_ldso_map_and_faults("glob:/usr/lib/libLLVM-[0-9]*.so", nmap / 10 ? nmap / 10 : 1);
    bench_anon_faults(n_spawn);
    bench_vma_scaling();
    bench_dir("kernel.readdir_usr_lib", "/usr/lib", n_spawn / 3 ? n_spawn / 3 : 1);
    bench_dir("kernel.readdir_usr_share_applications", "/usr/share/applications",
              n_spawn / 3 ? n_spawn / 3 : 1);
}

/* ------------------------------------------------------------------------
 * Section: ldso
 * --------------------------------------------------------------------- */
static void bench_self_dyn(void)
{
    unsigned n = n_spawn;
    uint64_t *main_v = samples(n), *total_v = samples(n);
    for (unsigned i = 0; i <= n; i++) {
        int p[2];
        if (pipe(p)) {
            fail("ldso.self_dyn_spawn_to_main", "pipe");
            goto out;
        }
        fcntl(p[0], F_SETFD, FD_CLOEXEC);
        char fdarg[16];
        snprintf(fdarg, sizeof(fdarg), "%d", p[1]);
        char *argv[] = {self_path, "--ts", fdarg, NULL};
        struct run r;
        if (run_once(SP_SPAWN, argv, environ, 1, p[0], p[1], 10, &r) ||
            !exited_ok(&r) || !r.main_ns) {
            fail("ldso.self_dyn_spawn_to_main", self_path);
            goto out;
        }
        if (i == 0)
            continue; /* warm-up */
        main_v[i - 1] = r.main_ns;
        total_v[i - 1] = r.ns;
    }
    uint64_t m = stats("ldso.self_dyn_spawn_to_main", main_v, n);
    stats("ldso.self_dyn_spawn_to_reap", total_v, n);
    struct summary *tiny = summary_for("kernel.posix_spawn_tiny");
    if (tiny && tiny->n)
        info("ldso_libc_init_overhead_us=%.1f (self_dyn_to_main p50 - "
             "posix_spawn_tiny p50)",
             m / 1e3 - tiny->p50);
out:
    free(main_v);
    free(total_v);
}

struct deps_arg {
    char (*paths)[PATH_MAX];
    int n;
    int flags;
};

static int child_dlopen_list(void *arg, uint64_t out[3])
{
    struct deps_arg *a = arg;
    struct rusage r0, r1;
    int o0 = count_objects();
    getrusage(RUSAGE_SELF, &r0);
    uint64_t t = now_ns();
    for (int i = 0; i < a->n; i++)
        if (!dlopen(a->paths[i], a->flags)) {
            printf("DLERROR %s\n", dlerror());
            return 1;
        }
    out[0] = now_ns() - t;
    getrusage(RUSAGE_SELF, &r1);
    out[1] = (uint64_t)(count_objects() - o0);
    out[2] = (uint64_t)(r1.ru_minflt - r0.ru_minflt);
    return 0;
}

/* Fresh-process samples of a dlopen set; optional cold sample first. */
static void bench_dlopen_set(const char *name, struct deps_arg *a, unsigned n)
{
    uint64_t out[3];
    if (opt_cold) {
        drop_caches();
        if (fresh_child(child_dlopen_list, a, out)) {
            fail(name, "cold");
            return;
        }
        cold_result(name, out[0]);
    } else if (fresh_child(child_dlopen_list, a, out)) { /* warm-up */
        fail(name, "warmup");
        return;
    }
    uint64_t *v = samples(n);
    uint64_t objs = 0, flt = 0;
    for (unsigned i = 0; i < n; i++) {
        if (fresh_child(child_dlopen_list, a, out)) {
            fail(name, NULL);
            free(v);
            return;
        }
        v[i] = out[0];
        objs = out[1];
        flt += out[2];
    }
    stats(name, v, n);
    info("%s objects_loaded=%" PRIu64 " minflt_avg=%" PRIu64, name, objs,
         flt / n);
    free(v);
}

#ifdef __x86_64__
static void calibrate_tsc(void)
{
    uint64_t t0 = now_ns(), c0 = __rdtsc();
    struct timespec d = {0, 50 * 1000 * 1000};
    nanosleep(&d, NULL);
    uint64_t t1 = now_ns(), c1 = __rdtsc();
    if (t1 > t0)
        tsc_per_ns = (double)(c1 - c0) / (double)(t1 - t0);
    info("tsc_mhz=%.1f (converts LD_DEBUG=statistics cycles)", tsc_per_ns * 1e3);
}
#else
static void calibrate_tsc(void) {}
#endif

static uint64_t field_after(const char *buf, const char *key)
{
    const char *p = strstr(buf, key);
    if (!p)
        return 0;
    p += strlen(key);
    while (*p == ' ' || *p == '\t')
        p++;
    return strtoull(p, NULL, 10);
}

/* glibc's own ld.so breakdown: startup / relocation / object loading. */
static void ldso_statistics(const struct target *t)
{
    const char *extra[] = {"LD_DEBUG=statistics"};
    char **env = env_with(extra, 1);
    int p[2];
    if (pipe2(p, O_CLOEXEC)) {
        free(env);
        return;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, devnull, 1);
    posix_spawn_file_actions_adddup2(&fa, p[1], 2);
    pid_t pid;
    int e = posix_spawn(&pid, t->argv[0], &fa, NULL, (char *const *)t->argv, env);
    posix_spawn_file_actions_destroy(&fa);
    free(env);
    close(p[1]);
    if (e) {
        close(p[0]);
        return;
    }
    static char buf[1 << 16];
    size_t len = 0;
    alarmed = 0;
    alarm(APP_TIMEOUT_S);
    for (;;) {
        ssize_t r = read(p[0], buf + len, sizeof(buf) - 1 - len);
        if (r > 0) {
            len += r;
            if (len == sizeof(buf) - 1) { /* keep the startup block, drain */
                char drain[4096];
                while ((r = read(p[0], drain, sizeof(drain))) > 0 ||
                       (r < 0 && errno == EINTR && !alarmed))
                    ;
                if (alarmed)
                    kill(pid, SIGKILL);
                break;
            }
            continue;
        }
        if (r < 0 && errno == EINTR) {
            if (alarmed)
                kill(pid, SIGKILL);
            continue;
        }
        break;
    }
    alarm(0);
    buf[len] = 0;
    close(p[0]);
    reap(pid, NULL, APP_TIMEOUT_S);
    uint64_t total = field_after(buf, "total startup time in dynamic loader:");
    uint64_t reloc = field_after(buf, "time needed for relocation:");
    uint64_t load = field_after(buf, "time needed to load objects:");
    uint64_t nrel = field_after(buf, "number of relocations:");
    uint64_t ncache = field_after(buf, "number of relocations from cache:");
    uint64_t nrelative = field_after(buf, "number of relative relocations:");
    if (!total) {
        printf("RESULT name=ldso.statistics.%s status=SKIP reason=no_ld_debug_output\n",
               t->name);
        return;
    }
    double to_ms = tsc_per_ns > 0 ? 1.0 / (tsc_per_ns * 1e6) : 0;
    printf("LDSO name=%s startup_cycles=%" PRIu64 " startup_ms=%.3f "
           "reloc_cycles=%" PRIu64 " reloc_ms=%.3f load_cycles=%" PRIu64
           " load_ms=%.3f relocations=%" PRIu64 " relative_relocations=%" PRIu64
           " cached_relocations=%" PRIu64 "\n",
           t->name, total, total * to_ms, reloc, reloc * to_ms, load,
           load * to_ms, nrel, nrelative, ncache);
}

static void section_ldso(void)
{
    section("ldso");
    calibrate_tsc();
    bench_self_dyn();

    const char *trace[] = {"LD_TRACE_LOADED_OBJECTS=1"};
    char **trace_env = env_with(trace, 1);
    static char needed[MAX_NEEDED][PATH_MAX];
    for (size_t i = 0; i < N_TARGETS; i++) {
        const struct target *t = &targets[i];
        char name[160];
        if (!t->ldso)
            continue;
        if (!target_present(t)) {
            snprintf(name, sizeof(name), "ldso.%s", t->name);
            skip(name, "not_installed");
            continue;
        }
        /* map-only: exec + ld.so search/open/mmap of the whole tree, prints
         * the list and exits before relocating anything. */
        snprintf(name, sizeof(name), "ldso.trace_map_only.%s", t->name);
        char *argv[] = {(char *)t->argv[0], NULL};
        uint64_t *v = samples(n_apps);
        struct run r;
        int bad = 0;
        for (unsigned k = 0; k <= n_apps && !bad; k++) {
            if (run_once(SP_SPAWN, argv, trace_env, 1, -1, -1, APP_TIMEOUT_S, &r) ||
                !exited_ok(&r))
                bad = 1;
            else if (k)
                v[k - 1] = r.ns;
        }
        if (bad)
            fail(name, t->argv[0]);
        else
            stats(name, v, n_apps);
        free(v);

        /* full load + BIND_NOW relocation of its DT_NEEDED, fresh process */
        int nn = elf_needed(t->argv[0], needed, MAX_NEEDED);
        snprintf(name, sizeof(name), "ldso.deps_dlopen_now.%s", t->name);
        if (nn <= 0) {
            skip(name, nn < 0 ? "not_elf" : "no_needed");
        } else {
            struct deps_arg a = {needed, nn, RTLD_NOW | RTLD_GLOBAL};
            bench_dlopen_set(name, &a, n_apps);
        }
        ldso_statistics(t);
    }
    free(trace_env);
}

/* ------------------------------------------------------------------------
 * Section: dlopen
 * --------------------------------------------------------------------- */
static int child_dlsym(void *arg, uint64_t out[3])
{
    const char *gtk = arg;
    void *h = dlopen(gtk, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        printf("DLERROR %s\n", dlerror());
        return 1;
    }
    /* lookup hit through the handle (what g_module_symbol / GI does) */
    MICRO("dlopen.dlsym_hit.gtk_widget_show", , {
        if (!dlsym(h, "gtk_widget_show")) { bad_ = 1; break; }
    }, );
    /* miss in the global scope walks every loaded object's hash table */
    MICRO("dlopen.dlsym_miss_global", , {
        if (dlsym(RTLD_DEFAULT, "bench_launch_no_such_symbol")) { bad_ = 1; break; }
    }, );
    MICRO("dlopen.dlopen_already_loaded", , {
        void *h2 = dlopen(gtk, RTLD_NOW | RTLD_GLOBAL);
        if (!h2) { bad_ = 1; break; }
        dlclose(h2);
    }, );
    info("dlsym objects_in_scope=%d", count_objects());
    out[0] = 0;
    return 0;
}

static void section_dlopen(void)
{
    section("dlopen");
    const char *env = getenv("BENCH_LAUNCH_LIBS");
    char *envcopy = env ? strdup(env) : NULL;
    const char *list[128];
    size_t nl = 0;
    if (envcopy) {
        char *save = NULL;
        for (char *s = strtok_r(envcopy, ":", &save); s && nl < 128;
             s = strtok_r(NULL, ":", &save))
            list[nl++] = s;
    } else {
        for (size_t i = 0; i < sizeof(default_libs) / sizeof(*default_libs); i++)
            list[nl++] = default_libs[i];
    }
    static char path[1][PATH_MAX];
    for (size_t i = 0; i < nl; i++) {
        char name[200], key[96];
        if (find_lib(list[i], path[0], sizeof(path[0]))) {
            key_of(base_name(list[i]), key, sizeof(key));
            snprintf(name, sizeof(name), "dlopen.now.%s", key);
            skip(name, "library_not_found");
            continue;
        }
        key_of(base_name(path[0]), key, sizeof(key));
        snprintf(name, sizeof(name), "dlopen.now.%s", key);
        struct deps_arg a = {path, 1, RTLD_NOW | RTLD_LOCAL};
        bench_dlopen_set(name, &a, n_apps);
    }
    free(envcopy);

    char gtk[PATH_MAX];
    if (!find_lib("libgtk-3.so.0", gtk, sizeof(gtk))) {
        uint64_t out[3];
        if (fresh_child(child_dlsym, gtk, out))
            fail("dlopen.dlsym", gtk);
    } else {
        skip("dlopen.dlsym", "no_libgtk3");
    }
}

/* ------------------------------------------------------------------------
 * Section: apps
 * --------------------------------------------------------------------- */
static void bench_app(const char *name, char *const argv[], unsigned n)
{
    struct run r;
    if (opt_cold) {
        drop_caches();
        if (run_once(SP_SPAWN, argv, environ, 1, -1, -1, APP_TIMEOUT_S, &r) ||
            r.timed_out) {
            fail(name, "cold");
            return;
        }
        cold_result(name, r.ns);
        info("%s cold_majflt=%ld cold_minflt=%ld", name, r.majflt, r.minflt);
    } else if (run_once(SP_SPAWN, argv, environ, 1, -1, -1, APP_TIMEOUT_S, &r) ||
               r.timed_out) {
        fail(name, "warmup");
        return;
    }
    uint64_t *v = samples(n);
    long minflt = 0, majflt = 0;
    int bad_status = 0;
    for (unsigned i = 0; i < n; i++) {
        if (run_once(SP_SPAWN, argv, environ, 1, -1, -1, APP_TIMEOUT_S, &r) ||
            r.timed_out) {
            fail(name, r.timed_out ? "timeout" : argv[0]);
            free(v);
            return;
        }
        if (!exited_ok(&r))
            bad_status = r.status;
        v[i] = r.ns;
        minflt += r.minflt;
        majflt += r.majflt;
    }
    stats(name, v, n);
    info("%s minflt_avg=%ld majflt_avg=%ld", name, minflt / (long)n,
         majflt / (long)n);
    if (bad_status) {
        printf("RESULT name=%s status=WARN wait_status=0x%x (timed anyway; "
               "rerun by hand to see why it failed)\n",
               name, bad_status);
        warnings++;
    }
    free(v);
}

static void section_apps(void)
{
    section("apps");
    for (size_t i = 0; i < N_TARGETS; i++) {
        const struct target *t = &targets[i];
        char name[160];
        snprintf(name, sizeof(name), "apps.%s", t->name);
        if (!target_present(t)) {
            skip(name, "not_installed");
            continue;
        }
        bench_app(name, (char *const *)t->argv, n_apps);
    }
}

/* ------------------------------------------------------------------------
 * Section: parallel
 * --------------------------------------------------------------------- */
static int spawn_batch(char *const argv[], unsigned w, int parallel)
{
    pid_t pids[64];
    fflush(NULL);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, devnull, 1);
    posix_spawn_file_actions_adddup2(&fa, devnull, 2);
    int rc = 0;
    for (unsigned i = 0; i < w; i++) {
        if (posix_spawn(&pids[i], argv[0], &fa, NULL, argv, environ)) {
            pids[i] = -1;
            rc = -1;
        }
        if (!parallel && pids[i] > 0 && reap(pids[i], NULL, APP_TIMEOUT_S))
            rc = -1;
    }
    if (parallel)
        for (unsigned i = 0; i < w; i++)
            if (pids[i] > 0 && reap(pids[i], NULL, APP_TIMEOUT_S))
                rc = -1;
    posix_spawn_file_actions_destroy(&fa);
    return rc;
}

static void bench_parallel_one(const char *tname, char *const argv[])
{
    char sname[160], pname[160];
    snprintf(sname, sizeof(sname), "parallel.serial_x%u.%s", workers, tname);
    snprintf(pname, sizeof(pname), "parallel.concurrent_x%u.%s", workers, tname);
    if (access(argv[0], X_OK)) {
        skip(pname, "not_installed");
        return;
    }
    spawn_batch(argv, workers, 1); /* warm-up */
    uint64_t *sv = samples(n_apps), *pv = samples(n_apps);
    for (unsigned i = 0; i < n_apps; i++) {
        uint64_t t = now_ns();
        if (spawn_batch(argv, workers, 0)) {
            fail(sname, argv[0]);
            goto out;
        }
        sv[i] = now_ns() - t;
        t = now_ns();
        if (spawn_batch(argv, workers, 1)) {
            fail(pname, argv[0]);
            goto out;
        }
        pv[i] = now_ns() - t;
    }
    uint64_t s = stats(sname, sv, n_apps);
    uint64_t p = stats(pname, pv, n_apps);
    info("parallel %s workers=%u speedup=%.2fx (ideal %ux)", tname, workers,
         p ? (double)s / (double)p : 0.0, workers);
out:
    free(sv);
    free(pv);
}

static void section_parallel(void)
{
    section("parallel");
    char *self[] = {self_path, "--exit", NULL};
    char *tiny[] = {tiny_path, NULL};
    bench_parallel_one("tiny_static", tiny);
    bench_parallel_one("self_dyn", self);
    for (size_t i = 0; i < N_TARGETS; i++) {
        const struct target *t = &targets[i];
        if (!strcmp(t->name, "python3") || !strcmp(t->name, "cinnamon_version") ||
            !strcmp(t->name, "gsettings_get") || !strcmp(t->name, "python3_gtk"))
            bench_parallel_one(t->name, (char *const *)t->argv);
    }
}

/* ------------------------------------------------------------------------
 * Summary, main
 * --------------------------------------------------------------------- */
static void fmt_us(double us, char *out, size_t len)
{
    if (us < 0)
        snprintf(out, len, "-");
    else if (us >= 1000.0)
        snprintf(out, len, "%.2f ms", us / 1000.0);
    else
        snprintf(out, len, "%.2f us", us);
}

static void print_summary(uint64_t wall_ns)
{
    printf("\n%-58s %11s %11s %11s %11s\n", "SUMMARY test", "p50", "mean",
           "p90", opt_cold ? "cold" : "");
    for (size_t i = 0; i < nsums; i++) {
        char a[24], b[24], c[24], d[24];
        fmt_us(sums[i].n ? sums[i].p50 : -1, a, sizeof(a));
        fmt_us(sums[i].n ? sums[i].mean : -1, b, sizeof(b));
        fmt_us(sums[i].n ? sums[i].p90 : -1, c, sizeof(c));
        fmt_us(sums[i].cold, d, sizeof(d));
        printf("%-58s %11s %11s %11s %11s\n", sums[i].name, a, b, c,
               opt_cold ? d : "");
    }
    printf("\nDONE status=%s errors=%d warnings=%d wall_s=%.1f\n",
           errors ? "ERROR" : "COMPLETE", errors, warnings, wall_ns / 1e9);
}

static void usage(void)
{
    puts("usage: bench_launch [all|kernel|ldso|dlopen|apps|parallel ...] [-n N]\n"
         "                    [--quick] [--cold] [--raw]\n"
         "       bench_launch cmd [-n N] [--cold] -- /path/prog args...\n"
         "  -n N     samples for ldso/dlopen/apps/parallel tests (default 10)\n"
         "  --quick  fewer samples (smoke run)\n"
         "  --cold   drop page cache before first run of each app/library (root)\n"
         "  --raw    print every sample\n"
         "  BENCH_LAUNCH_LIBS=a:b  override dlopen library list "
         "(sonames, paths or glob:pattern)");
}

int main(int argc, char **argv)
{
    /* child modes first: keep the dynamic-exec measurement minimal */
    if (argc == 3 && !strcmp(argv[1], "--ts")) {
        uint64_t t = now_ns();
        int fd = atoi(argv[2]);
        return write(fd, &t, sizeof(t)) == sizeof(t) ? 0 : 1;
    }
    if (argc == 2 && !strcmp(argv[1], "--exit"))
        return 0;

    enum { S_KERNEL = 1, S_LDSO = 2, S_DLOPEN = 4, S_APPS = 8, S_PAR = 16 };
    unsigned want = 0, n_set = 0;
    int quick = 0, cmd = 0;
    char **cmd_argv = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "all"))
            want |= 31;
        else if (!strcmp(a, "kernel"))
            want |= S_KERNEL;
        else if (!strcmp(a, "ldso"))
            want |= S_LDSO;
        else if (!strcmp(a, "dlopen"))
            want |= S_DLOPEN;
        else if (!strcmp(a, "apps"))
            want |= S_APPS;
        else if (!strcmp(a, "parallel"))
            want |= S_PAR;
        else if (!strcmp(a, "cmd"))
            cmd = 1;
        else if (!strcmp(a, "--quick"))
            quick = 1;
        else if (!strcmp(a, "--cold"))
            opt_cold = 1;
        else if (!strcmp(a, "--raw"))
            opt_raw = 1;
        else if (!strcmp(a, "-n") && i + 1 < argc)
            n_set = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(a, "--") && cmd) {
            cmd_argv = argv + i + 1;
            break;
        } else {
            usage();
            return !strcmp(a, "-h") || !strcmp(a, "--help") ? 0 : 2;
        }
    }
    if (!want)
        want = 31;
    if (quick) {
        n_apps = 3;
        n_spawn = 30;
        n_micro = 200;
    }
    if (n_set)
        n_apps = n_set;
    if (cmd && (!cmd_argv || !cmd_argv[0])) {
        usage();
        return 2;
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm; /* no SA_RESTART: wait4 must see EINTR */
    sigaction(SIGALRM, &sa, NULL);
    devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    ssize_t sl = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    if (devnull < 0 || sl <= 0) {
        perror("bench_launch init (/dev/null, /proc/self/exe)");
        return 1;
    }
    self_path[sl] = 0;
    long nc = sysconf(_SC_NPROCESSORS_ONLN);
    workers = nc < 2 ? 2 : nc > 8 ? 8 : (unsigned)nc;

    struct utsname un;
    if (uname(&un))
        snprintf(un.release, sizeof(un.release), "?");
    printf("BENCH name=bench_launch version=1 kernel=%s cpus=%ld workers=%u "
           "n=%u spawn_n=%u micro_n=%u cold=%d self=%s\n",
           un.release, nc, workers, n_apps, n_spawn, n_micro, opt_cold,
           self_path);

    const char *tmp = getenv("TMPDIR");
    if (write_tiny_elf(tmp && *tmp ? tmp : "/tmp")) {
        perror("bench_launch: writing tiny static ELF to $TMPDIR or /tmp");
        cleanup_files();
        return 1;
    }
    atexit(cleanup_files);

    uint64_t t0 = now_ns();
    if (cmd) {
        char key[96];
        key_of(base_name(cmd_argv[0]), key, sizeof(key));
        char name[128];
        snprintf(name, sizeof(name), "cmd.%s", key);
        bench_app(name, cmd_argv, n_apps);
    } else {
        if (want & S_KERNEL)
            section_kernel();
        if (want & S_LDSO)
            section_ldso();
        if (want & S_DLOPEN)
            section_dlopen();
        if (want & S_APPS)
            section_apps();
        if (want & S_PAR)
            section_parallel();
    }
    print_summary(now_ns() - t0);
    return errors ? 1 : 0;
}
