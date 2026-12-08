#define _POSIX_C_SOURCE 200809L /* gmtime_r */

#include "analysis.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "log.h"

#define NS_PER_S   INT64_C(1000000000)
#define NS_PER_H   (3600 * NS_PER_S)

static const int64_t window_width_ns[AN_WIN_COUNT] = {
    [AN_WIN_30M] = 10 * NS_PER_S,
    [AN_WIN_3H]  = 60 * NS_PER_S,
};

static const char *const diag_names[DIAG_COUNT] = {
    [DIAG_TOO_DRY]      = "too_dry",
    [DIAG_OVER_WATERED] = "over_watered",
};

static bool valid_sensor(uint32_t id)
{
    return id >= SENSOR_LIGHT && id <= SENSOR_SOIL;
}

void analysis_init(struct analysis *a, int64_t now_ns)
{
    memset(a, 0, sizeof *a);
    a->now_ns = now_ns;
    for (uint32_t id = SENSOR_LIGHT; id <= SENSOR_SOIL; id++) {
        struct an_sensor *s = &a->sensor[id];
        s->online = true;
        for (int w = 0; w < AN_WIN_COUNT; w++) {
            s->ring[w].width_ns = window_width_ns[w];
            for (int i = 0; i < AN_BUCKETS; i++)
                s->ring[w].b[i].slot = -1; /* never matches a real slot */
        }
    }
    for (int d = 0; d < DIAG_COUNT; d++)
        a->diag[d].state = DIAG_STATE_OFF;
}

static void ring_add(struct an_ring *r, int64_t t, double v)
{
    int64_t slot = t / r->width_ns;
    struct an_bucket *b = &r->b[slot % AN_BUCKETS];
    if (b->slot != slot) /* left over from an earlier lap: reuse it */
        *b = (struct an_bucket){ .slot = slot };
    b->sum += v;
    b->n++;
}

/* True if b holds samples inside the AN_BUCKETS-slot window ending at now. */
static bool in_window(const struct an_ring *r, const struct an_bucket *b, int64_t now)
{
    int64_t cur = now / r->width_ns;
    return b->n > 0 && b->slot <= cur && b->slot > cur - AN_BUCKETS;
}

static bool ring_stats(const struct an_ring *r, int64_t now, struct an_stats *out)
{
    *out = (struct an_stats){ 0 };
    double sum = 0, sx = 0, sy = 0;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    for (int i = 0; i < AN_BUCKETS; i++) {
        const struct an_bucket *b = &r->b[i];
        if (!in_window(r, b, now))
            continue;
        out->buckets++;
        out->samples += b->n;
        sum += b->sum;
        /* x: bucket middle, hours before now (negative). */
        sx += (double)(b->slot * r->width_ns + r->width_ns / 2 - now) / NS_PER_H;
        sy += b->sum / b->n;
        if (b->slot < lo)
            lo = b->slot;
        if (b->slot > hi)
            hi = b->slot;
    }
    if (out->buckets == 0)
        return false;
    out->mean = sum / out->samples;

    double mx = sx / out->buckets, my = sy / out->buckets, sxy = 0, sxx = 0;
    for (int i = 0; i < AN_BUCKETS; i++) {
        const struct an_bucket *b = &r->b[i];
        if (!in_window(r, b, now))
            continue;
        double dx = (double)(b->slot * r->width_ns + r->width_ns / 2 - now) / NS_PER_H - mx;
        sxy += dx * (b->sum / b->n - my);
        sxx += dx * dx;
    }
    out->rate_per_h = sxx > 0 ? sxy / sxx : 0.0;
    return out->buckets >= AN_MIN_BUCKETS && (hi - lo + 1) * 2 >= AN_BUCKETS;
}

bool analysis_stats(const struct analysis *a, uint32_t sensor_id, enum an_window w,
                    struct an_stats *out)
{
    *out = (struct an_stats){ 0 };
    if (!valid_sensor(sensor_id) || (unsigned)w >= AN_WIN_COUNT)
        return false;
    return ring_stats(&a->sensor[sensor_id].ring[w], a->now_ns, out);
}

static void format_wall(int64_t wall_ns, char *buf, size_t n)
{
    time_t secs = (time_t)(wall_ns / NS_PER_S);
    struct tm tm;
    if (wall_ns < 0 || gmtime_r(&secs, &tm) == NULL) {
        (void)snprintf(buf, n, "?");
        return;
    }
    (void)snprintf(buf, n, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900,
                   tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                   (int)(wall_ns % NS_PER_S / 1000000));
}

static void water_finish(struct an_water *w)
{
    char at[32];
    format_wall(w->peak_wall_ns, at, sizeof at);
    log_info(EV_WATERING_DETECTED,
             "sensor=soil at=%s rise_pct=%.1f from_pct=%.1f to_pct=%.1f over_s=%lld", at,
             w->peak - w->from, w->from, w->peak,
             (long long)((w->peak_ns - w->from_ns) / NS_PER_S));
    w->rising = false;
    w->after_ns = w->peak_ns;
}

/* Called with each good soil reading, before it is added to the rings. */
static void water_check(struct analysis *a, int64_t t, int64_t wall_ns, double v)
{
    struct an_water *w = &a->water;
    if (w->rising) {
        if (v > w->peak + WATER_SETTLE_PCT) {
            w->peak = v;
            w->peak_ns = t;
            w->peak_wall_ns = wall_ns;
            return;
        }
        water_finish(w);
        return;
    }

    /* Lowest bucket in the last WATER_WINDOW_S that starts after the last
     * watering's peak. */
    const struct an_ring *r = &a->sensor[SENSOR_SOIL].ring[AN_WIN_30M];
    int64_t since = t - (int64_t)WATER_WINDOW_S * NS_PER_S;
    bool found = false;
    double low = 0;
    int64_t low_ns = 0;
    for (int i = 0; i < AN_BUCKETS; i++) {
        const struct an_bucket *b = &r->b[i];
        int64_t start = b->slot * r->width_ns;
        if (b->n == 0 || b->slot < 0 || start > t || start + r->width_ns <= since ||
            start <= w->after_ns)
            continue;
        double m = b->sum / b->n;
        if (!found || m < low) {
            found = true;
            low = m;
            low_ns = start;
        }
    }
    if (!found || v - low < WATER_RISE_PCT)
        return;
    *w = (struct an_water){ .rising = true, .from = low, .from_ns = low_ns, .peak = v,
                            .peak_ns = t, .peak_wall_ns = wall_ns, .after_ns = w->after_ns };
}

void analysis_reading(struct analysis *a, const struct msg_reading *r)
{
    if (!valid_sensor(r->sensor_id))
        return;
    if (r->flags & (MSG_FLAG_SENSOR_ERROR | MSG_FLAG_SIMULATED))
        return;
    if (!isfinite(r->value) || r->mono_ns <= 0)
        return;
    struct an_sensor *s = &a->sensor[r->sensor_id];
    if (r->mono_ns <= s->last_ns)
        return; /* replayed or out of order */
    s->last_ns = r->mono_ns;
    if (r->mono_ns > a->now_ns)
        a->now_ns = r->mono_ns;

    if (r->sensor_id == SENSOR_SOIL)
        water_check(a, r->mono_ns, r->timestamp_ns, r->value);
    for (int w = 0; w < AN_WIN_COUNT; w++)
        ring_add(&s->ring[w], r->mono_ns, r->value);
}

void analysis_set_online(struct analysis *a, uint32_t sensor_id, bool online)
{
    if (valid_sensor(sensor_id))
        a->sensor[sensor_id].online = online;
}

/* The first sensor diagnosis d needs that is offline, or 0. */
static uint32_t missing_sensor(const struct analysis *a, enum diag_id d)
{
    if (!a->sensor[SENSOR_SOIL].online)
        return SENSOR_SOIL;
    if (d == DIAG_OVER_WATERED && !a->sensor[SENSOR_LIGHT].online)
        return SENSOR_LIGHT;
    return 0;
}

/* Hold `cond` for hold_s before flipping; true when it is time to flip. */
static bool held(struct an_diag *g, bool cond, int64_t now, long hold_s)
{
    if (!cond) {
        g->pending = false;
        return false;
    }
    if (!g->pending) {
        g->pending = true;
        g->pending_ns = now;
    }
    return now - g->pending_ns >= (int64_t)hold_s * NS_PER_S;
}

static void turn_on(struct an_diag *g, int64_t now)
{
    g->state = DIAG_STATE_ON;
    g->on_ns = now;
    g->pending = false;
}

static void turn_off(struct an_diag *g)
{
    g->state = DIAG_STATE_OFF;
    g->pending = false;
}

static long long on_for_s(const struct an_diag *g, int64_t now)
{
    return (long long)((now - g->on_ns) / NS_PER_S);
}

static void eval_too_dry(struct analysis *a, struct an_diag *g, int64_t now)
{
    struct an_stats s;
    if (!analysis_stats(a, SENSOR_SOIL, AN_WIN_30M, &s)) {
        g->pending = false;
        return;
    }
    if (g->state == DIAG_STATE_OFF) {
        bool cond = s.mean < DRY_ON_PCT && s.rate_per_h < DRY_FALLING_PCT_H;
        if (held(g, cond, now, DRY_HOLD_ON_S)) {
            turn_on(g, now);
            log_info(EV_DIAG_ON, "diag=too_dry soil_mean_30m=%.1f soil_rate_30m=%.2f",
                     s.mean, s.rate_per_h);
        }
    } else if (held(g, s.mean > DRY_OFF_PCT, now, DRY_HOLD_OFF_S)) {
        log_info(EV_DIAG_OFF, "diag=too_dry soil_mean_30m=%.1f soil_rate_30m=%.2f on_for_s=%lld",
                 s.mean, s.rate_per_h, on_for_s(g, now));
        turn_off(g);
    }
}

static void eval_over_watered(struct analysis *a, struct an_diag *g, int64_t now)
{
    struct an_stats s, l = { 0 };
    if (!analysis_stats(a, SENSOR_SOIL, AN_WIN_3H, &s)) {
        g->pending = false;
        return;
    }
    if (g->state == DIAG_STATE_OFF) {
        bool lit = analysis_stats(a, SENSOR_LIGHT, AN_WIN_3H, &l) && l.mean >= WET_LIGHT_LUX;
        bool cond = lit && s.mean > WET_ON_PCT && s.rate_per_h > WET_FLAT_PCT_H;
        if (held(g, cond, now, WET_HOLD_ON_S)) {
            turn_on(g, now);
            log_info(EV_DIAG_ON,
                     "diag=over_watered soil_mean_3h=%.1f soil_rate_3h=%.2f light_mean_3h=%.0f",
                     s.mean, s.rate_per_h, l.mean);
        }
    } else {
        bool cond = s.mean < WET_OFF_PCT || s.rate_per_h < WET_DRYING_PCT_H;
        if (held(g, cond, now, WET_HOLD_OFF_S)) {
            log_info(EV_DIAG_OFF,
                     "diag=over_watered soil_mean_3h=%.1f soil_rate_3h=%.2f on_for_s=%lld",
                     s.mean, s.rate_per_h, on_for_s(g, now));
            turn_off(g);
        }
    }
}

void analysis_tick(struct analysis *a, int64_t now_ns)
{
    if (now_ns > a->now_ns)
        a->now_ns = now_ns;
    int64_t now = a->now_ns;

    if (a->water.rising && now - a->water.peak_ns >= (int64_t)WATER_SETTLE_S * NS_PER_S)
        water_finish(&a->water);

    for (int d = 0; d < DIAG_COUNT; d++) {
        struct an_diag *g = &a->diag[d];
        uint32_t missing = missing_sensor(a, (enum diag_id)d);
        if (missing != 0) {
            if (g->state != DIAG_STATE_UNKNOWN)
                log_warn(EV_DIAG_UNKNOWN, "diag=%s reason=%s_offline", diag_names[d],
                         sensor_kind_name(missing));
            g->state = DIAG_STATE_UNKNOWN;
            g->pending = false;
            g->offline_id = missing;
            continue;
        }
        if (g->state == DIAG_STATE_UNKNOWN) {
            log_info(EV_DIAG_UNKNOWN, "diag=%s recovered=1", diag_names[d]);
            turn_off(g);
        }
        if (d == DIAG_TOO_DRY)
            eval_too_dry(a, g, now);
        else
            eval_over_watered(a, g, now);
    }
}

enum diag_state analysis_diag(const struct analysis *a, enum diag_id d)
{
    return (unsigned)d < DIAG_COUNT ? a->diag[d].state : DIAG_STATE_UNKNOWN;
}

const char *analysis_diag_name(enum diag_id d)
{
    return (unsigned)d < DIAG_COUNT ? diag_names[d] : NULL;
}

const char *analysis_diag_text(const struct analysis *a, enum diag_id d, char *buf, size_t n)
{
    if (n == 0)
        return buf;
    switch (analysis_diag(a, d)) {
    case DIAG_STATE_ON:
        (void)snprintf(buf, n, "ON");
        break;
    case DIAG_STATE_OFF:
        (void)snprintf(buf, n, "OFF");
        break;
    case DIAG_STATE_UNKNOWN: {
        const char *s = (unsigned)d < DIAG_COUNT ? sensor_kind_name(a->diag[d].offline_id) : NULL;
        (void)snprintf(buf, n, "UNKNOWN (%s offline)", s != NULL ? s : "sensor");
        break;
    }
    }
    return buf;
}
