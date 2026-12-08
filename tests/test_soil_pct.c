#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "backend_real.h"
#include "calibration.h"

#define PCT_TOL 1e-9

static int failures;

static void check_pct(uint16_t raw, double want)
{
    double got = soil_raw_to_percent(raw);
    double diff = got > want ? got - want : want - got;
    if (diff > PCT_TOL) {
        printf("FAIL raw=%u want=%.9f got=%.9f\n", raw, want, got);
        failures++;
    }
}

int main(void)
{
    if (SOIL_RAW_DRY != 876 || SOIL_RAW_WET != 415) {
        printf("FAIL SOIL_RAW_DRY=%d SOIL_RAW_WET=%d want 876, 415\n",
               SOIL_RAW_DRY, SOIL_RAW_WET);
        failures++;
    }

    check_pct(876, 0.0);                    /* DRY */
    check_pct(415, 100.0);                  /* WET */
    check_pct(416, 460.0 / 461.0 * 100.0);  /* just drier than WET: ~99.78, not 100 */

    /* Midpoint of DRY and WET is 645.5; the integer raws either side bracket 50. */
    check_pct(645, 231.0 / 461.0 * 100.0);  /* ~50.11 */
    check_pct(646, 230.0 / 461.0 * 100.0);  /* ~49.89 */
    if (!(soil_raw_to_percent(645) > 50.0 && soil_raw_to_percent(646) < 50.0)) {
        printf("FAIL midpoint: 645 and 646 do not bracket 50%%\n");
        failures++;
    }

    /* Out of the calibrated range: clamped, never below 0 or above 100. */
    check_pct(876 + 50, 0.0);               /* 50 above DRY */
    check_pct(877, 0.0);                    /* dry-air noise */
    check_pct(1023, 0.0);                   /* ADC full scale */
    check_pct(414, 100.0);                  /* wet noise */
    check_pct(0, 100.0);                    /* ADC zero */

    if (failures != 0) {
        printf("test_soil_pct: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    printf("test_soil_pct: all checks passed\n");
    return EXIT_SUCCESS;
}
