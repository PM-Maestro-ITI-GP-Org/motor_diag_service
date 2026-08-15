#ifndef SOMEIP_SD_H
#define SOMEIP_SD_H

#include <stdint.h>
#include <stddef.h>

/*
 * The service-provider half of SOME/IP-SD: enough to be discovered and
 * subscribed to, and nothing else. No FindService client side, no remote
 * subscription of our own -- this service offers and answers.
 *
 * SD messages are ordinary SOME/IP notifications with service 0xFFFF and
 * method 0x8100. Their payload is:
 *
 *     flags(1) reserved(3) entriesLen(4) entries... optionsLen(4) options...
 *
 * Entries are 16 bytes each, options are variable and referenced by index and
 * count from the entry that uses them.
 */

#define SD_SERVICE_ID        0xFFFFu
#define SD_METHOD_ID         0x8100u
#define SD_ENTRY_SIZE        16u

#define SD_ENTRY_FIND            0x00u
#define SD_ENTRY_OFFER           0x01u
#define SD_ENTRY_SUBSCRIBE       0x06u
#define SD_ENTRY_SUBSCRIBE_ACK   0x07u

/* Reboot flag in the SD flags byte. Set until our session id wraps, which is
 * how a client tells "this service restarted" from "this is the next offer". */
#define SD_FLAG_REBOOT       0x80u
#define SD_FLAG_UNICAST      0x40u

#define SD_OPTION_IPV4_ENDPOINT  0x04u
#define SD_L4_TCP                0x06u
#define SD_L4_UDP                0x11u

/* A parsed SubscribeEventgroup, and where to send its events. */
typedef struct {
    uint16_t service_id;
    uint16_t instance_id;
    uint16_t eventgroup_id;
    uint8_t  major_version;
    uint32_t ttl;            /* seconds; 0 means STOP subscribing */
    uint32_t endpoint_ipv4;  /* host order */
    uint16_t endpoint_port;
    uint8_t  endpoint_proto;
    uint8_t  counter;
    int      valid;
} sd_subscribe_t;

/* Build a complete SD message (SOME/IP header + payload) offering this service,
 * carrying a UDP endpoint option for events and a TCP one for the capture
 * method. ttl 0 makes it a StopOffer. Returns bytes written. */
size_t sd_build_offer(uint8_t *out, size_t cap,
                      uint16_t session_id, int reboot_flag,
                      uint32_t local_ipv4, uint16_t udp_port, uint16_t tcp_port,
                      uint32_t ttl);

/* Build a SubscribeEventgroupAck for a subscribe we accepted. */
size_t sd_build_subscribe_ack(uint8_t *out, size_t cap,
                              uint16_t session_id, int reboot_flag,
                              const sd_subscribe_t *sub);

/* Parse an inbound SD message. Fills `subs` with any SubscribeEventgroup
 * entries addressed to us and returns how many; sets *want_offer when a
 * FindService for us was seen. */
int sd_parse(const uint8_t *msg, size_t len,
             uint16_t our_service, uint16_t our_instance,
             sd_subscribe_t *subs, int max_subs,
             int *want_offer);

#endif
