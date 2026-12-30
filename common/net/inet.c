// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// NO_SYS lwIP callbacks run under the kernel's serialized network poll.
// Never retain pointers into userspace between calls.
#include "inet.h"
#include "ip_stack.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include <errno.h>
#include <poll.h>
#include <string.h>

enum { ENDPOINTS = 32, QUEUE = 8 };
typedef struct {
    struct pbuf *p;
    uint32_t address;
    uint16_t port, offset;
} Packet;
struct Endpoint {
    unsigned kind, connected, eof, shut;
    int error;
    struct tcp_pcb *tcp;
    struct udp_pcb *udp;
    unsigned head, count;
    union {
        Packet packets[QUEUE];
        Endpoint *accepted[QUEUE];
    };
};
static Endpoint endpoints[ENDPOINTS];

static Endpoint *reserve(unsigned kind) {
    for (unsigned i = 0; i < ENDPOINTS; i++)
        if (!endpoints[i].kind) {
            endpoints[i] = (Endpoint){.kind = kind};
            return endpoints + i;
        }
    return NULL;
}

static int status(err_t e) {
    switch (e) {
    case ERR_OK:
        return 0;
    case ERR_USE:
        return -EADDRINUSE;
    case ERR_MEM:
    case ERR_BUF:
        return -EAGAIN;
    case ERR_RTE:
        return -ENETUNREACH;
    case ERR_RST:
        return -ECONNRESET;
    case ERR_TIMEOUT:
        return -ETIMEDOUT;
    case ERR_CLSD:
    case ERR_CONN:
        return -ENOTCONN;
    default:
        return -EIO;
    }
}

static void failed(void *ctx, err_t e) {
    Endpoint *s = ctx;
    s->tcp = NULL;
    s->error = (!s->connected && e == ERR_RST) ? ECONNREFUSED : -status(e);
    s->eof = 1;
}
static err_t received(void *ctx, struct tcp_pcb *pcb, struct pbuf *p, err_t e) {
    Endpoint *s = ctx;
    if (!p) {
        s->eof = 1;
        return ERR_OK;
    }
    if (s->count == QUEUE)
        return ERR_MEM;
    s->packets[(s->head + s->count++) % QUEUE] = (Packet){.p = p};
    return ERR_OK;
}
static void datagram(void *ctx, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *ip, u16_t port) {
    Endpoint *s = ctx;
    if (s->count == QUEUE) {
        pbuf_free(p);
        return;
    }
    s->packets[(s->head + s->count++) % QUEUE] = (Packet){p, lwip_ntohl(ip->addr), port, 0};
}
static err_t connected(void *ctx, struct tcp_pcb *pcb, err_t e) {
    Endpoint *s = ctx;
    s->connected = 1;
    return ERR_OK;
}
static void attach(Endpoint *s, struct tcp_pcb *pcb) {
    s->tcp = pcb;
    tcp_arg(pcb, s);
    tcp_recv(pcb, received);
    tcp_err(pcb, failed);
}
static err_t accepted(void *ctx, struct tcp_pcb *pcb, err_t e) {
    Endpoint *s = ctx;
    if (!pcb || e)
        return e;
    Endpoint *child = s->count < QUEUE ? reserve(OS_TCP) : NULL;
    if (!child) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    attach(child, pcb);
    child->connected = 1;
    s->accepted[(s->head + s->count++) % QUEUE] = child;
    return ERR_OK;
}

void netClose(Endpoint *s) {
    if (s->udp)
        udp_remove(s->udp);
    if (s->tcp) {
        tcp_arg(s->tcp, NULL);
        if (s->kind == OS_LISTEN)
            tcp_accept(s->tcp, NULL);
        else {
            tcp_recv(s->tcp, NULL);
            tcp_err(s->tcp, NULL);
        }
        if (tcp_close(s->tcp) != ERR_OK)
            tcp_abort(s->tcp);
    }
    for (unsigned i = 0; i < s->count; i++) {
        unsigned j = (s->head + i) % QUEUE;
        if (s->kind == OS_LISTEN)
            netClose(s->accepted[j]);
        else
            pbuf_free(s->packets[j].p);
    }
    s->kind = 0;
}

int netOpen(Endpoint *listener, OsInet *r, Endpoint **out) {
    IpEnsure();
    IpPoll();
    if (r->operation == OS_ACCEPT) {
        if (!listener || listener->kind != OS_LISTEN)
            return -EINVAL;
        if (!listener->count)
            return -EAGAIN;
        *out = listener->accepted[listener->head];
        listener->head = (listener->head + 1) % QUEUE;
        listener->count--;
        return 0;
    }
    if (r->operation != OS_TCP && r->operation != OS_LISTEN && r->operation != OS_UDP)
        return -EINVAL;
    Endpoint *s = reserve(r->operation);
    if (!s)
        return -ENOBUFS;
    ip_addr_t ip = {lwip_htonl(r->address)};
    err_t e = ERR_MEM;
    if (s->kind == OS_UDP) {
        s->udp = udp_new();
        if (s->udp) {
            e = udp_bind(s->udp, &ip, r->port);
            if (!e)
                udp_recv(s->udp, datagram, s);
        }
    } else {
        struct tcp_pcb *pcb = tcp_new();
        if (pcb && s->kind == OS_LISTEN) {
            e = tcp_bind(pcb, &ip, r->port);
            if (!e) {
                s->tcp = tcp_listen(pcb);
                if (!s->tcp)
                    e = ERR_MEM;
                else {
                    tcp_arg(s->tcp, s);
                    tcp_accept(s->tcp, accepted);
                }
            }
            if (e)
                tcp_close(pcb);
        } else if (pcb) {
            attach(s, pcb);
            e = tcp_connect(pcb, &ip, r->port, connected);
        }
    }
    if (e) {
        netClose(s);
        return e == ERR_MEM ? -ENOBUFS : status(e);
    }
    *out = s;
    return 0;
}

short netPoll(Endpoint *s, short in, short out) {
    IpPoll();
    return (s->count || s->eof ? in : 0) | (s->error ? POLLERR : 0) |
           (s->udp || (s->tcp && s->connected && tcp_sndbuf(s->tcp)) ? out : 0);
}

int netIO(Endpoint *s, OsInet *r) {
    IpPoll();
    unsigned op = r->operation;
    if (op == OS_SOCKERR) {
        int e = s->error;
        s->error = 0;
        return e;
    }
    if (s->error && !s->count)
        return -s->error;
    struct udp_pcb *u = s->udp;
    struct tcp_pcb *t = s->tcp;
    void *buf = (void *)r->buffer;
    ip_addr_t ip = {lwip_htonl(r->address)};
    if (op == OS_PEEK || op == OS_RECV) {
        if (s->kind == OS_LISTEN)
            return -EINVAL;
        if (!s->count)
            return s->eof ? 0 : -EAGAIN;
        Packet *pkt = s->packets + s->head;
        unsigned n = r->length ? pbuf_copy_partial(pkt->p, buf, r->length, pkt->offset) : 0;
        r->address = pkt->address;
        r->port = pkt->port;
        if (op == OS_RECV) {
            pkt->offset += n;
            if (t)
                tcp_recved(t, n);
            if (u || pkt->offset == pkt->p->tot_len) {
                pbuf_free(pkt->p);
                s->head = (s->head + 1) % QUEUE;
                s->count--;
            }
        }
        return n;
    }
    if (!u && !t)
        return -ENOTCONN;
    if (op == OS_LOCAL || op == OS_PEER) {
        if (op == OS_PEER && !s->connected)
            return -ENOTCONN;
        if (op == OS_LOCAL) {
            r->address = lwip_ntohl(u ? u->local_ip.addr : t->local_ip.addr);
            r->port = u ? u->local_port : t->local_port;
        } else {
            r->address = lwip_ntohl(u ? u->remote_ip.addr : t->remote_ip.addr);
            r->port = u ? u->remote_port : t->remote_port;
        }
        return 0;
    }
    if (op == OS_TTL) {
        u8_t *ttl = u ? &u->ttl : &t->ttl;
        if (r->value > 255 || !r->value)
            return -EINVAL;
        if (r->value > 0)
            *ttl = r->value;
        return *ttl;
    }
    if (s->kind == OS_LISTEN)
        return -EINVAL;
    if (op == OS_CONNECT) {
        if (!u)
            return s->connected ? 0 : -EAGAIN;
        int rc = status(udp_connect(u, &ip, r->port));
        if (!rc)
            s->connected = 1;
        return rc;
    }
    if (op == OS_BROADCAST && u) {
        if (r->value == 1)
            ip_set_option(u, SOF_BROADCAST);
        if (!r->value)
            ip_reset_option(u, SOF_BROADCAST);
        return !!ip_get_option(u, SOF_BROADCAST);
    }
    if (op == OS_NODELAY && t) {
        if (r->value == 1)
            tcp_nagle_disable(t);
        if (!r->value)
            tcp_nagle_enable(t);
        return !!tcp_nagle_disabled(t);
    }
    if (op == OS_KEEPALIVE && t) {
        if (r->value == 1)
            ip_set_option(t, SOF_KEEPALIVE);
        if (!r->value)
            ip_reset_option(t, SOF_KEEPALIVE);
        return !!ip_get_option(t, SOF_KEEPALIVE);
    }
    if (op == OS_SHUTDOWN && t) {
        if (r->value < 1 || r->value > 3)
            return -EINVAL;
        if (r->value & 1)
            s->eof = 1;
        if (r->value & 2 && !s->shut) {
            int rc = status(tcp_shutdown(t, 0, 1));
            if (rc)
                return rc;
            s->shut = 1;
        }
        return 0;
    }
    if (op != OS_SEND && op != OS_SENDTO)
        return -EINVAL;
    if (u) {
        if (r->length > 65507)
            return -EMSGSIZE;
        if (op == OS_SEND && !s->connected)
            return -ENOTCONN;
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, r->length, PBUF_RAM);
        if (!p)
            return -ENOBUFS;
        err_t e = r->length ? pbuf_take(p, buf, r->length) : ERR_OK;
        if (!e)
            e = op == OS_SEND ? udp_send(u, p) : udp_sendto(u, p, &ip, r->port);
        pbuf_free(p);
        return e ? status(e) : (int)r->length;
    }
    if (!s->connected || s->shut)
        return -EPIPE;
    unsigned n = tcp_sndbuf(t);
    if (n > r->length)
        n = r->length;
    if (!n)
        return r->length ? -EAGAIN : 0;
    err_t e = tcp_write(t, buf, n, TCP_WRITE_FLAG_COPY);
    if (e)
        return status(e);
    tcp_output(t);
    return n;
}
