#include "user.h"
#include "tty.h"
#include <string.h>
#include "ip_stack.h"
#include <keyboard.h>
#include <signal.h>
#include <serial.h>
#include "font.h"
#include "thread.h"

static BOOLEAN mCapsLock  = FALSE;
static BOOLEAN mExtended  = FALSE;

static const CHAR8 mScanCodeSet1[128] = {
    0,  27, '1','2','3','4','5','6','7','8','9','0','-','=', '\b',
    '\t','q','w','e','r','t','y','u','i','o','p','[',']','\r', 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\',
    'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' '
};

static const CHAR8 mScanCodeSet1Shift[128] = {
    0,  27, '!','@','#','$','%','^','&','*','(',')','_','+', '\b',
    '\t','Q','W','E','R','T','Y','U','I','O','P','{','}','\r', 0,
    'A','S','D','F','G','H','J','K','L',':','"','~', 0, '|',
    'Z','X','C','V','B','N','M','<','>','?', 0, '*', 0, ' '
};

// Set 1 make codes. E0-prefixed keys occupy the upper half of the table.
// Unmapped E0 codes include Print Screen's synthetic Shift transitions.
static const UINT8 specialKeys[256] = {
    [0x1d] = KBD_LCTRL, [0x2a] = KBD_LSHIFT, [0x36] = KBD_RSHIFT,
    [0x37] = KBD_KP_MULTIPLY, [0x38] = KBD_LALT, [0x3a] = KBD_CAPS_LOCK,
    [0x45] = KBD_NUM_LOCK, [0x46] = KBD_SCROLL_LOCK,
    [0x47] = KBD_KP7, [0x48] = KBD_KP8, [0x49] = KBD_KP9,
    [0x4a] = KBD_KP_MINUS, [0x4b] = KBD_KP4, [0x4c] = KBD_KP5,
    [0x4d] = KBD_KP6, [0x4e] = KBD_KP_PLUS, [0x4f] = KBD_KP1,
    [0x50] = KBD_KP2, [0x51] = KBD_KP3, [0x52] = KBD_KP0, [0x53] = KBD_KP_DOT,
    [0x57] = KBD_F11, [0x58] = KBD_F12,
    [0x9c] = KBD_KP_ENTER, [0x9d] = KBD_RCTRL, [0xb5] = KBD_KP_DIVIDE,
    [0xb7] = KBD_PRINT_SCREEN, [0xb8] = KBD_RALT,
    [0xc7] = KBD_HOME, [0xc8] = KBD_UP, [0xc9] = KBD_PAGE_UP,
    [0xcb] = KBD_LEFT, [0xcd] = KBD_RIGHT, [0xcf] = KBD_END,
    [0xd0] = KBD_DOWN, [0xd1] = KBD_PAGE_DOWN,
    [0xd2] = KBD_INSERT, [0xd3] = KBD_DELETE
};

static KbdStream *streams[TTY_SLOTS];
#define activeStream streams[TtyVisible()]
static BOOLEAN held[256];
static int secret[TTY_SLOTS];
static UINT8 pauseIndex;

static void KeyTransition(UINT8 key, BOOLEAN down) {
    if (!key || held[key] == down) return; // suppress typematic repeats
    held[key] = down;
    KbdStream *stream = activeStream;
    if (secret[TtyVisible()] || !stream || stream->overflow) return;
    UINT8 next = stream->tail + 1;
    if (next == stream->head) {
        // Preserve the physical state even when the consumer falls behind.
        stream->overflow = TRUE;
        return;
    }
    stream->queue[stream->tail] = (KbdEvent){key, down};
    stream->tail = next;
}

static struct {
    CHAR8 chars[256];
    UINT8 head, tail;
    char lines[8][512];
    unsigned used;
} inputs[TTY_SLOTS];
#define gKeyQueue inputs[TtyVisible()].chars
#define gKeyHead inputs[TtyVisible()].head
#define gKeyTail inputs[TtyVisible()].tail

static void KbdQueuePush(CHAR8 c) {
    // The foreground desktop consumes raw events. Do not replay its
    // keystrokes into the line editor when it exits.
    if (UserPresents(TtyVisible())) return;
    UINT8 next = gKeyTail + 1;
    if (next != gKeyHead) {
        gKeyQueue[gKeyTail] = c;
        gKeyTail = next;
    }
}

static void KbdQueueStr(const char *s) {
    if (UserPresents(TtyVisible())) return;
    // Publish the entire escape sequence or drop it on overflow.
    UINT8 tail = gKeyTail;
    while (*s) {
        gKeyQueue[tail++] = (CHAR8)*s++;
        if (tail == gKeyHead) return;
    }
    gKeyTail = tail;
}

void WindowInputReset(unsigned tty) {
    memset(inputs+tty,0,sizeof inputs[tty]);
}

int WindowInput(unsigned tty,const char *bytes,unsigned size) {
    __typeof__(*inputs) *q=inputs+tty;
    if (size>(UINT8)(q->head-q->tail-1)) return 0;
    while (size--) q->chars[q->tail++]=*bytes++;
    return 1;
}

static BOOLEAN KbdQueuePop(CHAR8 *out) {
    __typeof__(*inputs) *q=inputs+TtyCurrent();
    if (q->head==q->tail) return FALSE;
    *out=q->chars[q->head++];
    return TRUE;
}

static CHAR8 KbdTranslateScanCode(UINT8 ScanCode) {
    // Pause has a six-byte make sequence and no separate break.
    static const UINT8 pause[] = {0xe1, 0x1d, 0x45, 0xe1, 0x9d, 0xc5};
    if (pauseIndex && ScanCode != pause[pauseIndex]) pauseIndex = 0;
    if (pauseIndex || ScanCode == 0xe1) {
        mExtended = FALSE;
        if (++pauseIndex == sizeof(pause)) {
            pauseIndex = 0;
            KeyTransition(KBD_PAUSE, TRUE);
            KeyTransition(KBD_PAUSE, FALSE);
        }
        return 0;
    }
    if (ScanCode == 0xE0) {
        mExtended = TRUE;
        return 0;
    }

    UINT8 code = (ScanCode & 0x7f) | (mExtended ? 0x80 : 0);
    UINT8 key = specialKeys[code];
    if (code >= 0x3b && code <= 0x44) key = KBD_F1 + code - 0x3b;
    if (!key && !mExtended) key = mScanCodeSet1[code];
    BOOLEAN down = !(ScanCode & 0x80);
    if (key == KBD_CAPS_LOCK && down && !held[key]) mCapsLock = !mCapsLock;
    if (down && key >= KBD_F1 && key <= KBD_F12 &&
        (held[KBD_LCTRL] || held[KBD_RCTRL]) && (held[KBD_LALT] || held[KBD_RALT]) &&
        TtyRequest(key-KBD_F1)) return 0;
    KeyTransition(key, down);

    if (mExtended) {
        mExtended = FALSE;
        // Ignore key releases (bit 7 set)
        if (ScanCode & 0x80) return 0;

        switch (ScanCode) {
            case 0x1C: return '\r';             // Keypad Enter
            case 0x35: return '/';              // Keypad '/'
            case 0x48: KbdQueueStr("\x1b[A");   break; // Up Arrow
            case 0x50: KbdQueueStr("\x1b[B");   break; // Down Arrow
            case 0x4D: KbdQueueStr("\x1b[C");   break; // Right Arrow
            case 0x4B: KbdQueueStr("\x1b[D");   break; // Left Arrow
            case 0x47: KbdQueueStr("\x1b[H");   break; // Home
            case 0x4F: KbdQueueStr("\x1b[F");   break; // End
            case 0x49: KbdQueueStr("\x1b[5~");  break; // Page Up
            case 0x51: KbdQueueStr("\x1b[6~");  break; // Page Down
            case 0x52: KbdQueueStr("\x1b[2~");  break; // Insert
            case 0x53: KbdQueueStr("\x1b[3~");  break; // Delete
            default:   break;
        }
        return 0;
    }

    // Ignore key releases (bit 7 set)
    if (ScanCode & 0x80) {
        return 0;
    }

    // Function keys F1..F10 (VT100 / xterm sequences understood by emu2's keyb.c)
    switch (ScanCode) {
        case 0x3B: KbdQueueStr("\x1bOP");   break; // F1
        case 0x3C: KbdQueueStr("\x1bOQ");   break; // F2
        case 0x3D: KbdQueueStr("\x1bOR");   break; // F3
        case 0x3E: KbdQueueStr("\x1bOS");   break; // F4
        case 0x3F: KbdQueueStr("\x1b[15~"); break; // F5
        case 0x40: KbdQueueStr("\x1b[17~"); break; // F6
        case 0x41: KbdQueueStr("\x1b[18~"); break; // F7
        case 0x42: KbdQueueStr("\x1b[19~"); break; // F8
        case 0x43: KbdQueueStr("\x1b[20~"); break; // F9
        case 0x44: KbdQueueStr("\x1b[21~"); break; // F10
        default:   break;
    }

    CHAR8 Ch = (held[KBD_LSHIFT] || held[KBD_RSHIFT]) ? mScanCodeSet1Shift[ScanCode] : mScanCodeSet1[ScanCode];

    // Console shortcuts use ASCII control codes. Raw key events stay unchanged.
    if ((held[KBD_LCTRL] || held[KBD_RCTRL]) &&
        ((Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z')))
        return Ch & 0x1f;

    if ((held[KBD_LCTRL] || held[KBD_RCTRL]) && Ch >= '[' && Ch <= '_')
        return Ch & 31;

    // Apply Caps Lock to alphabetic characters
    if (mCapsLock && Ch >= 'a' && Ch <= 'z') {
        Ch = (CHAR8)(Ch - ('a' - 'A'));
    } else if (mCapsLock && Ch >= 'A' && Ch <= 'Z') {
        Ch = (CHAR8)(Ch + ('a' - 'A'));
    }

    return Ch;
}

// The keyboard and PS/2 auxiliary device share the controller output FIFO.
static UINT8 mousePacket[3], mouseIndex, mouseButtons;
typedef struct {
    INT32 dx, dy;
    UINT8 buttons;
} MouseEvent;

// UINT8 indices wrap at the size of both rings. Only the worker produces
// events. Consumers mask interrupts briefly while copying them out.
static MouseEvent mouseQueue[256];
static UINT8 mouseHead, mouseTail;
static int inputWorker = -1;
static volatile BOOLEAN timerActive;

static UINT64 InputLock(void) {
    UINT64 flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static void InputUnlock(UINT64 flags) {
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
}

static BOOLEAN ControllerWrite(UINT16 port, UINT8 value) {
    for (UINTN i = 0; i < 10000; ++i) {
        if (!(inb(KBD_STATUS_PORT) & 2)) {
            outb(port, value);
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN MouseCommand(UINT8 command) {
    if (!ControllerWrite(KBD_CMD_PORT, 0xD4) ||
        !ControllerWrite(KBD_DATA_PORT, command)) return FALSE;
    for (UINTN i = 0; i < 10000; ++i) {
        UINT8 status = inb(KBD_STATUS_PORT);
        if ((status & 0x21) == 0x21) return inb(KBD_DATA_PORT) == 0xFA;
    }
    return FALSE;
}

static VOID MouseByte(UINT8 value) {
    if (!mouseIndex && !(value & 8)) return;
    mousePacket[mouseIndex++] = value;
    if (mouseIndex != 3) return;
    mouseIndex = 0;
    UINT8 flags = mousePacket[0];
    mouseButtons = flags & 3;
    INT32 dx = (flags & 0x40) ? 0 : (INT32)mousePacket[1] - ((flags & 16) ? 256 : 0);
    INT32 dy = (flags & 0x80) ? 0 : ((flags & 32) ? 256 : 0) - (INT32)mousePacket[2];

    // Combine motion only within the same button state. On overflow replace
    // the newest event so that a final button release is always delivered.
    UINT8 last = mouseTail - 1;
    MouseEvent *event = &mouseQueue[last];
    if (mouseHead != mouseTail && event->buttons == mouseButtons &&
        event->dx >= -32768 && event->dx <= 32767 &&
        event->dy >= -32768 && event->dy <= 32767) {
        event->dx += dx;
        event->dy += dy;
        return;
    }
    UINT8 next = mouseTail + 1;
    if (next != mouseHead) event = &mouseQueue[mouseTail++];
    *event = (MouseEvent){dx, dy, mouseButtons};
}

static void DrainInput(void) {
    // Bound IRQ time even if a controller continuously reports data.
    for (UINTN i = 0; i < 64; ++i) {
        UINT8 status = inb(KBD_STATUS_PORT);
        if (!(status & 1)) break;
        UINT8 data = inb(KBD_DATA_PORT);
        if (status & 0x20) MouseByte(data);
        else {
            CHAR8 ch = KbdTranslateScanCode(data);
            if (ch) KbdQueuePush(ch);
        }
    }
    for (UINTN i = 0; i < 16 && (inb(COM1 + 5) & 1); ++i) {
        CHAR8 ch = inb(COM1);
        if (ch == '\n') ch = '\r';
        if (ch == 0x7F) ch = '\b';
        KbdQueuePush(ch);
    }
}

VOID KbdTimerInterrupt(VOID) {
    if (inputWorker >= 0) {
        timerActive = TRUE;
        ThreadWakeInterruptWorker(inputWorker);
    }
    outb(0x20, 0x20); // master PIC EOI
}

int KbdWorkerId(void) { return inputWorker; }

VOID KbdStartWorker(VOID) {
    inputWorker = ThreadCreateInterruptWorker(DrainInput);
    if (inputWorker < 0) return;

    // Native PIC and PIT. Guest ports are emulated independently.
    outb(0x20, 0x11);
    outb(0xA0, 0x11);
    outb(0x21, 0x20);
    outb(0xA1, 0x28);
    outb(0x21, 4);
    outb(0xA1, 2);
    outb(0x21, 1);
    outb(0xA1, 1);
    outb(0xA1, 0xFF);
    outb(0x21, 0xFE); // IRQ0 only
    const UINT16 divisor = 1193182 / 250;
    outb(0x43, 0x34);
    outb(0x40, divisor & 255);
    outb(0x40, divisor >> 8);
    __asm__ volatile("sti" : : : "memory");
}

static UINT64 BeginRead(void) {
    UINT64 flags = InputLock();
    // Early boot, firmware without legacy IRQ routing, or exception console.
    if (!timerActive || !(flags & 0x200)) DrainInput();
    return flags;
}

// All stream changes happen with the input worker excluded. A child PE
// gets its own queue and the suspended caller is reconciled on return.
KbdStream *KbdSwitchStream(KbdStream *next) {
    UINT64 flags = BeginRead();
    KbdStream *previous = streams[TtyCurrent()];
    if (previous && previous->polled) inputs[TtyCurrent()].head = inputs[TtyCurrent()].tail;
    if (next && next->polled) next->overflow = TRUE;
    streams[TtyCurrent()] = next;
    InputUnlock(flags);
    return previous;
}

// Keep password keystrokes out of the separate game input queue.
void KbdSecret(int enabled) {
    UINT64 flags=InputLock();
    unsigned tty=TtyCurrent();
    secret[tty]=enabled;
    if (streams[tty]) streams[tty]->overflow=TRUE;
    InputUnlock(flags);
}

void KbdBeginDesktop(void) {
    UINT64 flags=InputLock();
    KbdStream *stream=streams[TtyCurrent()];
    if (stream) {
        memset(stream,0,sizeof *stream);
        // The Enter that started GUI may still be physically held.
        stream->delivered[KBD_ENTER]=held[KBD_ENTER];
        stream->overflow=TRUE;
    }
    InputUnlock(flags);
}

int KbdPollEvent(KbdEvent *event) {
    if (secret[TtyCurrent()]) return 0;
    if (TtyCurrent()!=TtyVisible() || !UserForeground()) return 0;
    UINT64 flags = BeginRead();
    KbdStream *stream = activeStream;
    int ready = 0;
    if (stream) {
        stream->polled = TRUE;
        if (stream->overflow) {
            // Rebuild only the changes required to match the current state.
            // Key zero is reserved, so all differences fit in 255 slots.
            stream->head = stream->tail = 0;
            for (unsigned k = 1; k < 256; ++k)
                if (stream->delivered[k] != held[k])
                    stream->queue[stream->tail++] = (KbdEvent){k, held[k]};
            stream->overflow = FALSE;
        }
        while (stream->head != stream->tail) {
            KbdEvent next = stream->queue[stream->head++];
            // Ignore the release of the Enter used to launch the program.
            if (stream->delivered[next.key] == next.pressed) continue;
            stream->delivered[next.key] = next.pressed;
            *event = next;
            ready = 1;
            break;
        }
    }
    InputUnlock(flags);
    return ready;
}

VOID MouseDiscardPending(VOID) {
    UINT64 flags = BeginRead();
    mouseHead = mouseTail;
    InputUnlock(flags);
}

UINT8 MousePoll(INT32 *dx, INT32 *dy) {
    UINT64 flags = BeginRead();
    MouseEvent event = {0, 0, mouseButtons};
    if (mouseHead != mouseTail) event = mouseQueue[mouseHead++];
    InputUnlock(flags);
    *dx = event.dx;
    *dy = event.dy;
    return event.buttons;
}

VOID KbdInit(VOID) {
    while (inb(KBD_STATUS_PORT) & 0x01) {
        (VOID)inb(KBD_DATA_PORT);
    }
    while (inb(KBD_STATUS_PORT) & 0x02) { }
    outb(KBD_CMD_PORT, 0xAE);
    if (ControllerWrite(KBD_CMD_PORT, 0xA8) && MouseCommand(0xF6))
        MouseCommand(0xF4);
}

VOID KbdReset(VOID) {
    UINT64 flags = InputLock();
    mouseIndex = mouseButtons = 0;
    mouseHead = mouseTail = 0;
    gKeyHead = gKeyTail = 0;
    for (unsigned i = 0; i < 256; ++i) held[i] = FALSE;
    if (activeStream) activeStream->overflow = TRUE;
    pauseIndex = 0;
    mCapsLock = FALSE;
    mExtended = FALSE;
    for (UINTN i = 0; i < 64 && (inb(KBD_STATUS_PORT) & 1); ++i)
        (VOID)inb(KBD_DATA_PORT);
    InputUnlock(flags);
}

BOOLEAN KbdTryGetChar(CHAR8 *OutChar) {
    if (!OutChar || (TtyCurrent()<TTY_COUNT && TtyCurrent()!=TtyVisible())) return FALSE;
    UINT64 flags = BeginRead();
    BOOLEAN available = KbdQueuePop(OutChar);
    InputUnlock(flags);
    return available;
}

int KbdTakeSignal(void) {
    if ((TtyCurrent()<TTY_COUNT && TtyCurrent()!=TtyVisible())) return 0;
    UINT64 flags = InputLock();
    int sig = 0;
    for (UINT8 i = inputs[TtyCurrent()].head; i != inputs[TtyCurrent()].tail; ++i) {
        CHAR8 c = inputs[TtyCurrent()].chars[i];
        sig = c == 3 ? SIGINT : c == 28 ? SIGQUIT : c == 26 ? SIGTSTP : 0;
        if (sig) {
            inputs[TtyCurrent()].head = i + 1;
            break;
        }
    }
    InputUnlock(flags);
    return sig;
}

CHAR8 KbdGetChar(VOID) {
    CHAR8 Ch;
    while (!KbdTryGetChar(&Ch)) {
        ThreadYield();
    }
    return Ch;
}

// The shell uses cooked input. Raw readers still receive the original ANSI
// sequences and control bytes. Keep history only for the initial shell.
#define history inputs[TtyCurrent()].lines
#define historyCount inputs[TtyCurrent()].used

static void moveLeft(size_t n) {
    while (n--) ConsoleWrite("\033[D",3);
}

size_t ConsoleReadLine(char *buf, size_t maxLen) {
    if (!buf || !maxLen) return 0;
    size_t len=0, pos=0;
    unsigned back=0;
    while (1) {
        CHAR8 c;
        while (1) {
            if ((!UserIsShell() || TtyCurrent()>=TTY_COUNT) && UserConsoleRead()) return SIZE_MAX-1;
            if (KbdTryGetChar(&c)) break;
            if (TtyCurrent()==TtyVisible()) IpPoll();
            ThreadYield();
        }
        if (c==27) {
            CHAR8 seq;
            if (!KbdTryGetChar(&seq) || (seq!='[' && seq!='O') || !KbdTryGetChar(&seq)) continue;
            if (seq>='0' && seq<='9') {
                CHAR8 end;
                do {
                    if (!KbdTryGetChar(&end)) break;
                } while (end>='0' && end<='9');
                if (seq!='3') continue;
                c=127;
            } else {
                switch (seq) {
                case 'A': c=16; break;
                case 'B': c=14; break;
                case 'C': c=6; break;
                case 'D': c=2; break;
                case 'H': c=1; break;
                case 'F': c=5; break;
                default: continue;
                }
            }
        }
        if (c==3 || c==28 || c==26) {
            ConsoleWrite("\033[K",3);
            PutChar('^'); PutChar(c+'@'); PutChar('\r'); PutChar('\n');
            return 0;
        }
        if (c==4 && !len) return SIZE_MAX;
        if (c=='\n' || c=='\r') {
            PutChar('\r'); PutChar('\n');
            if (UserIsShell() && len && len<sizeof history[0]) {
                char *slot=history[historyCount++ % 8];
                memcpy(slot,buf,len);
                slot[len]=0;
            }
            return len;
        }
        if (c==12) {
            ConsoleWrite("\033[2J\033[H",7);
            ConsoleWrite(buf,len);
            moveLeft(len-pos);
            continue;
        }
        if (c==1 || c==2) {
            size_t n=c==1 ? pos : !!pos;
            moveLeft(n); pos-=n;
            continue;
        }
        if (c==5 || c==6) {
            size_t n=c==5 ? len-pos : pos<len;
            ConsoleWrite(buf+pos,n); pos+=n;
            continue;
        }
        if (c==16 || c==14) {
            if (!UserIsShell()) continue;
            if (c==16 && back<8 && back<historyCount) back++;
            else if (c==14 && back) back--;
            else continue;
            moveLeft(pos);
            const char *saved=back ? history[(historyCount-back)%8] : "";
            len=strlen(saved);
            if (len>=maxLen) len=maxLen-1;
            memcpy(buf,saved,len);
            pos=0;
        } else if (c==21 || c==23 || c=='\b') {
            size_t start=pos;
            if (c==21) start=0;
            else if (c==23) {
                while (start && buf[start-1]==' ') start--;
                while (start && buf[start-1]!=' ') start--;
            } else if (start) start--;
            moveLeft(pos-start);
            memmove(buf+start,buf+pos,len-pos);
            len-=pos-start;
            pos=start;
        } else if (c==11) len=pos;
        else if (c==127 || c==4) {
            if (pos==len) continue;
            memmove(buf+pos,buf+pos+1,len-pos-1);
            len--;
        } else {
            if (c=='\t') c=' ';
            if (c<32 || len+1>=maxLen) continue;
            memmove(buf+pos+1,buf+pos,len-pos);
            buf[pos++]=c;
            len++;
            PutChar(c);
            if (pos==len) continue;
        }
        ConsoleWrite(buf+pos,len-pos);
        ConsoleWrite("\033[K",3);
        if (c==16 || c==14) pos=len;
        moveLeft(len-pos);
    }
}

int KbdReadable(void) {
    if (TtyCurrent()<TTY_COUNT && TtyCurrent()!=TtyVisible()) return 0;
    UINT64 flags=BeginRead();
    int ready=inputs[TtyCurrent()].head!=inputs[TtyCurrent()].tail;
    InputUnlock(flags);
    return ready;
}
