#ifndef EFI64_DOS_KEYBOARD_H
#define EFI64_DOS_KEYBOARD_H

#include <efi/efi.h>
#include "efi64dos.h"

typedef struct KbdStream {
    KbdEvent queue[256];
    UINT8 head, tail;
    BOOLEAN delivered[256];
    BOOLEAN overflow, polled;
} KbdStream;

KbdStream *KbdSwitchStream(KbdStream *next);
void KbdSecret(int enabled);
void KbdBeginDesktop(void);
int KbdPollEvent(KbdEvent *event);

#define KBD_DATA_PORT   0x60
#define KBD_STATUS_PORT 0x64
#define KBD_CMD_PORT    0x64

UINT8 MousePoll(INT32 *dx, INT32 *dy);
VOID MouseDiscardPending(VOID);
int KbdWorkerId(void);
VOID KbdStartWorker(VOID);
VOID KbdTimerInterrupt(VOID);
VOID KbdInit(VOID);
VOID KbdReset(VOID);
int KbdTakeSignal(void);
CHAR8 KbdGetChar(VOID);
BOOLEAN KbdTryGetChar(CHAR8 *OutChar);
size_t ConsoleReadLine(char *buf, size_t maxLen);

int KbdReadable(void);
#endif //EFI64_DOS_KEYBOARD_H
