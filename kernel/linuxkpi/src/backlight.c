/* Backlight class devices: panel brightness for i915 and amdgpu.
 *
 * Replaces upstream drivers/video/backlight/backlight.c. Each device is
 * published as /sys/devices/virtual/backlight/<name> with a link in
 * /sys/class/backlight, which is what logind, powerdevil and
 * systemd-backlight look for.
 *
 * The sysfs files belong to a permanent per-name record rather than to the
 * backlight_device: a file can still be open when the driver unregisters, and
 * a later registration under the same name reuses the directory. */

#include <linux/backlight.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <linuxkpi/log.h>
#include <linuxkpi/native.h>
#include <linuxkpi/native_sysfs.h>

/* Native, from ascension/fs/sysfs.h; that header cannot be mixed with Linux's. */
extern void *sysfs_virtual_device_dir(const char *class_name, const char *name);
extern void sysfs_virtual_device_link(void *class_dir, const char *class_name,
                                      const char *name, bool linked);
extern int sysfs_uevent_file(void *dir, void *ctx,
                             int (*show)(void *ctx, char *buf,
                                         unsigned int size));
extern void sysfs_uevent_emit(void *dir, const char *action);

struct kpi_backlight {
  struct list_head node;
  struct mutex lock; /* protects bd, and every call into its ops */
  struct backlight_device *bd;
  void *dir;
  char name[64];
};

static LIST_HEAD(kpi_backlights);
static DEFINE_MUTEX(kpi_backlights_lock);

/* ── attributes ─────────────────────────────────────────────────────────── */

enum kpi_bl_prop { BL_BRIGHTNESS, BL_ACTUAL, BL_MAX, BL_POWER, BL_TYPE, BL_SCALE };

static int kpi_bl_show(struct kpi_backlight *bl, enum kpi_bl_prop prop,
                       char *buf, unsigned int size) {
  static const char *const types[] = {
      [BACKLIGHT_RAW] = "raw",
      [BACKLIGHT_PLATFORM] = "platform",
      [BACKLIGHT_FIRMWARE] = "firmware",
  };
  static const char *const scales[] = {
      [BACKLIGHT_SCALE_UNKNOWN] = "unknown",
      [BACKLIGHT_SCALE_LINEAR] = "linear",
      [BACKLIGHT_SCALE_NON_LINEAR] = "non-linear",
  };
  struct backlight_device *bd;
  int value = 0;

  mutex_lock(&bl->lock);
  bd = bl->bd;
  if (!bd) {
    mutex_unlock(&bl->lock);
    return -ENXIO;
  }
  switch (prop) {
  case BL_TYPE:
  case BL_SCALE: {
    const char *text = prop == BL_TYPE ? types[bd->props.type]
                                       : scales[bd->props.scale];
    mutex_unlock(&bl->lock);
    return snprintf(buf, size, "%s\n", text);
  }
  case BL_BRIGHTNESS:
    value = bd->props.brightness;
    break;
  case BL_ACTUAL:
    value = bd->ops && bd->ops->get_brightness ? bd->ops->get_brightness(bd)
                                               : bd->props.brightness;
    break;
  case BL_MAX:
    value = bd->props.max_brightness;
    break;
  case BL_POWER:
    value = bd->props.power;
    break;
  }
  mutex_unlock(&bl->lock);
  return value < 0 ? value : snprintf(buf, size, "%d\n", value);
}

#define BL_SHOW(fn, prop)                                                      \
  static int fn(void *ctx, char *buf, unsigned int size) {                     \
    return kpi_bl_show(ctx, prop, buf, size);                                  \
  }
BL_SHOW(kpi_bl_brightness_show, BL_BRIGHTNESS)
BL_SHOW(kpi_bl_actual_show, BL_ACTUAL)
BL_SHOW(kpi_bl_max_show, BL_MAX)
BL_SHOW(kpi_bl_power_show, BL_POWER)
BL_SHOW(kpi_bl_type_show, BL_TYPE)
BL_SHOW(kpi_bl_scale_show, BL_SCALE)

static int kpi_bl_uevent_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  (void)buf;
  (void)size;
  return 0; /* no properties, as upstream */
}

static int kpi_bl_brightness_store(void *ctx, const char *buf,
                                   unsigned int size) {
  struct kpi_backlight *bl = ctx;
  unsigned long value;
  int ret = kstrtoul(buf, 0, &value);

  if (ret)
    return ret;
  mutex_lock(&bl->lock);
  ret = bl->bd ? backlight_device_set_brightness(bl->bd, value) : -ENXIO;
  mutex_unlock(&bl->lock);
  if (ret)
    return ret;
  sysfs_uevent_emit(bl->dir, "change");
  return (int)size;
}

static int kpi_bl_power_store(void *ctx, const char *buf, unsigned int size) {
  struct kpi_backlight *bl = ctx;
  unsigned long value;
  int ret = kstrtoul(buf, 0, &value);

  if (ret)
    return ret;
  if (value > BACKLIGHT_POWER_OFF)
    return -EINVAL;
  mutex_lock(&bl->lock);
  if (bl->bd) {
    int old = bl->bd->props.power;

    bl->bd->props.power = (int)value;
    ret = backlight_update_status(bl->bd);
    if (ret < 0)
      bl->bd->props.power = old;
  } else {
    ret = -ENXIO;
  }
  mutex_unlock(&bl->lock);
  return ret < 0 ? ret : (int)size;
}

/* ── registration ───────────────────────────────────────────────────────── */

int backlight_device_set_brightness(struct backlight_device *bd,
                                    unsigned long brightness) {
  int old = bd->props.brightness;
  int ret;

  if (brightness > (unsigned long)bd->props.max_brightness)
    return -EINVAL;
  bd->props.brightness = (int)brightness;
  ret = backlight_update_status(bd);
  if (ret < 0) {
    bd->props.brightness = old;
    return ret;
  }
  return 0;
}

/* Call with kpi_backlights_lock held. */
static struct kpi_backlight *kpi_bl_find(const char *name) {
  struct kpi_backlight *bl;

  list_for_each_entry(bl, &kpi_backlights, node)
    if (!strcmp(bl->name, name))
      return bl;
  return NULL;
}

static void kpi_bl_create_files(struct kpi_backlight *bl) {
  bl->dir = sysfs_virtual_device_dir("backlight", bl->name);
  if (!bl->dir)
    return;
  asc_sysfs_attr_file(bl->dir, "brightness", 0644, bl, kpi_bl_brightness_show,
                      kpi_bl_brightness_store, NULL);
  asc_sysfs_attr_file(bl->dir, "actual_brightness", 0444, bl,
                      kpi_bl_actual_show, NULL, NULL);
  asc_sysfs_attr_file(bl->dir, "max_brightness", 0444, bl, kpi_bl_max_show,
                      NULL, NULL);
  asc_sysfs_attr_file(bl->dir, "bl_power", 0644, bl, kpi_bl_power_show,
                      kpi_bl_power_store, NULL);
  asc_sysfs_attr_file(bl->dir, "type", 0444, bl, kpi_bl_type_show, NULL, NULL);
  asc_sysfs_attr_file(bl->dir, "scale", 0444, bl, kpi_bl_scale_show, NULL,
                      NULL);
  sysfs_uevent_file(bl->dir, bl, kpi_bl_uevent_show);
}

struct backlight_device *
backlight_device_register(const char *name, struct device *dev, void *devdata,
                          const struct backlight_ops *ops,
                          const struct backlight_properties *props) {
  struct backlight_device *bd;
  struct kpi_backlight *bl;

  if (!name || !*name || strlen(name) >= sizeof(bl->name))
    return ERR_PTR(-EINVAL);
  bd = kzalloc(sizeof(*bd), GFP_KERNEL);
  if (!bd)
    return ERR_PTR(-ENOMEM);
  if (props)
    bd->props = *props;
  if (bd->props.type <= 0 || bd->props.type >= BACKLIGHT_TYPE_MAX)
    bd->props.type = BACKLIGHT_RAW;
  if (bd->props.scale > BACKLIGHT_SCALE_NON_LINEAR)
    bd->props.scale = BACKLIGHT_SCALE_UNKNOWN;
  mutex_init(&bd->update_lock);
  mutex_init(&bd->ops_lock);
  INIT_LIST_HEAD(&bd->entry);
  bd->ops = ops;
  bd->dev.parent = dev;
  dev_set_name(&bd->dev, "%s", name); /* i915 frees its copy of the name */
  dev_set_drvdata(&bd->dev, devdata);

  mutex_lock(&kpi_backlights_lock);
  bl = kpi_bl_find(name);
  if (bl && bl->bd) {
    mutex_unlock(&kpi_backlights_lock);
    kfree(bd);
    return ERR_PTR(-EEXIST);
  }
  if (!bl) {
    bl = kzalloc(sizeof(*bl), GFP_KERNEL);
    if (!bl) {
      mutex_unlock(&kpi_backlights_lock);
      kfree(bd);
      return ERR_PTR(-ENOMEM);
    }
    mutex_init(&bl->lock);
    strscpy(bl->name, name, sizeof(bl->name));
    kpi_bl_create_files(bl);
    list_add_tail(&bl->node, &kpi_backlights);
  }
  mutex_lock(&bl->lock);
  bl->bd = bd;
  mutex_unlock(&bl->lock);
  if (bl->dir) {
    sysfs_virtual_device_link(asc_sysfs_class_dir("backlight"), "backlight",
                              bl->name, true);
    sysfs_uevent_emit(bl->dir, "add");
  }
  mutex_unlock(&kpi_backlights_lock);
  kprintf("[  OK  ] backlight: %s, brightness %d of %d\n", bl->name,
          bd->props.brightness, bd->props.max_brightness);
  return bd;
}

void backlight_device_unregister(struct backlight_device *bd) {
  struct kpi_backlight *bl;

  if (IS_ERR_OR_NULL(bd))
    return;
  mutex_lock(&kpi_backlights_lock);
  bl = kpi_bl_find(dev_name(&bd->dev));
  if (bl && bl->bd == bd) {
    if (bl->dir) {
      sysfs_uevent_emit(bl->dir, "remove");
      sysfs_virtual_device_link(asc_sysfs_class_dir("backlight"), "backlight",
                                bl->name, false);
    }
    mutex_lock(&bl->lock);
    bl->bd = NULL;
    mutex_unlock(&bl->lock);
  }
  mutex_unlock(&kpi_backlights_lock);
  kfree(bd);
}

/* Callers only test the result and drop it with put_device(), which does not
 * count references for a device without a class. */
struct backlight_device *backlight_device_get_by_name(const char *name) {
  struct kpi_backlight *bl;
  struct backlight_device *bd;

  mutex_lock(&kpi_backlights_lock);
  bl = kpi_bl_find(name);
  bd = bl ? bl->bd : NULL;
  mutex_unlock(&kpi_backlights_lock);
  return bd;
}

/* Some firmware hands the panel over at brightness 0, which would leave it
 * dark until userspace steps in. Runs from a work item after the i915 probe,
 * so it never re-enters the driver's modeset locks from registration. */
void linuxkpi_backlight_ensure_on(void) {
  struct kpi_backlight *bl;

  mutex_lock(&kpi_backlights_lock);
  bl = kpi_bl_find("intel_backlight");
  mutex_unlock(&kpi_backlights_lock);
  if (!bl)
    return;
  mutex_lock(&bl->lock);
  if (bl->bd && bl->bd->props.brightness == 0 &&
      bl->bd->props.max_brightness > 0) {
    kprintf("[I915] raising zero initial intel_backlight brightness to %d\n",
            bl->bd->props.max_brightness);
    bl->bd->props.power = BACKLIGHT_POWER_ON;
    backlight_device_set_brightness(bl->bd, bl->bd->props.max_brightness);
  }
  mutex_unlock(&bl->lock);
}

/* ── test device ────────────────────────────────────────────────────────── */

/* `kpi_backlight_test` on the command line adds a panel-less device, because
 * QEMU has no backlight (scripts/tests/test_backlight_boot.py). It refuses
 * level 13 so that a driver error can be tested too. */
static int kpi_bl_test_level = 40;

static int kpi_bl_test_update(struct backlight_device *bd) {
  if (bd->props.brightness == 13)
    return -EIO;
  kpi_bl_test_level = backlight_get_brightness(bd);
  return 0;
}

static int kpi_bl_test_get(struct backlight_device *bd) {
  (void)bd;
  return kpi_bl_test_level;
}

static const struct backlight_ops kpi_bl_test_ops = {
    .update_status = kpi_bl_test_update,
    .get_brightness = kpi_bl_test_get,
};

static int __init kpi_bl_test_init(void) {
  struct backlight_properties props = {
      .brightness = 40, .max_brightness = 100, .type = BACKLIGHT_RAW};

  if (!strstr(linuxkpi_boot_cmdline(), "kpi_backlight_test"))
    return 0;
  return PTR_ERR_OR_ZERO(backlight_device_register(
      "test_backlight", NULL, NULL, &kpi_bl_test_ops, &props));
}
late_initcall(kpi_bl_test_init);
