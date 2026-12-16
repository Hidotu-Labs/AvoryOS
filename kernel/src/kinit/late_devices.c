#include "boot_prof.h"
#include "kinit.h"

#include "drivers/audio/ac97.h"
#include "drivers/audio/alsa_emu.h"
#include "drivers/audio/audio_dsp.h"
#include "drivers/audio/hda.h"
#include "drivers/audio/sb16.h"
#include "drivers/net/e1000.h"
#include "drivers/net/rtl8139.h"
#include "lib/string.h"
#include "net/core.h"
#include <ascension/sched/sched.h>

extern void ksm_init(void);
extern void zram_init(void);

static bool late_net_core_initialized = false;
static bool late_enable_dhcp = false;
static bool late_devices_started = false;
static bool late_devices_done = false;

static void late_devices_run(void) {
  sb16_init();
  boot_prof_mark("sb16_init_done");
  ac97_init();
  hda_init();
  boot_prof_mark("hda_init_done");

  sb16_register_vfs();
  ac97_register_vfs();
  hda_register_vfs();
  audio_dsp_register_vfs();
  alsa_emu_register_vfs();

  if (!late_net_core_initialized)
    net_core_init();
  rtl8139_phase1_init();
  e1000_init();
  zram_init();
  ksm_init();
  kinit_network_start(late_enable_dhcp);
  boot_prof_mark("late_devices_done");
  __atomic_store_n(&late_devices_done, true, __ATOMIC_RELEASE);
}

static void late_devices_thread_entry(void) {
  late_devices_run();
}

void kinit_wait_late_devices(void) {
  if (!late_devices_started)
    return;
  while (!__atomic_load_n(&late_devices_done, __ATOMIC_ACQUIRE))
    sched_yield();
}

void kinit_late_devices(bool net_core_initialized, bool enable_dhcp,
                        bool async_ok) {
  late_net_core_initialized = net_core_initialized;
  late_enable_dhcp = enable_dhcp;
  late_devices_started = true;
  if (async_ok) {
    struct thread *t =
        sched_create_kernel_thread(late_devices_thread_entry, NULL, true);
    if (t) {
      strcpy(t->comm, "late-init");
      return;
    }
  }
  late_devices_run();
}