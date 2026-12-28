#include "string_internal.h"

static char tolower_char(char c) {
  if (c >= 'A' && c <= 'Z')
    return c + ('a' - 'A');
  return c;
}

int strcasecmp(const char *s1, const char *s2) {
  while (*s1 && *s2) {
    char c1 = tolower_char(*s1);
    char c2 = tolower_char(*s2);
    if (c1 != c2)
      return (unsigned char)c1 - (unsigned char)c2;
    s1++;
    s2++;
  }
  return (unsigned char)*s1 - (unsigned char)*s2;
}

int strncasecmp(const char *s1, const char *s2, size_t n) {
  while (n && *s1 && *s2) {
    char c1 = tolower_char(*s1);
    char c2 = tolower_char(*s2);
    if (c1 != c2)
      return (unsigned char)c1 - (unsigned char)c2;
    s1++;
    s2++;
    n--;
  }
  if (n == 0)
    return 0;
  return (unsigned char)*s1 - (unsigned char)*s2;
}

/* Emit one character and advance the output position.  The argument is
 * ALWAYS evaluated, even when the buffer is full: call sites pass
 * side-effecting expressions (e.g. `*fmt++` in the literal loop), and
 * skipping the evaluation used to leave `fmt` parked on the same character
 * forever once the buffer filled up (found via amdgpu's 27-char workqueue
 * name formatted into alloc_workqueue()'s 24-byte WQ_NAME_LEN buffer). */
#define EMIT(c)                          \
    do {                                 \
        char emit_c_ = (char)(c);        \
        if (pos + 1 < size)              \
            buf[pos] = emit_c_;          \
        pos++;                           \
    } while (0)

/* Write `str` of `len` characters with padding into the buffer. */
static size_t emit_padded(char *buf, size_t size, size_t pos,
                          const char *str, size_t len,
                          int width, int left_align, char pad_char) {
    /* Compare in size_t: truncating len to int went negative for
     * len > INT_MAX, inverting the padding bounds. */
    size_t w = len;
    size_t width_sz = width > 0 ? (size_t)width : 0;
    /* Pad on the left */
    if (!left_align && width_sz > w) {
        for (size_t i = 0; i < width_sz - w; i++)
            EMIT(pad_char);
    }
    /* Write the string */
    for (size_t i = 0; i < len; i++)
        EMIT(str[i]);
    /* Pad on the right */
    if (left_align && width_sz > w) {
        for (size_t i = 0; i < width_sz - w; i++)
            EMIT(' ');
    }
    return pos;
}

static int u64_to_buf(uint64_t val, unsigned int base, int uppercase,
                      char *tmp) {
    static const char lower[] = "0123456789abcdef";
    static const char upper[] = "0123456789ABCDEF";
    const char *digits = uppercase ? upper : lower;

    if (val == 0) {
        tmp[0] = '0';
        return 1;
    }

    char rev[66];
    int n = 0;
    while (val) {
        rev[n++] = digits[val % base];
        val /= base;
    }
    /* Reverse into tmp */
    for (int i = 0; i < n; i++)
        tmp[i] = rev[n - 1 - i];
    return n;
}

/* Symbolic errno names for %pe (subset of upstream errname()). */
static const char *string_errno_name(long err) {
    switch (err) {
    case 1:   return "EPERM";
    case 2:   return "ENOENT";
    case 3:   return "ESRCH";
    case 4:   return "EINTR";
    case 5:   return "EIO";
    case 6:   return "ENXIO";
    case 7:   return "E2BIG";
    case 8:   return "ENOEXEC";
    case 9:   return "EBADF";
    case 10:  return "ECHILD";
    case 11:  return "EAGAIN";
    case 12:  return "ENOMEM";
    case 13:  return "EACCES";
    case 14:  return "EFAULT";
    case 16:  return "EBUSY";
    case 17:  return "EEXIST";
    case 18:  return "EXDEV";
    case 19:  return "ENODEV";
    case 20:  return "ENOTDIR";
    case 21:  return "EISDIR";
    case 22:  return "EINVAL";
    case 23:  return "ENFILE";
    case 24:  return "EMFILE";
    case 25:  return "ENOTTY";
    case 27:  return "EFBIG";
    case 28:  return "ENOSPC";
    case 29:  return "ESPIPE";
    case 30:  return "EROFS";
    case 31:  return "EMLINK";
    case 32:  return "EPIPE";
    case 36:  return "ENAMETOOLONG";
    case 38:  return "ENOSYS";
    case 39:  return "ENOTEMPTY";
    case 40:  return "ELOOP";
    case 42:  return "ENOMSG";
    case 43:  return "EIDRM";
    case 61:  return "ENODATA";
    case 62:  return "ETIME";
    case 71:  return "EPROTO";
    case 74:  return "EBADMSG";
    case 75:  return "EOVERFLOW";
    case 84:  return "EILSEQ";
    case 88:  return "ENOTSOCK";
    case 89:  return "EDESTADDRREQ";
    case 90:  return "EMSGSIZE";
    case 92:  return "ENOPROTOOPT";
    case 93:  return "EPROTONOSUPPORT";
    case 95:  return "EOPNOTSUPP";
    case 97:  return "EAFNOSUPPORT";
    case 98:  return "EADDRINUSE";
    case 99:  return "EADDRNOTAVAIL";
    case 100: return "ENETDOWN";
    case 101: return "ENETUNREACH";
    case 103: return "ECONNABORTED";
    case 104: return "ECONNRESET";
    case 105: return "ENOBUFS";
    case 106: return "EISCONN";
    case 107: return "ENOTCONN";
    case 110: return "ETIMEDOUT";
    case 111: return "ECONNREFUSED";
    case 113: return "EHOSTUNREACH";
    case 114: return "EALREADY";
    case 115: return "EINPROGRESS";
    case 116: return "ESTALE";
    case 122: return "EDQUOT";
    case 125: return "ECANCELED";
    default:  return NULL;
    }
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap) {
    size_t pos = 0;

    /* Need at least 1 byte for the NUL terminator */
    if (!buf || size == 0)
        return 0;

    while (*fmt) {
        if (*fmt != '%') {
            EMIT(*fmt++);
            continue;
        }
        fmt++; /* skip '%' */

        /* ---- Parse flags ---- */
        int left_align = 0;
        int show_sign  = 0; /* '+' */
        int space_sign = 0; /* ' ' */
        int alt_form   = 0; /* '#' */
        char pad_char  = ' ';

        while (*fmt == '-' || *fmt == '0' || *fmt == '+' || *fmt == ' ' ||
               *fmt == '#') {
            if (*fmt == '-') left_align = 1;
            if (*fmt == '0' && !left_align) pad_char = '0';
            if (*fmt == '+') show_sign = 1;
            if (*fmt == ' ') space_sign = 1;
            if (*fmt == '#') alt_form = 1;
            fmt++;
        }
        /* Left-align overrides zero-pad */
        if (left_align) pad_char = ' ';

        /* ---- Parse width ---- */
        int width = 0;
        if (*fmt == '*') {
            width = va_arg(ap, int);
            fmt++;
            if (width < 0) {
                left_align = 1;
                /* -INT_MIN is UB; saturate instead. */
                width = width == INT_MIN ? INT_MAX : -width;
            }
        } else {
            while (*fmt >= '0' && *fmt <= '9') {
                /* Saturate instead of signed-overflow UB on huge
                 * widths in the format string. */
                if (width <= (INT_MAX - 9) / 10)
                    width = width * 10 + (*fmt - '0');
                else
                    width = INT_MAX;
                fmt++;
            }
        }

        /* ---- Parse precision ---- */
        int prec = -1; /* -1 means "not specified" */
        if (*fmt == '.') {
            fmt++;
            if (*fmt == '*') {
                /* "%.*s" takes the precision from an argument (stock
                 * drm_printf_indent() relies on it).  A negative value is
                 * treated as "not specified", as in C. */
                prec = va_arg(ap, int);
                fmt++;
                if (prec < 0)
                    prec = -1;
            } else {
                prec = 0;
                while (*fmt >= '0' && *fmt <= '9') {
                    if (prec <= (INT_MAX - 9) / 10)
                        prec = prec * 10 + (*fmt - '0');
                    else
                        prec = INT_MAX;
                    fmt++;
                }
            }
        }

        /* ---- Parse length modifier ---- */
        int is_ll = 0, is_l = 0, is_z = 0;
        if (*fmt == 'l') {
            fmt++;
            if (*fmt == 'l') { is_ll = 1; fmt++; }
            else              { is_l  = 1; }
        } else if (*fmt == 'z') {
            is_z = 1; fmt++;
        }

        char conv = *fmt++;

        /* ---- Handle each conversion ---- */
        switch (conv) {
        case '%':
            EMIT('%');
            break;

        case 'c':
            {
                char ch = (char)va_arg(ap, int);
                char tmp[1] = { ch };
                pos = emit_padded(buf, size, pos, tmp, 1,
                                  width, left_align, ' ');
            }
            break;

        case 's':
            {
                const char *s = va_arg(ap, const char *);
                if (!s) s = "(null)";
                size_t slen = strlen(s);
                if (prec >= 0 && (size_t)prec < slen)
                    slen = (size_t)prec;
                pos = emit_padded(buf, size, pos, s, slen,
                                  width, left_align, ' ');
            }
            break;

        case 'd':
        case 'i':
            {
                int64_t val;
                if      (is_ll) val = (int64_t)va_arg(ap, long long);
                else if (is_l)  val = (int64_t)va_arg(ap, long);
                else if (is_z)  val = (int64_t)va_arg(ap, int64_t);
                else            val = (int64_t)va_arg(ap, int);

                char tmp[66];
                int  neg = 0;
                int  n;
                if (val < 0) { neg = 1; val = -val; }
                n = u64_to_buf((uint64_t)val, 10, 0, tmp);

                /* Apply precision: minimum digit count */
                int digits = n;
                if (prec > digits) digits = prec;
                char sign = neg ? '-' : (show_sign ? '+' : (space_sign ? ' ' : 0));
                int sign_len = sign ? 1 : 0;
                int total = digits + sign_len;

                if (!left_align && pad_char == '0') {
                    /* sign then zeros then digits */
                    if (sign) EMIT(sign);
                    for (int i = total - sign_len; i < width - sign_len; i++)
                        EMIT('0');
                    for (int i = digits - n; i > 0; i--) EMIT('0');
                    for (int i = 0; i < n; i++) EMIT(tmp[i]);
                } else {
                    /* build into a local array for emit_padded */
                    char full[80];
                    int  fi = 0;
                    if (sign) full[fi++] = sign;
                    for (int i = digits - n; i > 0; i--) full[fi++] = '0';
                    for (int i = 0; i < n; i++) full[fi++] = tmp[i];
                    pos = emit_padded(buf, size, pos, full, (size_t)fi,
                                      width, left_align, pad_char);
                }
            }
            break;

        case 'u':
        case 'x':
        case 'X':
        case 'o':
            {
                uint64_t val;
                if      (is_ll) val = (uint64_t)va_arg(ap, unsigned long long);
                else if (is_l)  val = (uint64_t)va_arg(ap, unsigned long);
                else if (is_z)  val = (uint64_t)va_arg(ap, size_t);
                else            val = (uint64_t)va_arg(ap, unsigned int);

                unsigned int base = (conv == 'x' || conv == 'X') ? 16
                                  : (conv == 'o')                 ?  8
                                                                   : 10;
                int uppercase = (conv == 'X');

                char tmp[66];
                int n = u64_to_buf(val, base, uppercase, tmp);

                int digits = n;
                if (prec > digits) digits = prec;

                /* '%#x'/'%#X' prefix "0x"; '%#o' ensures a leading zero. */
                char prefix[2] = { 0, 0 };
                int prefix_len = 0;
                if (alt_form && val != 0) {
                    if (base == 16) {
                        prefix[0] = '0';
                        prefix[1] = uppercase ? 'X' : 'x';
                        prefix_len = 2;
                    } else if (base == 8 && tmp[0] != '0') {
                        prefix[0] = '0';
                        prefix_len = 1;
                    }
                }

                if (!left_align && pad_char == '0') {
                    for (int i = 0; i < prefix_len; i++) EMIT(prefix[i]);
                    for (int i = digits + prefix_len; i < width; i++) EMIT('0');
                    for (int i = digits - n; i > 0; i--) EMIT('0');
                    for (int i = 0; i < n; i++) EMIT(tmp[i]);
                } else {
                    char full[80];
                    int  fi = 0;
                    for (int i = 0; i < prefix_len; i++) full[fi++] = prefix[i];
                    for (int i = digits - n; i > 0; i--) full[fi++] = '0';
                    for (int i = 0; i < n; i++) full[fi++] = tmp[i];
                    pos = emit_padded(buf, size, pos, full, (size_t)fi,
                                      width, left_align, pad_char);
                }
            }
            break;

        case 'p':
            {
                char ext = *fmt;
                uintptr_t val;

                /* Kernel pointer extensions (mirrors lib/vsprintf.c). */
                if (ext == 'V') {
                    /* %pV: struct va_format { const char *fmt; va_list *va; } */
                    struct {
                        const char *fmt;
                        va_list *va;
                    } *vaf = va_arg(ap, void *);
                    fmt++;
                    if (vaf && vaf->fmt && vaf->va) {
                        char vbuf[256];
                        int vn = vsnprintf(vbuf, sizeof(vbuf), vaf->fmt,
                                           *vaf->va);
                        if (vn > 0)
                            pos = emit_padded(buf, size, pos, vbuf, (size_t)vn,
                                              width, left_align, ' ');
                    }
                    break;
                }

                if (ext == 'h') {
                    /* %*ph / %*phN / %phN: space-separated hex bytes. */
                    static const char hexd[] = "0123456789abcdef";
                    const unsigned char *data;
                    char hbuf[160];
                    int hn = 0;
                    int count = width;

                    fmt++;
                    if (*fmt >= '0' && *fmt <= '9') {
                        count = 0;
                        while (*fmt >= '0' && *fmt <= '9') {
                            if (count <= (INT_MAX - 9) / 10)
                                count = count * 10 + (*fmt - '0');
                            else
                                count = INT_MAX;
                            fmt++;
                        }
                    }
                    data = va_arg(ap, const unsigned char *);
                    if (count < 0)
                        count = 0;
                    for (int i = 0; i < count && hn + 3 < (int)sizeof(hbuf);
                         i++) {
                        if (i)
                            hbuf[hn++] = ' ';
                        hbuf[hn++] = hexd[data[i] >> 4];
                        hbuf[hn++] = hexd[data[i] & 0xf];
                    }
                    pos = emit_padded(buf, size, pos, hbuf, (size_t)hn, width,
                                      left_align, ' ');
                    break;
                }

                if (ext == 'M') {
                    /* %pM: colon-separated MAC address. */
                    static const char hexd[] = "0123456789abcdef";
                    const unsigned char *m = va_arg(ap, const unsigned char *);
                    char mbuf[18];
                    int mn = 0;

                    fmt++;
                    for (int i = 0; i < 6; i++) {
                        if (i)
                            mbuf[mn++] = ':';
                        mbuf[mn++] = hexd[m[i] >> 4];
                        mbuf[mn++] = hexd[m[i] & 0xf];
                    }
                    pos = emit_padded(buf, size, pos, mbuf, (size_t)mn, width,
                                      left_align, ' ');
                    break;
                }

                if (ext == 'a') {
                    /* %pa: physical address (always full-width hex). */
                    const uint64_t *pa = va_arg(ap, const uint64_t *);
                    char tmp[66];
                    char full[80];
                    int fi = 0;
                    int n = u64_to_buf(pa ? *pa : 0, 16, 0, tmp);

                    fmt++;
                    full[fi++] = '0';
                    full[fi++] = 'x';
                    for (int i = 0; i < 16 - n; i++)
                        full[fi++] = '0';
                    for (int i = 0; i < n; i++)
                        full[fi++] = tmp[i];
                    pos = emit_padded(buf, size, pos, full, (size_t)fi, width,
                                      left_align, ' ');
                    break;
                }

                if (ext == 'e' || ext == 'E') {
                    /* %pe: ERR_PTR as its symbolic errno, else signed decimal
                     * (same shape as upstream err_ptr()). */
                    long err = (long)va_arg(ap, void *);
                    const char *name = string_errno_name(err < 0 ? -err : err);
                    char ebuf[32];
                    int en = 0;

                    fmt++;
                    if (name) {
                        while (*name && en < (int)sizeof(ebuf) - 1)
                            ebuf[en++] = *name++;
                    } else {
                        char num[24];
                        int nn = u64_to_buf(
                            (uint64_t)(err < 0 ? -err : err), 10, 0, num);
                        if (err < 0)
                            ebuf[en++] = '-';
                        for (int i = 0; i < nn && en < (int)sizeof(ebuf) - 1;
                             i++)
                            ebuf[en++] = num[i];
                    }
                    pos = emit_padded(buf, size, pos, ebuf, (size_t)en, width,
                                      left_align, ' ');
                    break;
                }

                if (ext == 'S' || ext == 'B' || ext == 'F' || ext == 's' ||
                    ext == 'K' || ext == 'x') {
                    /* Symbolic printing needs kallsyms; the address is the
                     * best available representation. */
                    fmt++;
                }

                val = (uintptr_t)va_arg(ap, void *);
                {
                    char tmp[66];
                    int n = u64_to_buf((uint64_t)val, 16, 0, tmp);
                    /* "0x" prefix + zero-padded to pointer width */
                    int ptr_digits = (int)(sizeof(void *) * 2);
                    int digits = n > ptr_digits ? n : ptr_digits;
                    int total  = digits + 2; /* "0x" */

                    char full[80];
                    int fi = 0;
                    full[fi++] = '0';
                    full[fi++] = 'x';
                    for (int i = digits - n; i > 0; i--) full[fi++] = '0';
                    for (int i = 0; i < n; i++) full[fi++] = tmp[i];
                    pos = emit_padded(buf, size, pos, full, (size_t)(total > fi ? fi : total),
                                      width, left_align, ' ');
                }
            }
            break;

        default:
            /* Unknown specifier — emit literally */
            EMIT('%');
            EMIT(conv);
            break;
        }
    }

    /* NUL-terminate; pos is the logical length (may be >= size) */
    buf[pos < size ? pos : size - 1] = '\0';
    return (int)pos;
}

#undef EMIT

int snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int ret = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return ret;
}

int vscnprintf(char *buf, size_t size, const char *fmt, va_list args) {
    int n = vsnprintf(buf, size, fmt, args);
    return n < (int)size ? n : (int)size - 1;
}

int scnprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int ret = vscnprintf(buf, size, fmt, ap);
    va_end(ap);
    return ret;
}

int vsprintf(char *buf, const char *fmt, va_list ap) {
    /* Unbounded write — caller must ensure buf is large enough. */
    return vsnprintf(buf, (size_t)-1, fmt, ap);
}

int sprintf(char *buf, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    /* Unbounded write — caller must ensure buf is large enough. */
    int ret = vsnprintf(buf, (size_t)-1, fmt, ap);
    va_end(ap);
    return ret;
}
