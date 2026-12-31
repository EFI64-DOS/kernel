// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
/* One-shot SNTP. Replies are correlated with the request, not authenticated. */
#include "ntp.h"
#include "clock.h"
#include "ip_stack.h"
#include "lwip/udp.h"
#include "lwip/dns.h"
#include "desktop_preferences.h"
#include "fs.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SECOND 1000000000ULL
#define NTP_EPOCH 2208988800ULL

typedef struct {
    uint64_t sent, sample;
    uint8_t stamp[8];
} Query;

static uint16_t read16(const uint8_t *p) {
    return (p[0] << 8) | p[1];
}

static uint32_t read32(const uint8_t *p) {
    return ((uint32_t)read16(p) << 16) | read16(p + 2);
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = v >> 8;
    p[1] = v;
}

static void put32(uint8_t *p, uint32_t v) {
    put16(p, v >> 16);
    put16(p + 2, v);
}

static uint64_t nowNs(clockid_t id) {
    struct timespec ts;
    clock_gettime(id, &ts);
    return (uint64_t)ts.tv_sec * SECOND + ts.tv_nsec;
}

/* Unsigned subtraction maps the 2036 NTP rollover into Unix years 1970-2106. */
static uint64_t timestamp(const uint8_t *p) {
    uint32_t seconds = read32(p) - (uint32_t)NTP_EPOCH;
    return seconds * SECOND + ((read32(p + 4) * SECOND) >> 32);
}

static int parseReply(const Query *q, const uint8_t *ntp, uint64_t *sample) {
    unsigned version = (ntp[0] >> 3) & 7;
    if ((ntp[0] & 7) != 4 || (version != 3 && version != 4) ||
        (ntp[0] >> 6) == 3 || !ntp[1] || ntp[1] > 15 ||
        memcmp(ntp + 24, q->stamp, 8) ||
        !(read32(ntp + 32) | read32(ntp + 36)) ||
        !(read32(ntp + 40) | read32(ntp + 44))) return 0;

    uint64_t received = timestamp(ntp + 32), sent = timestamp(ntp + 40);
    uint64_t elapsed = nowNs(CLOCK_MONOTONIC) - q->sent;
    /* Reject implausible times before 2020 or from 2100 onward. */
    if (received < 1577836800ULL * SECOND || sent >= 4102444800ULL * SECOND ||
        sent < received || sent - received > elapsed) return 0;
    *sample = sent + (elapsed - (sent - received)) / 2;
    return 1;
}

/* The connected PCB filters the remote IP and port. lwIP handles framing,
 * routing, neighbor resolution, IP and UDP length and checksum checks. */
static void receive(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                    const ip_addr_t *addr, u16_t port) {
    (void)pcb;
    (void)addr;
    Query *q = arg;
    uint8_t reply[48];
    if (!q->sample && port == 123 && p->tot_len == sizeof(reply) &&
        pbuf_copy_partial(p, reply, sizeof(reply), 0) == sizeof(reply))
        parseReply(q, reply, &q->sample);
    pbuf_free(p);
}

static int unicast(uint32_t ip) {
    unsigned first = ip >> 24;
    return first && first != 127 && first < 224;
}

static int sendQuery(uint32_t server, Query *q, struct udp_pcb **out) {
    if (!unicast(server)) return -EINVAL;
    ip_addr_t addr; ip_addr_set_ip4_u32(&addr,lwip_htonl(server));
    struct udp_pcb *pcb = udp_new();
    if (!pcb) return -ENOMEM;
    int rc = -EIO;
    if (udp_connect(pcb, &addr, 123) != ERR_OK) goto done;
    udp_recv(pcb, receive, q);
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, 48, PBUF_RAM);
    if (!p) { rc = -ENOMEM; goto done; }
    uint8_t *request = p->payload;
    memset(request, 0, 48);
    request[0] = 0x23;
    q->sent = nowNs(CLOCK_MONOTONIC);
    uint64_t now = nowNs(CLOCK_REALTIME);
    put32(request + 40, now / SECOND + NTP_EPOCH);
    put32(request + 44, ((now % SECOND) << 32) / SECOND);
    memcpy(q->stamp, request + 40, 8);
    err_t result = udp_send(pcb, p);
    pbuf_free(p);
    if (result != ERR_OK) goto done;
    *out=pcb;
    return 0;
done:
    udp_remove(pcb);
    return rc;
}

// Keep DNS and UDP waits out of the GUI and the shared I/O worker. Late
// DNS callbacks must never complete a newer request after a link change.
static char configured[PREF_HOST_SIZE]=PREF_NTP_DEFAULT;
static int zoneMinutes;
static struct {
    char host[PREF_HOST_SIZE];
    unsigned ticket;
    int pending, result;
    uint64_t started;
    uint32_t address;
    struct udp_pcb *pcb;
    Query query;
} syncJob;

int ClockZoneMinutes(void) { return zoneMinutes; }

static void finishSync(int result) {
    if (syncJob.pcb) udp_remove(syncJob.pcb);
    syncJob.pcb=NULL;
    syncJob.pending=0;
    syncJob.result=result;
    if (!result) {
        ClockSetRealtime(syncJob.query.sample);
        FsSerialPrintf("NTP synchronized from %s\n",syncJob.host);
    } else {
        FsSerialPrintf("NTP failed for %s (%d), retaining current clock\n",syncJob.host,result);
    }
}

void NtpConfigure(const char *host,int minutes) {
    if (syncJob.pending && strcmp(syncJob.host,host)) finishSync(-ECANCELED);
    strcpy(configured,host);
    zoneMinutes=minutes;
}

static void resolvedHost(const char *name,const ip_addr_t *addr,void *id) {
    (void)name;
    if (!syncJob.pending || (uintptr_t)id!=syncJob.ticket) return;
    if (addr) syncJob.address=lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(addr)));
    if (!syncJob.address) syncJob.result=-EHOSTUNREACH;
}

static uint32_t online;
static int automatic=1;
void NtpAutomatic(int enabled) {
    automatic=enabled;
    if (!enabled && syncJob.pending) finishSync(-ECANCELED);
    if (enabled) online=0; // Let the network poller start or defer until online.
}
int NtpStart(const char *host) {
    if (!IpReady()) return -ENETDOWN;
    online=IpAddress(IpActive());
    if (syncJob.pending) {
        if (!strcmp(host,syncJob.host)) return syncJob.ticket;
        finishSync(-ECANCELED);
    }
    syncJob.ticket=syncJob.ticket%0x7fffffff+1;
    syncJob.pending=1;
    syncJob.result=-EINPROGRESS;
    syncJob.query=(Query){0};
    syncJob.started=nowNs(CLOCK_MONOTONIC);
    syncJob.address=0;
    strcpy(syncJob.host,host);
    ip_addr_t addr;
    err_t rc=dns_gethostbyname(syncJob.host,&addr,resolvedHost,(void *)(uintptr_t)syncJob.ticket);
    if (rc==ERR_OK) resolvedHost(host,&addr,(void *)(uintptr_t)syncJob.ticket);
    else if (rc!=ERR_INPROGRESS) finishSync(-EHOSTUNREACH);
    return syncJob.ticket;
}

int NtpStatus(unsigned ticket) {
    return ticket && ticket==syncJob.ticket ? syncJob.result : -ECANCELED;
}

void NtpPoll(void) {
    uint32_t address=IpReady()?IpAddress(IpActive()):0;
    if (address!=online) {
        if (syncJob.pending) finishSync(-ENETDOWN);
        online=address;
        if (address && automatic) NtpStart(configured);
    }
    if (!syncJob.pending) return;
    uint64_t now=nowNs(CLOCK_MONOTONIC);
    if (syncJob.result!=-EINPROGRESS) finishSync(syncJob.result);
    else if (syncJob.pcb) {
        if (syncJob.query.sample) finishSync(0);
        else if (now-syncJob.query.sent>=4*SECOND) finishSync(-ETIMEDOUT);
    } else if (syncJob.address) {
        int rc=sendQuery(syncJob.address,&syncJob.query,&syncJob.pcb);
        if (rc) finishSync(rc);
    } else if (now-syncJob.started>=12*SECOND) finishSync(-EHOSTUNREACH);
}

static int queryServer(uint32_t server,uint64_t *unix_ns) {
    Query q={0};
    struct udp_pcb *pcb;
    int rc=sendQuery(server,&q,&pcb);
    if (rc) return rc;
    rc = -ETIMEDOUT;
    while (nowNs(CLOCK_MONOTONIC) - q.sent < 4 * SECOND) {
        IpPoll();
        if (q.sample) {
            *unix_ns = q.sample;
            rc = 0;
            break;
        }
        usleep(1000);
    }
    udp_remove(pcb);
    return rc;
}

int NtpQuery(unsigned adapter, uint32_t local, uint32_t server, uint32_t gateway,
             uint64_t *unix_ns) {
    if (!unix_ns || !unicast(local) || !unicast(server) || server == local ||
        (gateway && (!unicast(gateway) || gateway == local))) return -EINVAL;
    int rc = IpStatic(adapter, local, gateway);
    return rc ? rc : queryServer(server, unix_ns);
}

int NtpQueryHost(unsigned adapter, const char *host, uint64_t *unix_ns) {
    if (!host || !*host || !unix_ns) return -EINVAL;
    int rc = IpAddress(adapter) ? 0 : IpDhcp(adapter);
    if (rc) return rc == -ETIMEDOUT ? -ENETUNREACH : rc;
    uint32_t server;
    if (IpResolve(host, &server)) return -EHOSTUNREACH;
    return queryServer(server, unix_ns);
}

static const char *skipSpaces(const char *p) {
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static int parseIp(const char **args, uint32_t *ip) {
    const char *p = skipSpaces(*args);
    uint32_t result = 0;
    for (unsigned i = 0; i < 4; i++) {
        unsigned value = 0, digits = 0;
        while (*p >= '0' && *p <= '9') {
            if (++digits > 3) return 0;
            value = value * 10 + (*p++ - '0');
        }
        if (!digits || value > 255 || (i < 3 && *p++ != '.')) return 0;
        result = (result << 8) | value;
    }
    if (*p && *p != ' ' && *p != '\t') return 0;
    *args = skipSpaces(p);
    *ip = result;
    return 1;
}

void NtpCommand(const char *args) {
    uint32_t server, local, gateway = 0;
    args = skipSpaces(args);
    if (*args) {
        char host[254];
        size_t len = strcspn(args, " \t");
        if (len >= sizeof(host)) {
            printf("NTP hostname too long\n");
            return;
        }
        memcpy(host, args, len);
        host[len] = 0;
        const char *rest = skipSpaces(args + len);
        uint64_t sample;
        int rc;
        if (*rest) {
            if (!parseIp(&args, &server) || !parseIp(&args, &local) ||
                (*args && !parseIp(&args, &gateway)) || *args) {
                printf("Usage: ntp HOST or ntp SERVER_IP LOCAL_IP [GATEWAY_IP]\n");
                return;
            }
            rc = NtpQuery(0, local, server, gateway, &sample);
        } else {
            rc = NtpQueryHost(0, host, &sample);
        }
        if (rc) {
            printf("NTP failed (%s), clock unchanged\n",
                   rc == -ENODEV ? "no NIC" : rc == -EINVAL ? "invalid address" :
                   rc == -ENETUNREACH ? "DHCP timeout" :
                   rc == -EHOSTUNREACH ? "DNS lookup failed" : rc == -ETIMEDOUT ?
                   "no valid server reply" : "network error");
            return;
        }
        ClockSetRealtime(sample);
    }
    time_t seconds = nowNs(CLOCK_REALTIME) / SECOND;
    struct tm utc;
    if (gmtime_r(&seconds, &utc))
        printf("%04d-%02d-%02d %02d:%02d:%02d UTC (%s)\n", utc.tm_year + 1900,
               utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec,
               ClockHasTimeSample() ? "manual or network time" : ClockReference() ? "RTC with system preferences" : "synthetic clock");
}
