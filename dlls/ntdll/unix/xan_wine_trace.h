/*
 * xan!Wine opt-in low-overhead ntdll tracing (v3, profiling only).
 *
 * Activated only when XAN_WINE_TRACE=1. Never logs filenames or payloads.
 * Uses bounded static BSS storage (zero hot-path allocations, blocking I/O, or
 * blocking locks). Output is written once on process exit if XAN_WINE_TRACE_DIR
 * is set (mode 0600).
 *
 * Instrumented categories (12 total):
 *   0  read_file                  NtReadFile (arg = requested length, sums bytes_read)
 *   1  server_call                other server_call_unlocked requests (arg = req ID)
 *   2  add_fd_completion          REQ_add_fd_completion (276)
 *   3  fsync_wait                 fsync_wait_objects (arg = handle count)
 *   4  vm_alloc                   NtAllocateVirtualMemory (arg = capped byte size)
 *   5  vm_free                    NtFreeVirtualMemory (arg = capped byte size)
 *   6  vm_protect                 NtProtectVirtualMemory (arg = capped byte size)
 *   7  add_completion             REQ_add_completion (271)
 *   8  remove_completion_imm      REQ_remove_completion (272), status == 0 (immediate)
 *   9  remove_completion_pending  REQ_remove_completion (272), STATUS_PENDING
 *   10 select                     REQ_select (29)
 *   11 get_thread_completion      REQ_get_thread_completion (273)
 *
 * Fixed latency histograms (12 log-spaced buckets) are recorded per thread for
 * categories 7..11 (add_completion, remove_completion_imm,
 * remove_completion_pending, select, get_thread_completion):
 *   bounds_us = [1, 2, 4, 8, 16, 32, 64, 128, 256, 1024, 4096, inf]
 *
 * Time-bucketed slow-event sampling (replaces first-only buffer):
 *   - 64 fixed 15-second buckets (covers 0..960 s; later events clamp to bucket 63).
 *   - Each bucket holds 16 slots: 12 first-seen + 4 slowest (max-duration) slots.
 *   - Plus 256 dedicated global outlier slots striped by (start_ns >> 20) & 255
 *     that keep the largest duration seen on each stripe across the entire launch.
 *   - Non-blocking per-slot try-lock prevents torn writes without spinning.
 *   - Explicit loss counters: overflow.{events,bucket_dropped,outliers_replaced,
 *     slot_contention,threads,depth} and per-bucket seen/dropped arrays.
 *
 * Nesting accounting:
 *   Each thread maintains a bounded call stack of depth XAN_WT_MAX_DEPTH.
 *   Inner call dur_ns is added to parent child_ns so self_ns = dur_ns - child_ns
 *   never double-counts elapsed time across categories.
 */
#ifndef __XAN_WINE_TRACE_H
#define __XAN_WINE_TRACE_H

#include <stdint.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <stdlib.h>
#include <stdio.h>
#include <fcntl.h>
#include <string.h>

#define XAN_WT_MAX_THREADS      512
#define XAN_WT_MAX_DEPTH        16
#define XAN_WT_MAX_REQ          384

#define XAN_WT_TIME_BUCKETS     64
#define XAN_WT_BUCKET_SEC       15ULL
#define XAN_WT_BUCKET_NS        (XAN_WT_BUCKET_SEC * 1000000000ULL)
#define XAN_WT_BUCKET_FIRST     12
#define XAN_WT_BUCKET_TOP       4
#define XAN_WT_BUCKET_SLOTS     (XAN_WT_BUCKET_FIRST + XAN_WT_BUCKET_TOP)
#define XAN_WT_OUTLIER_SLOTS    256

#define XAN_WT_HIST_BINS        12
#define XAN_WT_HIST_FIRST_CAT   7
#define XAN_WT_HIST_COUNT       6

enum xan_wt_cat
{
    XAN_WT_CAT_READ_FILE         = 0,
    XAN_WT_CAT_SERVER_CALL       = 1,
    XAN_WT_CAT_ADD_FD_COMPLETION = 2,
    XAN_WT_CAT_FSYNC_WAIT        = 3,
    XAN_WT_CAT_VM_ALLOC          = 4,
    XAN_WT_CAT_VM_FREE           = 5,
    XAN_WT_CAT_VM_PROTECT        = 6,
    XAN_WT_CAT_ADD_COMPLETION    = 7,
    XAN_WT_CAT_REM_COMP_IMM      = 8,
    XAN_WT_CAT_REM_COMP_PEND     = 9,
    XAN_WT_CAT_SELECT            = 10,
    XAN_WT_CAT_GET_THREAD_COMP   = 11,
    XAN_WT_CAT_REM_COMP_OTHER    = 12,
    XAN_WT_CAT_COUNT             = 13
};

struct xan_wt_frame
{
    uint64_t start_ns;
    uint64_t child_ns;
    uint32_t cat;
    uint32_t arg;
};

struct xan_wt_event
{
    _Atomic uint32_t lock;
    _Atomic uint32_t used;
    uint64_t start_ns;
    _Atomic uint64_t dur_ns;
    uint64_t self_ns;
    uint32_t tid;
    uint32_t arg;
    uint8_t  cat;
    uint8_t  parent_cat;
    uint8_t  depth;
    uint8_t  flags; /* bit 0: nested (depth > 0), bit 1: depth overflow, bit 2: outlier slot */
};

struct __attribute__((aligned(64))) xan_wt_thread_slot
{
    _Atomic uint32_t tid;
    uint32_t req_overflow;
    uint64_t count[XAN_WT_CAT_COUNT];
    uint64_t incl_ns[XAN_WT_CAT_COUNT];
    uint64_t self_ns[XAN_WT_CAT_COUNT];
    uint64_t max_ns[XAN_WT_CAT_COUNT];
    uint64_t slow_count[XAN_WT_CAT_COUNT];
    uint64_t hist[XAN_WT_HIST_COUNT][XAN_WT_HIST_BINS];
    uint64_t bytes_read;
    uint64_t req_count[XAN_WT_MAX_REQ];
};

struct xan_wt_anchor
{
    uint64_t mono_ns;
    uint64_t real_ns;
    int64_t  qpc;
    int64_t  qpc_freq;
};

extern _Atomic int xan_wt_state; /* 0=uninit, 1=disabled, 2=enabled */
extern uint64_t xan_wt_slow_ns;
extern _Atomic uint32_t xan_wt_thread_overflow;
extern _Atomic uint32_t xan_wt_depth_overflow;
extern _Atomic uint64_t xan_wt_events_seen;
extern _Atomic uint64_t xan_wt_events_dropped;
extern _Atomic uint64_t xan_wt_outliers_replaced;
extern _Atomic uint64_t xan_wt_slot_contention;
extern _Atomic uint32_t xan_wt_bucket_first_idx[XAN_WT_TIME_BUCKETS];
extern _Atomic uint64_t xan_wt_bucket_seen[XAN_WT_TIME_BUCKETS];
extern _Atomic uint64_t xan_wt_bucket_dropped[XAN_WT_TIME_BUCKETS];
extern struct xan_wt_thread_slot xan_wt_threads[XAN_WT_MAX_THREADS];
extern struct xan_wt_event xan_wt_bucket_events[XAN_WT_TIME_BUCKETS][XAN_WT_BUCKET_SLOTS];
extern struct xan_wt_event xan_wt_outliers[XAN_WT_OUTLIER_SLOTS];
extern struct xan_wt_anchor xan_wt_start_anchor;

void xan_wt_init_once(void);
void xan_wt_dump_at_exit(void);
void xan_wt_enter_slow( struct xan_wt_frame *saved, uint32_t *depth_out, uint32_t cat, uint32_t arg );
void xan_wt_exit_slow( uint32_t cat, uint32_t arg, uint32_t saved_depth, uint64_t extra_bytes );

static inline uint32_t xan_wt_cap_u32( size_t v )
{
    return v > 0xffffffffUL ? 0xffffffffU : (uint32_t)v;
}

static inline uint64_t xan_wt_now_ns(void)
{
    struct timespec ts;
    clock_gettime( CLOCK_MONOTONIC, &ts );
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline int xan_wt_is_enabled(void)
{
    int s = atomic_load_explicit( &xan_wt_state, memory_order_relaxed );
    if (__builtin_expect( s == 1, 1 )) return 0;
    if (__builtin_expect( s == 2, 0 )) return 1;
    xan_wt_init_once();
    return atomic_load_explicit( &xan_wt_state, memory_order_relaxed ) == 2;
}

static inline unsigned int xan_wt_hist_bin( uint64_t ns )
{
    if (ns < 1000ULL)    return 0;
    if (ns < 2000ULL)    return 1;
    if (ns < 4000ULL)    return 2;
    if (ns < 8000ULL)    return 3;
    if (ns < 16000ULL)   return 4;
    if (ns < 32000ULL)   return 5;
    if (ns < 64000ULL)   return 6;
    if (ns < 128000ULL)  return 7;
    if (ns < 256000ULL)  return 8;
    if (ns < 1024000ULL) return 9;
    if (ns < 4096000ULL) return 10;
    return 11;
}

#ifdef XAN_WINE_TRACE_IMPL

_Atomic int xan_wt_state = 0;
uint64_t xan_wt_slow_ns = 250000ULL;
_Atomic uint32_t xan_wt_thread_overflow = 0;
_Atomic uint32_t xan_wt_depth_overflow = 0;
_Atomic uint64_t xan_wt_events_seen = 0;
_Atomic uint64_t xan_wt_events_dropped = 0;
_Atomic uint64_t xan_wt_outliers_replaced = 0;
_Atomic uint64_t xan_wt_slot_contention = 0;
_Atomic uint32_t xan_wt_bucket_first_idx[XAN_WT_TIME_BUCKETS];
_Atomic uint64_t xan_wt_bucket_seen[XAN_WT_TIME_BUCKETS];
_Atomic uint64_t xan_wt_bucket_dropped[XAN_WT_TIME_BUCKETS];
struct xan_wt_thread_slot xan_wt_threads[XAN_WT_MAX_THREADS];
struct xan_wt_event xan_wt_bucket_events[XAN_WT_TIME_BUCKETS][XAN_WT_BUCKET_SLOTS];
struct xan_wt_event xan_wt_outliers[XAN_WT_OUTLIER_SLOTS];
struct xan_wt_anchor xan_wt_start_anchor;

static _Atomic int xan_wt_init_lock = 0;
static _Atomic int xan_wt_dumped = 0;
static char xan_wt_dir[512];

static __thread uint32_t xan_wt_tls_tid = 0;
static __thread int xan_wt_tls_slot = -1; /* -1=unclaimed, -2=overflow */
static __thread uint32_t xan_wt_tls_depth = 0;
static __thread struct xan_wt_frame xan_wt_tls_stack[XAN_WT_MAX_DEPTH];

static void xan_wt_capture_anchor( struct xan_wt_anchor *a )
{
    struct timespec mr, rt;
    LARGE_INTEGER cnt, freq;

    clock_gettime( CLOCK_MONOTONIC, &mr );
    clock_gettime( CLOCK_REALTIME, &rt );
    a->mono_ns = (uint64_t)mr.tv_sec * 1000000000ULL + (uint64_t)mr.tv_nsec;
    a->real_ns = (uint64_t)rt.tv_sec * 1000000000ULL + (uint64_t)rt.tv_nsec;
    cnt.QuadPart = 0;
    freq.QuadPart = 0;
    NtQueryPerformanceCounter( &cnt, &freq );
    a->qpc = cnt.QuadPart;
    a->qpc_freq = freq.QuadPart;
}

void xan_wt_init_once(void)
{
    int expected = 0;
    if (atomic_load_explicit( &xan_wt_state, memory_order_acquire ) != 0) return;
    if (!atomic_compare_exchange_strong_explicit( &xan_wt_init_lock, &expected, 1, memory_order_acq_rel, memory_order_relaxed ))
        return;
    if (atomic_load_explicit( &xan_wt_state, memory_order_relaxed ) == 0)
    {
        const char *en = getenv( "XAN_WINE_TRACE" );
        if (en && en[0] == '1' && en[1] == '\0')
        {
            const char *dir = getenv( "XAN_WINE_TRACE_DIR" );
            const char *thr = getenv( "XAN_WINE_TRACE_SLOW_US" );
            if (dir && dir[0])
            {
                size_t len = strlen( dir );
                if (len < sizeof(xan_wt_dir)) memcpy( xan_wt_dir, dir, len + 1 );
            }
            if (thr && thr[0])
            {
                long us = strtol( thr, NULL, 10 );
                if (us > 0) xan_wt_slow_ns = (uint64_t)us * 1000ULL;
            }
            xan_wt_capture_anchor( &xan_wt_start_anchor );
            atomic_store_explicit( &xan_wt_state, 2, memory_order_release );
        }
        else
        {
            atomic_store_explicit( &xan_wt_state, 1, memory_order_release );
        }
    }
}

static struct xan_wt_thread_slot *xan_wt_get_slot(void)
{
    int i;
    if (__builtin_expect( xan_wt_tls_slot >= 0, 1 )) return &xan_wt_threads[xan_wt_tls_slot];
    if (xan_wt_tls_slot == -2) return NULL;
    if (!xan_wt_tls_tid) xan_wt_tls_tid = (uint32_t)syscall( SYS_gettid );
    for (i = 0; i < XAN_WT_MAX_THREADS; i++)
    {
        uint32_t expected = 0;
        if (atomic_compare_exchange_strong_explicit( &xan_wt_threads[i].tid, &expected, xan_wt_tls_tid, memory_order_acq_rel, memory_order_relaxed ))
        {
            xan_wt_tls_slot = i;
            return &xan_wt_threads[i];
        }
    }
    xan_wt_tls_slot = -2;
    atomic_fetch_add_explicit( &xan_wt_thread_overflow, 1, memory_order_relaxed );
    return NULL;
}

static void xan_wt_store_event( struct xan_wt_event *ev, uint64_t start_ns, uint64_t dur_ns,
                                uint64_t self_ns, uint32_t tid, uint32_t arg,
                                uint8_t cat, uint8_t parent_cat, uint8_t depth, uint8_t flags )
{
    ev->start_ns = start_ns;
    ev->dur_ns = dur_ns;
    ev->self_ns = self_ns;
    ev->tid = tid;
    ev->arg = arg;
    ev->cat = cat;
    ev->parent_cat = parent_cat;
    ev->depth = depth;
    ev->flags = flags;
    atomic_store_explicit( &ev->used, 1, memory_order_release );
}

static int xan_wt_try_replace_if_slower( struct xan_wt_event *ev, uint64_t start_ns, uint64_t dur_ns,
                                         uint64_t self_ns, uint32_t tid, uint32_t arg,
                                         uint8_t cat, uint8_t parent_cat, uint8_t depth, uint8_t flags,
                                         int *replaced_out )
{
    uint32_t exp = 0;
    uint32_t was_used;
    *replaced_out = 0;
    if (atomic_load_explicit( &ev->used, memory_order_acquire ) && dur_ns <= ev->dur_ns) return 0;
    if (!atomic_compare_exchange_strong_explicit( &ev->lock, &exp, 1, memory_order_acq_rel, memory_order_relaxed ))
    {
        atomic_fetch_add_explicit( &xan_wt_slot_contention, 1, memory_order_relaxed );
        return 0;
    }
    was_used = atomic_load_explicit( &ev->used, memory_order_relaxed );
    if (!was_used || dur_ns > ev->dur_ns)
    {
        xan_wt_store_event( ev, start_ns, dur_ns, self_ns, tid, arg, cat, parent_cat, depth, flags );
        *replaced_out = was_used ? 1 : 0;
        atomic_store_explicit( &ev->lock, 0, memory_order_release );
        return 1;
    }
    atomic_store_explicit( &ev->lock, 0, memory_order_release );
    return 0;
}

static void xan_wt_record_slow_event( uint64_t start_ns, uint64_t dur_ns, uint64_t self_ns,
                                      uint32_t tid, uint32_t arg, uint8_t cat,
                                      uint8_t parent_cat, uint8_t depth, uint8_t flags )
{
    uint64_t rel_ns, b;
    uint32_t idx;
    int stored = 0, replaced = 0;
    uint32_t stripe;

    atomic_fetch_add_explicit( &xan_wt_events_seen, 1, memory_order_relaxed );
    rel_ns = (start_ns >= xan_wt_start_anchor.mono_ns) ? (start_ns - xan_wt_start_anchor.mono_ns) : 0;
    b = rel_ns / XAN_WT_BUCKET_NS;
    if (b >= XAN_WT_TIME_BUCKETS) b = XAN_WT_TIME_BUCKETS - 1;
    atomic_fetch_add_explicit( &xan_wt_bucket_seen[b], 1, memory_order_relaxed );

    /* 1. Try first-seen slots in this time bucket. */
    idx = atomic_load_explicit( &xan_wt_bucket_first_idx[b], memory_order_relaxed );
    if (idx < XAN_WT_BUCKET_FIRST)
    {
        idx = atomic_fetch_add_explicit( &xan_wt_bucket_first_idx[b], 1, memory_order_relaxed );
        if (idx < XAN_WT_BUCKET_FIRST)
        {
            xan_wt_store_event( &xan_wt_bucket_events[b][idx], start_ns, dur_ns, self_ns,
                                tid, arg, cat, parent_cat, depth, flags );
            stored = 1;
        }
    }

    /* 2. If bucket first-seen slots are full, try top-duration slots in this bucket. */
    if (!stored)
    {
        int k, min_k = 0;
        uint64_t min_dur = ~0ULL;
        for (k = 0; k < XAN_WT_BUCKET_TOP; k++)
        {
            struct xan_wt_event *ev = &xan_wt_bucket_events[b][XAN_WT_BUCKET_FIRST + k];
            uint64_t observed;
            if (!atomic_load_explicit( &ev->used, memory_order_relaxed ))
            {
                min_k = k;
                min_dur = 0;
                break;
            }
            observed = ev->dur_ns;
            if (observed < min_dur)
            {
                min_dur = observed;
                min_k = k;
            }
        }
        if (dur_ns > min_dur)
        {
            if (xan_wt_try_replace_if_slower( &xan_wt_bucket_events[b][XAN_WT_BUCKET_FIRST + min_k],
                                              start_ns, dur_ns, self_ns, tid, arg,
                                              cat, parent_cat, depth, flags, &replaced ))
            {
                stored = 1;
                if (replaced) atomic_fetch_add_explicit( &xan_wt_outliers_replaced, 1, memory_order_relaxed );
            }
        }
    }

    if (!stored)
    {
        atomic_fetch_add_explicit( &xan_wt_bucket_dropped[b], 1, memory_order_relaxed );
        atomic_fetch_add_explicit( &xan_wt_events_dropped, 1, memory_order_relaxed );
    }

    /* 3. Always offer to global duration-max outlier stripe (guarantees rare late spikes survive). */
    stripe = (uint32_t)((start_ns >> 20) & (XAN_WT_OUTLIER_SLOTS - 1));
    if (xan_wt_try_replace_if_slower( &xan_wt_outliers[stripe],
                                      start_ns, dur_ns, self_ns, tid, arg,
                                      cat, parent_cat, depth, (uint8_t)(flags | 4), &replaced ))
    {
        if (replaced) atomic_fetch_add_explicit( &xan_wt_outliers_replaced, 1, memory_order_relaxed );
    }
}

void xan_wt_enter_slow( struct xan_wt_frame *saved, uint32_t *depth_out, uint32_t cat, uint32_t arg )
{
    uint32_t d = xan_wt_tls_depth;
    (void)saved;
    *depth_out = d;
    if (d < XAN_WT_MAX_DEPTH)
    {
        xan_wt_tls_stack[d].start_ns = xan_wt_now_ns();
        xan_wt_tls_stack[d].child_ns = 0;
        xan_wt_tls_stack[d].cat = cat;
        xan_wt_tls_stack[d].arg = arg;
    }
    else
    {
        atomic_fetch_add_explicit( &xan_wt_depth_overflow, 1, memory_order_relaxed );
    }
    xan_wt_tls_depth = d + 1;
}

void xan_wt_exit_slow( uint32_t cat, uint32_t arg, uint32_t saved_depth, uint64_t extra_bytes )
{
    uint64_t end_ns = xan_wt_now_ns();
    struct xan_wt_thread_slot *slot = xan_wt_get_slot();
    uint64_t dur_ns = 0, self_ns = 0;
    uint8_t parent_cat = 0xff;
    uint8_t flags = (saved_depth > 0) ? 1 : 0;

    if (xan_wt_tls_depth > 0) xan_wt_tls_depth--;
    if (saved_depth < XAN_WT_MAX_DEPTH)
    {
        struct xan_wt_frame *f = &xan_wt_tls_stack[saved_depth];
        dur_ns = (end_ns >= f->start_ns) ? (end_ns - f->start_ns) : 0;
        self_ns = (dur_ns >= f->child_ns) ? (dur_ns - f->child_ns) : 0;
        if (saved_depth > 0 && saved_depth - 1 < XAN_WT_MAX_DEPTH)
        {
            xan_wt_tls_stack[saved_depth - 1].child_ns += dur_ns;
            parent_cat = (uint8_t)xan_wt_tls_stack[saved_depth - 1].cat;
        }
        if (slot && cat < XAN_WT_CAT_COUNT)
        {
            slot->count[cat]++;
            slot->incl_ns[cat] += dur_ns;
            slot->self_ns[cat] += self_ns;
            if (dur_ns > slot->max_ns[cat]) slot->max_ns[cat] = dur_ns;
            if (cat == XAN_WT_CAT_READ_FILE) slot->bytes_read += extra_bytes;
            if (cat >= XAN_WT_HIST_FIRST_CAT && cat < XAN_WT_CAT_COUNT)
                slot->hist[cat - XAN_WT_HIST_FIRST_CAT][xan_wt_hist_bin( dur_ns )]++;
            if (cat == XAN_WT_CAT_SERVER_CALL || cat == XAN_WT_CAT_ADD_FD_COMPLETION ||
                cat >= XAN_WT_HIST_FIRST_CAT)
            {
                if (arg < XAN_WT_MAX_REQ) slot->req_count[arg]++;
                else slot->req_overflow++;
            }
            if (dur_ns >= xan_wt_slow_ns)
            {
                slot->slow_count[cat]++;
                xan_wt_record_slow_event( f->start_ns, dur_ns, self_ns, xan_wt_tls_tid, arg,
                                          (uint8_t)cat, parent_cat,
                                          (uint8_t)(saved_depth > 255 ? 255 : saved_depth), flags );
            }
        }
    }
}

static void xan_wt_write_all( int fd, const char *buf, size_t len )
{
    while (len > 0)
    {
        ssize_t n = write( fd, buf, len );
        if (n <= 0) break;
        buf += n;
        len -= (size_t)n;
    }
}

static const char *const xan_wt_cat_names[XAN_WT_CAT_COUNT] = {
    "read_file", "server_call", "add_fd_completion",
    "fsync_wait", "vm_alloc", "vm_free", "vm_protect",
    "add_completion", "remove_completion_imm", "remove_completion_pending",
    "select", "get_thread_completion", "remove_completion_other"
};

__attribute__((destructor))
void xan_wt_dump_at_exit(void)
{
    int expected = 0;
    struct xan_wt_anchor end_anchor;
    char path[640], buf[1024];
    int fd, n, i, c, b, k, h, r, first_t = 1, first_r, first_e;

    if (atomic_load_explicit( &xan_wt_state, memory_order_acquire ) != 2) return;
    if (!xan_wt_dir[0]) return;
    if (!atomic_compare_exchange_strong_explicit( &xan_wt_dumped, &expected, 1, memory_order_acq_rel, memory_order_relaxed )) return;

    xan_wt_capture_anchor( &end_anchor );
    n = snprintf( path, sizeof(path), "%s/xan-wine-%lu.json", xan_wt_dir, (unsigned long)getpid() );
    if (n <= 0 || (size_t)n >= sizeof(path)) return;
    fd = open( path, O_WRONLY | O_CREAT | O_TRUNC, 0600 );
    if (fd < 0) return;

    n = snprintf( buf, sizeof(buf),
        "{\"schema\":3,\"name\":\"xan-wine\",\"pid\":%lu,\"slow_threshold_ns\":%llu,"
        "\"hist_bounds_us\":[1,2,4,8,16,32,64,128,256,1024,4096,0],"
        "\"limits\":{\"threads\":%d,\"depth\":%d,\"req_ids\":%d,"
        "\"time_buckets\":%d,\"bucket_sec\":%llu,\"bucket_slots\":%d,\"outlier_slots\":%d,"
        "\"thread_slot_bytes\":%zu,\"threads_bss_bytes\":%zu,\"buckets_bss_bytes\":%zu,\"outliers_bss_bytes\":%zu},"
        "\"overflow\":{\"threads\":%u,\"depth\":%u,\"events_seen\":%llu,\"events_dropped\":%llu,"
        "\"outliers_replaced\":%llu,\"slot_contention\":%llu},"
        "\"anchor_start\":{\"mono_ns\":%llu,\"real_ns\":%llu,\"qpc\":%lld,\"qpc_freq\":%lld},"
        "\"anchor_end\":{\"mono_ns\":%llu,\"real_ns\":%llu,\"qpc\":%lld,\"qpc_freq\":%lld},"
        "\"buckets\":[",
        (unsigned long)getpid(), (unsigned long long)xan_wt_slow_ns,
        XAN_WT_MAX_THREADS, XAN_WT_MAX_DEPTH, XAN_WT_MAX_REQ,
        XAN_WT_TIME_BUCKETS, (unsigned long long)XAN_WT_BUCKET_SEC, XAN_WT_BUCKET_SLOTS, XAN_WT_OUTLIER_SLOTS,
        sizeof(struct xan_wt_thread_slot), sizeof(xan_wt_threads),
        sizeof(xan_wt_bucket_events), sizeof(xan_wt_outliers),
        atomic_load_explicit( &xan_wt_thread_overflow, memory_order_relaxed ),
        atomic_load_explicit( &xan_wt_depth_overflow, memory_order_relaxed ),
        (unsigned long long)atomic_load_explicit( &xan_wt_events_seen, memory_order_relaxed ),
        (unsigned long long)atomic_load_explicit( &xan_wt_events_dropped, memory_order_relaxed ),
        (unsigned long long)atomic_load_explicit( &xan_wt_outliers_replaced, memory_order_relaxed ),
        (unsigned long long)atomic_load_explicit( &xan_wt_slot_contention, memory_order_relaxed ),
        (unsigned long long)xan_wt_start_anchor.mono_ns, (unsigned long long)xan_wt_start_anchor.real_ns,
        (long long)xan_wt_start_anchor.qpc, (long long)xan_wt_start_anchor.qpc_freq,
        (unsigned long long)end_anchor.mono_ns, (unsigned long long)end_anchor.real_ns,
        (long long)end_anchor.qpc, (long long)end_anchor.qpc_freq );
    if (n > 0) xan_wt_write_all( fd, buf, (size_t)n );

    for (b = 0; b < XAN_WT_TIME_BUCKETS; b++)
    {
        uint64_t bs = atomic_load_explicit( &xan_wt_bucket_seen[b], memory_order_relaxed );
        uint64_t bd = atomic_load_explicit( &xan_wt_bucket_dropped[b], memory_order_relaxed );
        n = snprintf( buf, sizeof(buf), "%s[%llu,%llu]", b ? "," : "",
                      (unsigned long long)bs, (unsigned long long)bd );
        if (n > 0) xan_wt_write_all( fd, buf, (size_t)n );
    }

    xan_wt_write_all( fd, "],\"threads\":[", 13 );
    for (i = 0; i < XAN_WT_MAX_THREADS; i++)
    {
        struct xan_wt_thread_slot *s = &xan_wt_threads[i];
        uint32_t tid = atomic_load_explicit( &s->tid, memory_order_acquire );
        uint64_t sc_all_n = 0, sc_all_incl = 0, sc_all_self = 0;
        if (!tid) continue;
        if (!first_t) xan_wt_write_all( fd, ",", 1 );
        first_t = 0;
        n = snprintf( buf, sizeof(buf),
            "{\"tid\":%u,\"bytes_read\":%llu,\"req_overflow\":%u",
            tid, (unsigned long long)s->bytes_read, s->req_overflow );
        if (n > 0) xan_wt_write_all( fd, buf, (size_t)n );
        for (c = 0; c < XAN_WT_CAT_COUNT; c++)
        {
            if (c == XAN_WT_CAT_SERVER_CALL || c == XAN_WT_CAT_ADD_FD_COMPLETION || c >= XAN_WT_HIST_FIRST_CAT)
            {
                sc_all_n += s->count[c];
                sc_all_incl += s->incl_ns[c];
                sc_all_self += s->self_ns[c];
            }
            n = snprintf( buf, sizeof(buf),
                ",\"%s\":{\"n\":%llu,\"incl_ns\":%llu,\"self_ns\":%llu,\"max_ns\":%llu,\"slow\":%llu",
                xan_wt_cat_names[c],
                (unsigned long long)s->count[c], (unsigned long long)s->incl_ns[c],
                (unsigned long long)s->self_ns[c], (unsigned long long)s->max_ns[c],
                (unsigned long long)s->slow_count[c] );
            if (n > 0) xan_wt_write_all( fd, buf, (size_t)n );
            if (c >= XAN_WT_HIST_FIRST_CAT)
            {
                xan_wt_write_all( fd, ",\"hist\":[", 9 );
                for (h = 0; h < XAN_WT_HIST_BINS; h++)
                {
                    n = snprintf( buf, sizeof(buf), "%s%llu", h ? "," : "",
                                  (unsigned long long)s->hist[c - XAN_WT_HIST_FIRST_CAT][h] );
                    if (n > 0) xan_wt_write_all( fd, buf, (size_t)n );
                }
                xan_wt_write_all( fd, "]", 1 );
            }
            xan_wt_write_all( fd, "}", 1 );
        }
        n = snprintf( buf, sizeof(buf),
            ",\"server_call_all\":{\"n\":%llu,\"incl_ns\":%llu,\"self_ns\":%llu},\"reqs\":{",
            (unsigned long long)sc_all_n, (unsigned long long)sc_all_incl, (unsigned long long)sc_all_self );
        if (n > 0) xan_wt_write_all( fd, buf, (size_t)n );
        first_r = 1;
        for (r = 0; r < XAN_WT_MAX_REQ; r++)
        {
            if (!s->req_count[r]) continue;
            n = snprintf( buf, sizeof(buf), "%s\"%d\":%llu", first_r ? "" : ",", r, (unsigned long long)s->req_count[r] );
            first_r = 0;
            if (n > 0) xan_wt_write_all( fd, buf, (size_t)n );
        }
        xan_wt_write_all( fd, "}}", 2 );
    }

    xan_wt_write_all( fd, "],\"slow_events\":[", 17 );
    first_e = 1;
    for (b = 0; b < XAN_WT_TIME_BUCKETS; b++)
    {
        for (k = 0; k < XAN_WT_BUCKET_SLOTS; k++)
        {
            const struct xan_wt_event *ev = &xan_wt_bucket_events[b][k];
            if (!atomic_load_explicit( &ev->used, memory_order_acquire )) continue;
            n = snprintf( buf, sizeof(buf),
                "%s{\"b\":%d,\"t\":%llu,\"dur\":%llu,\"self\":%llu,\"tid\":%u,\"cat\":%u,\"pcat\":%u,\"depth\":%u,\"arg\":%u,\"flags\":%u}",
                first_e ? "" : ",", b,
                (unsigned long long)ev->start_ns, (unsigned long long)ev->dur_ns, (unsigned long long)ev->self_ns,
                ev->tid, ev->cat, ev->parent_cat, ev->depth, ev->arg, ev->flags );
            first_e = 0;
            if (n > 0) xan_wt_write_all( fd, buf, (size_t)n );
        }
    }
    xan_wt_write_all( fd, "],\"outliers\":[", 14 );
    first_e = 1;
    for (i = 0; i < XAN_WT_OUTLIER_SLOTS; i++)
    {
        const struct xan_wt_event *ev = &xan_wt_outliers[i];
        if (!atomic_load_explicit( &ev->used, memory_order_acquire )) continue;
        n = snprintf( buf, sizeof(buf),
            "%s{\"t\":%llu,\"dur\":%llu,\"self\":%llu,\"tid\":%u,\"cat\":%u,\"pcat\":%u,\"depth\":%u,\"arg\":%u,\"flags\":%u}",
            first_e ? "" : ",",
            (unsigned long long)ev->start_ns, (unsigned long long)ev->dur_ns, (unsigned long long)ev->self_ns,
            ev->tid, ev->cat, ev->parent_cat, ev->depth, ev->arg, ev->flags );
        first_e = 0;
        if (n > 0) xan_wt_write_all( fd, buf, (size_t)n );
    }
    xan_wt_write_all( fd, "]}\n", 3 );
    close( fd );
}

#endif /* XAN_WINE_TRACE_IMPL */
#endif /* __XAN_WINE_TRACE_H */
