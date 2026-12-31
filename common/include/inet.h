// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include "edos_syscall.h"
// Keep the original EDOS IPv4 syscall wire layout unchanged.
typedef struct {
    union {
        OsInet v4;
        struct {
            uint64_t buffer;
            uint32_t length,address;
            uint16_t port,operation;
            int32_t value;
        };
    };
    unsigned family,scope;
    unsigned char ip6[16],name[108];
    unsigned nameLen;
} NetRequest;
typedef struct Endpoint Endpoint;
void netClose(Endpoint *);
int netOpen(Endpoint *,NetRequest *,Endpoint **);
int netIO(Endpoint *,NetRequest *);
short netPoll(Endpoint *,short,short);

// Split socket lifecycle for callers that bind before connect/listen.
int netSocket(int datagram,int family,Endpoint **out);
int netBind(Endpoint *,const NetRequest *);
int netListen(Endpoint *);
int netConnect(Endpoint *,const NetRequest *);
