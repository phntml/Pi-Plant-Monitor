#ifndef CALIBRATION_H
#define CALIBRATION_H

/*
 * Sensor calibration constants.
 */

/* BH1750 high-resolution mode: raw counts per lux (datasheet typ. 1.2). */
#define LIGHT_COUNTS_PER_LUX 1.2

/*
 * Soil probe through MCP3008 (10-bit raw). Measured on our probe, noise +/-1:
 *   dry air                      raw 874-877
 *   in water up to its line      raw 414-415
 * moisture % = (DRY - raw) / (DRY - WET) * 100, clamped to 0..100.
 */
#define SOIL_RAW_DRY 876
#define SOIL_RAW_WET 415

/*
 * Raw readings a connected probe can produce. SPI has no acknowledge, so an
 * unplugged probe or ADC is only visible as a floating input: rails (0, 1023)
 * or noise. Anything more than 100 counts outside the measured dry..wet span
 * is treated as a sensor fault, not clamped into a moisture %.
 * TODO(hardware): confirm against raw values captured with the probe and the
 * MCP3008 unplugged.
 */
#define SOIL_RAW_MIN_VALID (SOIL_RAW_WET - 100)
#define SOIL_RAW_MAX_VALID (SOIL_RAW_DRY + 100)

#endif /* CALIBRATION_H */
