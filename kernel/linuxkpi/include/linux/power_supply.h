/* Linux <linux/power_supply.h> overlay.
 *
 * Without CONFIG_POWER_SUPPLY the stock header defines
 * power_supply_is_system_supplied() as an -ENOSYS stub. Rename that stub and
 * declare the real one, linuxkpi/src/power_source.c. */
#ifndef LINUXKPI_LINUX_POWER_SUPPLY_H
#define LINUXKPI_LINUX_POWER_SUPPLY_H

#define power_supply_is_system_supplied kpi_stock_power_supply_is_system_supplied
#include_next <linux/power_supply.h>
#undef power_supply_is_system_supplied

int power_supply_is_system_supplied(void);

#endif
