#ifndef ANALYSIS_H
#define ANALYSIS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "msg.h"

/*
 * Analysis engine, run inside the hub: rolling statistics per sensor,
 * watering detection, and diagnoses with hysteresis. Everything is computed
 * here from our own readings; no models, no network.
 *
 * Time is CLOCK_MONOTONIC in ns throughout: a reading's mono_ns for samples,
 * the caller's clock for analysis_tick(). No globals and no allocation, so a
 * test can drive a struct analysis with made-up times.
 *
 * Rolling statistics. Each sensor has two fixed-size rings of AN_BUCKETS time
 * buckets (sum and count of the samples that fell in each):
 *
 *   AN_WIN_30M  10 s buckets, 30 min
 *   AN_WIN_3H   60 s buckets, 3 h
 *
 * so memory does not depend on the sample rate. A bucket is identified by its
 * start time, so one left over from an earlier lap of the ring, or from before
 * a gap, is simply not in the window. Readings flagged ERROR or SIMULATED
 * (SYNTHETIC in the CSV) are skipped, as is any reading not newer than the
 * last one taken from that sensor (a replay). Over a window:
 *
 *   mean  average of every sample in the window's buckets
 *   rate  least-squares slope of the bucket means against time, per hour
 *
 * Stats are only valid once the window holds at least AN_MIN_BUCKETS buckets
 * spanning at least half of it; until then diagnoses that need them wait.
 *
 * Watering. A soil reading at least WATER_RISE_PCT above the lowest bucket
 * mean in the last WATER_WINDOW_S starts a rise. The rise ends at the first
 * reading that does not climb more than WATER_SETTLE_PCT above its peak, or
 * WATER_SETTLE_S after the peak, and is then logged once:
 *
 *   WATERING_DETECTED sensor=soil at=<peak, ISO 8601 UTC> rise_pct= from_pct= to_pct= over_s=
 *
 * Buckets from before the peak are never used as the low point again, so one
 * watering is one event.
 *
 * Diagnoses. Each has separate on and off conditions (hysteresis), and each
 * condition must hold continuously for its hold time before the state flips,
 * so a value wobbling around one threshold cannot flap. Flips are logged as
 * DIAG_ON / DIAG_OFF.
 *
 *   too_dry       needs soil. ON: 30 m mean < DRY_ON_PCT and 30 m rate <
 *                 DRY_FALLING_PCT_H (low and still falling). OFF: 30 m mean
 *                 > DRY_OFF_PCT.
 *   over_watered  needs soil and light. ON: 3 h mean > WET_ON_PCT, 3 h rate
 *                 > WET_FLAT_PCT_H (almost no dry-down) and light 3 h mean >=
 *                 WET_LIGHT_LUX (it had the light to dry). OFF: 3 h mean <
 *                 WET_OFF_PCT or 3 h rate < WET_DRYING_PCT_H. The OFF
 *                 condition ignores light, so night alone never clears it.
 *
 * A sensor the hub reports offline (stale, or sending ERROR readings; see
 * analysis_set_online()) makes every diagnosis that needs it UNKNOWN, logged
 * once as WARN DIAG_UNKNOWN diag= reason=<sensor>_offline. When its sensors
 * are back it logs DIAG_UNKNOWN diag= recovered=1 and restarts at OFF; it
 * must earn ON again from data.
 */

/* Rolling statistics. */
#define AN_BUCKETS     180
#define AN_MIN_BUCKETS 3

enum an_window {
    AN_WIN_30M = 0,
    AN_WIN_3H  = 1,
    AN_WIN_COUNT
};

/*
 * Detection and diagnosis thresholds. PLACEHOLDERS until tuned on the real
 * pot and plant; moisture in %, rates in % per hour, light in lux.
 */
#define WATER_RISE_PCT    10.0
#define WATER_WINDOW_S    600
#define WATER_SETTLE_PCT  0.5
#define WATER_SETTLE_S    60

#define DRY_ON_PCT        25.0
#define DRY_OFF_PCT       35.0
#define DRY_FALLING_PCT_H (-0.2)
#define DRY_HOLD_ON_S     (10 * 60)
#define DRY_HOLD_OFF_S    (10 * 60)

#define WET_ON_PCT        80.0
#define WET_OFF_PCT       70.0
#define WET_FLAT_PCT_H    (-0.5)
#define WET_DRYING_PCT_H  (-1.0)
#define WET_LIGHT_LUX     200.0
#define WET_HOLD_ON_S     (3 * 3600)
#define WET_HOLD_OFF_S    (30 * 60)

enum diag_id {
    DIAG_TOO_DRY = 0,
    DIAG_OVER_WATERED = 1,
    DIAG_COUNT
};

enum diag_state {
    DIAG_STATE_OFF = 0,
    DIAG_STATE_ON,
    DIAG_STATE_UNKNOWN,
};

struct an_stats {
    double mean;
    double rate_per_h;
    uint32_t buckets; /* non-empty buckets in the window */
    uint32_t samples;
};

/* Fields below are private to analysis.c. */
struct an_bucket {
    int64_t slot; /* start time / width; identifies the bucket */
    double sum;
    uint32_t n;
};

struct an_ring {
    int64_t width_ns;
    struct an_bucket b[AN_BUCKETS];
};

struct an_sensor {
    struct an_ring ring[AN_WIN_COUNT];
    int64_t last_ns; /* newest sample taken; 0 = none */
    bool online;
};

struct an_water {
    bool rising;
    double from, peak;
    int64_t from_ns, peak_ns;  /* from: start of the low bucket */
    int64_t peak_wall_ns;      /* CLOCK_REALTIME of the peak reading */
    int64_t after_ns;          /* low points must be buckets starting after this */
};

struct an_diag {
    enum diag_state state;
    bool pending;          /* the condition to flip has held since pending_ns */
    int64_t pending_ns;
    int64_t on_ns;         /* when it turned ON */
    uint32_t offline_id;   /* while UNKNOWN: the sensor that is missing */
};

struct analysis {
    int64_t now_ns;
    struct an_sensor sensor[SENSOR_SOIL + 1]; /* by sensor_id; [0] unused */
    struct an_water water;
    struct an_diag diag[DIAG_COUNT];
};

/* Start empty, every sensor online, every diagnosis OFF. */
void analysis_init(struct analysis *a, int64_t now_ns);

/* Take one reading the hub accepted (any flags; skipped ones are ignored). */
void analysis_reading(struct analysis *a, const struct msg_reading *r);

/* Whether the hub currently has good readings from a sensor. */
void analysis_set_online(struct analysis *a, uint32_t sensor_id, bool online);

/* Re-evaluate the diagnoses at now_ns; call periodically (the hub: 1/s). */
void analysis_tick(struct analysis *a, int64_t now_ns);

/* Stats for a sensor's window ending now. False if not valid yet (or a bad
 * sensor_id / window); *out is still filled in where possible. */
bool analysis_stats(const struct analysis *a, uint32_t sensor_id, enum an_window w,
                    struct an_stats *out);

enum diag_state analysis_diag(const struct analysis *a, enum diag_id d);

/* "too_dry" or "over_watered"; NULL for anything else. */
const char *analysis_diag_name(enum diag_id d);

/* "ON", "OFF" or "UNKNOWN (soil offline)" into buf; returns buf. */
const char *analysis_diag_text(const struct analysis *a, enum diag_id d, char *buf, size_t n);

#endif /* ANALYSIS_H */
