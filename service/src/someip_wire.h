#ifndef SOMEIP_WIRE_H
#define SOMEIP_WIRE_H

#include <stdint.h>
#include <stddef.h>

/*
 * Raw SOME/IP framing, because the head unit speaks raw SOME/IP.
 *
 * There is no CommonAPI and no vsomeip on this path, and that is the head
 * unit's decision rather than ours: AOSP ships no Boost, so its client
 * (libmotorguardsomeip.so) is a self-contained implementation and its
 * motorservice/README.md states the consequence -- "the byte layouts below are
 * the contract". Nothing generates this from an IDL on either side, so the
 * numbers here are matched against that document and against the strings in
 * the shipped binary.
 *
 * Everything on the wire is BIG-endian, including the floats, per SOME/IP.
 */

/* ---- identity: motorservice/README.md, "Identity" ----------------------- */
#define DIAG_SERVICE_ID      0x1241u
#define DIAG_INSTANCE_ID     0x0001u
#define DIAG_MAJOR_VERSION   0x01u
#define DIAG_MINOR_VERSION   0x00000000u
#define DIAG_EVENTGROUP_ID   0x0001u
#define DIAG_EVENT_ID        0x8001u   /* method-id field of a notification */
#define DIAG_CAPTURE_METHOD  0x0002u

/* The head unit's compiled-in defaults. The SD port is the one number its
 * README singles out as most likely to be wrong on first contact: 30490 is the
 * SOME/IP standard, while the QNX vsomeip config elsewhere on this board uses
 * 30491. This service is not vsomeip and has no reason to inherit that, so it
 * uses the standard and matches the client with no property override. */
#define DIAG_SD_MULTICAST    "224.244.224.245"
#define DIAG_SD_PORT         30490u
#define DIAG_EVENT_PORT      30502u   /* our UDP source for events   */
#define DIAG_CAPTURE_PORT    30503u   /* our TCP listener for captures */

/* ---- SOME/IP message header (16 bytes) ---------------------------------- */
#define SOMEIP_HEADER_SIZE   16u

#define SOMEIP_MT_REQUEST       0x00u
#define SOMEIP_MT_NOTIFICATION  0x02u
#define SOMEIP_MT_RESPONSE      0x80u
#define SOMEIP_MT_ERROR         0x81u

#define SOMEIP_RC_OK            0x00u
#define SOMEIP_RC_NOT_READY     0x07u

typedef struct {
    uint16_t service_id;
    uint16_t method_id;      /* or event id, top bit set */
    uint32_t length;         /* bytes from request_id onward: payload + 8 */
    uint16_t client_id;
    uint16_t session_id;
    uint8_t  protocol_version;
    uint8_t  interface_version;
    uint8_t  message_type;
    uint8_t  return_code;
} someip_header_t;

/* Big-endian primitives. Written out rather than using htonl/htobe: this file
 * is also compiled by the host test, and the byte order of the wire is a
 * property of the protocol, not of whichever machine builds it. */
void     be_put_u8 (uint8_t *p, uint8_t v);
void     be_put_u16(uint8_t *p, uint16_t v);
void     be_put_u32(uint8_t *p, uint32_t v);
void     be_put_u64(uint8_t *p, uint64_t v);
void     be_put_f32(uint8_t *p, float v);
uint8_t  be_get_u8 (const uint8_t *p);
uint16_t be_get_u16(const uint8_t *p);
uint32_t be_get_u32(const uint8_t *p);
float    be_get_f32(const uint8_t *p);

void someip_put_header(uint8_t *p, const someip_header_t *h);
int  someip_get_header(const uint8_t *p, size_t len, someip_header_t *h);

/* ---- the 1 Hz fault event (docs/10 3.2) -- exactly 16 bytes -------------- */
#define DIAG_LAYOUT_VERSION      1u
#define DIAG_EVENT_PAYLOAD_SIZE  16u

#define DIAG_FLAG_RUL_VALID          0x01u
#define DIAG_FLAG_RUL_PERCENT_VALID  0x02u

typedef struct {
    uint8_t  fault_type;     /* 0 NORMAL, 1 ELECTRICAL, 2 MECHANICAL, 3 SENSOR */
    uint8_t  severity;       /* 0 none, 1 advisory, 2 urgent                   */
    uint8_t  flags;
    uint32_t timestamp_ms;   /* our monotonic clock */
    float    rul_hours;
    float    rul_percent;
} diag_fault_event_t;

void diag_put_fault_event(uint8_t *p, const diag_fault_event_t *e);

/* ---- the capture reply (docs/10 5.3) ------------------------------------ */
/* The head unit accepts a 20-byte packed header and a 24-byte aligned one,
 * arbitrating by total size. 20 is emitted: it is unambiguous arithmetic and
 * costs four bytes less per 9.6MB reply. */
#define DIAG_CAPTURE_HEADER_SIZE 20u
#define DIAG_CAPTURE_CHANNELS    12u

#define DIAG_CAP_OK                   0u
#define DIAG_CAP_BUSY                 1u
#define DIAG_CAP_ACQUISITION_FAILED   2u
#define DIAG_CAP_NOT_READY            3u
#define DIAG_CAP_UNSUPPORTED_DURATION 4u

void diag_put_capture_header(uint8_t *p,
                             uint8_t status,
                             uint16_t channel_count,
                             uint32_t sample_count,
                             float sample_rate_hz,
                             uint64_t captured_at_ms);

#endif
