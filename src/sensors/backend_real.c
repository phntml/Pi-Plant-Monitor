#define _POSIX_C_SOURCE 200809L /* nanosleep */

#include "backend.h"
#include "backend_real.h"
#include "calibration.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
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
 *   soil   not implemented yet: init fails with -ENOSYS.
 */

struct real_state {
    int fd;
    int needs_init;
};

double bh1750_raw_to_lux(uint16_t raw)
{
    return (double)raw / LIGHT_COUNTS_PER_LUX;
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

static int real_init(void **state, enum sensor_kind kind)
{
    *state = NULL;
    if (kind != SENSOR_LIGHT)
        return -ENOSYS;

    int rc;
    struct real_state *s = malloc(sizeof *s);
    if (s == NULL)
        return -ENOMEM;
    s->needs_init = 1;
    s->fd = open(BH1750_I2C_BUS, O_RDWR | O_CLOEXEC);
    if (s->fd < 0) {
        rc = -errno;
        goto fail_free;
    }
    if (ioctl(s->fd, I2C_SLAVE, BH1750_I2C_ADDR) < 0) {
        rc = -errno;
        goto fail_close;
    }
    if (ioctl(s->fd, I2C_TIMEOUT, BH1750_I2C_TIMEOUT_10MS) < 0) {
        rc = -errno;
        goto fail_close;
    }
    *state = s;
    return 0;

fail_close:
    close(s->fd); /* already failing; rc carries the first error */
fail_free:
    free(s);
    return rc;
}

static struct backend_reading real_read(void *state)
{
    struct real_state *s = state;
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
