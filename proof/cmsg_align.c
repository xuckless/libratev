// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (C) 1991-2026 Free Software Foundation, Inc.
// Copied from the GNU C Library 2.43: the macro __CMSG_PADDING, from sysdeps/unix/sysv/linux/bits/socket.h.
// Changed for libratev in December 2026: laid out anew; the rest is libratev's.
// This file is under the GNU LGPL, version 2.1 or later, not libratev's own licence: proof/LICENSE-LGPL-2.1.

// The arithmetic WP is given about glibc's control messages (proof/include/sys/socket.h, axioms
// low_bits and cmsg_align): x & 7 == x % 8 and CMSG_ALIGN(x) == x + __CMSG_PADDING(x), for every x
// below 2^32, with this libc's CMSG_ALIGN. glibc before 2.35 has no __CMSG_PADDING: then the proof header's.
// make prove runs it.
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>

#ifndef __CMSG_PADDING
#define __CMSG_PADDING(len) ((sizeof(size_t) - ((len) & (sizeof(size_t) - 1))) & (sizeof(size_t) - 1))
#endif

int main(void) {
    for (uint64_t x = 0; x <= UINT32_MAX; x++)
        if ((x & 7) != x % 8 || CMSG_ALIGN((size_t)x) != (size_t)x + __CMSG_PADDING((size_t)x)) {
            printf("cmsg_align: fails at %llu\n", (unsigned long long)x);
            return 1;
        }
    puts("cmsg_align: holds below 2^32");
    return 0;
}
