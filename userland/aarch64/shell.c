#include <stdbool.h>
#include <stdint.h>

enum syscall_number { READ = 63, WRITE = 64, EXIT = 93, CLONE = 220, EXECVE = 221, WAIT4 = 260 };

static long syscall(unsigned nr, long a, long b, long c, long d) {
    register long x0 asm("x0") = a;
    register long x1 asm("x1") = b;
    register long x2 asm("x2") = c;
    register long x3 asm("x3") = d;
    register long x4 asm("x4") = 0;
    register long x8 asm("x8") = nr;
    asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8) : "memory");
    return x0;
}

static void print(const char *text) {
    unsigned length = 0;
    while (text[length])
        ++length;
    syscall(WRITE, 1, (long)text, length, 0);
}

static bool equal(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void run_hello(void) {
    static const char path[] = "/bin/hello";
    long pid = syscall(CLONE, 17, 0, 0, 0);
    if (!pid) {
        const char *const argv[] = {path, 0};
        syscall(EXECVE, (long)path, (long)argv, 0, 0);
        print("execve failed\n");
        syscall(EXIT, 127, 0, 0, 0);
    } else if (pid < 0) {
        print("clone failed\n");
    } else {
        uint32_t status = 0;
        if (syscall(WAIT4, pid, (long)&status, 0, 0) != pid)
            print("wait4 failed\n");
        else if (status == (7U << 8))
            print("hello exited with status 7\n");
        else
            print("hello failed\n");
    }
}

_Noreturn void _start(void) {
    print("AvoryOS AArch64 serial shell\n");
    for (;;) {
        char line[64];
        unsigned length = 0;
        print("avory> ");
        while (true) {
            char ch;
            if (syscall(READ, 0, (long)&ch, 1, 0) != 1)
                syscall(EXIT, 1, 0, 0, 0);
            if (ch == '\r' || ch == '\n') {
                print("\n");
                break;
            }
            if ((ch == '\b' || ch == 127) && length) {
                --length;
                print("\b \b");
            } else if (ch >= ' ' && ch <= '~' && length + 1 < sizeof(line)) {
                line[length++] = ch;
                syscall(WRITE, 1, (long)&ch, 1, 0);
            }
        }
        line[length] = 0;
        if (equal(line, "exit"))
            syscall(EXIT, 0, 0, 0, 0);
        else if (equal(line, "help"))
            print("help  hello  exit\n");
        else if (equal(line, "hello") || equal(line, "/bin/hello"))
            run_hello();
        else if (length)
            print("Unknown command. Type help.\n");
    }
}
