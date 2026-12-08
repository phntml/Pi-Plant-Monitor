#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "backend_real.h"
#include "calibration.h"

#define LUX_TOL 1e-9

static int failures;

static void check_lux(uint16_t raw, double want)
{
    double got = bh1750_raw_to_lux(raw);
    double diff = got > want ? got - want : want - got;
    if (diff > LUX_TOL) {
        printf("FAIL raw=0x%04X want=%.6f got=%.6f\n", raw, want, got);
        failures++;
    }
}

int main(void)
{
    if (LIGHT_COUNTS_PER_LUX != 1.2) {
        printf("FAIL LIGHT_COUNTS_PER_LUX=%f want 1.2\n", LIGHT_COUNTS_PER_LUX);
        failures++;
    }
    check_lux(0x0000, 0.0);
    check_lux(0x012C, 250.0);
    check_lux(0xFFFF, 54612.5);

    if (failures != 0) {
        printf("test_light_lux: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    printf("test_light_lux: all checks passed\n");
    return EXIT_SUCCESS;
}
