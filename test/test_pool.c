/*
 * The small-block pool (src/runtime/js_pool.h), from both sides.
 *
 * From the inside, through js_realloc_raw, with a host allocator that checks what the engine
 * promises it: every block freed with the size it was made with, nothing written outside it,
 * nothing left when the VM goes. That allocator also chooses where its blocks start within a
 * 2048-byte page, because the pool cuts its pages out of them and the cut depends on the start.
 *
 * From the outside, through scripts: the heap limit is a cap on what the host hands out, at any
 * limit and at the moment it runs out; memory a script let go of returns to the host.
 *
 * Includes the internal header (test_slices.c is the only other test file that does): the
 * allocator has no public face but the two byte counts, and its promises are about single blocks.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lamassu.h"
#include "lamassu_compile.h"
#include "lamassu_internal.h"
/* The pool itself, for what a block's page and chunk say (test_runs): a second copy of its static
 * functions, its one exported function renamed out of the library's way */
#define js_pool_trim test_pool_trim
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "js_pool.h"
#pragma GCC diagnostic pop
#undef js_pool_trim

static int checks_run;
static int checks_failed;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks_run++;                                                        \
        if (!(cond)) {                                                       \
            checks_failed++;                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                    \
    } while (0)

/* ---- the checking host ---- */

#define PAGE 2048u /* JS_POOL_PAGE: the pool's, which this file is not meant to see */
#define CHUNK_MAX ((32u + 1u) * PAGE) /* the largest chunk the pool asks the host for */
#define GUARD 64u
#define ANYWHERE ((size_t)-1)

typedef struct {
    unsigned char *user, *raw;
    size_t size;
} HostBlock;

typedef struct {
    HostBlock *blocks;
    size_t count, cap;
    size_t live, worst; /* bytes out now, and at most */
    size_t handed;      /* bytes handed out in all */
    size_t smallest;    /* the smallest block asked for */
    size_t lead;        /* blocks start this far into a page (a multiple of 16), or ANYWHERE */
    int broken;         /* promises the engine broke */
} Host;

static HostBlock *host_find(Host *h, void *ptr) {
    for (size_t i = 0; i < h->count; i++)
        if (h->blocks[i].user == (unsigned char *)ptr)
            return &h->blocks[i];
    return NULL;
}

static unsigned char *host_alloc(Host *h, size_t size) {
    unsigned char *raw = malloc(size + PAGE + 2 * GUARD);
    if (!raw)
        return NULL;
    unsigned char *user = raw + GUARD;
    if (h->lead != ANYWHERE)
        user += (h->lead + PAGE - ((uintptr_t)user & (PAGE - 1))) & (PAGE - 1);
    else
        user += (16 - ((uintptr_t)user & 15)) & 15;
    memset(user - GUARD, 0xee, GUARD);
    memset(user + size, 0xee, GUARD);
    if (h->count == h->cap) {
        h->cap = h->cap ? h->cap * 2 : 64;
        h->blocks = realloc(h->blocks, h->cap * sizeof *h->blocks);
    }
    h->blocks[h->count++] = (HostBlock){user, raw, size};
    h->live += size;
    h->handed += size;
    if (h->live > h->worst)
        h->worst = h->live;
    if (!h->smallest || size < h->smallest)
        h->smallest = size;
    return user;
}

static void host_free(Host *h, HostBlock *b, size_t size) {
    if (b->size != size)
        h->broken++;
    for (size_t i = 0; i < GUARD; i++)
        if (b->user[-(ptrdiff_t)i - 1] != 0xee || b->user[b->size + i] != 0xee) {
            h->broken++;
            break;
        }
    h->live -= b->size;
    free(b->raw);
    *b = h->blocks[--h->count];
}

static void *host_realloc(void *ud, void *ptr, size_t old_size, size_t new_size) {
    Host *h = ud;
    HostBlock *b = ptr ? host_find(h, ptr) : NULL;
    if (ptr && !b) { /* not a block of ours: a pointer into the pool, or freed twice */
        h->broken++;
        return NULL;
    }
    if (!new_size) {
        if (b)
            host_free(h, b, old_size);
        return NULL;
    }
    unsigned char *np = host_alloc(h, new_size);
    if (np && b) {
        b = host_find(h, ptr); /* the table may have moved */
        memcpy(np, ptr, old_size < new_size ? old_size : new_size);
        host_free(h, b, old_size);
    }
    return np;
}

static JsVm *host_vm(Host *h, size_t lead, size_t heap_limit) {
    memset(h, 0, sizeof *h);
    h->lead = lead;
    JsVmConfig cfg = {0};
    cfg.realloc_fn = host_realloc;
    cfg.alloc_ud = h;
    cfg.heap_limit = heap_limit;
    return js_vm_new(&cfg);
}

/* The VM is gone: so is everything it had, and it kept its promises. */
static void host_done(Host *h) {
    CHECK(h->live == 0);
    CHECK(h->count == 0);
    CHECK(h->broken == 0);
    free(h->blocks);
}

/* The empty pages the pool holds, counted: what the VM keeps as it goes (JsVm.pool_spare, the room
 * the collector's pacing under a heap limit counts on) */
static bool spare_counted(JsVm *vm) {
    size_t spare = 0;
    for (uint32_t i = 0; i < vm->pool_index_n; i++)
        spare += (size_t)__builtin_popcount(vm->pool_index[i]->empty) * PAGE;
    return vm->pool_spare == spare;
}

static unsigned char pattern(size_t size, size_t n) {
    return (unsigned char)(size * 31 + n * 7 + 1);
}

static bool holds(const unsigned char *p, unsigned char byte, size_t size) {
    for (size_t i = 0; i < size; i++)
        if (p[i] != byte)
            return false;
    return true;
}

/* ---- single blocks ---- */

/* Every size the pool serves: aligned, whole, apart from its neighbours, and counted. */
static void test_blocks(size_t lead) {
    enum { PER = 9 };
    Host h;
    JsVm *vm = host_vm(&h, lead, 0);
    CHECK(vm != NULL);
    if (!vm)
        return;
    size_t held0 = js_vm_held_bytes(vm), asked0 = js_vm_allocated_bytes(vm);
    size_t index0 = vm->pool_index_cap * sizeof *vm->pool_index;
    CHECK(held0 == h.live);
    CHECK(asked0 <= held0);

    static unsigned char *blk[JS_POOL_MAX + 1][PER];
    size_t asked = 0;
    bool aligned = true, whole = true;
    for (size_t n = 0; n < PER; n++)
        for (size_t size = 1; size <= JS_POOL_MAX; size++) {
            unsigned char *p = js_realloc_raw(vm, NULL, 0, size);
            if (!p || ((uintptr_t)p & 15)) {
                aligned = false;
                continue;
            }
            memset(p, pattern(size, n), size);
            blk[size][n] = p;
            asked += size;
        }
    CHECK(aligned);
    for (size_t n = 0; n < PER; n++)
        for (size_t size = 1; size <= JS_POOL_MAX; size++)
            if (!blk[size][n] || !holds(blk[size][n], pattern(size, n), size))
                whole = false;
    CHECK(whole);
    CHECK(js_vm_allocated_bytes(vm) == asked0 + asked);
    CHECK(js_vm_held_bytes(vm) == h.live);
    CHECK(spare_counted(vm));
    CHECK(h.smallest > JS_POOL_MAX); /* the host is asked for the VM, chunks, their index and large blocks */

    /* A block grows in place while its class holds it, and moves with its contents after */
    unsigned char *p = blk[17][0];
    unsigned char *q = js_realloc_raw(vm, p, 17, 32);
    CHECK(q == p && holds(q, pattern(17, 0), 17));
    memset(q, 0x5a, 32);
    q = js_realloc_raw(vm, q, 32, 200);
    CHECK(q && holds(q, 0x5a, 32));
    memset(q, 0x5b, 200);
    size_t held = js_vm_held_bytes(vm);
    q = js_realloc_raw(vm, q, 200, 300); /* out of the pool */
    CHECK(q && holds(q, 0x5b, 200));
    CHECK(js_vm_held_bytes(vm) == held + 300);
    memset(q, 0x5c, 300);
    q = js_realloc_raw(vm, q, 300, 700);
    CHECK(q && holds(q, 0x5c, 300));
    CHECK(js_vm_held_bytes(vm) == held + 700);
    q = js_realloc_raw(vm, q, 700, 40); /* and back into it */
    CHECK(q && holds(q, 0x5c, 40));
    CHECK(js_vm_held_bytes(vm) <= held + CHUNK_MAX);
    q = js_realloc_raw(vm, q, 40, 8);
    CHECK(q && holds(q, 0x5c, 8));
    blk[17][0] = NULL;
    js_realloc_raw(vm, q, 8, 0);
    asked -= 17;

    for (size_t n = 0; n < PER; n++)
        for (size_t size = 1; size <= JS_POOL_MAX; size++)
            if (blk[size][n]) {
                if (!holds(blk[size][n], pattern(size, n), size))
                    whole = false;
                js_realloc_raw(vm, blk[size][n], size, 0);
                blk[size][n] = NULL;
            }
    CHECK(whole);
    CHECK(js_vm_allocated_bytes(vm) == asked0);
    CHECK(js_vm_held_bytes(vm) == h.live);
    CHECK(spare_counted(vm));
    /* The chunks stand empty: the second collection to find them so gives them back. (Not under
     * the address sanitizer, where the freed blocks are kept out of use for a while.) */
    js_gc_collect(vm);
    js_gc_collect(vm);
    CHECK(js_vm_held_bytes(vm) == h.live);
    CHECK(spare_counted(vm));
#if !JS_ASAN
    /* and the index of chunks keeps the size it grew to */
    CHECK(js_vm_held_bytes(vm) == held0 - index0 + vm->pool_index_cap * sizeof *vm->pool_index);
#else
    (void)index0;
#endif
    js_vm_free(vm);
    host_done(&h);
}

/* ---- under a heap limit ---- */

/* Blocks of SIZE bytes until the limit refuses one; how many, and where they are. */
static size_t fill(JsVm *vm, size_t size, unsigned char ***out) {
    size_t n = 0, cap = 1024;
    unsigned char **v = malloc(cap * sizeof *v);
    for (;;) {
        unsigned char *p = js_realloc_raw(vm, NULL, 0, size);
        if (!p)
            break;
        memset(p, pattern(size, n), size);
        if (n == cap) {
            cap *= 2;
            v = realloc(v, cap * sizeof *v);
        }
        v[n++] = p;
    }
    *out = v;
    return n;
}

static bool drain(JsVm *vm, size_t size, unsigned char **v, size_t n) {
    bool whole = true;
    for (size_t i = 0; i < n; i++) {
        if (!holds(v[i], pattern(size, i), size))
            whole = false;
        js_realloc_raw(vm, v[i], size, 0);
    }
    free(v);
    return whole;
}

/*
 * The limit caps what the host hands out. Pages emptied of one size serve another; chunks
 * emptied of everything make way for a large block; and at the limit the one shrink that needs
 * memory (a large block into a pool with no place for it) is refused and leaves the block whole.
 */
static void test_limit(size_t lead) {
    Host h;
    JsVm *vm = host_vm(&h, lead, 0);
    CHECK(vm != NULL);
    if (!vm)
        return;
    size_t held0 = js_vm_held_bytes(vm);
    js_vm_free(vm);
    host_done(&h);

    const size_t room = 300u * 1024;
    const size_t limit = held0 + room;
    vm = host_vm(&h, lead, limit);
    CHECK(vm != NULL);
    if (!vm)
        return;

    unsigned char **a, **b;
    size_t na = fill(vm, 32, &a);
    CHECK(na * 32 > room * 3 / 4); /* most of the room is blocks, not the pool's own */
    CHECK(js_vm_held_bytes(vm) == h.live && h.live <= limit);
    CHECK(spare_counted(vm));
    /* Another size gets what a page already of that size has left, which is nothing unless one
     * of the VM's own blocks opened such a page (none does where a pointer is 8 bytes, one does
     * where it is 4), and nothing from the host */
    size_t held = js_vm_held_bytes(vm);
    size_t nb = fill(vm, 48, &b);
    CHECK(nb * 48 < PAGE);
    CHECK(js_vm_held_bytes(vm) == held);
    CHECK(drain(vm, 48, b, nb));
    CHECK(js_realloc_raw(vm, NULL, 0, 4000) == NULL);
    CHECK(drain(vm, 32, a, na));
    nb = fill(vm, 48, &b); /* the same pages, another size */
    CHECK(nb * 48 > room * 3 / 4);
    CHECK(js_vm_held_bytes(vm) == h.live && h.live <= limit);
    CHECK(spare_counted(vm));
    CHECK(drain(vm, 48, b, nb));
    /* nothing but empty chunks stands between the limit and a block of nearly all the room */
    unsigned char *big = js_realloc_raw(vm, NULL, 0, room - CHUNK_MAX);
    CHECK(big != NULL);
    CHECK(js_vm_held_bytes(vm) == h.live && h.live <= limit);
    CHECK(spare_counted(vm));
    js_realloc_raw(vm, big, room - CHUNK_MAX, 0);

    /* No room for a chunk, and none in the pages the VM's own blocks had left open */
    unsigned char **c, **d;
    unsigned char *large = js_realloc_raw(vm, NULL, 0, 1000);
    unsigned char *mid = js_realloc_raw(vm, NULL, 0, 200);
    CHECK(large && mid);
    memset(large, 0x71, 1000);
    memset(mid, 0x72, 200);
    na = fill(vm, 16, &a);
    size_t nc = fill(vm, 64, &c);
    size_t nd = fill(vm, 200, &d);
    CHECK(js_realloc_raw(vm, NULL, 0, 64) == NULL);
    CHECK(js_realloc_raw(vm, large, 1000, 64) == NULL); /* would have to move into the pool */
    CHECK(holds(large, 0x71, 1000));
    unsigned char *kept = js_realloc_raw(vm, mid, 200, 64); /* a small block has its place already */
    CHECK(kept == mid && holds(kept, 0x72, 64));
    CHECK(js_realloc_raw(vm, large, 1000, 8000) == NULL); /* less than a chunk is left */
    CHECK(holds(large, 0x71, 1000));
    CHECK(js_vm_held_bytes(vm) == h.live && h.live <= limit);
    CHECK(spare_counted(vm));
    js_realloc_raw(vm, kept, 64, 0); /* a block of 208 bytes given back is no place for one of 64 */
    CHECK(js_realloc_raw(vm, large, 1000, 64) == NULL);
    kept = js_realloc_raw(vm, NULL, 0, 16); /* nor one of 16, with no page of that size open */
    CHECK(kept == NULL);
    CHECK(na > 0);
    js_realloc_raw(vm, a[--na], 16, 0);
    CHECK(js_realloc_raw(vm, large, 1000, 64) == NULL);
    unsigned char *small = js_realloc_raw(vm, large, 1000, 16);
    CHECK(small && holds(small, 0x71, 16));
    js_realloc_raw(vm, small, 16, 0);
    CHECK(drain(vm, 16, a, na));
    CHECK(drain(vm, 64, c, nc));
    CHECK(drain(vm, 200, d, nd));
    CHECK(js_vm_held_bytes(vm) == h.live);
    CHECK(spare_counted(vm));
    CHECK(h.worst <= limit);
    js_vm_free(vm);
    host_done(&h);
}

/* ---- runs and placement ---- */

#if !JS_ASAN
/* How many of N blocks at V are in chunk CH */
static size_t in_chunk(unsigned char **v, size_t n, const JsPoolChunk *ch) {
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (v[i] && pool_page_of(v[i])->chunk == ch)
            k++;
    return k;
}
#endif

/*
 * A block of a few pages that fits them well is a run of empty pages: no host memory, and it
 * grows, shrinks and leaves where it is. Small blocks fill a chunk already in use before an empty
 * one. Under a heap limit the pages between blocks that live serve blocks larger than a small
 * one: those that fit well, and those that do not once the host's memory is refused.
 */
static void test_runs(size_t lead) {
    Host h;
    JsVm *vm = host_vm(&h, lead, 0);
    CHECK(vm != NULL);
    if (!vm)
        return;

    /* a chunk of empty pages, from small blocks made and freed */
    unsigned char **a;
    size_t na = 0;
    a = malloc(4096 * sizeof *a);
    for (; na < 4096; na++)
        a[na] = js_realloc_raw(vm, NULL, 0, 32);
    for (size_t i = 0; i < na; i++)
        js_realloc_raw(vm, a[i], 32, 0);
    js_vm_free(vm); /* (the sanitizer keeps freed blocks for a while: a new VM instead) */
    host_done(&h);
    vm = host_vm(&h, lead, 0);
    if (!vm) {
        free(a);
        return;
    }
    /* small blocks until a chunk in use has 8 empty pages in a row (wherever the VM's own blocks
     * left the chunks, and whatever a pointer's size) */
    for (na = 0; na < 4096 && !(vm->pool_bucket_bits >> 8); na++)
        a[na] = js_realloc_raw(vm, NULL, 0, 32);
    CHECK(vm->pool_bucket_bits >> 8);
    size_t held = js_vm_held_bytes(vm);
    unsigned char *r = js_realloc_raw(vm, NULL, 0, 4000);
    CHECK(r && ((uintptr_t)r & 15) == 0);
    bool run = r && pool_owns(vm, r);
    CHECK(run);
    CHECK(js_vm_held_bytes(vm) == held); /* no host memory */
    if (run) {
        memset(r, 0x61, 4000);
        unsigned char *g = js_realloc_raw(vm, r, 4000, 6000); /* three pages: here or another run */
        CHECK(g && holds(g, 0x61, 4000) && js_vm_held_bytes(vm) == held);
        memset(g, 0x62, 6000);
        r = js_realloc_raw(vm, g, 6000, 3000); /* in place, its last page given back */
        CHECK(r == g && holds(r, 0x62, 3000) && js_vm_held_bytes(vm) == held);
        r = js_realloc_raw(vm, r, 3000, 100); /* a small block now */
        CHECK(r && holds(r, 0x62, 100) && pool_page_of(r)->cls != 0);
        r = js_realloc_raw(vm, r, 100, 70000); /* larger than any run: the host's */
        CHECK(r && holds(r, 0x62, 100) && !pool_owns(vm, r));
        CHECK(js_vm_held_bytes(vm) == held + 70000);
        js_realloc_raw(vm, r, 70000, 0);
    } else if (r) {
        js_realloc_raw(vm, r, 4000, 0);
    }
    CHECK(js_vm_held_bytes(vm) == h.live);
    CHECK(spare_counted(vm));

    /* Placement: chunk X emptied, chunk Y half emptied; as many small blocks again as Y has room
     * for all go to Y, and X stays empty */
    for (size_t i = 0; i < na; i++)
        js_realloc_raw(vm, a[i], 32, 0);
    js_vm_free(vm);
    host_done(&h);
    vm = host_vm(&h, lead, 0);
    if (!vm) {
        free(a);
        return;
    }
    for (na = 0; na < 4096; na++)
        a[na] = js_realloc_raw(vm, NULL, 0, 32);
    JsPoolChunk *x = pool_page_of(a[na - 1])->chunk, *y = pool_page_of(a[0])->chunk;
    CHECK(x != y);
    size_t freed = 0;
    for (size_t i = 0; i < na; i++) {
        JsPoolChunk *ch = pool_page_of(a[i])->chunk;
        JsPoolPage *pg = pool_page_of(a[i]);
        if (ch == x || (ch == y && pool_page_index(pg) % 2 == 0)) {
            if (ch == y)
                freed++;
            js_realloc_raw(vm, a[i], 32, 0);
            a[i] = NULL;
        }
    }
#if !JS_ASAN
    CHECK(x->empty == pool_all(x->pages));
    unsigned char **b = malloc(freed * sizeof *b);
    for (size_t i = 0; i < freed; i++)
        b[i] = js_realloc_raw(vm, NULL, 0, 32);
    CHECK(in_chunk(b, freed, y) == freed);
    CHECK(x->empty == pool_all(x->pages));
    for (size_t i = 0; i < freed; i++)
        js_realloc_raw(vm, b[i], 32, 0);
    free(b);
#else
    (void)freed;
#endif
    for (size_t i = 0; i < na; i++)
        if (a[i])
            js_realloc_raw(vm, a[i], 32, 0);
    free(a);
    js_vm_free(vm);
    host_done(&h);

    /* Under a limit: small blocks to the limit, one in 200 kept (about one in three pages), then blocks of 4000 bytes, and of 2500 (which fit two
     * pages badly, so take them only when the host's memory is refused) */
    vm = host_vm(&h, lead, 0);
    if (!vm)
        return;
    size_t held0 = js_vm_held_bytes(vm);
    js_vm_free(vm);
    host_done(&h);
    const size_t room = 600u * 1024;
    const size_t limit = held0 + room;
    static const size_t sizes[] = {4000, 2500};
    for (size_t si = 0; si < 2; si++) {
        vm = host_vm(&h, lead, limit);
        if (!vm)
            return;
        size_t n = fill(vm, 32, &a);
        for (size_t i = 0; i < n; i++)
            if (i % 200) {
                js_realloc_raw(vm, a[i], 32, 0);
                a[i] = NULL;
            }
        pool_flush(vm); /* (what the sanitizer keeps from use, back now) */
        /* what could go back to the host for them: the chunks with nothing kept (the small ones
         * made near the limit can have none) */
        size_t whole = 0;
        for (uint32_t i = 0; i < vm->pool_index_n; i++)
            if (vm->pool_index[i]->empty == pool_all(vm->pool_index[i]->pages))
                whole += pool_chunk_bytes(vm->pool_index[i]->pages);
        size_t size = sizes[si], made = 0;
        unsigned char *m[1024];
        while (made < 1024 && (m[made] = js_realloc_raw(vm, NULL, 0, size)) != NULL) {
            memset(m[made], 0x40 + (int)(made & 15), size);
            made++;
        }
        CHECK(made * size > whole + room / 4); /* the rest from pages between those kept */
        CHECK(js_vm_held_bytes(vm) == h.live && h.worst <= limit);
        CHECK(spare_counted(vm));
        bool whole_blocks = true;
        for (size_t i = 0; i < made; i++) {
            if (!holds(m[i], 0x40 + (int)(i & 15), size))
                whole_blocks = false;
            js_realloc_raw(vm, m[i], size, 0);
        }
        CHECK(whole_blocks);
        for (size_t i = 0; i < n; i++)
            if (a[i])
                js_realloc_raw(vm, a[i], 32, 0);
        free(a);
        js_vm_free(vm);
        host_done(&h);
    }
}

/* ---- scripts ---- */

typedef struct {
    size_t live, worst, handed;
} Watch;

static void *watch_realloc(void *ud, void *ptr, size_t old_size, size_t new_size) {
    Watch *w = ud;
    if (new_size == 0) {
        if (ptr) {
            w->live -= old_size;
            free(ptr);
        }
        return NULL;
    }
    void *p = realloc(ptr, new_size);
    if (!p)
        return NULL;
    w->live = w->live - old_size + new_size;
    if (new_size > old_size)
        w->handed += new_size - old_size;
    if (w->live > w->worst)
        w->worst = w->live;
    return p;
}

/* Runs SRC as a module: RAN to its end, FAILED with an error, or THREW a string of its own (the
 * scripts here do that for a wrong result). Being out of memory throws an Error, always: FAILED. */
enum { FAILED, RAN, THREW };

static int run(JsContext *ctx, const char *src) {
    JsVm *vm = js_context_vm(ctx);
    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof(uint16_t) + 2);
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];
    const char *em;
    uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    free(u);
    if (!js_is_function(fn))
        return FAILED;
    js_gc_protect(vm, &fn);
    JsValue p = js_run_module(ctx, fn);
    js_gc_protect(vm, &p);
    js_run_jobs(ctx);
    int how = FAILED;
    if (js_is_promise(p) && js_promise_state(p) == 1)
        how = RAN;
    else if (js_is_promise(p) && js_is_string(js_promise_result(p)))
        how = THREW;
    js_gc_unprotect(vm, &p);
    js_gc_unprotect(vm, &fn);
    return how;
}

/* What a script lets go of goes back: to the pool for the next script, then to the host. */
static void test_release(void) {
    Watch w = {0, 0, 0};
    JsVmConfig cfg = {0};
    cfg.realloc_fn = watch_realloc;
    cfg.alloc_ud = &w;
    cfg.gc_threshold = 8u * 1024 * 1024; /* no collection of its own while the second script runs */
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    CHECK(vm && ctx);
    size_t held0 = js_vm_held_bytes(vm);
    CHECK(held0 == w.live);
    CHECK(js_vm_allocated_bytes(vm) <= held0);

    CHECK(RAN == run(ctx, "globalThis.keep = []; for (let i = 0; i < 60000; i++) keep.push({ a: i, b: [i] });"));
    size_t full = js_vm_held_bytes(vm);
    CHECK(full == w.live);
    CHECK(full > held0 + 4u * 1024 * 1024);

    CHECK(RAN == run(ctx, "globalThis.keep = null;"));
    js_gc_collect(vm);
    CHECK(js_vm_held_bytes(vm) == w.live);
    CHECK(spare_counted(vm));
#if !JS_ASAN
    /* over a megabyte of strings of every small size, out of the pages the objects left */
    size_t handed = w.handed;
    CHECK(RAN == run(ctx, "let l = null; for (let i = 0; i < 10000; i++) l = [l, 'x'.repeat(i % 100)];"
                   "globalThis.keep = l;"));
    CHECK(w.handed - handed < 256u * 1024);
    CHECK(RAN == run(ctx, "globalThis.keep = null;"));
#endif
    js_gc_collect(vm);
    js_gc_collect(vm);
    js_gc_collect(vm);
    CHECK(js_vm_held_bytes(vm) == w.live);
    CHECK(spare_counted(vm));
#if !JS_ASAN
    CHECK(js_vm_held_bytes(vm) < held0 + (full - held0) / 8);
#endif
    js_vm_free(vm);
    CHECK(w.live == 0);
}

/*
 * A script that runs out of memory, at one limit after another: so that the limit falls on every
 * kind of request in turn (a chunk for the pool, a large block, the cut of an error's frames).
 * Never more from the host than the limit, and nothing left behind. Limits too small for a
 * context are part of it: the VM and the context then fail to start, and leave nothing either.
 */
static void test_every_limit(void) {
    static const char *src =
        "let keep = [], n = 0;"
        "function deep(d) { return d ? deep(d - 1) : new Error('e'); }"
        "try {"
        "  for (let i = 0; ; i++) {"
        "    keep.push({ i, s: 'k' + i, a: [i, i + 1, i + 2], e: i % 5 ? null : deep(i % 9) });"
        "    if (i % 40 === 39) keep.push(new Array(40).fill(i));"
        "    if (i % 97 === 96) keep.push(/a+b/.exec('xaab' + i));"
        "    n = i;"
        "  }"
        "} catch (e) { keep = null; }"
        "const after = []; for (let i = 0; i < 300; i++) after.push({ i, t: 'v' + i });"
        "globalThis.count = n + after.length;";
    size_t over = 0, left = 0, ran = 0, started = 0;
    for (size_t limit = 60u * 1024; limit < 700u * 1024; limit += 1531) {
        Watch w = {0, 0, 0};
        JsVmConfig cfg = {0};
        cfg.realloc_fn = watch_realloc;
        cfg.alloc_ud = &w;
        cfg.heap_limit = limit;
        JsVm *vm = js_vm_new(&cfg);
        JsContext *ctx = vm ? js_context_new(vm) : NULL;
        if (ctx) {
            started++;
            if (run(ctx, src) == RAN)
                ran++;
            if (js_vm_held_bytes(vm) != w.live)
                over++;
        }
        js_vm_free(vm);
        if (w.worst > limit) {
            over++;
            fprintf(stderr, "limit %zu: the host handed out %zu\n", limit, w.worst);
        }
        if (w.live) {
            left++;
            fprintf(stderr, "limit %zu: %zu bytes left behind\n", limit, w.live);
        }
    }
    CHECK(over == 0);
    CHECK(left == 0);
    CHECK(started > 200); /* most of the limits are enough for a context */
    CHECK(ran > 100);     /* and many for the script to recover and finish */
}

/*
 * A block that grows is not a GC safe point, at the heap limit or anywhere: its owner may hold a
 * cell nothing roots yet (an array while its elements are allocated, a string while the atom
 * table grows for it). The limit refuses the block, garbage or no garbage; making a cell is
 * where the collection happens.
 */
static void test_growth_does_not_collect(void) {
    Watch w = {0, 0, 0};
    JsVmConfig cfg = {0};
    cfg.realloc_fn = watch_realloc;
    cfg.alloc_ud = &w;
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    CHECK(vm && ctx);
    size_t floor = js_vm_held_bytes(vm);
    js_vm_free(vm);

    cfg.heap_limit = floor + 400u * 1024;
    cfg.gc_threshold = 64u * 1024 * 1024; /* the limit's own pacing aside, no collection is due */
    vm = js_vm_new(&cfg);
    ctx = js_context_new(vm);
    CHECK(vm && ctx);
    CHECK(RAN == run(ctx, "for (let i = 0; i < 500; i++) [i, 'g' + i, { i }];"));
    size_t cells = js_gc_live_cells(vm);

    /* the room goes to large blocks, then to small ones of every size */
    enum { MAX_HELD = 4096 };
    static void *held[MAX_HELD];
    static size_t held_size[MAX_HELD];
    size_t n = 0;
    for (size_t size = 4096; size >= 16; size = size > 256 ? 256 : size - 16)
        for (void *p; n < MAX_HELD && (p = js_realloc_raw(vm, NULL, 0, size)) != NULL; n++) {
            held[n] = p;
            held_size[n] = size;
        }
    CHECK(n > 0 && n < MAX_HELD);
    CHECK(js_realloc_raw(vm, NULL, 0, 4096) == NULL);
    CHECK(js_realloc_raw(vm, held[0], 4096, 3u * 4096) == NULL);
    CHECK(js_gc_live_cells(vm) == cells); /* refused, and nothing collected for it */

    /* a cell is refused too, collects, and has the garbage's room */
    static const uint16_t units[] = {'c', 'e', 'l', 'l'};
    JsValue str = js_string_new(vm, units, 4);
    CHECK(js_is_string(str));
    CHECK(js_gc_live_cells(vm) < cells);
    CHECK(w.live == js_vm_held_bytes(vm) && w.worst <= cfg.heap_limit);
    for (size_t i = 0; i < n; i++)
        js_realloc_raw(vm, held[i], held_size[i], 0);
    js_vm_free(vm);
    CHECK(w.live == 0);
}

/*
 * Garbage with buffers of every size, in heaps from too small to roomy: the script finishes with
 * the right answer or runs out of memory, and never sees an object whose memory went to
 * another. (It did, before growing a block stopped being a safe point: the array of
 * `new Array(n).fill(i)` was collected while its elements were allocated at the limit.)
 */
static void test_garbage_at_every_limit(void) {
    static const char *src =
        "const keep = []; let sum = 0, want = 0;"
        "for (let i = 0; i < 1200; i++) {"
        "  const a = new Array(1 + i % 700).fill(i);"
        "  const s = 'x'.repeat(1 + (i * 7) % 1500);"
        "  const o = {}; for (let k = 0; k < i % 30; k++) o['k' + k] = k;"
        "  const m = new Map(); for (let k = 0; k < i % 20; k++) m.set(k, a);"
        "  if (a.length !== 1 + i % 700 || a[a.length - 1] !== i || a[0] !== i) throw 'array';"
        "  if (s.length !== 1 + (i * 7) % 1500 || s[s.length - 1] !== 'x') throw 'string';"
        "  if (Object.keys(o).length !== i % 30 || (i % 30 && o.k0 !== 0)) throw 'object';"
        "  if (m.size !== i % 20 || (i % 20 && m.get(0) !== a)) throw 'map';"
        "  sum += a.length + s.length + m.size;"
        "  want += 1 + i % 700 + 1 + (i * 7) % 1500 + i % 20;"
        "  if (i % 50 === 0) keep.push([i, s.slice(0, 20)]);"
        "  if (keep.length > 10 && keep.shift()[0] !== i - 500) throw 'kept';"
        "}"
        "if (sum !== want) throw 'sum';";
    size_t ran = 0, threw = 0, over = 0, left = 0;
    for (size_t limit = 150u * 1024; limit < 600u * 1024; limit += 6151) {
        Watch w = {0, 0, 0};
        JsVmConfig cfg = {0};
        cfg.realloc_fn = watch_realloc;
        cfg.alloc_ud = &w;
        cfg.heap_limit = limit;
        JsVm *vm = js_vm_new(&cfg);
        JsContext *ctx = vm ? js_context_new(vm) : NULL;
        if (ctx) {
            int how = run(ctx, src);
            if (how == RAN)
                ran++;
            if (how == THREW) {
                threw++;
                fprintf(stderr, "limit %zu: a wrong result\n", limit);
            }
        }
        js_vm_free(vm);
        if (w.worst > limit)
            over++;
        if (w.live)
            left++;
    }
    CHECK(threw == 0);
    CHECK(over == 0);
    CHECK(left == 0);
    CHECK(ran > 20); /* the garbage is collected in time for the script to go on */
}

int main(void) {
    static const size_t leads[] = {ANYWHERE, 0, 16, 32, 48, 1024, PAGE - 16};
    for (size_t i = 0; i < sizeof leads / sizeof leads[0]; i++) {
        test_blocks(leads[i]);
        test_limit(leads[i]);
        test_runs(leads[i]);
    }
    test_release();
    test_every_limit();
    test_growth_does_not_collect();
    test_garbage_at_every_limit();
    if (checks_failed) {
        fprintf(stderr, "%d/%d pool checks FAILED\n", checks_failed, checks_run);
        return 1;
    }
    printf("all %d pool checks passed\n", checks_run);
    return 0;
}
