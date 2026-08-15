#include "capture_ring.h"

#include <stdlib.h>
#include <string.h>
#include <pthread.h>

struct capture_ring {
    motor_row_t *rows;
    uint64_t    *ts;
    uint32_t     capacity;
    uint32_t     count;      /* rows held, <= capacity */
    uint32_t     head;       /* next write slot */
    uint64_t     overwritten;
    pthread_mutex_t lock;
};

capture_ring_t *capture_ring_create(uint32_t capacity_rows)
{
    if (capacity_rows == 0) return NULL;

    capture_ring_t *r = (capture_ring_t *)calloc(1, sizeof(*r));
    if (!r) return NULL;

    /* Two allocations rather than one interleaved struct: the capture reply
     * wants the rows contiguous, and the timestamps are not sent at all --
     * samples are evenly spaced by construction and the head unit derives
     * sample time as i/sampleRateHz (docs/10 5.4). They are kept only so a
     * capture can be sanity-checked against the producer's own clock. */
    r->rows = (motor_row_t *)calloc(capacity_rows, sizeof(motor_row_t));
    r->ts   = (uint64_t *)calloc(capacity_rows, sizeof(uint64_t));
    if (!r->rows || !r->ts) { free(r->rows); free(r->ts); free(r); return NULL; }

    r->capacity = capacity_rows;
    pthread_mutex_init(&r->lock, NULL);
    return r;
}

void capture_ring_free(capture_ring_t *r)
{
    if (!r) return;
    pthread_mutex_destroy(&r->lock);
    free(r->rows);
    free(r->ts);
    free(r);
}

void capture_ring_push(capture_ring_t *r,
                       const motor_row_t *rows,
                       const uint64_t *row_ts,
                       uint16_t n)
{
    if (!r || !rows || n == 0) return;

    pthread_mutex_lock(&r->lock);

    /* A block larger than the whole window would wrap and leave only its tail;
     * keeping the tail is right, and cheaper than looping over rows nobody
     * will ever read. Cannot happen at 200 rows into a 200000-row window, but
     * the window is configurable and this is one comparison. */
    if (n > r->capacity) {
        rows   += (n - r->capacity);
        if (row_ts) row_ts += (n - r->capacity);
        n = (uint16_t)r->capacity;
    }

    for (uint16_t i = 0; i < n; ++i) {
        r->rows[r->head] = rows[i];
        r->ts[r->head]   = row_ts ? row_ts[i] : 0;
        r->head = (r->head + 1) % r->capacity;

        if (r->count < r->capacity) r->count++;
        else r->overwritten++;   /* the window slid; expected once full */
    }

    pthread_mutex_unlock(&r->lock);
}

uint32_t capture_ring_take(capture_ring_t *r,
                           uint32_t want,
                           motor_row_t *out_rows,
                           uint64_t *out_ts)
{
    if (!r || !out_rows || want == 0) return 0;

    pthread_mutex_lock(&r->lock);

    const uint32_t have = (want < r->count) ? want : r->count;

    /* Oldest first. The newest `have` rows end at head-1, so start `have`
     * behind it and walk forward, wrapping once at most -- hence two memcpys
     * rather than a per-row loop over what can be 200000 rows. */
    const uint32_t start = (r->head + r->capacity - have) % r->capacity;
    const uint32_t first = (have < r->capacity - start) ? have : (r->capacity - start);

    memcpy(out_rows, &r->rows[start], (size_t)first * sizeof(motor_row_t));
    if (out_ts) memcpy(out_ts, &r->ts[start], (size_t)first * sizeof(uint64_t));

    if (first < have) {
        memcpy(out_rows + first, &r->rows[0],
               (size_t)(have - first) * sizeof(motor_row_t));
        if (out_ts) memcpy(out_ts + first, &r->ts[0],
                           (size_t)(have - first) * sizeof(uint64_t));
    }

    pthread_mutex_unlock(&r->lock);
    return have;
}

uint32_t capture_ring_count(capture_ring_t *r)
{
    if (!r) return 0;
    pthread_mutex_lock(&r->lock);
    const uint32_t n = r->count;
    pthread_mutex_unlock(&r->lock);
    return n;
}

uint32_t capture_ring_capacity(capture_ring_t *r)
{
    return r ? r->capacity : 0;
}

uint64_t capture_ring_overwritten(capture_ring_t *r)
{
    if (!r) return 0;
    pthread_mutex_lock(&r->lock);
    const uint64_t n = r->overwritten;
    pthread_mutex_unlock(&r->lock);
    return n;
}
