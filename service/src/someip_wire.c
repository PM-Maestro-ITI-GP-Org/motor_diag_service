#include "someip_wire.h"
#include <string.h>

void be_put_u8 (uint8_t *p, uint8_t v)  { p[0] = v; }
void be_put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
void be_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
void be_put_u64(uint8_t *p, uint64_t v)
{
    be_put_u32(p, (uint32_t)(v >> 32));
    be_put_u32(p + 4, (uint32_t)v);
}

/* memcpy through a uint32_t rather than casting the pointer: type-punning a
 * float* to uint32_t* is undefined and aarch64 compilers do miscompile it at
 * -O2. The bit pattern is what IEEE-754 on the wire means. */
void be_put_f32(uint8_t *p, float v)
{
    uint32_t bits;
    memcpy(&bits, &v, sizeof bits);
    be_put_u32(p, bits);
}

uint8_t  be_get_u8 (const uint8_t *p) { return p[0]; }
uint16_t be_get_u16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
uint32_t be_get_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
float be_get_f32(const uint8_t *p)
{
    const uint32_t bits = be_get_u32(p);
    float v;
    memcpy(&v, &bits, sizeof v);
    return v;
}

void someip_put_header(uint8_t *p, const someip_header_t *h)
{
    be_put_u16(p + 0,  h->service_id);
    be_put_u16(p + 2,  h->method_id);
    be_put_u32(p + 4,  h->length);
    be_put_u16(p + 8,  h->client_id);
    be_put_u16(p + 10, h->session_id);
    be_put_u8 (p + 12, h->protocol_version);
    be_put_u8 (p + 13, h->interface_version);
    be_put_u8 (p + 14, h->message_type);
    be_put_u8 (p + 15, h->return_code);
}

int someip_get_header(const uint8_t *p, size_t len, someip_header_t *h)
{
    if (len < SOMEIP_HEADER_SIZE) return -1;

    h->service_id        = be_get_u16(p + 0);
    h->method_id         = be_get_u16(p + 2);
    h->length            = be_get_u32(p + 4);
    h->client_id         = be_get_u16(p + 8);
    h->session_id        = be_get_u16(p + 10);
    h->protocol_version  = be_get_u8 (p + 12);
    h->interface_version = be_get_u8 (p + 13);
    h->message_type      = be_get_u8 (p + 14);
    h->return_code       = be_get_u8 (p + 15);

    /* length counts from request_id, so it can never be below the 8 bytes of
     * header that follow it. A message claiming less is malformed, and
     * trusting it would underflow the payload-size arithmetic everywhere else. */
    if (h->length < 8) return -1;
    return 0;
}

void diag_put_fault_event(uint8_t *p, const diag_fault_event_t *e)
{
    be_put_u8 (p + 0,  DIAG_LAYOUT_VERSION);
    be_put_u8 (p + 1,  e->fault_type);
    be_put_u8 (p + 2,  e->severity);
    be_put_u8 (p + 3,  e->flags);
    be_put_u32(p + 4,  e->timestamp_ms);
    be_put_f32(p + 8,  e->rul_hours);
    be_put_f32(p + 12, e->rul_percent);
}

void diag_put_capture_header(uint8_t *p,
                             uint8_t status,
                             uint16_t channel_count,
                             uint32_t sample_count,
                             float sample_rate_hz,
                             uint64_t captured_at_ms)
{
    be_put_u8 (p + 0,  DIAG_LAYOUT_VERSION);
    be_put_u8 (p + 1,  status);
    be_put_u16(p + 2,  channel_count);
    be_put_u32(p + 4,  sample_count);
    be_put_f32(p + 8,  sample_rate_hz);
    be_put_u64(p + 12, captured_at_ms);   /* packed at 12: the 20-byte form */
}
