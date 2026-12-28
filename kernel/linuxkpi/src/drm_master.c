/* DRM master handover without virtual terminal switches.
 *
 * On Linux a new session gets its own VT. Switching to it makes the previous
 * display server drop DRM master, so logind's SET_MASTER for the new
 * compositor succeeds. AvoryOS has one VT and VT_ACTIVATE switches nothing:
 * SDDM's Xorg keeps master for five seconds after a Wayland login, logind gets
 * -EBUSY, and KWin exits because it cannot open the GPU.
 *
 * Do here what the VT switch would have done: when a CAP_SYS_ADMIN caller
 * (logind, seatd, a root display server) asks for master, take it from the
 * current holder. The old server's later modeset calls fail with -EACCES, so
 * its exit cannot disturb the new session's display either.
 *
 * Between the two owners the screen goes to the kernel console's buffer,
 * blanked, with every other plane off. Otherwise the greeter's last picture and
 * its cursor stay visible until the new compositor draws its first frame. */

#include <drm/drm_auth.h>
#include <drm/drm_client_event.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <linux/capability.h>
#include <linux/mutex.h>

#include <linuxkpi/drm_console.h>
#include <linuxkpi/log.h>

int linuxkpi_original_drm_setmaster_ioctl(struct drm_device *dev, void *data,
                                          struct drm_file *file_priv);

int drm_setmaster_ioctl(struct drm_device *dev, void *data,
                        struct drm_file *file_priv) {
  int ret = linuxkpi_original_drm_setmaster_ioctl(dev, data, file_priv);

  /* Retried because another open() can become master between the two steps. */
  for (int tries = 0; ret == -EBUSY && tries < 4; tries++) {
    bool dropped = false;

    /* The original also lets a former master ask without the capability. */
    if (!capable(CAP_SYS_ADMIN))
      return ret;

    mutex_lock(&dev->master_mutex);
    if (dev->master) {
      if (dev->driver->master_drop)
        dev->driver->master_drop(dev, file_priv);
      drm_master_put(&dev->master);
      dropped = true;
    }
    mutex_unlock(&dev->master_mutex);

    /* Takes master_mutex itself and does nothing if somebody is master again.
     * The buffer is already black in KD_GRAPHICS; the second call blanks the
     * console text that restoring draws in KD_TEXT. */
    if (dropped) {
      drm_client_dev_restore(dev);
      linuxkpi_drm_console_enter_graphics();
    }

    ret = linuxkpi_original_drm_setmaster_ioctl(dev, data, file_priv);
    if (dropped && !ret)
      kprintf("[DRM] %s: display handed over to a new session\n",
              dev->driver->name ? dev->driver->name : "drm");
  }
  return ret;
}
