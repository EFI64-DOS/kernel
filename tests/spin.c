// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Start with "spin &" and terminate with "kill %1".
int main(void) {
    for (;;) __asm__ volatile("pause");
}
