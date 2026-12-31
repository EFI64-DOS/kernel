// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>

/* IPv4 addresses in host integer order (192.0.2.1 = 0xc0000201).
 * Set gateway to zero for a directly reachable server. Serial callers only.
 * Success returns a UTC sample in Unix nanoseconds, without setting the clock. */
int NtpQuery(unsigned adapter, uint32_t local, uint32_t server, uint32_t gateway,
             uint64_t *unix_ns);
/* Acquire or reuse DHCP, resolve a hostname or numeric IPv4 address, then query. */
int NtpQueryHost(unsigned adapter, const char *host, uint64_t *unix_ns);
void NtpCommand(const char *args);

// Cooperative network worker. Manual requests return a positive ticket.
void NtpPoll(void);
void NtpAutomatic(int enabled);
void NtpConfigure(const char *host, int minutes);
int NtpStart(const char *host);
int NtpStatus(unsigned ticket);
int ClockZoneMinutes(void);
