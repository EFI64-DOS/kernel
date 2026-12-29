// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#define PAGE_SIZE_4K 4096ull
#define PAGE_MASK_4K (PAGE_SIZE_4K - 1)
#define PAGE_ROUND(n) (((n) + PAGE_MASK_4K) & ~PAGE_MASK_4K)
#define VM_WRITE 2ull
#define VM_USER 4ull
#define VM_NX (1ull << 63)
// Slot 128 is outside the firmware and legacy identity maps.
#define USER_BASE (128ull << 39)
#define USER_END (USER_BASE + (1ull << 39))
