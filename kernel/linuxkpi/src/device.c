/* LinuxKPI device core: identity, driver data, devres and the printk helpers.
 * See linux/device.h for the contract. */

#include "device_internal.h"

static LIST_HEAD(created_devices);
static LIST_HEAD(class_devices);
static DEFINE_SPINLOCK(class_devices_lock);

static bool device_refcounted(const struct device *dev);

/* ── identity / driver data ─────────────────────────────────────────────── */

void *dev_get_drvdata(const struct device *dev) {
  return dev ? dev->driver_data : NULL;
}

/* Backing functions for the _Generic dev_fwnode() macro in property.h. */
const struct fwnode_handle *__dev_fwnode_const(const struct device *dev) {
  return dev ? dev->fwnode : NULL;
}

struct fwnode_handle *__dev_fwnode(struct device *dev) {
  return dev ? dev->fwnode : NULL;
}

void dev_set_drvdata(struct device *dev, void *data) {
  if (dev)
    dev->driver_data = data;
}

void device_set_node(struct device *dev, struct fwnode_handle *fwnode) {
  dev->fwnode = fwnode;
  dev->of_node = to_of_node(fwnode);
}

void device_initialize(struct device *dev) {
  dev->power.can_wakeup = false;
  dev->power.should_wakeup = false;
  pm_runtime_init(dev);
  INIT_LIST_HEAD(&dev->devres_head);
  spin_lock_init(&dev->devres_lock);
  INIT_LIST_HEAD(&dev->kpi_list);
  INIT_LIST_HEAD(&dev->kpi_bus_node);
  INIT_LIST_HEAD(&dev->kpi_class_node);
  dev->kpi_refs = 1;
}

static const char *device_pci_ancestor_name(struct device *dev) {
  for (struct device *parent = dev->parent; parent; parent = parent->parent)
    if (parent->bus && parent->bus->name &&
        !strcmp(parent->bus->name, "pci"))
      return dev_name(parent);
  return NULL;
}

static bool device_is_drm_minor(struct device *dev) {
  return dev->devt && dev->class && dev->class->name &&
         !strcmp(dev->class->name, "drm") &&
         !(strncmp(dev_name(dev), "card", 4) == 0 && MINOR(dev->devt) >= 192);
}

int device_add(struct device *dev) {
  if (!dev)
    return -EINVAL;

  /* The device hierarchy feeds kobj.parent, which imported code passes to
   * sysfs_create_link() (DRM's MODESET-only controlD compat link reads it and
   * turns a NULL parent into -EINVAL, failing drm_dev_register). */
  dev->kobj.parent = dev->parent ? &dev->parent->kobj : NULL;
  if (!dev->kobj.name)
    dev->kobj.name = dev_name(dev);

  /* Dynamic sysfs: class devices get /sys/class/<class>/<name>, then their
   * attribute groups are materialized with real show/store callbacks. */
  if (dev->class) {
    void *class_dir = dev->class->kpi_dir;

    if (!class_dir && dev->class->name)
      class_dir = asc_sysfs_class_dir(dev->class->name);
    if (device_is_drm_minor(dev)) {
      dev->kobj.sd = asc_sysfs_drm_minor_add(
          class_dir, dev_name(dev), device_pci_ancestor_name(dev),
          dev->parent && dev->parent->bus ? dev->parent->bus->name : "virtual",
          dev_name(dev->parent ? dev->parent : dev),
          MAJOR(dev->devt), MINOR(dev->devt));
      if (!dev->kobj.sd)
        return -ENOMEM;
    } else if (class_dir) {
      dev->kobj.sd = (struct kernfs_node *)asc_sysfs_device_dir(
          class_dir, dev_name(dev));
    }
    device_add_groups(dev, dev->groups);
  }

  /* devtmpfs equivalent for character devices: a class devnode() names the
   * /dev path (DRM uses "dri/cardN" and "dri/renderD128").  Other classes
   * have no devnode yet, so this stays a no-op for them. */
  if (dev->class && dev->class->devnode && dev->devt) {
    char *node_name = dev->class->devnode(dev, NULL);

    if (node_name) {
      if (strncmp(node_name, "dri/", 4) == 0)
        linuxkpi_drm_devnode_register(dev, node_name);
      kfree(node_name);
    }
  }
  if (dev->class) {
    spin_lock(&class_devices_lock);
    list_add_tail(&dev->kpi_class_node, &class_devices);
    spin_unlock(&class_devices_lock);
    device_add_groups(dev, dev->class->dev_groups);
  }
  if (dev->type)
    device_add_groups(dev, dev->type->groups);
  int ret = linuxkpi_bus_add_device(dev);
  if (ret)
    device_del(dev);
  return ret;
}

int device_register(struct device *dev) {
  if (!dev)
    return -EINVAL;
  if (!dev->devres_head.next)
    device_initialize(dev);
  return device_add(dev);
}

void device_del(struct device *dev) {
  if (!dev)
    return;
  linuxkpi_bus_remove_device(dev);
  spin_lock(&class_devices_lock);
  if (dev->kpi_class_node.next)
    list_del_init(&dev->kpi_class_node);
  spin_unlock(&class_devices_lock);

  /* Remove the dynamic sysfs directory (and its attributes), then the
   * devtmpfs node, then let device_is_registered() turn false. */
  if (dev->kobj.sd && dev->class) {
    void *class_dir = dev->class->kpi_dir;

    if (!class_dir && dev->class->name)
      class_dir = asc_sysfs_class_dir(dev->class->name);
    if (device_is_drm_minor(dev))
      asc_sysfs_drm_minor_remove(class_dir, dev_name(dev),
                                device_pci_ancestor_name(dev),
                                dev->parent && dev->parent->bus ? dev->parent->bus->name : "virtual",
                                dev_name(dev->parent ? dev->parent : dev),
                                MAJOR(dev->devt), MINOR(dev->devt));
    else if (class_dir)
      asc_sysfs_remove(class_dir, dev_name(dev));
    dev->kobj.sd = NULL;
  }
  if (dev->class && dev->class->devnode && dev->devt) {
    char *node_name = dev->class->devnode(dev, NULL);

    if (node_name) {
      if (strncmp(node_name, "dri/", 4) == 0)
        linuxkpi_drm_devnode_unregister(node_name);
      kfree(node_name);
    }
  }
  dev->kobj.name = NULL;
}

void device_unregister(struct device *dev) {
  if (!dev)
    return;
  devres_release_all(dev);
  device_del(dev);
  /* Devices created by __kpi_device_create() are on the global list; manual
   * unregister+kfree (tests) must unlink them so the list never dangles. */
  if (dev->kpi_list.next && dev->kpi_list.next != &dev->kpi_list)
    list_del(&dev->kpi_list);
  if (device_refcounted(dev))
    put_device(dev);
  else if (dev->release)
    dev->release(dev);
}

static bool device_refcounted(const struct device *dev) {
  return (dev->bus && dev->bus->match) ||
         (dev->class && dev->class->dev_release);
}

struct device *get_device(struct device *dev) {
  if (dev && device_refcounted(dev))
    __atomic_add_fetch(&dev->kpi_refs, 1, __ATOMIC_RELAXED);
  return dev;
}

void put_device(struct device *dev) {
  if (!dev || !device_refcounted(dev) ||
      __atomic_sub_fetch(&dev->kpi_refs, 1, __ATOMIC_ACQ_REL))
    return;
  if (dev->release)
    dev->release(dev);
  else if (dev->type && dev->type->release)
    dev->type->release(dev);
  else if (dev->class && dev->class->dev_release)
    dev->class->dev_release(dev);
}

int dev_set_name(struct device *dev, const char *fmt, ...) {
  va_list ap;

  if (!dev)
    return -EINVAL;

  va_start(ap, fmt);
  vsnprintf(dev->kpi_name, sizeof(dev->kpi_name), fmt, ap);
  va_end(ap);
  dev->init_name = dev->kpi_name;
  return 0;
}

int __kpi_dev_printk(const char *level, const struct device *dev,
                     const char *fmt, ...) {
  char buf[192];
  va_list ap;
  int n;

  va_start(ap, fmt);
  n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);

  if (level && level[0] == '\001' && level[1])
    level += 2;
  kprintf("(%s) %s\n", dev_name(dev), buf);
  return n;
}

/* ── classes / device creation ──────────────────────────────────────────── */

struct class *class_create(const char *name) {
  struct class *cls = kzalloc(sizeof(*cls), GFP_KERNEL);

  if (cls) {
    cls->name = name;
    cls->kpi_dir = name ? asc_sysfs_class_dir(name) : NULL;
  }
  return cls;
}

int class_register(const struct class *cls) {
  if (!cls || !cls->name)
    return -EINVAL;
  return asc_sysfs_class_dir(cls->name) ? 0 : -ENOMEM;
}

void class_unregister(const struct class *cls) {
  /* Native sysfs owns the class directory. Each device removes its node
   * at device_del(), and the name can be reused by the next registration. */
  (void)cls;
}

struct device *class_find_device_by_name(const struct class *cls,
                                          const char *name) {
  struct device *dev;
  if (!cls || !name)
    return NULL;
  spin_lock(&class_devices_lock);
  list_for_each_entry(dev, &class_devices, kpi_class_node) {
    if (dev->class == cls && !strcmp(dev_name(dev), name)) {
      get_device(dev);
      spin_unlock(&class_devices_lock);
      return dev;
    }
  }
  spin_unlock(&class_devices_lock);
  return NULL;
}

void class_destroy(const struct class *cls) {
  if (cls)
    kfree((void *)cls);
}

static struct device *kpi_device_create_va(const struct class *cls,
                                           struct device *parent, dev_t devt,
                                           void *drvdata,
                                           const struct attribute_group **groups,
                                           const char *fmt, va_list ap) {
  struct device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);

  if (!dev)
    return ERR_PTR(-ENOMEM);

  device_initialize(dev);
  dev->class = (struct class *)cls;
  dev->parent = parent;
  dev->devt = devt;
  dev->driver_data = drvdata;
  dev->groups = groups;

  vsnprintf(dev->kpi_name, sizeof(dev->kpi_name), fmt, ap);
  dev->init_name = dev->kpi_name;

  list_add_tail(&dev->kpi_list, &created_devices);
  device_register(dev);
  return dev;
}

struct device *__kpi_device_create(const struct class *cls,
                                   struct device *parent, dev_t devt,
                                   void *drvdata, const char *fmt, ...) {
  struct device *dev;
  va_list ap;

  va_start(ap, fmt);
  dev = kpi_device_create_va(cls, parent, devt, drvdata, NULL, fmt, ap);
  va_end(ap);
  return dev;
}

struct device *device_create_with_groups(const struct class *cls,
                                         struct device *parent, dev_t devt,
                                         void *drvdata,
                                         const struct attribute_group **groups,
                                         const char *fmt, ...) {
  struct device *dev;
  va_list ap;

  va_start(ap, fmt);
  dev = kpi_device_create_va(cls, parent, devt, drvdata, groups, fmt, ap);
  va_end(ap);
  return dev;
}

void __kpi_device_destroy(const struct class *cls, dev_t devt) {
  struct device *dev, *tmp;

  (void)cls;
  list_for_each_entry_safe(dev, tmp, &created_devices, kpi_list) {
    if (dev->devt == devt) {
      device_unregister(dev);
      kfree(dev);
      return;
    }
  }
}
