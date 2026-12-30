/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _DARWIN_C_SOURCE
#include "husk-tl-gc.h"
#include "husk-tl-jni.h"
#include "husk-tl-swap.h"

#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *tl_dvm;
void tl_log_line(const char *fmt, ...);

#define GC_TOMBSTONE ((jobj *)(uintptr_t)1)
#define GC_MAX_TLS_ROOTS 512

static pthread_mutex_t g_gc_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_gc_in_progress;
static int g_gc_enabled = -1;

static jobj **g_slots;
static uint8_t *g_marks;
static uint32_t *g_sizes;
static size_t g_cap;
static size_t g_count;
static size_t g_tombs;

static uint64_t g_live_bytes;
static uint64_t g_alloc_since_gc;
static uint64_t g_threshold = 24ull << 20;
static uint64_t g_max_bytes = 512ull << 20;

static jobj **g_tls_roots[GC_MAX_TLS_ROOTS];
static int g_ntls_roots;

static inline size_t ptr_hash(uintptr_t p)
{
    uint64_t x = (uint64_t)p >> 3;
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return (size_t)x;
}

static bool gc_is_enabled(void)
{
    if (g_gc_enabled < 0) {
        const char *e = getenv("TL_GC");
        g_gc_enabled = (e && !strcmp(e, "0")) ? 0 : 1;
    }
    return g_gc_enabled != 0;
}

static void gc_rehash(size_t new_cap)
{
    jobj **ns = calloc(new_cap, sizeof(*ns));
    uint8_t *nm = calloc(new_cap, sizeof(*nm));
    uint32_t *nz = calloc(new_cap, sizeof(*nz));
    if (!ns || !nm || !nz) { free(ns); free(nm); free(nz); return; }

    size_t mask = new_cap - 1;
    size_t nc = 0;
    for (size_t i = 0; i < g_cap; i++) {
        jobj *o = g_slots[i];
        if (!o || o == GC_TOMBSTONE) continue;
        size_t k = ptr_hash((uintptr_t)o) & mask;
        while (ns[k]) k = (k + 1) & mask;
        ns[k] = o;
        nz[k] = g_sizes[i];
        nc++;
    }
    free(g_slots); free(g_marks); free(g_sizes);
    g_slots = ns; g_marks = nm; g_sizes = nz;
    g_cap = new_cap; g_count = nc; g_tombs = 0;
}

void tl_gc_register_tls_root(jobj **slot)
{
    if (!slot) return;
    pthread_mutex_lock(&g_gc_lock);
    for (int i = 0; i < g_ntls_roots; i++) {
        if (g_tls_roots[i] == slot) { pthread_mutex_unlock(&g_gc_lock); return; }
    }
    if (g_ntls_roots < GC_MAX_TLS_ROOTS) g_tls_roots[g_ntls_roots++] = slot;
    pthread_mutex_unlock(&g_gc_lock);
}

void tl_gc_register(jobj *o, size_t approx_bytes)
{
    if (!o || o->kind == TL_K_CLASS) return;
    pthread_mutex_lock(&g_gc_lock);
    if (g_cap == 0) gc_rehash(4096);
    else if ((g_count + g_tombs) * 10 >= g_cap * 7) {
        size_t next = (g_count * 2 >= g_cap) ? g_cap * 2 : g_cap;
        gc_rehash(next);
    }
    if (g_cap > 0) {
        size_t mask = g_cap - 1;
        size_t k = ptr_hash((uintptr_t)o) & mask;
        size_t first_tomb = (size_t)-1;
        for (;;) {
            jobj *cur = g_slots[k];
            if (!cur) {
                size_t idx = (first_tomb != (size_t)-1) ? first_tomb : k;
                if (g_slots[idx] == GC_TOMBSTONE) g_tombs--;
                g_slots[idx] = o;
                g_marks[idx] = 0;
                g_sizes[idx] = (uint32_t)(approx_bytes > UINT32_MAX ? UINT32_MAX : approx_bytes);
                g_count++;
                break;
            }
            if (cur == GC_TOMBSTONE && first_tomb == (size_t)-1) first_tomb = k;
            else if (cur == o) break;
            k = (k + 1) & mask;
        }
    }
    g_live_bytes += approx_bytes;
    g_alloc_since_gc += approx_bytes;
    pthread_mutex_unlock(&g_gc_lock);
}

void tl_gc_note_bytes(size_t bytes)
{
    if (!bytes) return;
    pthread_mutex_lock(&g_gc_lock);
    g_live_bytes += bytes;
    g_alloc_since_gc += bytes;
    pthread_mutex_unlock(&g_gc_lock);
}

void tl_gc_maybe_collect(void)
{
    if (!tl_dvm || !gc_is_enabled()) return;
    bool need = false;
    pthread_mutex_lock(&g_gc_lock);
    if (!g_gc_in_progress && g_alloc_since_gc >= g_threshold && g_count > 1024) need = true;
    pthread_mutex_unlock(&g_gc_lock);
    if (need) tl_gc_collect();
}

/* Lookup index in g_slots while g_gc_lock is held. */
static ssize_t gc_find_locked(const void *p)
{
    uintptr_t u = (uintptr_t)p;
    if (u < 0x10000 || (u & 7) != 0 || g_cap == 0) return -1;
    size_t mask = g_cap - 1;
    size_t k = ptr_hash(u) & mask;
    for (;;) {
        jobj *cur = g_slots[k];
        if (!cur) return -1;
        if (cur == (const jobj *)p) return (ssize_t)k;
        k = (k + 1) & mask;
    }
}

typedef struct {
    jobj **stack;
    size_t sp;
    size_t cap;
} mark_buf;

static void mark_push(mark_buf *mb, const void *p)
{
    ssize_t idx = gc_find_locked(p);
    if (idx < 0 || g_marks[idx]) return;
    g_marks[idx] = 1;
    if (mb->sp < mb->cap) mb->stack[mb->sp++] = g_slots[idx];
}

typedef struct {
    jobj **v;
    size_t n;
    size_t cap;
} root_vec;

static void root_vec_emit(jobj *o, void *ctx)
{
    uintptr_t u = (uintptr_t)o;
    if (u < 0x10000 || (u & 7) != 0) return;
    root_vec *rv = (root_vec *)ctx;
    if (rv->n == rv->cap) {
        size_t nc = rv->cap ? rv->cap * 2 : 4096;
        jobj **nv = realloc(rv->v, nc * sizeof(*nv));
        if (!nv) return;
        rv->v = nv;
        rv->cap = nc;
    }
    rv->v[rv->n++] = o;
}

static void scan_range(mark_buf *mb, uintptr_t lo, uintptr_t hi)
{
    if (lo >= hi) return;
    lo = (lo + sizeof(uintptr_t) - 1) & ~(uintptr_t)(sizeof(uintptr_t) - 1);
    for (uintptr_t a = lo; a + sizeof(uintptr_t) <= hi; a += sizeof(uintptr_t)) {
        uintptr_t v = *(const uintptr_t *)a;
        if (v >= 0x10000 && (v & 7) == 0) mark_push(mb, (const void *)v);
    }
}

static void scan_data_segments(mark_buf *mb)
{
    const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(0);
    if (!mh) return;
    unsigned long sz = 0;
    const uint8_t *p = getsectiondata(mh, "__DATA", "__data", &sz);
    if (p && sz) scan_range(mb, (uintptr_t)p, (uintptr_t)p + sz);
    sz = 0;
    p = getsectiondata(mh, "__DATA", "__bss", &sz);
    if (p && sz) scan_range(mb, (uintptr_t)p, (uintptr_t)p + sz);
    sz = 0;
    p = getsectiondata(mh, "__DATA", "__common", &sz);
    if (p && sz) scan_range(mb, (uintptr_t)p, (uintptr_t)p + sz);
}

static void free_jobj(jobj *o)
{
    switch (o->kind) {
    case TL_K_STRING:
        free(o->str.utf8);
        free(o->str.u16);
        break;
    case TL_K_PRIM_ARRAY:
        if (o->arr.data) {
            if (!tl_swap_free(o->arr.data, (size_t)o->arr.len * o->arr.esz))
                free(o->arr.data);
        }
        break;
    case TL_K_OBJ_ARRAY:
        free(o->oarr.v);
        break;
    default:
        break;
    }
    free(o->fields);
    free(o);
}

void tl_gc_collect(void)
{
    if (!tl_dvm || !gc_is_enabled()) return;

    /* 1. Snapshot exact JNI/DVM roots BEFORE acquiring g_gc_lock to avoid lock inversion. */
    root_vec rv = { NULL, 0, 0 };
    tl_jni_gc_roots(root_vec_emit, &rv);
    tl_dvm_gc_roots(root_vec_emit, &rv);
    tl_dvm_natives_gc_roots(root_vec_emit, &rv);

    pthread_mutex_lock(&g_gc_lock);
    if (g_gc_in_progress || g_count == 0) {
        pthread_mutex_unlock(&g_gc_lock);
        free(rv.v);
        return;
    }
    g_gc_in_progress = true;

    size_t mb_cap = g_count + 64;
    jobj **mb_arr = malloc(mb_cap * sizeof(jobj *));
    if (!mb_arr) {
        g_gc_in_progress = false;
        pthread_mutex_unlock(&g_gc_lock);
        free(rv.v);
        return;
    }
    mark_buf mb = { mb_arr, 0, mb_cap };
    memset(g_marks, 0, g_cap);

    for (size_t i = 0; i < rv.n; i++) mark_push(&mb, rv.v[i]);
    free(rv.v);
    for (int i = 0; i < g_ntls_roots; i++) {
        if (g_tls_roots[i] && *g_tls_roots[i]) mark_push(&mb, *g_tls_roots[i]);
    }
    for (size_t i = 0; i < g_cap; i++) {
        jobj *o = g_slots[i];
        if (!o || o == GC_TOMBSTONE) continue;
        if (o->grefs > 0 || o->refs >= (1u << 29) || o->native != NULL || o->monitor != NULL)
            mark_push(&mb, o);
    }

    /* 2. Stop-the-world: suspend all other Mach threads. */
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t nthreads = 0;
    thread_t self_mt = mach_thread_self();
    kern_return_t kr = task_threads(mach_task_self(), &threads, &nthreads);
    if (kr == KERN_SUCCESS && threads) {
        for (mach_msg_type_number_t i = 0; i < nthreads; i++) {
            if (threads[i] == self_mt) continue;
            if (thread_suspend(threads[i]) == KERN_SUCCESS) {
                arm_thread_state64_t st;
                mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
                if (thread_get_state(threads[i], ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) == KERN_SUCCESS) {
                    for (int r = 0; r < 29; r++) mark_push(&mb, (const void *)(uintptr_t)st.__x[r]);
                    mark_push(&mb, (const void *)(uintptr_t)arm_thread_state64_get_fp(st));
                    mark_push(&mb, (const void *)(uintptr_t)arm_thread_state64_get_lr(st));
                    uintptr_t sp = (uintptr_t)arm_thread_state64_get_sp(st);
                    pthread_t pt = pthread_from_mach_thread_np(threads[i]);
                    if (pt) {
                        uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(pt);
                        size_t ssz = pthread_get_stacksize_np(pt);
                        if (sp >= top - ssz && sp < top) scan_range(&mb, sp, top);
                    }
                }
            }
        }
    }

    /* 3. Scan current thread's registers (spilled via setjmp) + stack, and main __DATA. */
    jmp_buf jb;
    setjmp(jb);
    scan_range(&mb, (uintptr_t)&jb, (uintptr_t)&jb + sizeof(jb));
    {
        pthread_t me = pthread_self();
        uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(me);
        size_t ssz = pthread_get_stacksize_np(me);
        volatile uintptr_t sp_anchor = 0;
        uintptr_t cur_sp = (uintptr_t)&sp_anchor;
        if (cur_sp >= top - ssz && cur_sp < top) scan_range(&mb, cur_sp, top);
    }
    scan_data_segments(&mb);

    /* 4. Trace object graph using pre-allocated mark stack (zero malloc). */
    while (mb.sp > 0) {
        jobj *o = mb.stack[--mb.sp];
        if (o->kind == TL_K_OBJ_ARRAY && o->oarr.v) {
            for (uint32_t i = 0; i < o->oarr.len; i++) mark_push(&mb, o->oarr.v[i]);
        }
        if (o->fields) {
            uint32_t nf = __atomic_load_n(&o->nfields, __ATOMIC_ACQUIRE);
            for (uint32_t i = 0; i < nf; i++) mark_push(&mb, o->fields[i].l);
        }
    }

    /* 5. Resume all other threads BEFORE any free()! */
    if (threads) {
        for (mach_msg_type_number_t i = 0; i < nthreads; i++) {
            if (threads[i] != self_mt) thread_resume(threads[i]);
            mach_port_deallocate(mach_task_self(), threads[i]);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)threads, nthreads * sizeof(thread_t));
    }
    mach_port_deallocate(mach_task_self(), self_mt);

    /* 6. Sweep unmarked objects. */
    size_t freed_n = 0;
    uint64_t freed_b = 0, live_b = 0;
    for (size_t i = 0; i < g_cap; i++) {
        jobj *o = g_slots[i];
        if (!o || o == GC_TOMBSTONE) continue;
        if (g_marks[i]) {
            live_b += g_sizes[i];
            continue;
        }
        g_slots[i] = GC_TOMBSTONE;
        g_count--;
        g_tombs++;
        freed_n++;
        freed_b += g_sizes[i];
        free_jobj(o);
    }

    g_live_bytes = live_b;
    g_alloc_since_gc = 0;
    uint64_t next_thresh = live_b / 2;
    if (next_thresh < (16ull << 20)) next_thresh = 16ull << 20;
    if (next_thresh > (64ull << 20)) next_thresh = 64ull << 20;
    g_threshold = next_thresh;

    free(mb_arr);
    g_gc_in_progress = false;
    pthread_mutex_unlock(&g_gc_lock);

    if (freed_n > 0) {
        tl_log_line("gc: swept %zu objects (%.1f MiB freed, %.1f MiB live, swap %.1f MiB)",
                    freed_n, freed_b / 1048576.0, live_b / 1048576.0,
                    tl_swap_used_bytes() / 1048576.0);
    }
}

void tl_gc_stats(uint64_t *live_bytes, uint64_t *live_objs, uint64_t *max_bytes)
{
    pthread_mutex_lock(&g_gc_lock);
    if (live_bytes) *live_bytes = g_live_bytes;
    if (live_objs) *live_objs = g_count;
    if (max_bytes) *max_bytes = g_max_bytes;
    pthread_mutex_unlock(&g_gc_lock);
}
