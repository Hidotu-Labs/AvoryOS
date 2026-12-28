#include "procfs_internal.h"

static uint32_t procfs_sys_overflowuid_read(vfs_node_t *node, uint32_t offset,
                                            uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "65534\n";
    uint32_t len = 6;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_overflowgid_read(vfs_node_t *node, uint32_t offset,
                                            uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "65534\n";
    uint32_t len = 6;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_pid_max_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "32768\n";
    uint32_t len = 6;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_hostname_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
    (void)node;
    char val[67], domain[65];
    uts_namespace_read(sched_get_current(), val, domain);
    uint32_t len = (uint32_t)strlen(val);
    val[len++] = '\n';
    if (offset >= len) return 0;
    if (size > len - offset) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

/* kernel.domainname (NIS domain of the caller's UTS namespace). systemd's
 * ProtectHostname= bind-mounts over it in every sandboxed service, so the
 * file has to exist. */
static uint32_t procfs_sys_domainname_read(vfs_node_t *node, uint32_t offset,
                                           uint32_t size, uint8_t *buffer) {
    (void)node;
    char host[65], val[67];
    uts_namespace_read(sched_get_current(), host, val);
    uint32_t len = (uint32_t)strlen(val);
    val[len++] = '\n';
    if (offset >= len) return 0;
    if (size > len - offset) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_domainname_write(vfs_node_t *node, uint32_t offset,
                                            uint32_t size, uint8_t *buffer) {
    (void)node;
    if (offset != 0 || !buffer) return (uint32_t)-22;
    uint32_t len = size;
    while (len && (buffer[len - 1] == '\n' || buffer[len - 1] == '\0')) len--;
    if (len > 64) return (uint32_t)-22;
    char name[65];
    memcpy(name, buffer, len);
    name[len] = '\0';
    int r = uts_namespace_set(sched_get_current(), name, len, 1);
    return r < 0 ? (uint32_t)r : size;
}

/* /proc/sys/kernel/uname_linux: programs the adaptive uname policy reports
 * "Linux" to, one absolute path per line. Writing "path" adds an entry and
 * "-path" removes one; the boot scripts save and restore this file. */
extern uint32_t uname_policy_dump(char *buf, uint32_t cap);
extern bool uname_policy_add(const char *path);
extern void uname_policy_remove(const char *path);
static uint32_t procfs_sys_uname_linux_read(vfs_node_t *node, uint32_t offset,
                                            uint32_t size, uint8_t *buffer) {
    const uint32_t cap = 128 * 257;
    char *tmp = kmalloc_fallback(cap);
    if (!tmp) return (uint32_t)-12;
    uint32_t len = uname_policy_dump(tmp, cap);
    if (node) node->length = len;
    uint32_t n = 0;
    if (offset < len) {
        n = size < len - offset ? size : len - offset;
        memcpy(buffer, tmp + offset, n);
    }
    kfree(tmp);
    return n;
}

static uint32_t procfs_sys_uname_linux_write(vfs_node_t *node, uint32_t offset,
                                             uint32_t size, uint8_t *buffer) {
    (void)node; (void)offset;
    if (!buffer) return (uint32_t)-22;
    if (!capability_has(sched_get_current(), CAP_SYS_ADMIN)) return (uint32_t)-1;
    char line[256];
    uint32_t i = 0;
    while (i < size) {
        uint32_t len = 0;
        while (i < size && buffer[i] != '\n' && buffer[i] != '\0') {
            if (len < sizeof(line) - 1) line[len++] = (char)buffer[i];
            i++;
        }
        i++;
        line[len] = 0;
        if (line[0] == '-') uname_policy_remove(line + 1);
        else if (line[0] == '/') uname_policy_add(line);
    }
    return size;
}

static uint32_t procfs_sys_osrelease_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
    (void)node;
    /* The same version uname -r reports. */
    static const char val[] = AVORY_BUILD_VERSION "\n";
    uint32_t len = sizeof(val) - 1;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_ostype_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "Linux\n";
    uint32_t len = 6;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_version_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "#1 SMP\n";
    uint32_t len = 7;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_cap_last_cap_read(vfs_node_t *node, uint32_t offset,
                                            uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "40\n";
    uint32_t len = 3;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_ngroups_max_read(vfs_node_t *node, uint32_t offset,
                                           uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "65536\n";
    uint32_t len = 6;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_max_user_ns_read(vfs_node_t *node, uint32_t offset,
                                            uint32_t size, uint8_t *buffer) {
    (void)node;
    /* Advertised value. The kernel does not count namespaces; nesting is
     * bounded by USER_NS_MAX_LEVEL. */
    const char *val = "1024\n";
    uint32_t len = 5;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_unprivileged_userns_clone_read(vfs_node_t *node, uint32_t offset,
                                                          uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "1\n";
    uint32_t len = 2;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_file_max_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "1048576\n";
    uint32_t len = 8;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

/* /proc/sys/kernel/random/{boot_id,uuid}: random v4 UUIDs. boot_id is fixed
 * for the boot (systemd and journald key their state on it), uuid is fresh on
 * every open. */
static uint64_t procfs_uuid_mix(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static void procfs_uuid_format(char out[38], uint64_t seed) {
    uint64_t hi = procfs_uuid_mix(seed), lo = procfs_uuid_mix(seed ^ hi);
    uint8_t b[16];
    for (int i = 0; i < 8; i++) {
        b[i] = (uint8_t)(hi >> (i * 8));
        b[8 + i] = (uint8_t)(lo >> (i * 8));
    }
    b[6] = (uint8_t)((b[6] & 0x0f) | 0x40); /* version 4 */
    b[8] = (uint8_t)((b[8] & 0x3f) | 0x80); /* RFC 4122 variant */
    static const char hex[] = "0123456789abcdef";
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        out[o++] = hex[b[i] >> 4];
        out[o++] = hex[b[i] & 15];
    }
    out[o++] = '\n';
    out[o] = '\0';
}

static uint32_t procfs_uuid_copy(const char *val, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
    if (offset >= 37) return 0;
    if (offset + size > 37) size = 37 - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_boot_id_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
    (void)node;
    static char boot_id[38];
    static spinlock_t boot_id_lock = SPINLOCK_INIT;
    spinlock_acquire(&boot_id_lock);
    if (!boot_id[0])
        procfs_uuid_format(boot_id, hal_cpu_cycle_count());
    spinlock_release(&boot_id_lock);
    return procfs_uuid_copy(boot_id, offset, size, buffer);
}

static uint32_t procfs_sys_uuid_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
    (void)node;
    /* A read from offset 0 starts a new value; a continuation of a short
     * read sees the same one. */
    static char uuid[38];
    static uint64_t counter;
    static spinlock_t uuid_lock = SPINLOCK_INIT;
    spinlock_acquire(&uuid_lock);
    if (offset == 0 || !uuid[0])
        procfs_uuid_format(uuid, hal_cpu_cycle_count() ^ (++counter << 48));
    uint32_t n = procfs_uuid_copy(uuid, offset, size, buffer);
    spinlock_release(&uuid_lock);
    return n;
}

/* systemd raises fs.file-max at boot. There is no global file table limit to
 * change, so the write is accepted and the reported value stays. */
static uint32_t procfs_sys_accept_write(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
    (void)node;
    (void)offset;
    (void)buffer;
    return size;
}

/* Per-process descriptor ceiling (MAX_FDS); systemd caps RLIMIT_NOFILE here. */
static uint32_t procfs_sys_nr_open_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
    (void)node;
    char val[16];
    int len = snprintf(val, sizeof(val), "%u\n", (unsigned)MAX_FDS);
    if (len <= 0 || offset >= (uint32_t)len) return 0;
    if (offset + size > (uint32_t)len) size = (uint32_t)len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_inotify_limit_read(vfs_node_t *node, uint32_t offset,
                                               uint32_t size, uint8_t *buffer) {
    char value[24];
    uint32_t len = snprintf(value, sizeof(value), "%u\n", node->impl);
    if (offset >= len) return 0;
    if (size > len - offset) size = len - offset;
    memcpy(buffer, value + offset, size);
    return size;
}

static uint32_t procfs_sys_mount_max_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "100000\n";
    uint32_t len = 7;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_max_map_count_read(vfs_node_t *node, uint32_t offset,
                                              uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "65530\n";
    uint32_t len = 6;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_drop_caches_read(vfs_node_t *node, uint32_t offset,
                                            uint32_t size, uint8_t *buffer) {
    (void)node;
    const char *val = "0\n";
    uint32_t len = 2;
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_drop_caches_write(vfs_node_t *node, uint32_t offset,
                                             uint32_t size, uint8_t *buffer) {
    (void)node;
    (void)offset;
    if (!buffer || size == 0) return 0;

    extern size_t mm_file_cache_reclaim(size_t target) __attribute__((weak));
    extern size_t vfs_dentry_reclaim_pages(size_t target) __attribute__((weak));
    extern size_t ext2_buffer_cache_shrink(size_t max_buffers) __attribute__((weak));
    extern void kmem_cache_shrink_all(void) __attribute__((weak));
    extern size_t thread_stack_cache_reclaim(size_t max_reclaim) __attribute__((weak));
    extern void pmm_pcp_drain_all(void) __attribute__((weak));

    char c = (char)buffer[0];
    if (c == '1' || c == '2' || c == '3') {
        if (c == '1' || c == '3') {
            /* Dirty pages are never reclaimed, so write them back first. This
             * matches the usual "sync; echo 3 > drop_caches" sequence. */
            vfs_dentry_sync_all();
            if (mm_file_cache_reclaim)
                mm_file_cache_reclaim((size_t)-1);
            if (vfs_dentry_reclaim_pages)
                vfs_dentry_reclaim_pages((size_t)-1);
            if (ext2_buffer_cache_shrink)
                ext2_buffer_cache_shrink((size_t)-1);
        }
        if (c == '2' || c == '3') {
            if (vfs_dentry_reclaim_pages)
                vfs_dentry_reclaim_pages((size_t)-1);
            if (kmem_cache_shrink_all)
                kmem_cache_shrink_all();
            if (thread_stack_cache_reclaim)
                thread_stack_cache_reclaim(64);
        }
        if (pmm_pcp_drain_all)
            pmm_pcp_drain_all();
        if (c == '3') {
            ksm_scan_pass();
        }
        kprintf("%s", ("[PROCFS] drop_caches completed\n"));
    }
    return size;
}

/* Also /sys/kernel/mm/transparent_hugepage/enabled, where programs look. */
uint32_t procfs_sys_thp_enabled_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
    (void)node;
    int mode = vmm_thp_mode();
    const char *val = mode == THP_MODE_ALWAYS  ? "[always] madvise never\n"
                      : mode == THP_MODE_NEVER ? "always madvise [never]\n"
                                               : "always [madvise] never\n";
    uint32_t len = (uint32_t)strlen(val);
    if (offset >= len) return 0;
    if (size > len - offset) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

uint32_t procfs_sys_thp_enabled_write(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
    (void)node;
    (void)offset;
    if (!buffer || size == 0) return 0;
    if (buffer[0] == 'a') vmm_set_thp_mode(THP_MODE_ALWAYS);
    else if (buffer[0] == 'm') vmm_set_thp_mode(THP_MODE_MADVISE);
    else if (buffer[0] == 'n') vmm_set_thp_mode(THP_MODE_NEVER);
    else return (uint32_t)-22;
    return size;
}

static uint32_t procfs_sys_ksm_run_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
    (void)node;
    char val[8];
    snprintf(val, sizeof(val), "%d\n", ksm_is_running() ? 1 : 0);
    uint32_t len = strlen(val);
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, val + offset, size);
    return size;
}

static uint32_t procfs_sys_ksm_run_write(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
    (void)node;
    (void)offset;
    if (!buffer || size == 0) return 0;
    char c = (char)buffer[0];
    if (c == '1') {
        ksm_set_running(true);
    } else if (c == '0') {
        ksm_set_running(false);
    }
    return size;
}

static uint32_t procfs_sys_ksm_pages_shared_read(vfs_node_t *node, uint32_t offset,
                                                 uint32_t size, uint8_t *buffer) {
    (void)node;
    struct ksm_stats st;
    ksm_get_stats(&st);
    uint64_t val = st.pages_shared;
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu\n", (unsigned long long)val);
    uint32_t len = strlen(buf);
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint32_t procfs_sys_ksm_pages_sharing_read(vfs_node_t *node, uint32_t offset,
                                                  uint32_t size, uint8_t *buffer) {
    (void)node;
    struct ksm_stats st;
    ksm_get_stats(&st);
    uint64_t val = st.pages_sharing + st.zero_pages_merged;
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu\n", (unsigned long long)val);
    uint32_t len = strlen(buf);
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint32_t procfs_sys_ksm_zero_pages_merged_read(vfs_node_t *node, uint32_t offset,
                                                      uint32_t size, uint8_t *buffer) {
    (void)node;
    struct ksm_stats st;
    ksm_get_stats(&st);
    uint64_t val = st.zero_pages_merged;
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu\n", (unsigned long long)val);
    uint32_t len = strlen(buf);
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, buf + offset, size);
    return size;
}

/* Background passes run while free RAM exceeded the eager watermark. */
static uint32_t procfs_sys_ksm_passes_idle_read(vfs_node_t *node, uint32_t offset,
                                                uint32_t size, uint8_t *buffer) {
    (void)node;
    struct ksm_stats st;
    ksm_get_stats(&st);
    uint64_t val = st.passes_idle;
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu\n", (unsigned long long)val);
    uint32_t len = strlen(buf);
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, buf + offset, size);
    return size;
}

static vfs_node_t *procfs_create_dir_node(const char *name) {
    vfs_node_t *dir = kmalloc(sizeof(vfs_node_t));
    if (!dir) return NULL;
    procfs_node_init(dir);
    strncpy(dir->name, name, VFS_NAME_MAX);
    dir->flags = FS_DIRECTORY | FS_PERSISTENT;
    dir->mask  = 0555;
    ramfs_mount_on(dir);
    return dir;
}

static void procfs_add_file_node(vfs_node_t *parent, const char *name, read_type_t rfunc, uint32_t len) {
    vfs_node_t *n = kmalloc(sizeof(vfs_node_t));
    if (!n) return;
    procfs_node_init(n);
    strncpy(n->name, name, VFS_NAME_MAX);
    n->flags = FS_FILE | FS_PERSISTENT;
    n->mask = 0444;
    n->read = rfunc;
    n->length = len;
    ramfs_mount_node(parent, n);
}

void procfs_sys_init(vfs_node_t *procfs_root) {
    vfs_node_t *sys_dir = procfs_create_dir_node("sys");
    if (!sys_dir) return;

    // /proc/sys/kernel/
    vfs_node_t *kernel_dir = procfs_create_dir_node("kernel");
    if (kernel_dir) {
        procfs_add_file_node(kernel_dir, "unprivileged_userns_clone", procfs_sys_unprivileged_userns_clone_read, 16);
        procfs_add_file_node(kernel_dir, "overflowuid", procfs_sys_overflowuid_read, 16);
        procfs_add_file_node(kernel_dir, "overflowgid", procfs_sys_overflowgid_read, 16);
        procfs_add_file_node(kernel_dir, "pid_max",     procfs_sys_pid_max_read, 16);
        procfs_add_file_node(kernel_dir, "hostname",    procfs_sys_hostname_read, 32);
        procfs_add_file_node(kernel_dir, "domainname",  procfs_sys_domainname_read, 32);
        {
            vfs_node_t *dn = vfs_finddir(kernel_dir, "domainname");
            if (dn) {
                dn->write = procfs_sys_domainname_write;
                dn->mask = 0644;
                vfs_close(dn);
            }
        }
        procfs_add_file_node(kernel_dir, "uname_linux", procfs_sys_uname_linux_read, 0);
        {
            vfs_node_t *ul = vfs_finddir(kernel_dir, "uname_linux");
            if (ul) {
                ul->write = procfs_sys_uname_linux_write;
                ul->mask = 0644;
                vfs_close(ul);
            }
        }
        procfs_add_file_node(kernel_dir, "osrelease",   procfs_sys_osrelease_read, 32);
        procfs_add_file_node(kernel_dir, "ostype",      procfs_sys_ostype_read, 16);
        procfs_add_file_node(kernel_dir, "version",     procfs_sys_version_read, 32);
        procfs_add_file_node(kernel_dir, "cap_last_cap", procfs_sys_cap_last_cap_read, 16);
        procfs_add_file_node(kernel_dir, "ngroups_max",  procfs_sys_ngroups_max_read, 16);
        vfs_node_t *random_dir = procfs_create_dir_node("random");
        if (random_dir) {
            procfs_add_file_node(random_dir, "boot_id", procfs_sys_boot_id_read, 37);
            procfs_add_file_node(random_dir, "uuid",    procfs_sys_uuid_read, 37);
            ramfs_mount_node(kernel_dir, random_dir);
        }
        ramfs_mount_node(sys_dir, kernel_dir);
    }

    // /proc/sys/user/
    vfs_node_t *user_dir = procfs_create_dir_node("user");
    if (user_dir) {
        procfs_add_file_node(user_dir, "max_user_namespaces", procfs_sys_max_user_ns_read, 16);
        ramfs_mount_node(sys_dir, user_dir);
    }

    // /proc/sys/fs/
    vfs_node_t *fs_dir = procfs_create_dir_node("fs");
    if (fs_dir) {
        procfs_add_file_node(fs_dir, "file-max",  procfs_sys_file_max_read, 16);
        procfs_add_file_node(fs_dir, "nr_open",   procfs_sys_nr_open_read, 16);
        /* systemd raises both at boot; accept the write and keep reporting
         * the real ceiling (it re-reads nr_open before setrlimit). */
        {
            const char *writable[] = {"file-max", "nr_open"};
            for (unsigned i = 0; i < 2; i++) {
                vfs_node_t *fm = vfs_finddir(fs_dir, writable[i]);
                if (fm) {
                    fm->write = procfs_sys_accept_write;
                    fm->mask = 0644;
                    vfs_close(fm);
                }
            }
        }
        procfs_add_file_node(fs_dir, "mount-max", procfs_sys_mount_max_read, 16);
        vfs_node_t *inotify_dir = procfs_create_dir_node("inotify");
        if (inotify_dir) {
            const char *names[] = {"max_user_watches", "max_user_instances"};
            const uint32_t limits[] = {MAX_INOTIFY_WATCHES, MAX_INOTIFY_INSTANCES};
            for (unsigned i = 0; i < 2; i++) {
                vfs_node_t *n = kmalloc(sizeof(*n));
                if (!n) continue;
                procfs_node_init(n);
                strcpy(n->name, names[i]);
                n->flags = FS_FILE | FS_PERSISTENT;
                n->mask = 0444;
                n->impl = limits[i];
                n->length = 16;
                n->read = procfs_sys_inotify_limit_read;
                ramfs_mount_node(inotify_dir, n);
            }
            ramfs_mount_node(fs_dir, inotify_dir);
        }
        ramfs_mount_node(sys_dir, fs_dir);
    }

    // /proc/sys/vm/
    vfs_node_t *vm_dir = procfs_create_dir_node("vm");
    if (vm_dir) {
        procfs_add_file_node(vm_dir, "max_map_count", procfs_sys_max_map_count_read, 16);

        vfs_node_t *dc_node = kmalloc(sizeof(*dc_node));
        if (dc_node) {
            procfs_node_init(dc_node);
            strcpy(dc_node->name, "drop_caches");
            dc_node->flags = FS_FILE | FS_PERSISTENT;
            dc_node->mask = 0644;
            dc_node->length = 4;
            dc_node->read = procfs_sys_drop_caches_read;
            dc_node->write = procfs_sys_drop_caches_write;
            ramfs_mount_node(vm_dir, dc_node);
        }

        vfs_node_t *thp_node = kmalloc(sizeof(*thp_node));
        if (thp_node) {
            procfs_node_init(thp_node);
            strcpy(thp_node->name, "thp_enabled");
            thp_node->flags = FS_FILE | FS_PERSISTENT;
            thp_node->mask = 0644;
            thp_node->length = 32;
            thp_node->read = procfs_sys_thp_enabled_read;
            thp_node->write = procfs_sys_thp_enabled_write;
            ramfs_mount_node(vm_dir, thp_node);
        }

        vfs_node_t *ksm_run_node = kmalloc(sizeof(*ksm_run_node));
        if (ksm_run_node) {
            procfs_node_init(ksm_run_node);
            strcpy(ksm_run_node->name, "ksm_run");
            ksm_run_node->flags = FS_FILE | FS_PERSISTENT;
            ksm_run_node->mask = 0644;
            ksm_run_node->length = 4;
            ksm_run_node->read = procfs_sys_ksm_run_read;
            ksm_run_node->write = procfs_sys_ksm_run_write;
            ramfs_mount_node(vm_dir, ksm_run_node);
        }

        procfs_add_file_node(vm_dir, "ksm_pages_shared", procfs_sys_ksm_pages_shared_read, 16);
        procfs_add_file_node(vm_dir, "ksm_pages_sharing", procfs_sys_ksm_pages_sharing_read, 16);
        procfs_add_file_node(vm_dir, "ksm_zero_pages_merged", procfs_sys_ksm_zero_pages_merged_read, 16);
        procfs_add_file_node(vm_dir, "ksm_passes_idle", procfs_sys_ksm_passes_idle_read, 16);

        ramfs_mount_node(sys_dir, vm_dir);
    }

    ramfs_mount_node(procfs_root, sys_dir);
}
