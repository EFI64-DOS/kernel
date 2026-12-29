// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stddef.h>
typedef struct UnixStream UnixStream;
typedef int (*UnixSink)(const void *,size_t);
UnixStream *UnixPair(const void *request,size_t length,UnixSink sink);
int UnixRead(UnixStream *,void *,size_t);
int UnixWrite(UnixStream *,const void *,size_t);
short UnixPoll(UnixStream *,short,short);
