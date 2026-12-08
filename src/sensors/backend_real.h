#ifndef BACKEND_REAL_H
#define BACKEND_REAL_H

/*
 * Real backend hardware constants.
 *
 * Light: BH1750 (GY-302 board) on I2C bus 1.
 *   init:  write POWER_ON, write CONT_HRES, wait MEAS_WAIT_MS
 *   read:  2 bytes, big-endian; lux = raw / LIGHT_COUNTS_PER_LUX
 */

#include <stdint.h>

#define BH1750_I2C_BUS          "/dev/i2c-1"
#define BH1750_I2C_ADDR         0x23
#define BH1750_CMD_POWER_ON     0x01
#define BH1750_CMD_CONT_HRES    0x10 /* continuous high-resolution mode */
#define BH1750_MEAS_WAIT_MS     200  /* first measurement ready (max 180 ms) */
#define BH1750_I2C_TIMEOUT_10MS 10   /* I2C_TIMEOUT ioctl units are 10 ms: 100 ms */

/* Convert a raw BH1750 reading to lux. Pure; no hardware access. */
double bh1750_raw_to_lux(uint16_t raw);

#endif /* BACKEND_REAL_H */
