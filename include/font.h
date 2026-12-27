#pragma once

#include <x86_64/efibind.h>
#include <bootinfo.h>
#include <global.h>

#define FONT_W 8
#define FONT_H 16

#include "console_glyphs.h"

_Static_assert(sizeof(font8x16_basic) == 95 * 16, "Font entry count mismatch!");

void ConsoleClear(void);
void ConsoleResetAnsi(void);
void ConsoleInit(const BootInfo *Info);
void DrawGlyph8x16(UINT32 col, UINT32 row, CHAR8 ch, UINT32 fg, UINT32 bg);
void ScrollUp(void);
void ConsoleWrite(const char *text, UINTN length);
void PutChar(CHAR8 ch);
void PrintFont(CHAR8 *Str);
void kprintf(const char * restrict format, ...);
void kvprintf(const char *format, __builtin_va_list args);
VOID ConsoleDrawVgaCell(UINT32 col, UINT32 row, UINT8 ch, UINT8 attr);
VOID ConsoleSetGraphicsSize(UINT32 width, UINT32 height);
VOID ConsoleDrawPixel(UINT32 x, UINT32 y, UINT32 rgb);
VOID ConsoleSetDosTextSize(UINT32 cols, UINT32 rows);
