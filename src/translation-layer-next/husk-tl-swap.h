/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HUSK_TL_SWAP_H
#define HUSK_TL_SWAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Userspace swap file backing for large anonymous/array allocations on iOS.
 * File-backed MAP_SHARED pages can be paged out by XNU under memory pressure
 * instead of staying pinned in Jetsam's dirty anonymous phys_footprint. */
bool tl_swap_enabled(void);
size_t tl_swap_threshold(void);
void *tl_swap_alloc(size_t len, int prot, void *hint, bool fixed);
bool tl_swap_free(void *addr, size_t len);
bool tl_swap_contains(const void *addr);
uint64_t tl_swap_used_bytes(void);

/* Lightweight ring-buffer of recent failed lookups/syscalls, dumped on exit. */
void tl_diag_record(const char *kind, const char *detail, int err);
void tl_diag_dump(const char *reason);

/* Short-lived trace window activated after AIR opens application.xml. */
void tl_air_trace_start(void);
void tl_air_trace_stop(void);
bool tl_air_trace_take(void);

#endif
