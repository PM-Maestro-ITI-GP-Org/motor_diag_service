#include "someip_sd.h"
#include "someip_wire.h"
#include <string.h>

/* One IPv4 endpoint option on the wire: 12 bytes. The Length field is 9 --
 * it counts what follows Length and Type, not the whole option, which is the
 * detail that puts every subsequent option at the wrong offset if misread. */
#define SD_OPT_SIZE 12u

static void put_ipv4_option(uint8_t *p, uint32_t ipv4, uint8_t proto, uint16_t port)
{
    be_put_u16(p + 0, 0x0009);
    be_put_u8 (p + 2, SD_OPTION_IPV4_ENDPOINT);
    be_put_u8 (p + 3, 0x00);
    be_put_u32(p + 4, ipv4);
    be_put_u8 (p + 8, 0x00);
    be_put_u8 (p + 9, proto);
    be_put_u16(p + 10, port);
}

/* Entry types 0x00/0x01 (service entries) carry minorVersion in the last four
 * bytes; 0x06/0x07 (eventgroup entries) carry reserved+counter then the
 * eventgroup id there instead. Same 16 bytes, different tail. */
static void put_service_entry(uint8_t *p, uint8_t type,
                              uint8_t idx1, uint8_t n1,
                              uint16_t service, uint16_t instance,
                              uint8_t major, uint32_t ttl, uint32_t minor)
{
    be_put_u8 (p + 0, type);
    be_put_u8 (p + 1, idx1);
    be_put_u8 (p + 2, 0);
    be_put_u8 (p + 3, (uint8_t)((n1 & 0x0F) << 4));
    be_put_u16(p + 4, service);
    be_put_u16(p + 6, instance);
    be_put_u8 (p + 8, major);
    /* ttl is 24-bit, big-endian, immediately after major */
    be_put_u8 (p + 9,  (uint8_t)(ttl >> 16));
    be_put_u8 (p + 10, (uint8_t)(ttl >> 8));
    be_put_u8 (p + 11, (uint8_t)ttl);
    be_put_u32(p + 12, minor);
}

static void put_eventgroup_entry(uint8_t *p, uint8_t type,
                                 uint8_t idx1, uint8_t n1,
                                 uint16_t service, uint16_t instance,
                                 uint8_t major, uint32_t ttl,
                                 uint8_t counter, uint16_t eventgroup)
{
    be_put_u8 (p + 0, type);
    be_put_u8 (p + 1, idx1);
    be_put_u8 (p + 2, 0);
    be_put_u8 (p + 3, (uint8_t)((n1 & 0x0F) << 4));
    be_put_u16(p + 4, service);
    be_put_u16(p + 6, instance);
    be_put_u8 (p + 8, major);
    be_put_u8 (p + 9,  (uint8_t)(ttl >> 16));
    be_put_u8 (p + 10, (uint8_t)(ttl >> 8));
    be_put_u8 (p + 11, (uint8_t)ttl);
    be_put_u8 (p + 12, 0);
    be_put_u8 (p + 13, (uint8_t)(counter & 0x0F));
    be_put_u16(p + 14, eventgroup);
}

static size_t finish_sd(uint8_t *out, uint16_t session_id, int reboot_flag,
                        size_t entries_len, size_t options_len)
{
    /* payload = flags(1)+res(3) + entriesLen(4) + entries + optionsLen(4) + options */
    const size_t payload = 4 + 4 + entries_len + 4 + options_len;

    someip_header_t h;
    h.service_id        = SD_SERVICE_ID;
    h.method_id         = SD_METHOD_ID;
    h.length            = (uint32_t)(8 + payload);
    h.client_id         = 0x0000;
    h.session_id        = session_id;
    h.protocol_version  = 0x01;
    h.interface_version = 0x01;
    h.message_type      = SOMEIP_MT_NOTIFICATION;
    h.return_code       = SOMEIP_RC_OK;
    someip_put_header(out, &h);

    be_put_u8 (out + SOMEIP_HEADER_SIZE, (uint8_t)(reboot_flag ? SD_FLAG_REBOOT | SD_FLAG_UNICAST
                                                               : SD_FLAG_UNICAST));
    be_put_u8 (out + SOMEIP_HEADER_SIZE + 1, 0);
    be_put_u8 (out + SOMEIP_HEADER_SIZE + 2, 0);
    be_put_u8 (out + SOMEIP_HEADER_SIZE + 3, 0);
    be_put_u32(out + SOMEIP_HEADER_SIZE + 4, (uint32_t)entries_len);
    be_put_u32(out + SOMEIP_HEADER_SIZE + 8 + entries_len, (uint32_t)options_len);

    return SOMEIP_HEADER_SIZE + payload;
}

size_t sd_build_offer(uint8_t *out, size_t cap,
                      uint16_t session_id, int reboot_flag,
                      uint32_t local_ipv4, uint16_t udp_port, uint16_t tcp_port,
                      uint32_t ttl)
{
    const size_t need = SOMEIP_HEADER_SIZE + 4 + 4 + SD_ENTRY_SIZE + 4 + 2 * SD_OPT_SIZE;
    if (cap < need) return 0;

    uint8_t *entries = out + SOMEIP_HEADER_SIZE + 8;
    /* One entry referencing two options: index 0, count 2. The head unit needs
     * the UDP one for events; it warns "offer carried no UDP endpoint; events
     * have nowhere to go" if it is missing, so both are always sent. */
    put_service_entry(entries, SD_ENTRY_OFFER, 0, 2,
                      DIAG_SERVICE_ID, DIAG_INSTANCE_ID,
                      DIAG_MAJOR_VERSION, ttl, DIAG_MINOR_VERSION);

    uint8_t *options = entries + SD_ENTRY_SIZE + 4;
    put_ipv4_option(options,               local_ipv4, SD_L4_UDP, udp_port);
    put_ipv4_option(options + SD_OPT_SIZE, local_ipv4, SD_L4_TCP, tcp_port);

    return finish_sd(out, session_id, reboot_flag, SD_ENTRY_SIZE, 2 * SD_OPT_SIZE);
}

size_t sd_build_subscribe_ack(uint8_t *out, size_t cap,
                              uint16_t session_id, int reboot_flag,
                              const sd_subscribe_t *sub)
{
    const size_t need = SOMEIP_HEADER_SIZE + 4 + 4 + SD_ENTRY_SIZE + 4;
    if (cap < need || !sub) return 0;

    uint8_t *entries = out + SOMEIP_HEADER_SIZE + 8;
    /* An Ack carries no options: the client already told us where to send. */
    put_eventgroup_entry(entries, SD_ENTRY_SUBSCRIBE_ACK, 0, 0,
                         sub->service_id, sub->instance_id,
                         sub->major_version, sub->ttl,
                         sub->counter, sub->eventgroup_id);

    return finish_sd(out, session_id, reboot_flag, SD_ENTRY_SIZE, 0);
}

int sd_parse(const uint8_t *msg, size_t len,
             uint16_t our_service, uint16_t our_instance,
             sd_subscribe_t *subs, int max_subs,
             int *want_offer)
{
    if (want_offer) *want_offer = 0;

    someip_header_t h;
    if (someip_get_header(msg, len, &h) != 0) return 0;
    if (h.service_id != SD_SERVICE_ID || h.method_id != SD_METHOD_ID) return 0;

    /* Trust the header's length over the datagram's: a short read is a
     * truncated message and walking past it reads whatever was in the buffer. */
    size_t avail = SOMEIP_HEADER_SIZE + (size_t)h.length - 8;
    if (avail > len) return 0;

    const uint8_t *p = msg + SOMEIP_HEADER_SIZE;
    size_t remaining = avail - SOMEIP_HEADER_SIZE;
    if (remaining < 8) return 0;

    const uint32_t entries_len = be_get_u32(p + 4);
    if (8 + (size_t)entries_len + 4 > remaining) return 0;

    const uint8_t *entries = p + 8;
    const uint8_t *opts_len_at = entries + entries_len;
    const uint32_t options_len = be_get_u32(opts_len_at);
    const uint8_t *options = opts_len_at + 4;
    if ((size_t)(options - p) + options_len > remaining) return 0;

    int found = 0;

    for (uint32_t off = 0; off + SD_ENTRY_SIZE <= entries_len; off += SD_ENTRY_SIZE) {
        const uint8_t *e = entries + off;
        const uint8_t type = be_get_u8(e);
        const uint16_t service  = be_get_u16(e + 4);
        const uint16_t instance = be_get_u16(e + 6);

        if (service != our_service) continue;
        if (instance != our_instance && instance != 0xFFFFu) continue;

        if (type == SD_ENTRY_FIND) {
            if (want_offer) *want_offer = 1;
            continue;
        }
        if (type != SD_ENTRY_SUBSCRIBE || found >= max_subs) continue;

        const uint8_t idx1 = be_get_u8(e + 1);
        const uint8_t n1   = (uint8_t)(be_get_u8(e + 3) >> 4);

        sd_subscribe_t s;
        memset(&s, 0, sizeof s);
        s.service_id    = service;
        s.instance_id   = instance;
        s.major_version = be_get_u8(e + 8);
        s.ttl = ((uint32_t)be_get_u8(e + 9) << 16) |
                ((uint32_t)be_get_u8(e + 10) << 8) | be_get_u8(e + 11);
        s.counter       = (uint8_t)(be_get_u8(e + 13) & 0x0F);
        s.eventgroup_id = be_get_u16(e + 14);

        /* Walk this entry's options to find where events should go. Options
         * are a flat array indexed from the entry, so idx1 is a count of
         * options to skip, not a byte offset. */
        uint32_t o_off = 0;
        uint8_t  seen = 0;
        while (o_off + 4 <= options_len) {
            const uint8_t *o = options + o_off;
            const uint16_t olen = be_get_u16(o);
            const uint8_t  otype = be_get_u8(o + 2);
            const uint32_t whole = 3u + olen;   /* length + type + payload */

            if (o_off + whole > options_len) break;

            if (seen >= idx1 && seen < (uint8_t)(idx1 + n1) &&
                otype == SD_OPTION_IPV4_ENDPOINT && olen >= 9) {
                s.endpoint_ipv4  = be_get_u32(o + 4);
                s.endpoint_proto = be_get_u8(o + 9);
                s.endpoint_port  = be_get_u16(o + 10);
                if (s.endpoint_proto == SD_L4_UDP) s.valid = 1;
            }
            ++seen;
            o_off += whole;
        }

        subs[found++] = s;
    }

    return found;
}
