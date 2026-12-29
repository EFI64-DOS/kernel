#include "proc.h"
#include <stdio.h>
#include <efi/efi.h>
#include <string.h>
#include "bootinfo.h"
#include "font.h"
#include "os_api.h"
#include "tty.h"
#include "vmm.h"

#define FONT_W 8
#define FONT_H 16

UINT32 *gFbBase   = NULL;
UINT32  gFbStride = 0;
static UINT32 gFbWidth = 0;
static UINT32 gFbHeight = 0;
static OsFramebuffer nativeScreen;
static OsTextScreen terminals[TTY_SLOTS-TTY_COUNT],*textScreen;

int WindowScreenRead(unsigned tty,void *out,unsigned sequence) {
    OsTextScreen *t=terminals+(tty-TTY_COUNT);
    if (sequence==t->sequence) return 0;
    memcpy(out,t,sizeof *t);
    return 1;
}

unsigned ConsoleDimensions(void) {
    return (gFbWidth<<16) | (gFbHeight&0xffff);
}

OsFramebuffer ConsoleFramebuffer(void) {
    OsFramebuffer result = nativeScreen;
    if (textScreen) return (OsFramebuffer){0};
    if (result.pixels) result.pixels = gFbBase;
    return result;
}
static UINT32 gDosTextCols = 80;
static UINT32 gDosTextRows = 25;
static UINT32 gDosTextScale = 65536;
static UINT32 gDosTextOriginX = 0;
static UINT32 gDosTextOriginY = 0;
static UINT32 pixelWidth = 640, pixelHeight = 480;
static UINT32 gDosPixelScale = 65536;
static UINT32 gDosPixelOriginX = 0;
static UINT32 gDosPixelOriginY = 0;
UINT32  gCols     = 0;
UINT32  gRows     = 0;
UINT32  gCursorX  = 0;
UINT32  gCursorY  = 0;
UINT32  gFgColor  = 0x00AAAAAA;
UINT32  gBgColor  = 0x00000000;

static void UpdateDosDisplayScale(void) {
    UINT64 sx = gFbWidth ? ((UINT64)gFbWidth << 16) / pixelWidth : 65536;
    UINT64 sy = gFbHeight ? ((UINT64)gFbHeight << 16) / pixelHeight : 65536;
    gDosPixelScale = (UINT32)(sx < sy ? sx : sy);

    UINT32 pixelW = (UINT32)(((UINT64)pixelWidth * gDosPixelScale) >> 16);
    UINT32 pixelH = (UINT32)(((UINT64)pixelHeight * gDosPixelScale) >> 16);
    gDosPixelOriginX = gFbWidth > pixelW ? (gFbWidth - pixelW) / 2 : 0;
    gDosPixelOriginY = gFbHeight > pixelH ? (gFbHeight - pixelH) / 2 : 0;

    if (!gDosTextCols || !gDosTextRows) return;
    sx = gFbWidth ? ((UINT64)gFbWidth << 16) / (gDosTextCols * FONT_W) : 65536;
    sy = gFbHeight ? ((UINT64)gFbHeight << 16) / (gDosTextRows * FONT_H) : 65536;
    gDosTextScale = (UINT32)(sx < sy ? sx : sy);
    if (gDosTextScale < 65536) gDosTextScale = 65536;
    UINT32 textW = (UINT32)(((UINT64)gDosTextCols * FONT_W * gDosTextScale) >> 16);
    UINT32 textH = (UINT32)(((UINT64)gDosTextRows * FONT_H * gDosTextScale) >> 16);
    gDosTextOriginX = gFbWidth > textW ? (gFbWidth - textW) / 2 : 0;
    gDosTextOriginY = gFbHeight > textH ? (gFbHeight - textH) / 2 : 0;
}

void ConsoleInit(const BootInfo *Info) {
    if (!Info || Info->Magic != BOOTINFO_MAGIC) return;

    gFbBase   = (UINT32 *)(UINTN)Info->Framebuffer.BaseAddress;
    gFbStride = Info->Framebuffer.PixelsPerScanLine;
    gFbWidth  = Info->Framebuffer.Width;
    gFbHeight = Info->Framebuffer.Height;
    const FramebufferInfo *fb = &Info->Framebuffer;
    nativeScreen = (OsFramebuffer){0};
    if (gFbBase && gFbWidth && gFbHeight && gFbStride >= gFbWidth &&
        fb->BufferSize / sizeof(UINT32) / gFbStride >= gFbHeight &&
        (fb->PixelFormat == PixelRedGreenBlueReserved8BitPerColor ||
         fb->PixelFormat == PixelBlueGreenRedReserved8BitPerColor)) {
        nativeScreen = (OsFramebuffer){gFbBase, gFbWidth, gFbHeight, gFbStride,
            fb->PixelFormat == PixelRedGreenBlueReserved8BitPerColor};
    }
    UpdateDosDisplayScale();
    gCols     = Info->Framebuffer.Width / FONT_W;
    gRows     = Info->Framebuffer.Height / FONT_H;
    ConsoleClear();
}

static const UINT8 *GetGlyphRows(CHAR8 ch, UINT8 boxRows[16]) {
    memset(boxRows, 0, 16);
    const UINT8 *glyph = NULL;

    if (ch >= 0xB0 && ch <= 0xDF) {
        BOOLEAN vSingle = (ch == 0xB3 || ch == 0xB4 || ch == 0xB9 || ch == 0xBA || ch == 0xBB ||
                           ch == 0xBC || ch == 0xBF || ch == 0xC0 || ch == 0xC1 || ch == 0xC2 ||
                           ch == 0xC3 || ch == 0xC5 || ch == 0xC8 || ch == 0xC9 || ch == 0xCA ||
                           ch == 0xCB || ch == 0xCC || ch == 0xCE || ch == 0xD9 || ch == 0xDA);
        BOOLEAN hSingle = (ch == 0xB4 || ch == 0xB9 || ch == 0xBB || ch == 0xBC || ch == 0xBF ||
                           ch == 0xC0 || ch == 0xC1 || ch == 0xC2 || ch == 0xC3 || ch == 0xC4 ||
                           ch == 0xC5 || ch == 0xC8 || ch == 0xC9 || ch == 0xCA || ch == 0xCB ||
                           ch == 0xCC || ch == 0xCD || ch == 0xCE || ch == 0xD9 || ch == 0xDA);

        if (ch == 0xDB) {
            for (int r = 0; r < 16; r++) boxRows[r] = 0xFF;
        } else if (ch >= 0xB0 && ch <= 0xB2) {
            UINT8 pat = (ch == 0xB0) ? 0x55 : (ch == 0xB1) ? 0xAA : 0xFF;
            for (int r = 0; r < 16; r++) boxRows[r] = (r & 1) ? pat : (UINT8)~pat;
        } else {
            BOOLEAN dbl = (ch == 0xBA || ch == 0xCD || ch == 0xC9 || ch == 0xBB || ch == 0xC8 || ch == 0xBC || ch == 0xCE);
            int yTop = (ch == 0xBF || ch == 0xDA || ch == 0xC2 || ch == 0xBB || ch == 0xC9 || ch == 0xCB) ? 7 : 0;
            int yBot = (ch == 0xC0 || ch == 0xD9 || ch == 0xC1 || ch == 0xC8 || ch == 0xBC || ch == 0xCA) ? 8 : 15;
            int xLft = (ch == 0xC0 || ch == 0xDA || ch == 0xC3 || ch == 0xC8 || ch == 0xC9 || ch == 0xCC) ? 3 : 0;
            int xRgt = (ch == 0xBF || ch == 0xD9 || ch == 0xB4 || ch == 0xBB || ch == 0xBC || ch == 0xB9) ? 4 : 7;

            if (vSingle) {
                for (int r = yTop; r <= yBot; r++) boxRows[r] |= dbl ? 0x28 : 0x10;
            }
            if (hSingle) {
                UINT8 mask = 0;
                for (int bit = xLft; bit <= xRgt; bit++) mask |= (UINT8)(0x80 >> bit);
                boxRows[7] |= mask;
                if (dbl) boxRows[9] |= mask;
            }
        }
        glyph = boxRows;
    } else {
        UINT8 idx = (ch >= 0x20 && ch <= 0x7E) ? (UINT8)(ch - 0x20) : (UINT8)('?' - 0x20);
        glyph = font8x16_basic[idx];
    }

    return glyph;
}

void DrawGlyph8x16(UINT32 col, UINT32 row, CHAR8 ch, UINT32 fg, UINT32 bg) {
    if (textScreen) {
        if (col<WT_COLS && row<WT_ROWS)
            textScreen->cells[row*WT_COLS+col]=(OsCell){fg,bg,(unsigned char)ch};
        return;
    }
    UINT8 boxRows[16];
    const UINT8 *glyph = GetGlyphRows(ch, boxRows);
    UINT32 px = col * FONT_W;
    UINT32 py = row * FONT_H;

    for (UINT32 y = 0; y < FONT_H; y++) {
        UINT8 bits = glyph[y];
        UINT32 *dst = gFbBase + (py + y) * gFbStride + px;
        for (UINT32 x = 0; x < FONT_W; x++) {
            dst[x] = (bits & (0x80u >> x)) ? fg : bg;
        }
    }
}


void ScrollUp(void) {
    if (textScreen) {
        OsCell *c=textScreen->cells;
        memmove(c,c+WT_COLS,(WT_ROWS-1)*WT_COLS*sizeof *c);
        for (unsigned i=(WT_ROWS-1)*WT_COLS;i<WT_ROWS*WT_COLS;i++)
            c[i]=(OsCell){gFgColor,gBgColor,' '};
        return;
    }
    UINT32 totalScanlines = gRows * FONT_H;

    for (UINT32 y = FONT_H; y < totalScanlines; y++) {
        UINT32 *dst = gFbBase + (y - FONT_H) * gFbStride;
        UINT32 *src = gFbBase + y * gFbStride;
        for (UINT32 x = 0; x < gCols * FONT_W; x++) {
            dst[x] = src[x];
        }
    }

    for (UINT32 y = totalScanlines - FONT_H; y < totalScanlines; y++) {
        UINT32 *dst = gFbBase + y * gFbStride;
        for (UINT32 x = 0; x < gCols * FONT_W; x++) {
            dst[x] = gBgColor;
        }
    }
}

// Standard 16-color CGA/EGA/VGA 32-bit XRGB palette
static const UINT32 kVgaPalette[16] = {
    0x00000000, // 0: Black
    0x000000AA, // 1: Blue
    0x0000AA00, // 2: Green
    0x0000AAAA, // 3: Cyan
    0x00AA0000, // 4: Red
    0x00AA00AA, // 5: Magenta
    0x00AA5500, // 6: Brown
    0x00AAAAAA, // 7: Light Gray
    0x00555555, // 8: Dark Gray
    0x005555FF, // 9: Light Blue
    0x0055FF55, // 10: Light Green
    0x0055FFFF, // 11: Light Cyan
    0x00FF5555, // 12: Light Red
    0x00FF55FF, // 13: Light Magenta
    0x00FFFF55, // 14: Yellow
    0x00FFFFFF  // 15: White
};

// Native text output can split a CSI sequence across several writes.
static struct {
    enum { TEXT, ESCAPE, CSI, DISCARD } state;
    UINT32 params[16], index, savedX, savedY;
    UINT8 fg, bg;
    BOOLEAN privateMode, bright, reverse, wrap, visible;
    // Keep the saved pixels with the terminal when switching virtual screens.
    BOOLEAN drawn;
    UINT32 under[2][FONT_W];
} ansi;

// User video mappings stay attached to a terminal's page-aligned buffer.
// Only the selected terminal is scanned out to the hardware framebuffer.
typedef struct {
    UINT32 *pixels;
    UINT32 x, y, fg, bg;
    __typeof__(ansi) parser;
} VirtualScreen;
static VirtualScreen screens[TTY_SLOTS];

void WindowScreenReset(unsigned tty) {
    OsTextScreen *t=terminals+(tty-TTY_COUNT);
    memset(t,0,sizeof *t);
    t->sequence=1;
    screens[tty]=(VirtualScreen){.fg=0xaaaaaa,.parser={.fg=7,.visible=TRUE}};
}

int ConsoleAllocate(unsigned tty) {
    if (!nativeScreen.pixels) return 0;
    VirtualScreen *s = screens + tty;
    if (s->pixels) return 1;
    size_t length = (size_t)gFbStride * gFbHeight * sizeof(UINT32);
    s->pixels = VmmAllocate(length);
    if (!s->pixels) return 0;
    s->fg = 0xaaaaaa;
    s->parser.fg = 7;
    s->parser.visible = TRUE;
    if (!tty) memcpy(s->pixels,gFbBase,length);
    return 1;
}

void ConsoleBind(unsigned tty) {
    VirtualScreen *old = screens + TtyCurrent();
    old->x = gCursorX; old->y = gCursorY;
    old->fg = gFgColor; old->bg = gBgColor;
    old->parser = ansi;
    if (textScreen) {
        textScreen->x=gCursorX;
        textScreen->y=gCursorY;
        textScreen->cursor=ansi.visible;
    }
    textScreen=tty>=TTY_COUNT ? terminals+(tty-TTY_COUNT) : NULL;
    gCols=textScreen ? WT_COLS : gFbWidth/FONT_W;
    gRows=textScreen ? WT_ROWS : gFbHeight/FONT_H;
    VirtualScreen *next = screens + tty;
    gFbBase = next->pixels;
    gCursorX = next->x; gCursorY = next->y;
    gFgColor = next->fg; gBgColor = next->bg;
    ansi = next->parser;
}

void ConsolePresent(unsigned tty) {
    UINT32 *src = screens[tty].pixels, *dst = nativeScreen.pixels;
    size_t count = (size_t)gFbStride*gFbHeight;
    __asm__ volatile("rep movsl" : "+S"(src), "+D"(dst), "+c"(count) : : "memory");
}

// Ring 3 draws into its existing terminal buffer. Only kernel-owned
// pointers and the physical GOP pitch participate in the final copy.
int ConsoleDamage(unsigned x,unsigned y,unsigned w,unsigned h) {
    if (x>=gFbWidth || y>=gFbHeight || w>gFbWidth-x || h>gFbHeight-y) return 0;
    if (TtyCurrent()!=TtyVisible()) return 1;
    for (unsigned row=y;row<y+h;row++) {
        size_t off=(size_t)row*gFbStride+x;
        UINT32 *src=gFbBase+off;
        volatile UINT32 *dst=nativeScreen.pixels+off;
        size_t count=w;
        __asm__ volatile("rep movsl" : "+S"(src), "+D"(dst), "+c"(count) : : "memory");
    }
    return 1;
}

// Visibility is the ANSI preference. A fresh buffer has no painted cursor
// to remove, and a graphics client can overwrite it between text writes.
static void PaintCursor(BOOLEAN show) {
    if (textScreen || !gFbBase || gCursorX>=gCols || gCursorY>=gRows) return;
    if (show==ansi.drawn || (show && !ansi.visible)) return;
    for (UINT32 y=0; y<2; ++y) {
        UINT32 *line=gFbBase+((gCursorY+1)*FONT_H-2+y)*gFbStride+gCursorX*FONT_W;
        for (UINT32 x=0; x<FONT_W; ++x) {
            if (show) {
                ansi.under[y][x]=line[x];
                line[x]^=0xffffff;
            } else if (line[x]==(ansi.under[y][x]^0xffffff)) {
                line[x]=ansi.under[y][x];
            }
        }
    }
    ansi.drawn=show;
}

void ConsoleResetAnsi(void) {
    PaintCursor(FALSE);
    memset(&ansi, 0, sizeof(ansi));
    ansi.fg = 7;
    ansi.visible = TRUE;
    gFgColor = 0xaaaaaa;
    gBgColor = 0;
    PaintCursor(TRUE);
}

void ConsoleClear(void) {
    PaintCursor(FALSE);
    if (textScreen) {
        memset(textScreen->cells,0,sizeof textScreen->cells);
        textScreen->sequence++;
    }
    if (gFbBase)
        memset(gFbBase, 0, (UINTN)gFbStride * gFbHeight * sizeof(*gFbBase));
    gCursorX = gCursorY = 0;
    ConsoleResetAnsi();
}

static UINT32 ConsoleColor(UINT8 index) {
    // ANSI orders red before blue. VGA uses the opposite order.
    static const UINT8 vga[] = {0, 4, 2, 6, 1, 5, 3, 7};
    UINT32 rgb = kVgaPalette[vga[index & 7] | (index & 8)];
    if (textScreen || !nativeScreen.redFirst) return rgb;
    return ((rgb & 255) << 16) | (rgb & 0xff00) | (rgb >> 16);
}

static void SetAttributes(void) {
    for (UINT32 i = 0; i <= ansi.index; ++i) {
        UINT32 p = ansi.params[i];
        if (!p) {
            ansi.fg = 7;
            ansi.bg = 0;
            ansi.bright = ansi.reverse = FALSE;
        } else if (p == 1 || p == 22) ansi.bright = p == 1;
        else if (p == 7 || p == 27) ansi.reverse = p == 7;
        else if (p >= 30 && p <= 37) ansi.fg = p - 30;
        else if (p >= 40 && p <= 47) ansi.bg = p - 40;
        else if (p >= 90 && p <= 97) ansi.fg = p - 90 + 8;
        else if (p >= 100 && p <= 107) ansi.bg = p - 100 + 8;
        else if (p == 39) ansi.fg = 7;
        else if (p == 49) ansi.bg = 0;
        else if (p == 38 || p == 48) {
            // Skip unsupported extended colors as a group.
            if (++i > ansi.index) break;
            if (ansi.params[i] == 5) ++i;
            else if (ansi.params[i] == 2) i += 3;
            else break;
        }
    }
    UINT32 fg = ConsoleColor(ansi.fg | (ansi.bright ? 8 : 0));
    UINT32 bg = ConsoleColor(ansi.bg);
    gFgColor = ansi.reverse ? bg : fg;
    gBgColor = ansi.reverse ? fg : bg;
}

static UINT32 ClampCell(UINT32 pos, UINT32 size) {
    return pos < size ? pos : size - 1;
}

static void EraseCells(UINT32 first, UINT32 end) {
    if (textScreen) {
        while (first<end && first<WT_COLS*WT_ROWS)
            textScreen->cells[first++]=(OsCell){gFgColor,gBgColor,' '};
        return;
    }
    while (first < end) {
        UINT32 col = first % gCols, row = first / gCols;
        UINT32 count = end - first;
        if (count > gCols - col) count = gCols - col;
        for (UINT32 y = 0; y < FONT_H; ++y) {
            UINT32 *dst = gFbBase + (row * FONT_H + y) * gFbStride + col * FONT_W;
            for (UINT32 x = 0; x < count * FONT_W; ++x) dst[x] = gBgColor;
        }
        first += count;
    }
}

static void DispatchCsi(CHAR8 op) {
    UINT32 p = ansi.params[0], n = p ? p : 1;
    if (ansi.privateMode) {
        if (p == 25 && (op == 'h' || op == 'l')) ansi.visible = op == 'h';
        return;
    }
    switch (op) {
    case 'm': SetAttributes(); return;
    case 's': ansi.savedX = gCursorX; ansi.savedY = gCursorY; return;
    case 'u': gCursorX = ansi.savedX; gCursorY = ansi.savedY; break;
    case 'H': case 'f':
        gCursorY = ClampCell(n - 1, gRows);
        gCursorX = ClampCell(ansi.params[1] ? ansi.params[1] - 1 : 0, gCols);
        break;
    case 'G': gCursorX = ClampCell(n - 1, gCols); break;
    case 'd': gCursorY = ClampCell(n - 1, gRows); break;
    case 'A': gCursorY = n > gCursorY ? 0 : gCursorY - n; break;
    case 'B': gCursorY = ClampCell(gCursorY + n, gRows); break;
    case 'C': gCursorX = ClampCell(gCursorX + n, gCols); break;
    case 'D': gCursorX = n > gCursorX ? 0 : gCursorX - n; break;
    case 'J': case 'K': {
        UINT32 first = op == 'K' ? gCursorY * gCols : 0;
        UINT32 end = op == 'K' ? first + gCols : gRows * gCols;
        UINT32 pos = gCursorY * gCols + gCursorX;
        if (p == 0) EraseCells(pos, end);
        if (p == 1) EraseCells(first, pos + 1);
        if (p == 2) EraseCells(first, end);
        break;
    }
    default: return;
    }
    ansi.wrap = FALSE;
}

static void NextLine(void) {
    gCursorX = 0;
    if (++gCursorY == gRows) {
        ScrollUp();
        --gCursorY;
    }
}

static void WriteGlyph(CHAR8 ch) {
    // Only the next printable character wraps a full line.
    if (ansi.wrap) NextLine();
    DrawGlyph8x16(gCursorX, gCursorY, ch, gFgColor, gBgColor);
    ansi.wrap = gCursorX == gCols - 1;
    if (!ansi.wrap) ++gCursorX;
}

static void ConsoleByte(CHAR8 ch) {
    if (ch == 27) {
        ansi.state = ESCAPE;
        return;
    }
    if (ch < 32) {
        ansi.state = TEXT;
        if (ch == '\r') gCursorX = 0;
        else if (ch == '\n') NextLine();
        else if (ch == '\b') {
            if (!ansi.wrap && !gCursorX) return;
            if (!ansi.wrap) --gCursorX;
            DrawGlyph8x16(gCursorX, gCursorY, ' ', gFgColor, gBgColor);
        } else if (ch == '\t') {
            UINT32 spaces = ansi.wrap ? 8 : 8 - (gCursorX & 7);
            while (spaces--) {
                WriteGlyph(' ');
                if (ansi.wrap) break;
            }
            return;
        } else return;
        ansi.wrap = FALSE;
        return;
    }
    if (ansi.state == ESCAPE) {
        ansi.state = TEXT;
        if (ch == '[') {
            ansi.state = CSI;
            ansi.index = 0;
            ansi.privateMode = FALSE;
            memset(ansi.params, 0, sizeof(ansi.params));
        }
        return;
    }
    if (ansi.state != TEXT) {
        if (ch >= 0x40 && ch <= 0x7e) {
            if (ansi.state == CSI) DispatchCsi(ch);
            ansi.state = TEXT;
        } else if (ansi.state == CSI) {
            UINT32 *p = &ansi.params[ansi.index];
            if (ch >= '0' && ch <= '9') {
                if (*p < 65536) *p = *p * 10 + ch - '0';
            } else if (ch == ';' && ansi.index + 1 < sizeof(ansi.params)/sizeof(*p)) {
                ++ansi.index;
            } else if (ch == '?' && !ansi.index && !*p) ansi.privateMode = TRUE;
            else ansi.state = DISCARD;
        }
        return;
    }
    WriteGlyph(ch);
}

void ConsoleWrite(const char *text, UINTN length) {
    if ((!textScreen && !gFbBase) || !gCols || !gRows) return;
    if (textScreen) textScreen->sequence++;
    PaintCursor(FALSE);
    for (UINTN i = 0; i < length; ++i) ConsoleByte((CHAR8)text[i]);
    PaintCursor(TRUE);
}

void PutChar(CHAR8 ch) {
    ConsoleWrite((const char *)&ch, 1);
}

void PrintFont(CHAR8 *Str) {
    if (!Str) return;
    while (*Str) {
        PutChar(*Str++);
    }
}
static void PrintUnsigned(UINT64 val, UINT32 base, BOOLEAN uppercase, INT32 width, CHAR8 padChar) {
    const CHAR8 *digits = uppercase ? (const CHAR8 *)"0123456789ABCDEF"
                                    : (const CHAR8 *)"0123456789abcdef";
    CHAR8 buf[32];
    INT32 i = 0;

    if (val == 0) {
        buf[i++] = '0';
    } else {
        while (val > 0) {
            buf[i++] = digits[val % base];
            val /= base;
        }
    }

    while (i < width) {
        buf[i++] = padChar;
    }

    while (i > 0) {
        PutChar(buf[--i]);
    }
}

static void PrintSigned(INT64 val, INT32 width, CHAR8 padChar) {
    UINT64 uval;
    if (val < 0) {
        PutChar('-');
        uval = (UINT64)(-(val + 1)) + 1ULL; // Safely handles INT64_MIN
        if (width > 0) width--;
    } else {
        uval = (UINT64)val;
    }
    PrintUnsigned(uval, 10, FALSE, width, padChar);
}

void kvprintf(const char * format, __builtin_va_list args) {
    if (!format) return;

    while (*format) {
        if (*format != '%') {
            if (*format == '\n') PutChar('\r'); // Keep CRLF happy for serial terminals
            PutChar(*format++);
            continue;
        }

        format++; // Skip '%'
        if (!*format) break;

        // Parse optional zero-padding and width (e.g., %08x, %016llx)
        CHAR8 padChar = ' ';
        if (*format == '0') {
            padChar = '0';
            format++;
        }

        INT32 width = 0;
        while (*format >= '0' && *format <= '9') {
            width = width * 10 + (*format - '0');
            format++;
        }

        // Parse optional length modifier ('l' or 'll')
        INT32 lengthMod = 0;
        while (*format == 'l') {
            lengthMod++;
            format++;
        }

        switch (*format) {
            case 'c': {
                CHAR8 c = (CHAR8)__builtin_va_arg(args, int);
                PutChar(c);
                break;
            }
            case 's': {
                const CHAR8 *s = __builtin_va_arg(args, const CHAR8 *);
                if (!s) s = (const CHAR8 *)"(null)";
                while (*s) {
                    if (*s == '\n') PutChar('\r');
                    PutChar(*s++);
                }
                break;
            }
            case 'd':
            case 'i': {
                // Note: On Windows x64 ABI, 'long' is 32-bit, 'long long' is 64-bit
                INT64 v = (lengthMod >= 2) ? __builtin_va_arg(args, INT64)
                                           : (INT64)__builtin_va_arg(args, INT32);
                PrintSigned(v, width, padChar);
                break;
            }
            case 'u': {
                UINT64 v = (lengthMod >= 2) ? __builtin_va_arg(args, UINT64)
                                            : (UINT64)__builtin_va_arg(args, UINT32);
                PrintUnsigned(v, 10, FALSE, width, padChar);
                break;
            }
            case 'x':
            case 'X': {
                BOOLEAN upper = (*format == 'X');
                UINT64 v = (lengthMod >= 2) ? __builtin_va_arg(args, UINT64)
                                            : (UINT64)__builtin_va_arg(args, UINT32);
                PrintUnsigned(v, 16, upper, width, padChar);
                break;
            }
            case 'p': {
                UINT64 ptr = (UINT64)(UINTN)__builtin_va_arg(args, void *);
                PutChar('0');
                PutChar('x');
                PrintUnsigned(ptr, 16, FALSE, 16, '0');
                break;
            }
            case '%': {
                PutChar('%');
                break;
            }
            default: {
                PutChar('%');
                PutChar(*format);
                break;
            }
        }
        format++;
    }
}

void kprintf(const char * restrict format, ...) {
    __builtin_va_list args;
    __builtin_va_start(args, format);
    char message[512];
    __builtin_va_list copy;
    __builtin_va_copy(copy,args);
    if (vsnprintf(message,sizeof message,format,copy)>0) KlogWrite(message);
    __builtin_va_end(copy);
    kvprintf(format, args);
    __builtin_va_end(args);
}

VOID ConsoleDrawVgaCell(UINT32 col, UINT32 row, UINT8 ch, UINT8 attr) {
    if (!gFbBase || !gDosTextCols || !gDosTextRows ||
        col >= gDosTextCols || row >= gDosTextRows) return;
    UINT32 fg = kVgaPalette[attr & 0x0F];
    UINT32 bg = kVgaPalette[(attr >> 4) & 0x0F];
    UINT32 scale = gDosTextScale;
    UINT8 boxRows[16];
    const UINT8 *glyph = GetGlyphRows((CHAR8)ch, boxRows);
    UINT32 sourceX = col * FONT_W;
    UINT32 sourceY = row * FONT_H;

    for (UINT32 y = 0; y < FONT_H; y++) {
        UINT32 top = gDosTextOriginY + (UINT32)(((UINT64)(sourceY + y) * scale) >> 16);
        UINT32 bottom = gDosTextOriginY + (UINT32)(((UINT64)(sourceY + y + 1) * scale + 0xFFFF) >> 16);
        if (bottom > gFbHeight) bottom = gFbHeight;
        for (UINT32 x = 0; x < FONT_W; x++) {
            UINT32 left = gDosTextOriginX + (UINT32)(((UINT64)(sourceX + x) * scale) >> 16);
            UINT32 right = gDosTextOriginX + (UINT32)(((UINT64)(sourceX + x + 1) * scale + 0xFFFF) >> 16);
            if (right > gFbWidth) right = gFbWidth;
            UINT32 color = (glyph[y] & (0x80u >> x)) ? fg : bg;
            for (UINT32 py = top; py < bottom; py++) {
                UINT32 *dst = gFbBase + py * gFbStride + left;
                for (UINT32 px = left; px < right; px++) *dst++ = color;
            }
        }
    }
}

VOID ConsoleSetGraphicsSize(UINT32 width, UINT32 height) {
    if (!width || !height) return;
    pixelWidth = width;
    pixelHeight = height;
    UpdateDosDisplayScale();
    if (gFbBase) memset(gFbBase, 0, (UINTN)gFbStride * gFbHeight * sizeof(*gFbBase));
}

VOID ConsoleDrawPixel(UINT32 x, UINT32 y, UINT32 rgb) {
    if (!gFbBase || !gFbStride || x >= pixelWidth || y >= pixelHeight) return;
    UINT32 scale = gDosPixelScale;
    UINT32 left = gDosPixelOriginX + (UINT32)(((UINT64)x * scale) >> 16);
    UINT32 right = gDosPixelOriginX + (UINT32)(((UINT64)(x + 1) * scale) >> 16);
    UINT32 top = gDosPixelOriginY + (UINT32)(((UINT64)y * scale) >> 16);
    UINT32 bottom = gDosPixelOriginY + (UINT32)(((UINT64)(y + 1) * scale) >> 16);
    if (right > gFbWidth) right = gFbWidth;
    if (bottom > gFbHeight) bottom = gFbHeight;
    UINT32 color = rgb & 0x00FFFFFF;
    for (UINT32 py = top; py < bottom; py++) {
        UINT32 *dst = gFbBase + py * gFbStride + left;
        for (UINT32 px = left; px < right; px++) *dst++ = color;
    }
}

VOID ConsoleSetDosTextSize(UINT32 cols, UINT32 rows) {
    // Remove text left outside the centered graphics viewport.
    if (!cols && !rows && gDosTextCols && gFbBase)
        memset(gFbBase, 0, (UINTN)gFbStride * gFbHeight * sizeof(*gFbBase));
    gDosTextCols = cols;
    gDosTextRows = rows;
    UpdateDosDisplayScale();
}
