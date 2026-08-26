/*
 * motor_diag_service -- the diagnostics unit's SOME/IP publisher.
 *
 * Runs on the QNX guest. Offers service 0x1241 on the Ethernet the head unit
 * shares with it, publishes a 1 Hz fault classification, and answers capture
 * requests with the raw signals.
 *
 * Two shared-memory regions feed it, and it owns neither:
 *
 *   /motor_ctrl        motor_data_producer's block ring -- 12 channels at
 *                      20 kHz, raw ADC counts, 16 blocks (~160 ms) deep
 *   /motor_ai_result   the AI pipeline's three verdicts, as free text
 *
 * Raw SOME/IP rather than CommonAPI, and that is the head unit's constraint
 * rather than a preference: AOSP ships no Boost, so its client is a
 * self-contained implementation and its README states the consequence --
 * "the byte layouts below are the contract". Nothing generates either side
 * from an IDL, so someip_wire.h is matched against that document by hand and
 * covered by host tests.
 */

#include "someip_wire.h"
#include "someip_sd.h"
#include "capture_ring.h"
#include "fault_override_shm.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <motor_wire.h>
#include <motor_shm.h>

#define AI_RESULT_SHM_NAME "/motor_ai_result"
#define AI_RESULT_STR_LEN  256u

/* Mirrors motor_ai_client's ai_result_shm.h. Duplicated rather than shared
 * because that header lives in the client's repository and this service is not
 * built from it; the layout is a contract either way, and a mismatch shows up
 * as a magic check failure at startup rather than as garbled text. */
typedef struct {
    _Alignas(64) _Atomic uint32_t seqlock;
    uint64_t timestamp;
    uint32_t producer_seq;
    uint16_t flags;
    uint16_t _pad;
    char     anomaly[AI_RESULT_STR_LEN];
    char     fault_class[AI_RESULT_STR_LEN];
    char     pred_maint[AI_RESULT_STR_LEN];
} ai_snapshot_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t _pad0;
    _Alignas(64) ai_snapshot_t snapshot;
} ai_region_t;

#define AI_RESULT_SHM_MAGIC 0x41495200u

/* Average length of a month, in hours: 365.25 * 24 / 12. */
#define HOURS_PER_MONTH 730.5f

/* ------------------------------------------------------------------ state */
static volatile sig_atomic_t g_running = 1;
static void on_signal(int s) { (void)s; g_running = 0; }

static const shm_region_t *g_motor;      /* /motor_ctrl, read-only  */
static ino_t g_motor_ino;                /* inode of the mapped region, so a
                                           * motor_data_producer restart (its
                                           * shutdown path shm_unlink()s
                                           * MOTOR_SHM_NAME, and startup
                                           * shm_open(O_CREAT)s it fresh)
                                           * is detected instead of drained
                                           * forever from an orphaned mapping
                                           * frozen at its last value -- the
                                           * same bug g_ai_ino below was
                                           * fixed for, on a different feed */
static const ai_region_t  *g_ai;         /* /motor_ai_result        */
static ino_t g_ai_ino;                   /* inode of the mapped region, so a
                                           * motor_ai_client restart (which
                                           * recreates the object) is detected
                                           * instead of read forever from an
                                           * orphaned mapping */

/* fault_tester's injection region. Optional: absent means no override, which
 * is the normal case and not an error. Checked before the AI's verdict so an
 * injected fault is authoritative rather than racing motor_ai_client, which
 * republishes once per window. */
static const fault_override_region_t *g_override;   /* attached lazily */
static capture_ring_t     *g_ring;

static uint32_t g_local_ip;              /* host order */
static uint32_t g_sample_rate = 20000;   /* stm.sample_rate_hz */
static uint32_t g_window_sec  = 10;

/* One subscriber is all the head unit ever is, but the array makes an extra
 * one a replacement rather than a crash. */
#define MAX_SUBS 4
typedef struct {
    uint32_t ip;
    uint16_t port;
    time_t   expires;
    int      used;
} subscriber_t;
static subscriber_t g_subs[MAX_SUBS];
static pthread_mutex_t g_subs_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

/* ------------------------------------------------------- shared memory in */
static int attach_shm(void)
{
    int fd = shm_open(MOTOR_SHM_NAME, O_RDONLY, 0);
    if (fd == -1) { perror("shm_open /motor_ctrl"); return -1; }
    struct stat st;
    if (fstat(fd, &st) == -1) { perror("fstat /motor_ctrl"); close(fd); return -1; }
    g_motor = mmap(NULL, sizeof(shm_region_t), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (g_motor == MAP_FAILED) { perror("mmap /motor_ctrl"); return -1; }
    if (!motor_shm_region_valid(g_motor)) {
        fprintf(stderr, "[diag] /motor_ctrl failed its magic/version check -- "
                        "is motor_data_producer built from the same motor_wire.h?\n");
        return -1;
    }
    g_motor_ino = st.st_ino;

    /* /motor_ai_result is attached lazily instead, from attach_ai_shm() below --
     * see its comment for why trying exactly once here is what left every fault
     * event silently unpublished after a fresh boot. */
    return 0;
}

/* Attached on first use, and re-validated on every publish attempt (the 1 Hz
 * path in main()) -- this used to be the AI half of attach_shm(), tried
 * exactly ONCE at startup. start-guest1.sh starts motor_ai_client
 * immediately after motor_diag_service, with no wait between them, so a boot
 * that reaches this attach first (the common case: motor_ai_client's own
 * startup — loading models, opening its SOME/IP client — takes longer) found
 * no /motor_ai_result yet, logged the one warning below, and left g_ai null
 * for the rest of the process's life. build_fault_event() then silently
 * returned 0 forever: no fault event ever published, no matter how many good
 * verdicts motor_ai_client went on to write -- indistinguishable from the
 * pipeline actually being down, which is what made this hard to find.
 * Mirrors read_override()'s lazy attach, for the same reason.
 *
 * That fix made the FIRST attach robust; it left a second copy of the same
 * bug for every attach after the first. Once g_ai was non-null this used to
 * `return` unconditionally, caching the mapping forever. shm_unlink() +
 * shm_open(O_CREAT) in ai_result_writer_open() means a motor_ai_client
 * restart (crash, redeploy, the QNX guest coming up before the Linux guest
 * that hosts the actual AI server) creates a *new* shm object under the same
 * name -- this process's old mapping still resolves (POSIX keeps a mapped
 * region alive after unlink) but is now permanently frozen at whatever it
 * last held, disconnected from every future write. Comparing the inode on
 * each attempt catches that recreation and re-maps onto the live object,
 * the same way the fix above caught the first-attach race. The extra
 * shm_open+fstat+close is one syscall trio at 1 Hz -- free. */
static void attach_ai_shm(void)
{
    const int fd = shm_open(AI_RESULT_SHM_NAME, O_RDONLY, 0);
    if (fd == -1) return;   /* nothing to attach to yet; keep any mapping we already have */

    struct stat st;
    if (fstat(fd, &st) == -1) { close(fd); return; }

    if (g_ai && st.st_ino == g_ai_ino) {
        close(fd);   /* same object already mapped */
        return;
    }

    const void *m = mmap(NULL, sizeof(ai_region_t), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return;

    const ai_region_t *region = (const ai_region_t *)m;
    if (region->magic != AI_RESULT_SHM_MAGIC) {
        fprintf(stderr, "[diag] %s magic 0x%08x is not 0x%08x -- ignoring it\n",
                AI_RESULT_SHM_NAME, region->magic, AI_RESULT_SHM_MAGIC);
        munmap((void *)m, sizeof(ai_region_t));
        return;
    }

    if (g_ai) {
        fprintf(stderr, "[diag] %s was recreated (motor_ai_client restarted) -- "
                        "re-attaching to the new region\n", AI_RESULT_SHM_NAME);
        munmap((void *)g_ai, sizeof(ai_region_t));
    } else {
        fprintf(stderr, "[diag] %s attached\n", AI_RESULT_SHM_NAME);
    }
    g_ai = region;
    g_ai_ino = st.st_ino;
}

/* Re-checks /motor_ctrl's inode and re-maps if motor_data_producer was
 * restarted -- its shutdown path shm_unlink()s MOTOR_SHM_NAME and its
 * startup shm_open(O_CREAT)s a new object under the same name, which orphans
 * whatever this process still has mapped (POSIX keeps a mapping valid after
 * unlink) at whatever it last held. Mirrors attach_ai_shm() above; called
 * from drain_thread() below rather than from the 1 Hz publish path because
 * /motor_ctrl is drained on its own thread. Returns 1 if a new region was
 * mapped -- the caller must then re-derive anything held over from the old
 * g_motor, in particular drain_thread's ring pointer and read cursor -- 0
 * otherwise (including "producer not up right now": keep draining the old
 * mapping rather than stall waiting for it to come back). */
static int recheck_motor_shm(void)
{
    const int fd = shm_open(MOTOR_SHM_NAME, O_RDONLY, 0);
    if (fd == -1) return 0;

    struct stat st;
    if (fstat(fd, &st) == -1) { close(fd); return 0; }

    if (st.st_ino == g_motor_ino) {
        close(fd);   /* same object already mapped */
        return 0;
    }

    const void *m = mmap(NULL, sizeof(shm_region_t), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return 0;

    if (!motor_shm_region_valid((const shm_region_t *)m)) {
        munmap((void *)m, sizeof(shm_region_t));
        return 0;
    }

    fprintf(stderr, "[diag] %s was recreated (motor_data_producer restarted) -- "
                    "re-attaching to the new region\n", MOTOR_SHM_NAME);
    munmap((void *)g_motor, sizeof(shm_region_t));
    g_motor = (const shm_region_t *)m;
    g_motor_ino = st.st_ino;
    return 1;
}

/* Drain /motor_ctrl into our own window, forever. The producer's ring holds
 * ~160 ms; a capture needs 10 s, so this has to keep up or the window has
 * holes. Polled rather than blocking: there is no notification on that ring by
 * design, every consumer keeps its own cursor. */
static void *drain_thread(void *arg)
{
    (void)arg;
    const shm_block_ring_t *ring = &g_motor->ring;
    uint64_t read_pos = motor_ring_write_pos(ring);
    static shm_block_t scratch;
    uint64_t lapped = 0;
    time_t last_recheck = 0;

    while (g_running) {
        const time_t now = time(NULL);
        if (now != last_recheck) {
            last_recheck = now;
            if (recheck_motor_shm()) {
                /* A fresh object: our cursor and depth are meaningless
                 * against it. Re-derive both and start draining from
                 * wherever the new producer is now, same as at startup. */
                ring = &g_motor->ring;
                read_pos = motor_ring_write_pos(ring);
                lapped = 0;
            }
        }

        const uint64_t wp = motor_ring_write_pos(ring);
        if (wp - read_pos > ring->depth) {
            lapped += (wp - read_pos) - ring->depth;
            read_pos = wp - ring->depth;
        }
        while (read_pos < wp) {
            if (motor_ring_read_slot(ring, read_pos, &scratch))
                capture_ring_push(g_ring, scratch.rows, scratch.row_ts, scratch.n_rows);
            read_pos++;
        }
        if (lapped && (lapped % 100) == 0) {
            fprintf(stderr, "[diag] lapped %llu blocks -- not draining fast enough\n",
                    (unsigned long long)lapped);
            lapped++;   /* only complain once per hundred */
        }
        struct timespec d = { 0, 5 * 1000 * 1000L };   /* 5 ms << 160 ms of ring */
        nanosleep(&d, NULL);
    }
    return NULL;
}

/* ------------------------------------------------- AI verdicts -> the wire */
/*
 * The AI pipeline speaks free text ("normal", "unclassified", "unknown"); the
 * head unit's event carries an enum and two floats. This is where the two
 * meet, and it is the weakest joint in the chain: the real models are not
 * written yet, so the vocabulary they will emit is not known. Matching is
 * substring and case-insensitive so that "bearing_fault" and "BEARING FAULT"
 * land in the same place, and anything unrecognised becomes a fault of unknown
 * type rather than NORMAL -- silently reporting a healthy motor because a
 * string changed is the one failure here that matters.
 */
static int ci_contains(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    if (!nl) return 0;
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nl && p[i] &&
               ((p[i] | 32) == (needle[i] | 32))) ++i;
        if (i == nl) return 1;
    }
    return 0;
}

static uint8_t map_fault_type(const char *fault_class)
{
    if (ci_contains(fault_class, "electric") || ci_contains(fault_class, "phase") ||
        ci_contains(fault_class, "current")  || ci_contains(fault_class, "wind"))   return 1;
    if (ci_contains(fault_class, "mechan")   || ci_contains(fault_class, "bearing") ||
        ci_contains(fault_class, "vib")      || ci_contains(fault_class, "rotor"))  return 2;
    if (ci_contains(fault_class, "sensor")   || ci_contains(fault_class, "encoder") ||
        ci_contains(fault_class, "tach"))                                           return 3;
    return 0;
}

/* Pull the RUL figure out of whatever the model wrote, in hours -- the unit
 * the wire field is named for. The observed phrasing is
 * "healthy, health 1.00, RUL 4.00 months (provisional)": grabbing the first
 * number anywhere in the sentence (the previous version of this function)
 * finds the health SCORE, not the estimate, and every window then reported
 * "1.00" regardless of what the model actually predicted -- indistinguishable
 * from a constant, which is exactly what it looked like on the head unit.
 *
 * Anchored on "RUL" and falls back to the first number in the whole string
 * only when that marker is absent, so an unfamiliar phrasing still surfaces
 * something rather than nothing. Returns -1 when there is no number at all.
 */
static float parse_rul_hours(const char *s)
{
    const char *scan = s;
    for (const char *p = s; *p; ++p) {
        if ((p[0] | 32) == 'r' && (p[1] | 32) == 'u' && (p[2] | 32) == 'l') {
            scan = p + 3;
            break;
        }
    }

    const char *digits = NULL;
    for (const char *p = scan; *p; ++p) {
        if ((*p >= '0' && *p <= '9') || (*p == '.' && p[1] >= '0' && p[1] <= '9')) {
            digits = p;
            break;
        }
    }
    if (!digits) return -1.0f;

    char *after = NULL;
    const float value = strtof(digits, &after);

    /* Units: every phrasing seen so far says "months". Hours and days are
     * handled too in case that changes; anything else -- including no unit
     * word within a few characters of the number -- is taken as already
     * being hours, which is what the wire field assumes when the model
     * states a bare number. */
    if (ci_contains(after, "month")) return value * HOURS_PER_MONTH;
    if (ci_contains(after, "day"))   return value * 24.0f;
    return value;
}

/* False when there is no verdict to publish, which is a real answer: docs/10
 * 3.4 is explicit that absence is representable on the far side and a
 * fabricated OK is not, so the caller sends nothing at all. */
/* Read the injected verdict, if one is being held. Returns 0 when there is no
 * override region, it is not active, or it could not be read cleanly. */
static int read_override(char *anomaly, char *fault_class, char *pred_maint)
{
    /* Attached on first use rather than only at startup. fault_tester creates
     * the region when it runs, which is usually long after this service
     * started -- attaching once at boot meant an injected fault was silently
     * ignored for the lifetime of the process. Retried at most once a second
     * (this is called from the 1 Hz publish), so a failed attach costs one
     * shm_open per second and nothing else. */
    if (!g_override) {
        const int fd = shm_open(FAULT_OVERRIDE_SHM_NAME, O_RDONLY, 0);
        if (fd == -1) return 0;
        const void *m = mmap(NULL, sizeof(fault_override_region_t), PROT_READ,
                             MAP_SHARED, fd, 0);
        close(fd);
        if (m == MAP_FAILED) return 0;
        g_override = (const fault_override_region_t *)m;
        fprintf(stderr, "[diag] fault override region attached\n");
    }
    if (g_override->magic != FAULT_OVERRIDE_MAGIC) return 0;

    for (int tries = 0; tries < 8; ++tries) {
        const uint32_t s0 = atomic_load_explicit(&g_override->seqlock,
                                                 memory_order_acquire);
        if (s0 & 1u) continue;
        const uint32_t active = g_override->active;
        memcpy(anomaly,     g_override->anomaly,     FAULT_OVERRIDE_STR_LEN);
        memcpy(fault_class, g_override->fault_class, FAULT_OVERRIDE_STR_LEN);
        memcpy(pred_maint,  g_override->pred_maint,  FAULT_OVERRIDE_STR_LEN);
        atomic_thread_fence(memory_order_acquire);
        const uint32_t s1 = atomic_load_explicit(&g_override->seqlock,
                                                 memory_order_relaxed);
        if (s0 == s1) {
            anomaly[FAULT_OVERRIDE_STR_LEN - 1] = 0;
            fault_class[FAULT_OVERRIDE_STR_LEN - 1] = 0;
            pred_maint[FAULT_OVERRIDE_STR_LEN - 1] = 0;
            {   /* Log only on transitions, so a held fault does not spam. */
                static int last = -1;
                if ((int)active != last) {
                    fprintf(stderr, "[diag] override %s%s%s\n",
                            active ? "ACTIVE: " : "cleared",
                            active ? fault_class : "",
                            active ? "" : "");
                    last = (int)active;
                }
            }
            return active ? 1 : 0;
        }
    }
    /* Warned once, not per second. A seqlock that never settles means either
     * two writers (fault_tester is single-writer by design) or a writer killed
     * mid-update leaving it odd. Silence here would present as "the injected
     * fault is simply ignored", which is what made this hard to find. */
    {   static int warned = 0;
        if (!warned) {
            fprintf(stderr, "[diag] override: seqlock never settled -- is more than "
                            "one fault_tester running?\n");
            warned = 1;
        }
    }
    return 0;
}

static int map_snapshot(const ai_snapshot_t *snap, diag_fault_event_t *e);

static int build_fault_event(diag_fault_event_t *e)
{
    /* An injected fault takes precedence over the AI, and deliberately goes
     * through the same mapping below -- so a test exercises the real
     * string-to-enum path rather than a shortcut around it. */
    char o_anom[FAULT_OVERRIDE_STR_LEN], o_cls[FAULT_OVERRIDE_STR_LEN],
         o_rul[FAULT_OVERRIDE_STR_LEN];
    if (read_override(o_anom, o_cls, o_rul)) {
        ai_snapshot_t inj;
        memset(&inj, 0, sizeof inj);
        snprintf(inj.anomaly,     AI_RESULT_STR_LEN, "%s", o_anom);
        snprintf(inj.fault_class, AI_RESULT_STR_LEN, "%s", o_cls);
        snprintf(inj.pred_maint,  AI_RESULT_STR_LEN, "%s", o_rul);
        return map_snapshot(&inj, e);
    }

    attach_ai_shm();
    if (!g_ai) return 0;

    /* Seqlock read, written as a for-loop rather than a do/while: `continue`
     * in a do/while jumps to the condition, which read the post-copy sequence
     * before it had been assigned. The compiler caught it; the bug it would
     * have caused is a torn verdict accepted as valid. */
    ai_snapshot_t s;
    uint32_t seq = 0;
    int stable = 0;
    for (int tries = 0; tries < 8 && !stable; ++tries) {
        const uint32_t s0 = atomic_load_explicit(&g_ai->snapshot.seqlock,
                                                 memory_order_acquire);
        if (s0 & 1u) continue;                 /* writer mid-update */
        memcpy(&s, &g_ai->snapshot, sizeof s);
        atomic_thread_fence(memory_order_acquire);
        const uint32_t s1 = atomic_load_explicit(&g_ai->snapshot.seqlock,
                                                 memory_order_relaxed);
        if (s0 == s1) { seq = s0; stable = 1; }
    }
    if (!stable) return 0;   /* the writer never held still; try again next second */
    if (seq == 0) return 0;  /* never written: the classifier has not run */

    return map_snapshot(&s, e);
}

/* The string-to-wire mapping, shared by the AI path and the injected one. */
static int map_snapshot(const ai_snapshot_t *snap, diag_fault_event_t *e)
{
    ai_snapshot_t s = *snap;
    s.anomaly[AI_RESULT_STR_LEN - 1] = 0;
    s.fault_class[AI_RESULT_STR_LEN - 1] = 0;
    s.pred_maint[AI_RESULT_STR_LEN - 1] = 0;

    memset(e, 0, sizeof *e);
    e->timestamp_ms = (uint32_t)now_ms();

    const int normal  = ci_contains(s.anomaly, "normal");
    const int unknown = ci_contains(s.anomaly, "unknown");
    if (unknown) return 0;   /* the pipeline's own "I have not decided yet" */

    if (normal) {
        e->fault_type = 0;
        e->severity   = 0;
    } else {
        e->fault_type = map_fault_type(s.fault_class);
        /* Advisory unless the classifier said something stronger. Escalating
         * on a keyword is safe; de-escalating on one is not. */
        e->severity = (ci_contains(s.fault_class, "critical") ||
                       ci_contains(s.fault_class, "urgent")   ||
                       ci_contains(s.anomaly, "critical")) ? 2 : 1;
    }

    const float hours = parse_rul_hours(s.pred_maint);
    if (hours >= 0.0f) {
        e->rul_hours = hours;
        e->flags |= DIAG_FLAG_RUL_VALID;
        /* rulPercent is deliberately never synthesised from hours against an
         * assumed design life -- the bar it draws would be a claim nobody
         * made (docs/09 2). It is sent only if the model states it. */
    }
    return 1;
}

/* --------------------------------------------------------------- capture */
/* motor_row_t carries raw ADC/tach counts on the wire (motor_wire.h: "Raw
 * counts on the wire; scaling to engineering units is applied downstream
 * from the config constants") -- but until now nothing downstream ever did
 * that: fill_channels() forwarded raw counts straight into the SOME/IP
 * capture reply, in direct violation of MotorDiagService.fidl's
 * requestCapture contract ("already scaled -- amps, volts, g, rev/min --
 * ... Never raw ADC counts"). That is what pins the head unit's plot at the
 * edge of its display range: it is drawing genuine raw ADC counts on axes
 * sized for calibrated physical units.
 *
 * The real scale/offset constants live in motor-data-producer/config.json's
 * `pi.scaling` block. This service has no access to that at runtime: the
 * /motor_ctrl shared-memory contract in motor_shm.h carries motor_row_t's
 * raw counts and nothing else -- no calibration fields ride along with it.
 * Mirrored here as named constants rather than growing that cross-repo
 * shared-memory contract for three float pairs. Whoever calibrates the
 * sensors against a known reference needs to update BOTH copies:
 * config.json (which still governs the producer's own local Qt display) and
 * the constants below.
 *
 * All three pairs are identity today, same as config.json -- nobody has run
 * a real calibration yet. Applying them here is still the correct fix: it
 * closes the missing multiply-add so the wire contract is honoured, and the
 * moment real constants replace these, the plot corrects itself with no
 * further app-side change. Until then the plot stays exactly as pegged as
 * it is now -- this fixes the missing step, not the missing measurement.
 *
 * One scale/offset pair per PHYSICAL QUANTITY, not per ADC channel: config.json
 * defines current_scale/current_offset for the whole 8-entry current[] scan
 * (which is Speed_volt_cmd, three phase currents, three phase voltages and
 * the DC bus -- current, voltage AND a command voltage sharing one constant).
 * That is what the config schema offers today; a real calibration will very
 * likely need config.json to grow separate constants per quantity, since a
 * current sensor and a voltage divider do not share one raw-count-to-SI
 * slope. Flagged here rather than solved here -- that is a config.json
 * schema change on the producer side, not this file's to decide alone.
 */
#define CAL_CURRENT_SCALE   1.0f
#define CAL_CURRENT_OFFSET  0.0f
#define CAL_VIB_SCALE       1.0f
#define CAL_VIB_OFFSET      0.0f
#define CAL_RPM_SCALE       1.0f
#define CAL_RPM_OFFSET      0.0f

/* Channel order is fixed by docs/10 5.3 and is NOT the shm order:
 *   0 Speed_volt_cmd = current[7],  1..3 Current_0..2 = current[0..2],
 *   4..6 Volt_0..2   = current[3..5], 7 DC_bus_volt   = current[6],
 *   8..10 vib_x/y/z,                 11 rpm
 * Channel-major, so the head unit fills one FloatArray per channel without
 * transposing 2.4 million floats on a user-visible path. */
static void fill_channels(const motor_row_t *rows, uint32_t n, float *out)
{
    /* Was { 7, 0, 1, 2, 3, 4, 5, 6 } -- current[7]=speed cmd, current[3..5]=
     * phase volts, current[6]=DC bus -- attributed to MotorDataService.fidl.
     * qt-cluster's own bench capture (728,800 rows) disagrees and settles it
     * from the raw signals themselves: speed cmd is current[3] (a slow
     * analogue level, 1.1-4.2 V), the phase voltages are current[4..6] (raw
     * PWM, pinned near 0 or the rail), and the DC bus is current[7] (steady,
     * ~48 V worth of counts) -- everything one slot later than this array
     * assumed. Sending the old mapping means every "DC bus" reading on the
     * head unit was actually a phase voltage, and "Speed cmd" was the real
     * DC bus. */
    static const int cur_idx[8] = { 3, 0, 1, 2, 4, 5, 6, 7 };
    for (int ch = 0; ch < 8; ++ch) {
        float *dst = out + (size_t)ch * n;
        const int src = cur_idx[ch];
        for (uint32_t i = 0; i < n; ++i)
            dst[i] = (float)rows[i].current[src] * CAL_CURRENT_SCALE + CAL_CURRENT_OFFSET;
    }
    float *vx = out + (size_t)8 * n, *vy = out + (size_t)9 * n;
    float *vz = out + (size_t)10 * n, *rp = out + (size_t)11 * n;
    for (uint32_t i = 0; i < n; ++i) {
        vx[i] = (float)rows[i].vib_x * CAL_VIB_SCALE + CAL_VIB_OFFSET;
        vy[i] = (float)rows[i].vib_y * CAL_VIB_SCALE + CAL_VIB_OFFSET;
        vz[i] = (float)rows[i].vib_z * CAL_VIB_SCALE + CAL_VIB_OFFSET;
        rp[i] = (float)rows[i].rpm   * CAL_RPM_SCALE + CAL_RPM_OFFSET;
    }
}

/* Write the whole buffer or fail. send() on a 9.6 MB reply returns short
 * constantly; treating that as an error was the first bug this hit. */
static int send_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        const ssize_t w = send(fd, p, n, 0);
        if (w > 0) { p += w; n -= (size_t)w; continue; }
        if (w < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        return -1;
    }
    return 0;
}

static void serve_capture(int fd)
{
    uint8_t req[64];
    const ssize_t got = recv(fd, req, sizeof req, 0);
    someip_header_t h;
    if (got < (ssize_t)SOMEIP_HEADER_SIZE || someip_get_header(req, (size_t)got, &h) != 0) {
        fprintf(stderr, "[diag] capture: malformed request (%zd bytes)\n", got);
        return;
    }
    if (h.service_id != DIAG_SERVICE_ID || h.method_id != DIAG_CAPTURE_METHOD) {
        fprintf(stderr, "[diag] capture: not our method (%04x.%04x)\n",
                h.service_id, h.method_id);
        return;
    }

    /* The request carries a requested duration; we clamp and report what we
     * actually captured rather than assuming it was honoured (docs/10 5.2). */
    float want_sec = (float)g_window_sec;
    if (got >= (ssize_t)(SOMEIP_HEADER_SIZE + 5) &&
        be_get_u8(req + SOMEIP_HEADER_SIZE) == DIAG_LAYOUT_VERSION) {
        const float asked = be_get_f32(req + SOMEIP_HEADER_SIZE + 1);
        if (asked > 0.0f && asked <= (float)g_window_sec) want_sec = asked;
    }

    uint32_t want_rows = (uint32_t)(want_sec * (float)g_sample_rate);
    const uint32_t have = capture_ring_count(g_ring);

    uint8_t  status = DIAG_CAP_OK;
    uint32_t n = want_rows;
    if (have < want_rows) {
        /* Short of a full window: refuse rather than pad. A ragged or shorter
         * capture is an index-out-of-bounds in the head unit's plot, and it
         * rejects one anyway (docs/10 5.4). */
        status = DIAG_CAP_NOT_READY;
        n = 0;
        fprintf(stderr, "[diag] capture: only %u of %u rows buffered -- NOT_READY\n",
                have, want_rows);
    }

    motor_row_t *rows = NULL;
    float *samples = NULL;
    if (status == DIAG_CAP_OK) {
        rows    = (motor_row_t *)malloc((size_t)n * sizeof(motor_row_t));
        samples = (float *)malloc((size_t)n * DIAG_CAPTURE_CHANNELS * sizeof(float));
        if (!rows || !samples) { status = DIAG_CAP_ACQUISITION_FAILED; n = 0; }
        else {
            const uint32_t took = capture_ring_take(g_ring, n, rows, NULL);
            if (took != n) { status = DIAG_CAP_NOT_READY; n = 0; }
            else fill_channels(rows, n, samples);
        }
    }

    const size_t payload = DIAG_CAPTURE_HEADER_SIZE +
                           (size_t)n * DIAG_CAPTURE_CHANNELS * sizeof(float);
    uint8_t hdr[SOMEIP_HEADER_SIZE + DIAG_CAPTURE_HEADER_SIZE];

    someip_header_t rh = h;
    rh.length         = (uint32_t)(8 + payload);
    rh.message_type   = SOMEIP_MT_RESPONSE;
    rh.return_code    = SOMEIP_RC_OK;
    rh.interface_version = DIAG_MAJOR_VERSION;
    someip_put_header(hdr, &rh);
    diag_put_capture_header(hdr + SOMEIP_HEADER_SIZE, status,
                            DIAG_CAPTURE_CHANNELS, n,
                            (float)g_sample_rate, now_ms());

    if (send_all(fd, hdr, sizeof hdr) == 0 && n) {
        /* Floats go out big-endian one at a time. memcpy of the host array
         * would be 9.6 MB of little-endian and decode as noise. */
        uint8_t *be = (uint8_t *)malloc((size_t)n * DIAG_CAPTURE_CHANNELS * 4);
        if (be) {
            const size_t total = (size_t)n * DIAG_CAPTURE_CHANNELS;
            for (size_t i = 0; i < total; ++i) be_put_f32(be + i * 4, samples[i]);
            send_all(fd, be, total * 4);
            free(be);
        }
    }
    fprintf(stderr, "[diag] capture: status=%u %u channels x %u samples @ %u Hz (%zu bytes)\n",
            status, DIAG_CAPTURE_CHANNELS, n, g_sample_rate, payload);

    free(rows);
    free(samples);
}

/* ------------------------------------------------------------ main loop */
static int udp_socket(uint16_t port, int reuse)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (reuse) { int on = 1; setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on); }
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

int main(int argc, char **argv)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    const char *local = (argc > 1) ? argv[1] : "192.168.2.50";
    if (argc > 2) g_window_sec = (uint32_t)atoi(argv[2]);
    g_local_ip = ntohl(inet_addr(local));

    if (attach_shm() != 0) return 1;

    g_ring = capture_ring_create(g_sample_rate * g_window_sec);
    if (!g_ring) { fprintf(stderr, "[diag] could not allocate the capture window\n"); return 1; }
    fprintf(stderr, "[diag] window %u s = %u rows (%.1f MB)\n", g_window_sec,
            capture_ring_capacity(g_ring),
            capture_ring_capacity(g_ring) * (double)sizeof(motor_row_t) / 1e6);

    pthread_t th;
    pthread_create(&th, NULL, drain_thread, NULL);

    const int sd_fd = udp_socket(DIAG_SD_PORT, 1);
    const int ev_fd = udp_socket(DIAG_EVENT_PORT, 1);
    if (sd_fd < 0 || ev_fd < 0) { perror("[diag] udp bind"); return 1; }

    struct ip_mreq mreq;
    mreq.imr_multiaddr.s_addr = inet_addr(DIAG_SD_MULTICAST);
    mreq.imr_interface.s_addr = htonl(g_local_ip);
    if (setsockopt(sd_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) < 0)
        fprintf(stderr, "[diag] multicast join %s failed: %s (discovery will not work)\n",
                DIAG_SD_MULTICAST, strerror(errno));

    /* IP_ADD_MEMBERSHIP above only pins the RECEIVE side to this interface.
     * Sends still follow the routing table's idea of how to reach a multicast
     * address, which on this guest is the default route -- vtnet0, the NAT'd
     * link to the internet, not vtnet2 where the head unit is. Every
     * OFFER_SERVICE this service sends would leave on the wrong wire and the
     * head unit would sit on "Connecting" forever, having never heard one. */
    struct in_addr mcast_if;
    mcast_if.s_addr = htonl(g_local_ip);
    if (setsockopt(sd_fd, IPPROTO_IP, IP_MULTICAST_IF, &mcast_if, sizeof mcast_if) < 0)
        fprintf(stderr, "[diag] multicast egress pin to %s failed: %s (offers may leave "
                "on the wrong interface)\n", local, strerror(errno));

    const int tcp_fd = socket(AF_INET, SOCK_STREAM, 0);
    { int on = 1; setsockopt(tcp_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on); }
    struct sockaddr_in ta; memset(&ta, 0, sizeof ta);
    ta.sin_family = AF_INET; ta.sin_addr.s_addr = htonl(INADDR_ANY);
    ta.sin_port = htons(DIAG_CAPTURE_PORT);
    if (bind(tcp_fd, (struct sockaddr *)&ta, sizeof ta) < 0 || listen(tcp_fd, 2) < 0) {
        perror("[diag] tcp bind"); return 1;
    }

    struct sockaddr_in sd_group; memset(&sd_group, 0, sizeof sd_group);
    sd_group.sin_family = AF_INET;
    sd_group.sin_addr.s_addr = inet_addr(DIAG_SD_MULTICAST);
    sd_group.sin_port = htons(DIAG_SD_PORT);

    fprintf(stderr, "[diag] service %04x.%04x v%u on %s: events udp/%u, capture tcp/%u, sd %s:%u\n",
            DIAG_SERVICE_ID, DIAG_INSTANCE_ID, DIAG_MAJOR_VERSION, local,
            DIAG_EVENT_PORT, DIAG_CAPTURE_PORT, DIAG_SD_MULTICAST, DIAG_SD_PORT);

    uint16_t session = 1;
    int reboot = 1;
    time_t last_offer = 0, last_event = 0;
    uint8_t buf[2048];

    while (g_running) {
        fd_set rf; FD_ZERO(&rf);
        FD_SET(sd_fd, &rf); FD_SET(tcp_fd, &rf);
        int maxfd = (sd_fd > tcp_fd ? sd_fd : tcp_fd);
        struct timeval tv = { 0, 200 * 1000 };

        const int r = select(maxfd + 1, &rf, NULL, NULL, &tv);
        const time_t now = time(NULL);

        if (r > 0 && FD_ISSET(sd_fd, &rf)) {
            struct sockaddr_in from; socklen_t fl = sizeof from;
            const ssize_t n = recvfrom(sd_fd, buf, sizeof buf, 0,
                                       (struct sockaddr *)&from, &fl);
            if (n > 0) {
                sd_subscribe_t subs[MAX_SUBS]; int want_offer = 0;
                const int got = sd_parse(buf, (size_t)n, DIAG_SERVICE_ID, DIAG_INSTANCE_ID,
                                         subs, MAX_SUBS, &want_offer);
                for (int i = 0; i < got; ++i) {
                    /* An endpoint option is optional in the entry; when absent
                     * the sender's own address is where events go. */
                    uint32_t ip = subs[i].valid ? subs[i].endpoint_ipv4
                                                : ntohl(from.sin_addr.s_addr);
                    uint16_t pt = subs[i].valid ? subs[i].endpoint_port
                                                : ntohs(from.sin_port);
                    pthread_mutex_lock(&g_subs_lock);
                    int slot = -1;
                    for (int k = 0; k < MAX_SUBS; ++k)
                        if (g_subs[k].used && g_subs[k].ip == ip && g_subs[k].port == pt) slot = k;
                    if (slot < 0)
                        for (int k = 0; k < MAX_SUBS && slot < 0; ++k) if (!g_subs[k].used) slot = k;
                    if (slot >= 0) {
                        if (subs[i].ttl == 0) {
                            g_subs[slot].used = 0;      /* StopSubscribe */
                        } else {
                            g_subs[slot].used = 1;
                            g_subs[slot].ip = ip;
                            g_subs[slot].port = pt;
                            g_subs[slot].expires = now + (time_t)subs[i].ttl;
                        }
                    }
                    pthread_mutex_unlock(&g_subs_lock);

                    struct in_addr ia; ia.s_addr = htonl(ip);
                    fprintf(stderr, "[diag] subscribe eventgroup %04x ttl %u -> events to %s:%u\n",
                            subs[i].eventgroup_id, subs[i].ttl, inet_ntoa(ia), pt);

                    if (subs[i].ttl != 0) {
                        const size_t alen = sd_build_subscribe_ack(buf, sizeof buf,
                                                                   session++, reboot, &subs[i]);
                        if (alen) sendto(sd_fd, buf, alen, 0,
                                         (struct sockaddr *)&from, fl);
                    }
                }
                if (want_offer) last_offer = 0;   /* answer a FindService now */
            }
        }

        if (r > 0 && FD_ISSET(tcp_fd, &rf)) {
            const int c = accept(tcp_fd, NULL, NULL);
            if (c >= 0) { serve_capture(c); close(c); }
        }

        /* Offer every 2 s, which is the cyclic_offer_delay the rest of this
         * board's SOME/IP configuration uses. */
        if (now - last_offer >= 2) {
            last_offer = now;
            const size_t n = sd_build_offer(buf, sizeof buf, session++, reboot,
                                            g_local_ip, DIAG_EVENT_PORT,
                                            DIAG_CAPTURE_PORT, 3);
            if (n) sendto(sd_fd, buf, n, 0, (struct sockaddr *)&sd_group, sizeof sd_group);
            if (session > 4) reboot = 0;
        }

        if (now - last_event >= 1) {
            last_event = now;
            diag_fault_event_t e;
            if (build_fault_event(&e)) {
                uint8_t msg[SOMEIP_HEADER_SIZE + DIAG_EVENT_PAYLOAD_SIZE];
                someip_header_t eh;
                eh.service_id = DIAG_SERVICE_ID; eh.method_id = DIAG_EVENT_ID;
                eh.length = 8 + DIAG_EVENT_PAYLOAD_SIZE;
                eh.client_id = 0; eh.session_id = session;
                eh.protocol_version = 1; eh.interface_version = DIAG_MAJOR_VERSION;
                eh.message_type = SOMEIP_MT_NOTIFICATION; eh.return_code = SOMEIP_RC_OK;
                someip_put_header(msg, &eh);
                diag_put_fault_event(msg + SOMEIP_HEADER_SIZE, &e);

                pthread_mutex_lock(&g_subs_lock);
                for (int k = 0; k < MAX_SUBS; ++k) {
                    if (!g_subs[k].used) continue;
                    if (g_subs[k].expires <= now) { g_subs[k].used = 0; continue; }
                    struct sockaddr_in d; memset(&d, 0, sizeof d);
                    d.sin_family = AF_INET;
                    d.sin_addr.s_addr = htonl(g_subs[k].ip);
                    d.sin_port = htons(g_subs[k].port);
                    sendto(ev_fd, msg, sizeof msg, 0, (struct sockaddr *)&d, sizeof d);
                }
                pthread_mutex_unlock(&g_subs_lock);
            }
        }
    }

    fprintf(stderr, "[diag] stopping\n");
    const size_t n = sd_build_offer(buf, sizeof buf, session++, 0,
                                    g_local_ip, DIAG_EVENT_PORT, DIAG_CAPTURE_PORT, 0);
    if (n) sendto(sd_fd, buf, n, 0, (struct sockaddr *)&sd_group, sizeof sd_group);
    close(sd_fd); close(ev_fd); close(tcp_fd);
    return 0;
}
