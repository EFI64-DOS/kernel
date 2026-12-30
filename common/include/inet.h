// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include "edos_syscall.h"
typedef struct Endpoint Endpoint;
void netClose(Endpoint *);
int netOpen(Endpoint *,OsInet *,Endpoint **);
int netIO(Endpoint *,OsInet *);
short netPoll(Endpoint *,short,short);
