#ifndef LINUXKPI_ASM_SWITCH_TO_OVERLAY_H
#define LINUXKPI_ASM_SWITCH_TO_OVERLAY_H

#ifdef LINUXKPI_NET_FRONTEND
/* Legacy 2.6-era wrapper includes <asm/switch_to.h>; AvoryOS handles context
 * switching natively. */
#else
#include_next <asm/switch_to.h>
#endif

#endif
