#ifndef KINIT_BOOT_PROF_H
#define KINIT_BOOT_PROF_H

#include <stdint.h>

void boot_prof_mark(const char *label);
void boot_prof_dump(void);

#endif
