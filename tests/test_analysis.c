#define _POSIX_C_SOURCE 200809L /* gmtime_r */
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "analysis.h"
#include "log.h"

/*
 * Drives the analysis engine directly with made-up times (no hub), logging to
 * a temp file whose lines are counted after each step:
 *
 *   1. rolling stats: mean and rate over both windows, fixed-size rings,
 *      ERROR / SIMULATED / replayed readings skipped, data ageing out;
 *   2. watering: one event per sharp rise with its size and time; none for
 *      slow rises or noise;
 *   3. too_dry: needs the hold time, hysteresis band, exactly one ON / OFF;
 *   4. over_watered: needs light, holds 3 h, night does not clear it,
 *      drying does;
 *   5. UNKNOWN when a needed sensor is offline, recovered=1 when it is back.
 */

#define NS      INT64_C(1000000000)
#define T0_S    1000.0            /* mono start; anything > 0 */
#define WALL0_S 1700000000.0      /* 2023-11-14T22:13:20Z */
#define STEP_S  10.0

static char logpath[64];
static uint32_t seqs[SENSOR_SOIL + 1];

static int64_t ns(double s)
{
    return (int64_t)llround(s * 1e9);
}

static void feed(struct analysis *a, uint32_t id, double t_s, double v, uint32_t flags)
{
    struct msg_reading r = {
        .sensor_id = id, .seq = seqs[id]++, .timestamp_ns = ns(WALL0_S + t_s),
        .mono_ns = ns(T0_S + t_s), .value = v, .flags = flags,
    };
    analysis_reading(a, &r);
}

static void tick(struct analysis *a, double t_s)
{
    analysis_tick(a, ns(T0_S + t_s));
}

/* Occurrences of needle in the log so far. */
static int count(const char *needle)
{
    FILE *f = fopen(logpath, "r");
    assert(f != NULL);
    char line[LOG_LINE_MAX + 1];
    int n = 0;
    while (fgets(line, sizeof line, f) != NULL)
        if (strstr(line, needle) != NULL)
            n++;
    assert(fclose(f) == 0);
    return n;
}

/* Copy the last log line containing needle into out. */
static void last_line(const char *needle, char *out, size_t n)
{
    FILE *f = fopen(logpath, "r");
    assert(f != NULL);
    char line[LOG_LINE_MAX + 1];
    bool found = false;
    while (fgets(line, sizeof line, f) != NULL)
        if (strstr(line, needle) != NULL) {
            assert(snprintf(out, n, "%s", line) < (int)n);
            found = true;
        }
    assert(found);
    assert(fclose(f) == 0);
}

static double field(const char *line, const char *key)
{
    const char *p = strstr(line, key);
    assert(p != NULL);
    return strtod(p + strlen(key), NULL);
}

static void reset_log(void)
{
    assert(truncate(logpath, 0) == 0);
}

static bool close_to(double got, double want, double eps)
{
    if (fabs(got - want) <= eps)
        return true;
    fprintf(stderr, "got %f, want %f +- %f\n", got, want, eps);
    return false;
}

static void test_stats(void)
{
    static struct analysis a;
    analysis_init(&a, ns(T0_S));
    struct an_stats s;

    /* Too little data. */
    feed(&a, SENSOR_SOIL, 0, 50, 0);
    feed(&a, SENSOR_SOIL, 10, 50, 0);
    tick(&a, 10);
    assert(!analysis_stats(&a, SENSOR_SOIL, AN_WIN_30M, &s));
    assert(!analysis_stats(&a, SENSOR_LIGHT, AN_WIN_30M, &s));
    assert(!analysis_stats(&a, 7, AN_WIN_30M, &s));

    /* 4 h of soil falling 2 %/h from 60, one reading per 10 s. */
    double t = 20, v = 0;
    for (; t <= 4 * 3600; t += STEP_S) {
        v = 60 - 2 * t / 3600;
        feed(&a, SENSOR_SOIL, t, v, 0);
    }
    t -= STEP_S;
    tick(&a, t);
    assert(analysis_stats(&a, SENSOR_SOIL, AN_WIN_30M, &s));
    assert(close_to(s.rate_per_h, -2.0, 0.01));
    assert(close_to(s.mean, v + 2 * 0.25, 0.05)); /* value 15 min ago */
    assert(s.buckets == AN_BUCKETS && s.samples == AN_BUCKETS); /* 30 min at 10 s */
    assert(analysis_stats(&a, SENSOR_SOIL, AN_WIN_3H, &s));
    assert(close_to(s.rate_per_h, -2.0, 0.01));
    assert(close_to(s.mean, v + 2 * 1.5, 0.05)); /* value 1.5 h ago */
    /* The ring has wrapped (4 h > 3 h) but holds only the last 3 h. */
    assert(s.buckets == AN_BUCKETS && s.samples >= 6 * AN_BUCKETS - 6);

    /* ERROR, SIMULATED and replayed readings change nothing. */
    struct an_stats before;
    assert(analysis_stats(&a, SENSOR_SOIL, AN_WIN_30M, &before));
    feed(&a, SENSOR_SOIL, t + 5, 1000, MSG_FLAG_SENSOR_ERROR);
    feed(&a, SENSOR_SOIL, t + 6, 1000, MSG_FLAG_SIMULATED);
    feed(&a, SENSOR_SOIL, t + 7, 1000, MSG_FLAG_SIMULATED | MSG_FLAG_SENSOR_ERROR);
    feed(&a, SENSOR_SOIL, t - 100, 1000, 0); /* older than the last one */
    feed(&a, SENSOR_SOIL, t, 1000, 0);       /* same time as the last one */
    assert(analysis_stats(&a, SENSOR_SOIL, AN_WIN_30M, &s));
    assert(s.samples == before.samples && s.mean == before.mean);

    /* Ages out: 31 min later the 30 m window is empty, the 3 h one is not. */
    tick(&a, t + 31 * 60);
    assert(!analysis_stats(&a, SENSOR_SOIL, AN_WIN_30M, &s) && s.buckets == 0);
    assert(analysis_stats(&a, SENSOR_SOIL, AN_WIN_3H, &s));
    tick(&a, t + 3 * 3600 + 60);
    assert(!analysis_stats(&a, SENSOR_SOIL, AN_WIN_3H, &s) && s.buckets == 0);

    /* No watering or diagnosis came of any of that. */
    assert(count("WATERING_DETECTED") == 0);
    assert(count("DIAG_") == 0);
}

static void test_watering(void)
{
    static struct analysis a;
    analysis_init(&a, ns(T0_S));
    reset_log();

    /* 30 min drying slowly near 30 %, with +-0.4 noise. */
    double t = 0;
    for (int i = 0; t < 1800; t += STEP_S, i++) {
        feed(&a, SENSOR_SOIL, t, 30 - t / 3600 * 0.5 + (i % 2 ? 0.4 : -0.4), 0);
        tick(&a, t);
    }
    assert(count("WATERING_DETECTED") == 0);

    /* Watered: 29.35 -> 45 -> 60 -> 63, then levels off. */
    const double rise[] = { 45, 60, 63, 63.2, 63.1 };
    double peak_t = t + 2 * STEP_S;
    for (size_t i = 0; i < sizeof rise / sizeof rise[0]; i++, t += STEP_S) {
        feed(&a, SENSOR_SOIL, t, rise[i], 0);
        tick(&a, t);
    }
    assert(count("WATERING_DETECTED") == 1);
    char line[LOG_LINE_MAX + 1];
    last_line("WATERING_DETECTED", line, sizeof line);
    assert(strstr(line, " INFO ") != NULL);
    assert(strstr(line, "sensor=soil ") != NULL);
    assert(close_to(field(line, "to_pct="), 63.0, 0.01));
    assert(close_to(field(line, "from_pct="), 29.35, 0.5));
    assert(close_to(field(line, "rise_pct="), 63.0 - field(line, "from_pct="), 0.06));
    double over = field(line, "over_s=");
    assert(over >= 20 && over <= 45); /* from the low bucket's start */

    char at[64];
    time_t secs = (time_t)(WALL0_S + peak_t);
    struct tm tm;
    assert(gmtime_r(&secs, &tm) != NULL);
    assert(strftime(at, sizeof at, "at=%Y-%m-%dT%H:%M:%S.000Z ", &tm) > 0);
    assert(strstr(line, at) != NULL);

    /* Steady, then a slow rise (5 %/h) and noise (+-1): nothing more. */
    for (double end = t + 3600; t < end; t += STEP_S) {
        feed(&a, SENSOR_SOIL, t, 63 + (fmod(t, 20) < 10 ? 1 : -1), 0);
        tick(&a, t);
    }
    for (double base = t, end = t + 3600; t < end; t += STEP_S) {
        feed(&a, SENSOR_SOIL, t, 63 + 5 * (t - base) / 3600, 0);
        tick(&a, t);
    }
    assert(count("WATERING_DETECTED") == 1);

    /* Watered again: a second event. The sensor stops before it levels off,
     * so the tick ends it WATER_SETTLE_S after the peak. */
    feed(&a, SENSOR_SOIL, t, 85, 0);
    tick(&a, t);
    assert(count("WATERING_DETECTED") == 1);
    tick(&a, t + WATER_SETTLE_S - 1);
    assert(count("WATERING_DETECTED") == 1);
    tick(&a, t + WATER_SETTLE_S);
    assert(count("WATERING_DETECTED") == 2);
    last_line("WATERING_DETECTED", line, sizeof line);
    assert(close_to(field(line, "to_pct="), 85.0, 0.01));
    assert(field(line, "rise_pct=") >= 15);

    /* Synthetic readings never count. */
    t += 1800;
    for (double end = t + 600; t < end; t += STEP_S)
        feed(&a, SENSOR_SOIL, t, 20, 0);
    feed(&a, SENSOR_SOIL, t, 80, MSG_FLAG_SIMULATED);
    feed(&a, SENSOR_SOIL, t + 10, 80, MSG_FLAG_SIMULATED);
    tick(&a, t + 100);
    assert(count("WATERING_DETECTED") == 2);
}

static double soil_t;

/* Feed soil (and tick) every 10 s for dur_s, value from f(t). */
static void run_soil(struct analysis *a, double dur_s, double (*f)(double t, double t0))
{
    double t0 = soil_t;
    for (double end = soil_t + dur_s; soil_t < end; soil_t += STEP_S) {
        feed(a, SENSOR_SOIL, soil_t, f(soil_t, t0), 0);
        tick(a, soil_t);
    }
}

static double falling_from_30(double t, double t0) { return 30 - 3 * (t - t0) / 3600; }
static double at_20(double t, double t0) { (void)t; (void)t0; return 20; }
static double at_30(double t, double t0) { (void)t; (void)t0; return 30; }
static double at_34(double t, double t0) { (void)t; (void)t0; return 34; }
static double at_45(double t, double t0) { (void)t; (void)t0; return 45; }
static double at_50(double t, double t0) { (void)t; (void)t0; return 50; }
static double falling_from_27(double t, double t0) { return 27 - 12 * (t - t0) / 3600; }

static bool too_dry_cond(const struct analysis *a)
{
    struct an_stats s;
    return analysis_stats(a, SENSOR_SOIL, AN_WIN_30M, &s) && s.mean < DRY_ON_PCT &&
           s.rate_per_h < DRY_FALLING_PCT_H;
}

static void test_too_dry(void)
{
    static struct analysis a;
    analysis_init(&a, ns(T0_S));
    reset_log();
    soil_t = 0;

    /* Condition true for less than the hold, then watered: never ON. */
    run_soil(&a, 1800, at_30);
    double first = -1;
    for (double end = soil_t + 3600; soil_t < end; soil_t += STEP_S) {
        feed(&a, SENSOR_SOIL, soil_t, falling_from_27(soil_t, end - 3600), 0);
        tick(&a, soil_t);
        if (first < 0 && too_dry_cond(&a))
            first = soil_t;
        if (first >= 0 && soil_t - first >= 5 * 60)
            break;
    }
    assert(first >= 0 && too_dry_cond(&a));
    run_soil(&a, 600, at_50);
    assert(count("DIAG_ON") == 0 && analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_OFF);

    /* Low and still falling: ON exactly one hold time after the condition. */
    run_soil(&a, 1800, at_30);
    first = -1;
    double on = -1;
    for (double t0 = soil_t, end = soil_t + 4 * 3600; soil_t < end && on < 0;
         soil_t += STEP_S) {
        feed(&a, SENSOR_SOIL, soil_t, falling_from_30(soil_t, t0), 0);
        tick(&a, soil_t);
        if (first < 0 && too_dry_cond(&a))
            first = soil_t;
        if (analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_ON)
            on = soil_t;
    }
    assert(first >= 0 && on >= 0);
    assert(on - first >= DRY_HOLD_ON_S && on - first <= DRY_HOLD_ON_S + STEP_S);
    assert(count("DIAG_ON diag=too_dry ") == 1);
    char line[LOG_LINE_MAX + 1];
    last_line("DIAG_ON", line, sizeof line);
    assert(field(line, "soil_mean_30m=") < DRY_ON_PCT);
    assert(field(line, "soil_rate_30m=") < DRY_FALLING_PCT_H);

    /* Flat and low (no longer falling), then inside the hysteresis band
     * (above the ON threshold, below OFF): stays ON. */
    run_soil(&a, 3600, at_20);
    run_soil(&a, 3600, at_30);
    run_soil(&a, 3600, at_34);
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_ON);
    assert(count("DIAG_OFF") == 0);

    /* 30 min at 45 holds the 30 m mean above 35 for well over the hold:
     * OFF, once. */
    run_soil(&a, 1800, at_45);
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_OFF);
    assert(count("DIAG_OFF diag=too_dry ") == 1);
    last_line("DIAG_OFF", line, sizeof line);
    assert(field(line, "soil_mean_30m=") > DRY_OFF_PCT);
    assert(field(line, "on_for_s=") > 3 * 3600);

    /* Back in the band: no new ON (needs < 25 and falling). */
    run_soil(&a, 3600, at_30);
    assert(count("DIAG_ON") == 1 && count("DIAG_OFF") == 1);
    assert(count("DIAG_UNKNOWN") == 0);
}

static void test_too_dry_no_flap(void)
{
    static struct analysis a;
    analysis_init(&a, ns(T0_S));
    reset_log();
    soil_t = 0;

    /* Bounce between 25 and 35 % for 6 h (crossing each threshold over and
     * over, a few minutes at a time) after a real dry spell: one ON, no OFF. */
    run_soil(&a, 1800, at_30);
    run_soil(&a, 3 * 3600, falling_from_30);
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_ON);
    for (double end = soil_t + 6 * 3600; soil_t < end; soil_t += STEP_S) {
        double phase = fmod(soil_t, 8 * 60);
        feed(&a, SENSOR_SOIL, soil_t, phase < 4 * 60 ? 24 : 38, 0);
        tick(&a, soil_t);
    }
    assert(count("DIAG_ON") == 1);
    assert(count("DIAG_OFF") == 0);
}

static double ow_light;
static double ow_soil_rate;
static double ow_soil;

/* Soil (from ow_soil at ow_soil_rate %/h) and light (ow_light) every 10 s. */
static void run_both(struct analysis *a, double dur_s)
{
    for (double end = soil_t + dur_s; soil_t < end; soil_t += STEP_S) {
        ow_soil += ow_soil_rate * STEP_S / 3600;
        feed(a, SENSOR_SOIL, soil_t, ow_soil + (fmod(soil_t, 20) < 10 ? 0.2 : -0.2), 0);
        feed(a, SENSOR_LIGHT, soil_t + 1, ow_light, 0);
        tick(a, soil_t + 1);
    }
}

static void test_over_watered(void)
{
    static struct analysis a;
    char buf[64];

    /* Wet and dark for 8 h: the soil can't be expected to dry. */
    analysis_init(&a, ns(T0_S));
    reset_log();
    soil_t = 0;
    ow_soil = 85, ow_soil_rate = 0, ow_light = 5;
    run_both(&a, 8 * 3600);
    assert(analysis_diag(&a, DIAG_OVER_WATERED) == DIAG_STATE_OFF);

    /* Wet and bright: ON, but only after the window fills (1.5 h) and the
     * 3 h hold. */
    analysis_init(&a, ns(T0_S));
    soil_t = 0;
    ow_soil = 85, ow_soil_rate = 0, ow_light = 500;
    run_both(&a, 4 * 3600);
    assert(analysis_diag(&a, DIAG_OVER_WATERED) == DIAG_STATE_OFF);
    run_both(&a, 1 * 3600);
    assert(analysis_diag(&a, DIAG_OVER_WATERED) == DIAG_STATE_ON);
    assert(strcmp(analysis_diag_text(&a, DIAG_OVER_WATERED, buf, sizeof buf), "ON") == 0);
    assert(count("DIAG_ON diag=over_watered ") == 1);
    char line[LOG_LINE_MAX + 1];
    last_line("DIAG_ON", line, sizeof line);
    assert(close_to(field(line, "soil_mean_3h="), 85, 0.1));
    assert(close_to(field(line, "light_mean_3h="), 500, 1));
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_OFF);

    /* Night: light gone, soil still wet. Stays ON. */
    ow_light = 0;
    run_both(&a, 6 * 3600);
    assert(analysis_diag(&a, DIAG_OVER_WATERED) == DIAG_STATE_ON);

    /* Drying properly at 2 %/h: OFF once the 3 h rate shows it, after the hold. */
    ow_light = 500, ow_soil_rate = -2;
    run_both(&a, 3 * 3600);
    assert(analysis_diag(&a, DIAG_OVER_WATERED) == DIAG_STATE_OFF);
    assert(count("DIAG_OFF diag=over_watered ") == 1);
    assert(count("DIAG_ON diag=over_watered ") == 1);
}

static void test_unknown(void)
{
    static struct analysis a;
    char buf[64];
    analysis_init(&a, ns(T0_S));
    reset_log();
    assert(strcmp(analysis_diag_text(&a, DIAG_TOO_DRY, buf, sizeof buf), "OFF") == 0);

    /* Soil offline: both diagnoses need it. */
    analysis_set_online(&a, SENSOR_SOIL, false);
    tick(&a, 1);
    tick(&a, 2);
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_UNKNOWN);
    assert(analysis_diag(&a, DIAG_OVER_WATERED) == DIAG_STATE_UNKNOWN);
    assert(strcmp(analysis_diag_text(&a, DIAG_TOO_DRY, buf, sizeof buf),
                  "UNKNOWN (soil offline)") == 0);
    assert(strcmp(analysis_diag_text(&a, DIAG_OVER_WATERED, buf, sizeof buf),
                  "UNKNOWN (soil offline)") == 0);
    assert(count(" WARN ") == 2);
    assert(count("DIAG_UNKNOWN diag=too_dry reason=soil_offline\n") == 1);
    assert(count("DIAG_UNKNOWN diag=over_watered reason=soil_offline\n") == 1);

    /* Soil back, light gone: only over_watered needs light. */
    analysis_set_online(&a, SENSOR_SOIL, true);
    analysis_set_online(&a, SENSOR_LIGHT, false);
    tick(&a, 3);
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_OFF);
    assert(count("DIAG_UNKNOWN diag=too_dry recovered=1\n") == 1);
    assert(analysis_diag(&a, DIAG_OVER_WATERED) == DIAG_STATE_UNKNOWN);
    assert(strcmp(analysis_diag_text(&a, DIAG_OVER_WATERED, buf, sizeof buf),
                  "UNKNOWN (light offline)") == 0);
    assert(count("DIAG_UNKNOWN diag=over_watered") == 1); /* no repeat */

    analysis_set_online(&a, SENSOR_LIGHT, true);
    tick(&a, 4);
    assert(analysis_diag(&a, DIAG_OVER_WATERED) == DIAG_STATE_OFF);
    assert(count("DIAG_UNKNOWN diag=over_watered recovered=1\n") == 1);

    /* An ON diagnosis that loses its sensor: UNKNOWN, then OFF on return,
     * then ON again only after a fresh hold. */
    soil_t = 10;
    run_soil(&a, 1800, at_30);
    run_soil(&a, 3 * 3600, falling_from_30);
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_ON);
    analysis_set_online(&a, SENSOR_SOIL, false);
    tick(&a, soil_t);
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_UNKNOWN);
    analysis_set_online(&a, SENSOR_SOIL, true);
    tick(&a, soil_t + 1);
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_OFF);
    soil_t += 2;
    run_soil(&a, DRY_HOLD_ON_S - 30, at_20);
    assert(analysis_diag(&a, DIAG_TOO_DRY) == DIAG_STATE_OFF);
    assert(count("DIAG_OFF") == 0); /* UNKNOWN is not OFF */
}

int main(void)
{
    assert(snprintf(logpath, sizeof logpath, "/tmp/test_analysis.%ld", (long)getpid()) <
           (int)sizeof logpath);
    assert(log_open(logpath, "test") == 0);

    test_stats();
    test_watering();
    test_too_dry();
    test_too_dry_no_flap();
    test_over_watered();
    test_unknown();

    assert(log_close() == 0);
    assert(unlink(logpath) == 0);
    printf("test_analysis: all asserts passed\n");
    return 0;
}
