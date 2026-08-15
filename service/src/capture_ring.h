#ifndef CAPTURE_RING_H
#define CAPTURE_RING_H

#include <stdint.h>
#include <stddef.h>
#include <motor_wire.h>   /* motor_row_t */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * A rolling window of the most recent rows, and the reason this service exists
 * as a process rather than as a handler.
 *
 * The head unit asks for a 10-second capture and expects it within 5 seconds
 * (Android/docs/10 sections 5.6, 6), which rules out capturing anything after the
 * request arrives. It also expects the capture to reflect the motor's state at
 * the moment of the request -- so the data has to already be in hand when the
 * request lands.
 *
 * It cannot come from the producer's shared memory either. That ring is
 * MOTOR_RING_DEPTH (16) blocks of 200 rows: 3200 rows, about 160 ms at 20 kHz.
 * A 10-second window is 200,000 rows, roughly sixty times more history than the
 * producer keeps. So this holds its own copy, continuously topped up from that
 * ring before it laps.
 *
 * The cost is honest and worth stating: 200,000 rows at sizeof(motor_row_t)
 * (24 B) is ~4.8 MB resident, plus 1.6 MB of per-row timestamps.
 */

typedef struct capture_ring capture_ring_t;

/* capacity_rows is the window: sample_rate_hz * seconds. */
capture_ring_t *capture_ring_create(uint32_t capacity_rows);
void            capture_ring_free(capture_ring_t *r);

/* Append one block's rows. Overwrites the oldest once full, which is the
 * intended behaviour -- this is a window, not a queue. row_ts may be NULL. */
void capture_ring_push(capture_ring_t *r,
                       const motor_row_t *rows,
                       const uint64_t *row_ts,
                       uint16_t n);

/* Copy the newest `want` rows, OLDEST FIRST, into caller storage. Returns how
 * many were actually copied, which is less than `want` until the window has
 * filled for the first time -- the caller reports that as NOT_READY rather
 * than padding, because a short capture is an index-out-of-bounds in the
 * head unit's plot (section 5.4).
 *
 * out_ts may be NULL. */
uint32_t capture_ring_take(capture_ring_t *r,
                           uint32_t want,
                           motor_row_t *out_rows,
                           uint64_t *out_ts);

uint32_t capture_ring_count(capture_ring_t *r);
uint32_t capture_ring_capacity(capture_ring_t *r);

/* Rows dropped because push() outran the window. Always 0 in normal operation;
 * non-zero means this service is not draining fast enough. */
uint64_t capture_ring_overwritten(capture_ring_t *r);

#ifdef __cplusplus
}
#endif

#endif
