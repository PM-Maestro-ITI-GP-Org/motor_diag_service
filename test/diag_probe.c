/*
 * A stand-in for the head unit: discover, subscribe, receive events, capture.
 * Speaks the same bytes libmotorguardsomeip.so does, using the service's own
 * wire code -- so a disagreement here is a disagreement with the contract,
 * not with a second implementation of it.
 */
#include "someip_wire.h"
#include "someip_sd.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <net/if.h>
#endif

static int fails;
#define CHECK(c,w) do { if (c) printf("OK   %s\n", w); else { printf("FAIL %s\n", w); ++fails; } } while (0)

int main(int argc, char **argv)
{
    /* Line-buffered: this runs over adb and ssh with stdout on a pipe, where
     * the default full buffering means a probe that blocks shows nothing at
     * all rather than showing where it stopped. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    const char *local = (argc > 1) ? argv[1] : "192.168.2.2";
    const uint32_t local_ip = ntohl(inet_addr(local));

    /* ---- join SD and wait for an OfferService --------------------------- */
    int sd = socket(AF_INET, SOCK_DGRAM, 0);
    int on = 1; setsockopt(sd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct sockaddr_in a; memset(&a,0,sizeof a);
    a.sin_family=AF_INET; a.sin_addr.s_addr=htonl(INADDR_ANY); a.sin_port=htons(DIAG_SD_PORT);
    if (bind(sd,(struct sockaddr*)&a,sizeof a)<0){perror("bind sd");return 1;}
    struct ip_mreq mr; mr.imr_multiaddr.s_addr=inet_addr(DIAG_SD_MULTICAST);
    mr.imr_interface.s_addr=htonl(local_ip);
    if (setsockopt(sd,IPPROTO_IP,IP_ADD_MEMBERSHIP,&mr,sizeof mr)<0) perror("join");

    /* our event socket: the port we advertise in the subscribe */
    int ev = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ea; memset(&ea,0,sizeof ea);
    ea.sin_family=AF_INET; ea.sin_addr.s_addr=htonl(INADDR_ANY); ea.sin_port=0;
    bind(ev,(struct sockaddr*)&ea,sizeof ea);
    socklen_t el=sizeof ea; getsockname(ev,(struct sockaddr*)&ea,&el);
    const uint16_t my_port = ntohs(ea.sin_port);
    printf("probe: local %s, event port %u\n", local, my_port);

    uint8_t buf[4096];
    struct sockaddr_in from; socklen_t fl;
    uint32_t peer_ip=0; uint16_t peer_udp=0, peer_tcp=0;

    for (int i=0;i<12 && !peer_udp;i++) {
        fd_set r; FD_ZERO(&r); FD_SET(sd,&r);
        struct timeval tv={1,0};
        if (select(sd+1,&r,NULL,NULL,&tv)<=0) continue;
        fl=sizeof from;
        ssize_t n=recvfrom(sd,buf,sizeof buf,0,(struct sockaddr*)&from,&fl);
        if (n<16) continue;
        someip_header_t h;
        if (someip_get_header(buf,(size_t)n,&h)!=0) continue;
        if (h.service_id!=SD_SERVICE_ID||h.method_id!=SD_METHOD_ID) continue;
        /* find an OfferService entry for 0x1241 and read its two options */
        const uint8_t *p=buf+16; uint32_t el2=be_get_u32(p+4);
        const uint8_t *ent=p+8; const uint8_t *ol=ent+el2;
        uint32_t opl=be_get_u32(ol); const uint8_t *opt=ol+4;
        for (uint32_t o=0;o+16<=el2;o+=16) {
            const uint8_t *e=ent+o;
            if (be_get_u8(e)!=SD_ENTRY_OFFER) continue;
            if (be_get_u16(e+4)!=DIAG_SERVICE_ID) continue;
            uint32_t oo=0;
            while (oo+4<=opl) {
                const uint8_t *oq=opt+oo; uint16_t ln=be_get_u16(oq);
                if (be_get_u8(oq+2)==SD_OPTION_IPV4_ENDPOINT && ln>=9) {
                    if (be_get_u8(oq+9)==SD_L4_UDP) { peer_ip=be_get_u32(oq+4); peer_udp=be_get_u16(oq+10); }
                    if (be_get_u8(oq+9)==SD_L4_TCP) { peer_tcp=be_get_u16(oq+10); }
                }
                oo += 3u+ln;
            }
        }
    }
    struct in_addr pa; pa.s_addr=htonl(peer_ip);
    CHECK(peer_udp!=0, "discovered an OfferService for 0x1241 on multicast");
    if (!peer_udp) { printf("\nFAILURES: %d\n", ++fails); return 1; }
    printf("     offer: %s udp/%u tcp/%u\n", inet_ntoa(pa), peer_udp, peer_tcp);
    CHECK(peer_udp==DIAG_EVENT_PORT && peer_tcp==DIAG_CAPTURE_PORT, "offer advertises 30502/30503");

    /* ---- subscribe ------------------------------------------------------ */
    size_t entries_len=16, options_len=12;
    size_t payload=4+4+entries_len+4+options_len;
    someip_header_t sh={SD_SERVICE_ID,SD_METHOD_ID,(uint32_t)(8+payload),0x1341,1,1,1,SOMEIP_MT_NOTIFICATION,0};
    someip_put_header(buf,&sh);
    uint8_t *p=buf+16; be_put_u32(p,0); be_put_u32(p+4,(uint32_t)entries_len);
    uint8_t *e=p+8;
    be_put_u8(e,SD_ENTRY_SUBSCRIBE); be_put_u8(e+1,0); be_put_u8(e+2,0); be_put_u8(e+3,1<<4);
    be_put_u16(e+4,DIAG_SERVICE_ID); be_put_u16(e+6,DIAG_INSTANCE_ID);
    be_put_u8(e+8,DIAG_MAJOR_VERSION);
    be_put_u8(e+9,0); be_put_u8(e+10,0); be_put_u8(e+11,16);
    be_put_u8(e+12,0); be_put_u8(e+13,0); be_put_u16(e+14,DIAG_EVENTGROUP_ID);
    uint8_t *ol2=e+entries_len; be_put_u32(ol2,(uint32_t)options_len);
    uint8_t *op=ol2+4;
    be_put_u16(op,0x0009); be_put_u8(op+2,SD_OPTION_IPV4_ENDPOINT); be_put_u8(op+3,0);
    be_put_u32(op+4,local_ip); be_put_u8(op+8,0); be_put_u8(op+9,SD_L4_UDP); be_put_u16(op+10,my_port);
    struct sockaddr_in to; memset(&to,0,sizeof to);
    to.sin_family=AF_INET; to.sin_addr.s_addr=htonl(peer_ip); to.sin_port=htons(DIAG_SD_PORT);
    sendto(sd,buf,16+payload,0,(struct sockaddr*)&to,sizeof to);
    printf("     sent SubscribeEventgroup 0x0001 ttl 16, events -> :%u\n", my_port);

    /* ---- ack + events --------------------------------------------------- */
    int acked=0, events=0; uint8_t last[16];
    time_t deadline=time(NULL)+8;
    while (time(NULL)<deadline && events<2) {
        fd_set r; FD_ZERO(&r); FD_SET(sd,&r); FD_SET(ev,&r);
        int mx=(sd>ev?sd:ev); struct timeval tv={1,0};
        if (select(mx+1,&r,NULL,NULL,&tv)<=0) continue;
        if (FD_ISSET(sd,&r)) {
            fl=sizeof from; ssize_t n=recvfrom(sd,buf,sizeof buf,0,(struct sockaddr*)&from,&fl);
            if (n>=16+8+16) {
                const uint8_t *ee=buf+16+8;
                if (be_get_u8(ee)==SD_ENTRY_SUBSCRIBE_ACK && be_get_u16(ee+4)==DIAG_SERVICE_ID) acked=1;
            }
        }
        if (FD_ISSET(ev,&r)) {
            ssize_t n=recv(ev,buf,sizeof buf,0);
            if (n==(ssize_t)(16+DIAG_EVENT_PAYLOAD_SIZE)) {
                someip_header_t h; someip_get_header(buf,(size_t)n,&h);
                if (h.service_id==DIAG_SERVICE_ID && h.method_id==DIAG_EVENT_ID &&
                    h.message_type==SOMEIP_MT_NOTIFICATION) {
                    memcpy(last,buf+16,16); events++;
                }
            }
        }
    }
    CHECK(acked, "SubscribeEventgroupAck received");
    CHECK(events>0, "1 Hz fault event received");
    if (events) {
        printf("     event: layout=%u faultType=%u severity=%u flags=0x%02x ts=%ums rulH=%.1f rulPct=%.1f\n",
               be_get_u8(last), be_get_u8(last+1), be_get_u8(last+2), be_get_u8(last+3),
               be_get_u32(last+4), (double)be_get_f32(last+8), (double)be_get_f32(last+12));
        CHECK(be_get_u8(last)==DIAG_LAYOUT_VERSION, "event layout version = 1");
        CHECK(be_get_u8(last+1)<=3, "faultType within 0..3");
        CHECK(be_get_u8(last+2)<=2, "severity within 0..2");
    }
    if (events>=2) CHECK(1, "events arrive repeatedly (1 Hz cadence)");

    /* ---- capture over TCP ----------------------------------------------- */
    int tc=socket(AF_INET,SOCK_STREAM,0);
#ifdef __ANDROID__
    /* Android has no ip rule for eth0, so an unmarked socket -- even with the
     * source pinned -- routes out the default network (wlan0) and the SYN never
     * reaches this wire. Binding the socket to the interface bypasses the route
     * lookup. The head unit's motor_link.cpp needs exactly this. */
    {
        const char *dev = getenv("DIAG_BIND_IFACE");
        if (dev && setsockopt(tc, SOL_SOCKET, SO_BINDTODEVICE, dev, strlen(dev)+1) < 0)
            perror("SO_BINDTODEVICE");
    }
#endif
    struct sockaddr_in ta; memset(&ta,0,sizeof ta);
    ta.sin_family=AF_INET; ta.sin_addr.s_addr=htonl(peer_ip); ta.sin_port=htons(peer_tcp);
    if (connect(tc,(struct sockaddr*)&ta,sizeof ta)==0) {
        CHECK(1,"capture: TCP connect to 30503");
        uint8_t req[16+5];
        someip_header_t rh={DIAG_SERVICE_ID,DIAG_CAPTURE_METHOD,8+5,0x1341,2,1,DIAG_MAJOR_VERSION,SOMEIP_MT_REQUEST,0};
        someip_put_header(req,&rh);
        be_put_u8(req+16,DIAG_LAYOUT_VERSION); be_put_f32(req+17,10.0f);
        send(tc,req,sizeof req,0);

        uint8_t rhb[16+DIAG_CAPTURE_HEADER_SIZE]; size_t got=0;
        while (got<sizeof rhb) { ssize_t k=recv(tc,rhb+got,sizeof rhb-got,0); if (k<=0) break; got+=(size_t)k; }
        if (got==sizeof rhb) {
            someip_header_t h; someip_get_header(rhb,got,&h);
            const uint8_t *cp=rhb+16;
            const uint8_t st=be_get_u8(cp+1); const uint16_t ch=be_get_u16(cp+2);
            const uint32_t sc=be_get_u32(cp+4); const float sr=be_get_f32(cp+8);
            printf("     capture: status=%u channels=%u samples=%u rate=%.0f payload=%u\n",
                   st,ch,sc,(double)sr,h.length-8);
            CHECK(h.message_type==SOMEIP_MT_RESPONSE,"capture: reply is a RESPONSE");
            CHECK(be_get_u8(cp)==DIAG_LAYOUT_VERSION,"capture: layout version 1");
            if (st==0) {
                CHECK(ch==12,"capture: 12 channels");
                CHECK(sr>19900.0f&&sr<20100.0f,"capture: ~20 kHz (within 0.5%)");
                const size_t expect=DIAG_CAPTURE_HEADER_SIZE+(size_t)ch*sc*4;
                CHECK(h.length-8==expect,"capture: payload = header + channels*samples*4");
                size_t body=expect-DIAG_CAPTURE_HEADER_SIZE, rd=0; int finite=1; size_t nz=0;
                uint8_t *bb=malloc(body);
                while (rd<body){ssize_t k=recv(tc,bb+rd,body-rd,0); if(k<=0)break; rd+=(size_t)k;}
                CHECK(rd==body,"capture: full body received");
                for (size_t i=0;i+4<=rd;i+=4){float f=be_get_f32(bb+i); if(f!=f||f>1e30f||f<-1e30f)finite=0; if(f!=0.0f)nz++;}
                CHECK(finite,"capture: no NaN or infinity (head unit rejects either)");
                printf("     capture: %zu of %zu samples non-zero\n", nz, rd/4);
                free(bb);
            } else {
                printf("     (status %u -- window still filling)\n", st);
            }
        } else CHECK(0,"capture: reply header truncated");
        close(tc);
    } else CHECK(0,"capture: TCP connect to 30503");

    printf(fails?"\nFAILURES: %d\n":"\nall passed (%d)\n", fails);
    return fails!=0;
}
