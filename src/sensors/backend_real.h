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

/*
 * Soil: probe AOUT -> MCP3008 CH0, MCP3008 on SPI0 CE0.
 *   init:  SPI mode 0, 8 bits/word, 1 MHz
 *   read:  one 3-byte full-duplex transfer
 *            tx {START_BIT, SINGLE_ENDED | ch << 4, 0x00}
 *            raw = ((rx[1] & 0x03) << 8) | rx[2]      (10 bits)
 *          moisture % = soil_raw_to_percent(raw)
 */
#define MCP3008_SPI_DEV        "/dev/spidev0.0"
#define MCP3008_SPI_MODE       0       /* SPI_MODE_0: CPOL=0, CPHA=0 */
#define MCP3008_SPI_BITS       8
#define MCP3008_SPI_SPEED_HZ   1000000
#define MCP3008_START_BIT      0x01
#define MCP3008_SINGLE_ENDED   0x80
#define SOIL_MCP3008_CHANNEL   0

/* Convert a raw MCP3008 soil reading to moisture %, clamped to 0..100.
 * Pure; no hardware access. */
double soil_raw_to_percent(uint16_t raw);

/* Nonzero if raw is in SOIL_RAW_MIN_VALID..SOIL_RAW_MAX_VALID (calibration.h),
 * i.e. a value a connected probe can produce. Pure; no hardware access. */
int soil_raw_valid(uint16_t raw);

/* MCP3008 null bit: rx[1] bit 2, always driven low by a responding chip. */
#define MCP3008_NULL_BIT       0x04

#endif /* BACKEND_REAL_H */
