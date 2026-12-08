#define _POSIX_C_SOURCE 200809L /* nanosleep */

#include "backend.h"
#include "backend_real.h"
#include "calibration.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/spi/spidev.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

/*
 * Real backend: the physical sensor.
 *
 *   light  BH1750 over I2C (see backend_real.h). init opens the bus, selects
 *          the device and sets the adapter timeout so a transfer can't hang;
 *          a missing bus fails init. The chip's power-on/mode sequence runs on
 *          the next read whenever needs_init is set: at start, and after any
 *          failed transfer, so an unplugged sensor recovers once replugged.
 *   soil   MCP3008 ADC over SPI (see backend_real.h). init opens the spidev
 *          node and sets mode, word size and clock; a missing node fails init.
 *          Each read is one 3-byte transfer, converted to moisture % with the
 *          calibration in calibration.h. A failed transfer is reported as a
 *          failed reading with its errno, never as a value. SPI has no ACK, so
 *          a pulled ADC or probe can't fail the transfer: a set null bit or a
 *          raw value outside SOIL_RAW_MIN_VALID..MAX_VALID fails with ERANGE.
 */

_Static_assert(SOIL_RAW_DRY > SOIL_RAW_WET, "soil calibration: DRY must read above WET");
_Static_assert(SOIL_RAW_MIN_VALID > 0 && SOIL_RAW_MAX_VALID < 1023,
               "soil validity window must exclude the ADC rails (unplugged)");

struct real_state {
    enum sensor_kind kind;
    int fd;
    int needs_init; /* light only */
};

double bh1750_raw_to_lux(uint16_t raw)
{
    return (double)raw / LIGHT_COUNTS_PER_LUX;
}

double soil_raw_to_percent(uint16_t raw)
{
    double pct = (double)(SOIL_RAW_DRY - (int)raw) / (SOIL_RAW_DRY - SOIL_RAW_WET) * 100.0;
    if (pct < 0.0)
        return 0.0;
    if (pct > 100.0)
        return 100.0;
    return pct;
}

int soil_raw_valid(uint16_t raw)
{
    return raw >= SOIL_RAW_MIN_VALID && raw <= SOIL_RAW_MAX_VALID;
}

/* Write one command byte. 0 or -errno; a short write is -EIO. */
static int bh1750_cmd(int fd, uint8_t cmd)
{
    ssize_t n = write(fd, &cmd, 1);
    if (n < 0)
        return -errno;
    return n == 1 ? 0 : -EIO;
}

static int sleep_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0) {
        if (errno != EINTR)
            return -errno;
    }
    return 0;
}

/* Power on, select continuous high-res mode, wait for the first result. */
static int bh1750_setup(struct real_state *s)
{
    int rc = bh1750_cmd(s->fd, BH1750_CMD_POWER_ON);
    if (rc < 0)
        return rc;
    rc = bh1750_cmd(s->fd, BH1750_CMD_CONT_HRES);
    if (rc < 0)
        return rc;
    return sleep_ms(BH1750_MEAS_WAIT_MS);
}

/* Light: open the I2C bus, select the BH1750, bound transfer time. */
static int light_open(struct real_state *s)
{
    s->fd = open(BH1750_I2C_BUS, O_RDWR | O_CLOEXEC);
    if (s->fd < 0)
        return -errno;
    if (ioctl(s->fd, I2C_SLAVE, BH1750_I2C_ADDR) < 0)
        return -errno;
    if (ioctl(s->fd, I2C_TIMEOUT, BH1750_I2C_TIMEOUT_10MS) < 0)
        return -errno;
    return 0;
}

/* Soil: open the spidev node and set mode, word size and clock. */
static int soil_open(struct real_state *s)
{
    uint8_t mode = MCP3008_SPI_MODE;
    uint8_t bits = MCP3008_SPI_BITS;
    uint32_t speed = MCP3008_SPI_SPEED_HZ;

    s->fd = open(MCP3008_SPI_DEV, O_RDWR | O_CLOEXEC);
    if (s->fd < 0)
        return -errno;
    if (ioctl(s->fd, SPI_IOC_WR_MODE, &mode) < 0)
        return -errno;
    if (ioctl(s->fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0)
        return -errno;
    if (ioctl(s->fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed) < 0)
        return -errno;
    return 0;
}

static int real_init(void **state, enum sensor_kind kind)
{
    *state = NULL;
    if (kind != SENSOR_LIGHT && kind != SENSOR_SOIL)
        return -ENOSYS;

    struct real_state *s = malloc(sizeof *s);
    if (s == NULL)
        return -ENOMEM;
    s->kind = kind;
    s->needs_init = 1;
    s->fd = -1;

    int rc = kind == SENSOR_LIGHT ? light_open(s) : soil_open(s);
    if (rc < 0) {
        if (s->fd >= 0)
            close(s->fd); /* already failing; rc carries the first error */
        free(s);
        return rc;
    }
    *state = s;
    return 0;
}

static struct backend_reading light_read(struct real_state *s)
{
    int err;

    if (s->needs_init) {
        int rc = bh1750_setup(s);
        if (rc < 0) {
            err = -rc;
            goto fail;
        }
        s->needs_init = 0;
    }

    uint8_t buf[2];
    ssize_t n = read(s->fd, buf, sizeof buf);
    if (n < 0) {
        err = errno;
        goto fail;
    }
    if (n != (ssize_t)sizeof buf) {
        err = EIO;
        goto fail;
    }
    uint16_t raw = (uint16_t)((buf[0] << 8) | buf[1]);
    return (struct backend_reading){ .status = BACKEND_OK, .value = bh1750_raw_to_lux(raw) };

fail:
    s->needs_init = 1;
    return (struct backend_reading){ .status = BACKEND_FAIL, .err = err };
}

/* One single-ended conversion on SOIL_MCP3008_CHANNEL. */
static struct backend_reading soil_read(struct real_state *s)
{
    uint8_t tx[3] = { MCP3008_START_BIT,
                      MCP3008_SINGLE_ENDED | (SOIL_MCP3008_CHANNEL << 4),
                      0x00 };
    uint8_t rx[3] = { 0 };
    struct spi_ioc_transfer tr = {
        .tx_buf        = (unsigned long)tx,
        .rx_buf        = (unsigned long)rx,
        .len           = sizeof tx,
        .speed_hz      = MCP3008_SPI_SPEED_HZ,
        .bits_per_word = MCP3008_SPI_BITS,
    };

    int n = ioctl(s->fd, SPI_IOC_MESSAGE(1), &tr);
    if (n < 0)
        return (struct backend_reading){ .status = BACKEND_FAIL, .err = errno };
    if (n != (int)sizeof tx)
        return (struct backend_reading){ .status = BACKEND_FAIL, .err = EIO };

    uint16_t raw = (uint16_t)(((rx[1] & 0x03) << 8) | rx[2]);
    if ((rx[1] & MCP3008_NULL_BIT) != 0 || !soil_raw_valid(raw))
        return (struct backend_reading){ .status = BACKEND_FAIL, .err = ERANGE };
    return (struct backend_reading){ .status = BACKEND_OK, .value = soil_raw_to_percent(raw) };
}

static struct backend_reading real_read(void *state)
{
    struct real_state *s = state;
    return s->kind == SENSOR_LIGHT ? light_read(s) : soil_read(s);
}

static int real_close(void *state)
{
    struct real_state *s = state;
    if (s == NULL)
        return 0;
    int rc = close(s->fd) < 0 ? -errno : 0;
    free(s);
    return rc;
}

const struct backend_ops backend_real_ops = {
    .name      = "real",
    .simulated = 0,
    .init      = real_init,
    .read      = real_read,
    .close     = real_close,
};
