/* Minimal Linux I2C core for LinuxKPI (Phase 5 C4).
 *
 * Scope: adapter registration and master transfers for the DRM DDC/EDID path
 * and the amdgpu DM adapter.  This is deliberately not i2c-core-base.c (the
 * plan rules that import out of P5): no clients/instantiation, no
 * OF/ACPI adapter lookup, no /dev/i2c-N, no suspend/resume.  Lock ops and the
 * SMBus data types exist for i2c-algo-bit/drm_dp_helper; SMBus emulation
 * itself is still absent.  Every divergence is recorded in
 * docs/graphics/linuxkpi-driver-development.md. */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/sprintf.h>

#define I2C_KPI_MAX_ADAPTERS 64

struct device_type i2c_adapter_type = {
    .name = "i2c_adapter",
};

/* Default bus locking: upstream's i2c_adapter_lock_ops over rt_mutex; ours is
 * the plain sleeping mutex.  Drivers with segment-aware needs (drm_dp_helper)
 * replace lock_ops after registration. */
static void i2c_kpi_lock_bus(struct i2c_adapter *adap, unsigned int flags) {
  (void)flags;
  mutex_lock(&adap->bus_lock);
}

static int i2c_kpi_trylock_bus(struct i2c_adapter *adap, unsigned int flags) {
  (void)flags;
  return mutex_trylock(&adap->bus_lock);
}

static void i2c_kpi_unlock_bus(struct i2c_adapter *adap, unsigned int flags) {
  (void)flags;
  mutex_unlock(&adap->bus_lock);
}

static const struct i2c_lock_operations i2c_kpi_default_lock_ops = {
    .lock_bus = i2c_kpi_lock_bus,
    .trylock_bus = i2c_kpi_trylock_bus,
    .unlock_bus = i2c_kpi_unlock_bus,
};

/* Adapter registry.  The array caps the bus count at 64; slots are taken
 * lowest-free-first (dynamic) or at adap->nr (numbered). */
static struct i2c_adapter *i2c_kpi_adapters[I2C_KPI_MAX_ADAPTERS];
static DEFINE_MUTEX(i2c_kpi_adapters_lock);

static int i2c_kpi_register(struct i2c_adapter *adap, int nr) {
  int id = nr;

  if (!adap || !adap->algo)
    return -EINVAL;

  mutex_lock(&i2c_kpi_adapters_lock);
  if (id < 0) {
    for (id = 0; id < I2C_KPI_MAX_ADAPTERS; id++)
      if (!i2c_kpi_adapters[id])
        break;
    if (id == I2C_KPI_MAX_ADAPTERS) {
      mutex_unlock(&i2c_kpi_adapters_lock);
      return -ENOSPC;
    }
  } else if (id >= I2C_KPI_MAX_ADAPTERS) {
    mutex_unlock(&i2c_kpi_adapters_lock);
    return -EINVAL;
  } else if (i2c_kpi_adapters[id]) {
    mutex_unlock(&i2c_kpi_adapters_lock);
    return -EBUSY;
  }

  mutex_init(&adap->bus_lock);
  /* Upstream i2c_register_adapter() default; i2c-algo-bit's SCL-stretch
   * wait times out after adap->timeout jiffies, so 0 fails every slow ack. */
  if (!adap->timeout)
    adap->timeout = HZ;
  if (!adap->lock_ops)
    adap->lock_ops = &i2c_kpi_default_lock_ops;
  adap->nr = id;
  adap->dev.type = &i2c_adapter_type;
  if (!adap->name[0])
    snprintf(adap->name, sizeof(adap->name), "i2c-%d", id);
  i2c_kpi_adapters[id] = adap;
  mutex_unlock(&i2c_kpi_adapters_lock);
  return 0;
}

int i2c_add_adapter(struct i2c_adapter *adap) { return i2c_kpi_register(adap, -1); }

int i2c_add_numbered_adapter(struct i2c_adapter *adap) {
  if (adap->nr < 0)
    return -EINVAL;
  return i2c_kpi_register(adap, adap->nr);
}

void i2c_del_adapter(struct i2c_adapter *adap) {
  if (!adap)
    return;

  mutex_lock(&i2c_kpi_adapters_lock);
  if (adap->nr >= 0 && adap->nr < I2C_KPI_MAX_ADAPTERS &&
      i2c_kpi_adapters[adap->nr] == adap)
    i2c_kpi_adapters[adap->nr] = NULL;
  mutex_unlock(&i2c_kpi_adapters_lock);
}

struct i2c_adapter *i2c_get_adapter(int nr) {
  struct i2c_adapter *adap = NULL;

  if (nr < 0 || nr >= I2C_KPI_MAX_ADAPTERS)
    return NULL;

  mutex_lock(&i2c_kpi_adapters_lock);
  adap = i2c_kpi_adapters[nr];
  mutex_unlock(&i2c_kpi_adapters_lock);
  return adap;
}

/* No adapter reference counting: adapters live as long as their driver owns
 * them and i2c_del_adapter() only unregisters (documented in the gap log). */
void i2c_put_adapter(struct i2c_adapter *adap) { (void)adap; }

struct i2c_adapter *i2c_verify_adapter(struct device *dev) {
  if (!dev || dev->type != &i2c_adapter_type)
    return NULL;
  return to_i2c_adapter(dev);
}

int __i2c_transfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num) {
  int ret = -EOPNOTSUPP;
  int retries, try;

  if (!adap || !adap->algo || !adap->algo->master_xfer)
    return -EOPNOTSUPP;

  /* Unlocked flavor: assume the caller already holds adap->bus_lock.  Retry
   * the whole transfer on -EAGAIN up to adap->retries extra attempts. */
  retries = adap->retries > 0 ? adap->retries : 0;
  for (try = 0; try <= retries; try++) {
    ret = adap->algo->master_xfer(adap, msgs, num);
    if (ret != -EAGAIN)
      break;
  }
  return ret;
}

int i2c_transfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num) {
  int ret;

  if (!adap || !adap->algo || !adap->algo->master_xfer)
    return -EOPNOTSUPP;

  /* Upstream takes the root-adapter lock through lock_ops; DP AUX replaces
   * the default mutex with segment-aware locking. */
  i2c_lock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
  ret = __i2c_transfer(adap, msgs, num);
  i2c_unlock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
  return ret;
}

int i2c_transfer_buffer_flags(const struct i2c_client *client, char *buf,
                              int count, u16 flags) {
  /* msg.len is u16: a count above 0xFFFF would silently truncate to
   * a short transfer (and a negative count to a huge one). */
  if (!client || !buf || count < 0 || count > 0xFFFF)
    return -EINVAL;
  struct i2c_msg msg = {
      .addr = client->addr,
      .flags = flags | (client->flags & I2C_CLIENT_TEN ? I2C_M_TEN : 0),
      .len = (u16)count,
      .buf = (u8 *)buf,
  };
  int ret;

  ret = i2c_transfer(client->adapter, &msg, 1);
  return ret == 1 ? count : ret;
}

int i2c_master_send(const struct i2c_client *client, const char *buf,
                    int count) {
  return i2c_transfer_buffer_flags(client, (char *)buf, count, 0);
}

int i2c_master_recv(const struct i2c_client *client, char *buf, int count) {
  return i2c_transfer_buffer_flags(client, buf, count, I2C_M_RD);
}

/* Upstream instantiates a client from board info; AvoryOS has no client
 * model, so optional probes get -ENODEV. */
struct i2c_client *i2c_new_client_device(struct i2c_adapter *adap,
                                         const struct i2c_board_info *info) {
  (void)adap;
  (void)info;
  return ERR_PTR(-ENODEV);
}

/* No I2C client-driver binding or module loader exists. DDC adapters and
 * transfers remain supported independently of these optional clients. */
int i2c_register_driver(struct module *owner, struct i2c_driver *driver) {
  (void)owner;
  (void)driver;
  return -EOPNOTSUPP;
}
void i2c_del_driver(struct i2c_driver *driver) { (void)driver; }
void i2c_unregister_device(struct i2c_client *client) { (void)client; }

static void kpi_i2c_del_adapter_action(void *data) {
  i2c_del_adapter(data);
}

int devm_i2c_add_adapter(struct device *dev, struct i2c_adapter *adap) {
  int ret = i2c_add_adapter(adap);
  if (ret)
    return ret;
  return devm_add_action_or_reset(dev, kpi_i2c_del_adapter_action, adap);
}
