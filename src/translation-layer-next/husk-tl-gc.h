/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HUSK_TL_GC_H
#define HUSK_TL_GC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct jobj jobj;

void tl_gc_register(jobj *o, size_t approx_bytes);
void tl_gc_note_bytes(size_t bytes);
void tl_gc_maybe_collect(void);
void tl_gc_collect(void);
void tl_gc_stats(uint64_t *live_bytes, uint64_t *live_objs, uint64_t *max_bytes);
void tl_gc_register_tls_root(jobj **slot);

/* Implemented by JNI and DVM to emit exact internal roots before STW. */
typedef void (*tl_gc_root_fn)(jobj *o, void *ctx);
void tl_jni_gc_roots(tl_gc_root_fn emit, void *ctx);
void tl_dvm_gc_roots(tl_gc_root_fn emit, void *ctx);
void tl_dvm_natives_gc_roots(tl_gc_root_fn emit, void *ctx);

#endif
