#include "kprintf.h"
#include "kprintf_internal.h"

void vkprintf(const char *fmt, va_list ap) {
  kprintf_vemit(fmt, ap);
}

void kprintf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vkprintf(fmt, ap);
  va_end(ap);
}