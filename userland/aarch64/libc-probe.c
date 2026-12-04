#include <string.h>
#ifdef AVORY_DYNAMIC_LIBC
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#endif
#include <sys/auxv.h>
#include <unistd.h>

#ifdef AVORY_ROOT_LIBRARY
extern unsigned avory_probe_value(void);
#endif

static _Thread_local volatile int probe_tls = 31;

int main(int argc, char **argv) {
#ifdef AVORY_ROOT_LIBRARY
    if (avory_probe_value() != 0xabcd)
        return 1;
    static const char dso[] = "AArch64 shared object loaded from ext4: PASS\n";
    if (write(STDOUT_FILENO, dso, sizeof(dso) - 1) != sizeof(dso) - 1)
        return 1;
#endif
#ifdef AVORY_DYNAMIC_LIBC
    int fd = open("/p4-state", O_RDONLY);
    char data[32] = {0};
    struct stat info;
    if (fd < 0 || fstat(fd, &info) || info.st_size != 14 ||
        read(fd, data, sizeof(data)) != 14 || close(fd) ||
        strcmp(data, "avory-written\n"))
        return 1;
    DIR *dir = opendir("/bin");
    if (!dir)
        return 1;
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL)
        if (!strcmp(entry->d_name, "hello"))
            found = 1;
    if (closedir(dir) || !found)
        return 1;
    static const char text[] = "AArch64 dynamic musl from ext4: PASS\n";
#else
    static const char text[] = "AArch64 musl libc startup and TLS: PASS\n";
#endif
    if (argc != 1 || strcmp(argv[0], "/bin/hello") || getauxval(AT_PAGESZ) != 4096 ||
        probe_tls != 31)
        return 1;
    probe_tls += 11;
    return probe_tls == 42 && write(STDOUT_FILENO, text, sizeof(text) - 1) ==
                             (ssize_t)(sizeof(text) - 1) ? 7 : 1;
}
