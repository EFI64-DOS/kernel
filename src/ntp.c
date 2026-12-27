// SPDX-License-Identifier: GPL-2.0-only
/* One-shot SNTP over untagged Ethernet. Owns the selected RX queue during
 * the exchange. The response is correlated with the request, not authenticated. */
#include "ntp.h"
#include "clock.h"
#include "net.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SECOND 1000000000ULL
#define NTP_EPOCH 2208988800ULL
#define UDP_SIZE (8 + 48)
#define IP_SIZE (20 + UDP_SIZE)

typedef struct {
    unsigned adapter;
    uint32_t local, server, hop;
    const uint8_t *mac;
    uint8_t peer[6];
    uint16_t port;
    uint64_t sent;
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

/* All supported headers and payloads have even length. */
static uint16_t checksum(const uint8_t *p, unsigned len, uint32_t sum) {
    for (unsigned i = 0; i < len; i += 2) sum += read16(p + i);
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static uint16_t udpChecksum(const uint8_t *ip) {
    uint32_t sum = 17 + UDP_SIZE;
    for (unsigned i = 12; i < 20; i += 2) sum += read16(ip + i);
    return checksum(ip + 20, UDP_SIZE, sum);
}

static int sendArp(const Query *q, const uint8_t *target) {
    uint8_t frame[42] = {0};
    if (target) {
        memcpy(frame, target, 6);
        memcpy(frame + 32, target, 6);
    } else {
        memset(frame, 0xff, 6);
    }
    memcpy(frame + 6, q->mac, 6);
    put16(frame + 12, 0x0806);
    put16(frame + 14, 1);
    put16(frame + 16, 0x0800);
    frame[18] = 6;
    frame[19] = 4;
    put16(frame + 20, target ? 2 : 1);
    memcpy(frame + 22, q->mac, 6);
    put32(frame + 28, q->local);
    put32(frame + 38, q->hop);
    return NetSend(q->adapter, frame, sizeof(frame));
}

static int handleArp(Query *q, const uint8_t *f) {
    if (read32(f + 14) != 0x00010800 || read16(f + 18) != 0x0604 ||
        read32(f + 28) != q->hop || read32(f + 38) != q->local ||
        (f[6] & 1) || memcmp(f + 6, f + 22, 6)) return 0;
    if (read16(f + 20) == 1) {
        sendArp(q, f + 6);
    } else if (read16(f + 20) == 2 && !memcmp(f, q->mac, 6) &&
               !memcmp(f + 32, q->mac, 6)) {
        memcpy(q->peer, f + 6, 6);
        return 1;
    }
    return 0;
}

static int sendRequest(Query *q) {
    uint8_t frame[14 + IP_SIZE] = {0};
    uint8_t *ip = frame + 14, *udp = ip + 20, *ntp = udp + 8;
    memcpy(frame, q->peer, 6);
    memcpy(frame + 6, q->mac, 6);
    put16(frame + 12, 0x0800);
    ip[0] = 0x45;
    put16(ip + 2, IP_SIZE);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = 17;
    put32(ip + 12, q->local);
    put32(ip + 16, q->server);
    put16(ip + 10, checksum(ip, 20, 0));

    q->sent = nowNs(CLOCK_MONOTONIC);
    q->port = 49152 + (q->sent & 0x3fff);
    put16(udp, q->port);
    put16(udp + 2, 123);
    put16(udp + 4, UDP_SIZE);
    ntp[0] = 0x23; /* v4 client */
    uint64_t now = nowNs(CLOCK_REALTIME);
    put32(ntp + 40, now / SECOND + NTP_EPOCH);
    put32(ntp + 44, ((now % SECOND) << 32) / SECOND);
    memcpy(q->stamp, ntp + 40, 8);
    uint16_t sum = udpChecksum(ip);
    put16(udp + 6, sum ? sum : 0xffff);
    return NetSend(q->adapter, frame, sizeof(frame));
}

/* Unsigned subtraction maps the 2036 NTP rollover into Unix years 1970-2106. */
static uint64_t timestamp(const uint8_t *p) {
    uint32_t seconds = read32(p) - (uint32_t)NTP_EPOCH;
    return seconds * SECOND + ((read32(p + 4) * SECOND) >> 32);
}

static int parseReply(const Query *q, const uint8_t *f, uint64_t *sample) {
    const uint8_t *ip = f + 14, *udp = ip + 20, *ntp = udp + 8;
    if (memcmp(f, q->mac, 6) || memcmp(f + 6, q->peer, 6) ||
        ip[0] != 0x45 || read16(ip + 2) != IP_SIZE || (read16(ip + 6) & 0xbfff) ||
        ip[9] != 17 || checksum(ip, 20, 0) ||
        read32(ip + 12) != q->server || read32(ip + 16) != q->local ||
        read16(udp) != 123 || read16(udp + 2) != q->port ||
        read16(udp + 4) != UDP_SIZE || (read16(udp + 6) && udpChecksum(ip)))
        return 0;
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

static int waitReply(Query *q, uint64_t *sample, uint64_t timeout) {
    uint8_t frame[NET_FRAME_MAX];
    uint64_t start = nowNs(CLOCK_MONOTONIC);
    while (nowNs(CLOCK_MONOTONIC) - start < timeout) {
        NetPoll();
        int len = NetReceive(q->adapter, frame, sizeof(frame));
        if (len < 0) return len;
        if (!len) {
            usleep(1000);
        } else if (len >= 42 && read16(frame + 12) == 0x0806) {
            if ((!sample || read16(frame + 20) == 1) && handleArp(q, frame)) return 0;
        } else if (sample && len >= 14 + IP_SIZE && read16(frame + 12) == 0x0800) {
            if (parseReply(q, frame, sample)) return 0;
        }
    }
    return -ETIMEDOUT;
}

static int unicast(uint32_t ip) {
    unsigned first = ip >> 24;
    return first && first != 127 && first < 224;
}

int NtpQuery(unsigned adapter, uint32_t local, uint32_t server, uint32_t gateway,
             uint64_t *unix_ns) {
    if (!unix_ns || !unicast(local) || !unicast(server) || server == local ||
        (gateway && (!unicast(gateway) || gateway == local))) return -EINVAL;
    if (adapter >= NetInit()) return -ENODEV;
    Query q = { .adapter = adapter, .local = local, .server = server,
                .hop = gateway ? gateway : server, .mac = NetGetInfo(adapter)->mac };
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        NetPoll();
        int rc = sendArp(&q, NULL);
        if (rc) return rc;
        rc = waitReply(&q, NULL, SECOND);
        if (rc == -ETIMEDOUT) continue;
        if (rc) return rc;
        rc = sendRequest(&q);
        if (rc) return rc;
        return waitReply(&q, unix_ns, 3 * SECOND);
    }
    return -EHOSTUNREACH;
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
        if (!parseIp(&args, &server) || !parseIp(&args, &local) ||
            (*args && !parseIp(&args, &gateway)) || *args) {
            printf("Usage: ntp SERVER_IP LOCAL_IP [GATEWAY_IP]\n");
            return;
        }
        uint64_t sample;
        int rc = NtpQuery(0, local, server, gateway, &sample);
        if (rc) {
            printf("NTP failed (%s), clock unchanged\n",
                   rc == -ENODEV ? "no NIC" : rc == -EINVAL ? "invalid address" :
                   rc == -EHOSTUNREACH ? "ARP timeout" : rc == -ETIMEDOUT ?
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
               ClockHasTimeSample() ? "NTP, unauthenticated" : "synthetic clock");
}
