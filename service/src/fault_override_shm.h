#ifndef FAULT_OVERRIDE_SHM_H
#define FAULT_OVERRIDE_SHM_H

#include <stdint.h>
#include <stdatomic.h>

/*
 * A dedicated region for injected faults, separate from /motor_ai_result.
 *
 * The obvious approach -- write the AI's own region and let the newest write
 * win -- does not work, and the reason is worth recording. motor_ai_client
 * republishes once per window; at a 200-row window that is ~100 times a
 * second, so an injector writing at any sane rate loses the race almost every
 * time. Making the injector write faster would only make the result depend on
 * which process was scheduled last.
 *
 * So the override is its own region and motor_diag_service checks it FIRST.
 * While `active` is set the injected verdict is authoritative and the AI's is
 * ignored; clear it and the pipeline is back exactly as it was. Deterministic
 * either way, and nothing has to be stopped to test.
 *
 * This header is duplicated in motor_diag_service. It is a contract between
 * the two, and the magic below is what catches a mismatch loudly.
 */

#define FAULT_OVERRIDE_SHM_NAME  "/motor_fault_override"
#define FAULT_OVERRIDE_MAGIC     0x464F5652u   /* "FOVR" */
#define FAULT_OVERRIDE_VERSION   1u
#define FAULT_OVERRIDE_STR_LEN   256u

#ifndef FAULT_OVERRIDE_CACHELINE
#define FAULT_OVERRIDE_CACHELINE 64u
#endif

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t _pad0;

    /* seqlock, same protocol as the AI region: odd while writing. */
    _Alignas(FAULT_OVERRIDE_CACHELINE) _Atomic uint32_t seqlock;

    /* 0 = ignore this region entirely and use the AI's verdict. */
    uint32_t active;

    char anomaly[FAULT_OVERRIDE_STR_LEN];
    char fault_class[FAULT_OVERRIDE_STR_LEN];
    char pred_maint[FAULT_OVERRIDE_STR_LEN];
} fault_override_region_t;

#endif
