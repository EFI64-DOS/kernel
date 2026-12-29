// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Anonymous AF_UNIX stream pair with a synchronous kernel peer. The peer
// sends one request, shuts down its write half and drains replies inline.
#include "unix_stream.h"
#include "heap.h"
#undef const // EFI headers define const away.
#include <stdint.h>
#include <string.h>
#include <poll.h>
#include <errno.h>

typedef struct {
    uint8_t bytes[4096];
    size_t start,end;
    int shutdown;
} Queue;

struct UnixStream {
    Queue rx[2];
    UnixSink sink;
};

static int sendLocal(UnixStream *s,unsigned side,const void *data,size_t len) {
    Queue *q=&s->rx[1-side];
    if (q->shutdown) { errno=EPIPE; return -1; }
    if (q->start==q->end) q->start=q->end=0;
    if (len>sizeof q->bytes-q->end) len=sizeof q->bytes-q->end;
    if (!len) { errno=EAGAIN; return -1; }
    memcpy(q->bytes+q->end,data,len);
    q->end+=len;
    return (int)len;
}

UnixStream *UnixPair(const void *request,size_t length,UnixSink sink) {
    if (!length || length>sizeof ((Queue *)0)->bytes || !sink) { errno=EINVAL; return NULL; }
    UnixStream *s=HeapTryAlloc(sizeof *s);
    if (!s) { errno=ENOMEM; return NULL; }
    memset(s,0,sizeof *s);
    s->sink=sink;
    sendLocal(s,1,request,length);
    s->rx[0].shutdown=1;
    return s;
}

int UnixRead(UnixStream *s,void *buf,size_t len) {
    Queue *q=&s->rx[0];
    if (len>q->end-q->start) len=q->end-q->start;
    memcpy(buf,q->bytes+q->start,len);
    q->start+=len;
    return (int)len;
}

int UnixWrite(UnixStream *s,const void *buf,size_t len) {
    Queue *q=&s->rx[1];
    int n=sendLocal(s,0,buf,len);
    if (n<0) return n;
    if (!s->sink(q->bytes+q->start,q->end-q->start)) {
        q->shutdown=1;
        errno=EIO;
        return -1;
    }
    q->start=q->end;
    return n;
}

short UnixPoll(UnixStream *s,short in,short out) {
    return (s->rx[0].shutdown || s->rx[0].end>s->rx[0].start ? in : 0) |
           (s->rx[1].shutdown ? POLLERR : out);
}
