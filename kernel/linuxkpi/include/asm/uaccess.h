#ifndef LINUXKPI_ASM_UACCESS_OVERLAY_H
#define LINUXKPI_ASM_UACCESS_OVERLAY_H

#ifdef LINUXKPI_NET_FRONTEND
#include <linux/uaccess.h>
#else
#include_next <asm/uaccess.h>
#endif

#endif
