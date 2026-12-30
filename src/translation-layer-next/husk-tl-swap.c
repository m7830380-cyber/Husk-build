/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _DARWIN_C_SOURCE
#include "husk-tl-swap.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

void tl_log_line(const char *fmt, ...);
const char *tl_data_dir(void);

#define SWAP_MAX_ENTRIES 4096

typedef struct {
    uintptr_t addr;
    size_t len;
} swap_entry;

static pthread_mutex_t g_swap_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_swap_once = PTHREAD_ONCE_INIT;
static swap_entry g_swap_entries[SWAP_MAX_ENTRIES];
static int g_swap_nentries;
static uint64_t g_swap_used;
static uint64_t g_swap_budget = 2048ull << 20; /* 2 GiB cap */
static _Atomic size_t g_swap_thresh = 2u << 20; /* 2 MiB minimum */
static _Atomic bool g_swap_on = true;
static bool g_swap_dir_ok;
static char g_swap_dir[1024];
static _Atomic uint64_t g_swap_seq;

static void swap_cleanup_old(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    char p[1280];
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "swap-", 5)) continue;
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        unlink(p);
    }
    closedir(d);
}

static void swap_refresh_env(void)
{
    if (!g_swap_dir_ok) { atomic_store_explicit(&g_swap_on, false, memory_order_relaxed); return; }
    const char *env = getenv("TL_SWAP");
    atomic_store_explicit(&g_swap_on, !(env && !strcmp(env, "0")), memory_order_relaxed);
    const char *th = getenv("TL_SWAP_THRESHOLD");
    size_t t = (th && atoll(th) > 0) ? (size_t)atoll(th) : (2u << 20);
    atomic_store_explicit(&g_swap_thresh, t, memory_order_relaxed);
}

static void swap_init_once(void)
{
    const char *mb = getenv("TL_SWAP_MAX_MIB");
    if (mb && atoll(mb) > 0) g_swap_budget = (uint64_t)atoll(mb) << 20;

    const char *base = getenv("TMPDIR");
    if (!base || !*base) base = tl_data_dir();
    if (!base || !*base) return;

    snprintf(g_swap_dir, sizeof(g_swap_dir), "%s/husk-swap", base);
    mkdir(g_swap_dir, 0755);
    swap_cleanup_old(g_swap_dir);

    struct statfs fs;
    if (statfs(g_swap_dir, &fs) == 0) {
        uint64_t avail = (uint64_t)fs.f_bavail * (uint64_t)fs.f_bsize;
        uint64_t half = avail / 2;
        if (half < g_swap_budget) g_swap_budget = half;
    }
    g_swap_dir_ok = g_swap_budget >= (32ull << 20);
    swap_refresh_env();
    tl_log_line("swap: %s (dir=%s, thresh=%zu KiB, budget=%llu MiB)",
                atomic_load_explicit(&g_swap_on, memory_order_relaxed) ? "enabled" : "disabled", g_swap_dir,
                atomic_load_explicit(&g_swap_thresh, memory_order_relaxed) >> 10, (unsigned long long)(g_swap_budget >> 20));
}

bool tl_swap_enabled(void)
{
    pthread_once(&g_swap_once, swap_init_once);
    swap_refresh_env();
    return atomic_load_explicit(&g_swap_on, memory_order_relaxed);
}

size_t tl_swap_threshold(void)
{
    pthread_once(&g_swap_once, swap_init_once);
    swap_refresh_env();
    return atomic_load_explicit(&g_swap_thresh, memory_order_relaxed);
}

void *tl_swap_alloc(size_t len, int prot, void *hint, bool fixed)
{
    if (!tl_swap_enabled() || len < atomic_load_explicit(&g_swap_thresh, memory_order_relaxed)) return NULL;
    if (prot & PROT_EXEC) return NULL;

    pthread_mutex_lock(&g_swap_lock);
    if (g_swap_nentries >= SWAP_MAX_ENTRIES || g_swap_used + len > g_swap_budget) {
        pthread_mutex_unlock(&g_swap_lock);
        return NULL;
    }
    pthread_mutex_unlock(&g_swap_lock);

    char path[1280];
    uint64_t seq = atomic_fetch_add(&g_swap_seq, 1) + 1;
    snprintf(path, sizeof(path), "%s/swap-%d-%llu.bin", g_swap_dir, (int)getpid(), (unsigned long long)seq);

    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return NULL;
    /* Unlink immediately: APFS keeps the backing vnode until munmap, and reclaims space on crash. */
    unlink(path);

    if (ftruncate(fd, (off_t)len) != 0) { close(fd); return NULL; }

    int mflags = MAP_SHARED | (fixed ? MAP_FIXED : 0);
    void *p = mmap(hint, len, prot, mflags, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;

    pthread_mutex_lock(&g_swap_lock);
    if (g_swap_nentries < SWAP_MAX_ENTRIES) {
        g_swap_entries[g_swap_nentries++] = (swap_entry){ (uintptr_t)p, len };
        g_swap_used += len;
    }
    pthread_mutex_unlock(&g_swap_lock);
    return p;
}

bool tl_swap_free(void *addr, size_t len)
{
    if (!addr) return false;
    uintptr_t a = (uintptr_t)addr;
    size_t mapped_len = 0;
    bool found = false;

    pthread_mutex_lock(&g_swap_lock);
    size_t len_pg = (len + 0x3fffu) & ~(size_t)0x3fffu;
    for (int i = 0; i < g_swap_nentries; i++) {
        size_t elen = g_swap_entries[i].len;
        size_t elen_pg = (elen + 0x3fffu) & ~(size_t)0x3fffu;
        if (g_swap_entries[i].addr == a && (len == 0 || elen == len || elen_pg == len_pg)) {
            mapped_len = elen;
            g_swap_entries[i] = g_swap_entries[--g_swap_nentries];
            g_swap_used = g_swap_used >= mapped_len ? g_swap_used - mapped_len : 0;
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_swap_lock);

    if (!found) return false;
    munmap(addr, mapped_len);
    return true;
}

bool tl_swap_contains(const void *addr)
{
    if (!addr) return false;
    uintptr_t a = (uintptr_t)addr;
    bool in = false;
    pthread_mutex_lock(&g_swap_lock);
    for (int i = 0; i < g_swap_nentries; i++) {
        if (a >= g_swap_entries[i].addr && a < g_swap_entries[i].addr + g_swap_entries[i].len) {
            in = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_swap_lock);
    return in;
}

uint64_t tl_swap_used_bytes(void)
{
    pthread_mutex_lock(&g_swap_lock);
    uint64_t u = g_swap_used;
    pthread_mutex_unlock(&g_swap_lock);
    return u;
}

/* ----------------------------------------------------------- failure diag */

#define DIAG_CAP 64
typedef struct {
    char line[192];
} diag_slot;

static pthread_mutex_t g_diag_lock = PTHREAD_MUTEX_INITIALIZER;
static diag_slot g_diag_ring[DIAG_CAP];
static uint32_t g_diag_head;

void tl_diag_record(const char *kind, const char *detail, int err)
{
    pthread_mutex_lock(&g_diag_lock);
    diag_slot *s = &g_diag_ring[g_diag_head++ % DIAG_CAP];
    snprintf(s->line, sizeof(s->line), "%s: %s (err=%d)",
             kind ? kind : "?", detail ? detail : "", err);
    pthread_mutex_unlock(&g_diag_lock);
}

void tl_diag_dump(const char *reason)
{
    pthread_mutex_lock(&g_diag_lock);
    uint32_t n = g_diag_head < DIAG_CAP ? g_diag_head : DIAG_CAP;
    uint32_t start = g_diag_head >= DIAG_CAP ? g_diag_head - DIAG_CAP : 0;
    tl_log_line("diag: recent %u failures before %s:", n, reason ? reason : "exit");
    for (uint32_t i = 0; i < n; i++) {
        tl_log_line("diag:   %s", g_diag_ring[(start + i) % DIAG_CAP].line);
    }
    pthread_mutex_unlock(&g_diag_lock);
}

static _Atomic int g_air_trace_budget;

void tl_air_trace_start(void)
{
    atomic_store_explicit(&g_air_trace_budget, 120, memory_order_relaxed);
}

void tl_air_trace_stop(void)
{
    atomic_store_explicit(&g_air_trace_budget, 0, memory_order_relaxed);
}

bool tl_air_trace_take(void)
{
    int cur = atomic_load_explicit(&g_air_trace_budget, memory_order_relaxed);
    while (cur > 0) {
        if (atomic_compare_exchange_weak_explicit(&g_air_trace_budget, &cur, cur - 1,
                memory_order_relaxed, memory_order_relaxed))
            return true;
    }
    return false;
}
