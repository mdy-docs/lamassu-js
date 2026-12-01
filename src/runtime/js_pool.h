/*
 * The small-block pool: where the VM keeps its blocks of JS_POOL_MAX bytes or fewer, and those up
 * to a chunk's size that fit its pages well.
 *
 * A script's heap is mostly small blocks (a cell, a property map's entries, an array's first
 * elements), and a general allocator pays for each of them with a header, a search and, freed
 * one at a time by the sweep, a coalesce. Here the host allocator is asked for chunks of pages
 * and for the large blocks only; a small block is the head of a list.
 *
 *   - A page is JS_POOL_PAGE bytes at an address that is a multiple of it, so a block finds its
 *     page by masking its own address. It serves one size class at a time: blocks of 16 * cls
 *     bytes, handed out from its untouched part and then from the list of those given back.
 *   - A page whose last block is given back is empty, and any class may take it, or a run.
 *   - A chunk is a run of pages from the host, at most 32, with a bit for each page that is
 *     empty. One whose pages are all empty goes back to the host: at once when the heap limit is
 *     in the way of a request (pool_release), otherwise when it has stood empty from one
 *     collection to the next (js_pool_trim).
 *   - A run is a block of more than JS_POOL_MAX bytes on empty pages next to each other in one
 *     chunk, starting where a page's first block would (its page says cls 0 and how many pages
 *     it has). A block of that size takes one when it wastes no more than a quarter of the pages
 *     (pool_fits), or whenever the heap limit would refuse it the host's memory: the pages a
 *     chunk keeps for the blocks still in it are then not lost to the rest.
 *
 * Where a page or a run comes from decides whether chunks can go back to the host, since one
 * block in use keeps a whole chunk: a page is taken from a chunk already in use before an empty
 * one, and from the shortest run of empty pages that will do, so that the long runs stay for the
 * blocks that need them and empty chunks stay empty. Chunks are listed by their longest run for
 * that (pool_bucket). Blocks are never moved, so what this leaves is the memory between blocks
 * that live: no request larger than a chunk can be served from it.
 *
 * Which blocks are the pool's: one of JS_POOL_MAX bytes or fewer always is, and its page says
 * whether it is a run (cls 0) or in a class. A larger one is a run only if it starts where a run
 * starts in a page (JS_POOL_HEAD past a multiple of JS_POOL_PAGE) and that page is in a chunk,
 * which pool_index (the chunks by address) answers for the few host blocks that start there.
 *
 * The host therefore sees chunks, the index and large blocks, each freed with its exact size as
 * before, and vm->bytes_held counts them: that is what heap_limit caps, so the limit bounds what
 * the host hands out, the pool's unused room included. vm->bytes_live goes on counting the bytes
 * asked for, which is what paces the collector.
 *
 * Under the address sanitizer a block's bytes beyond those asked for are poisoned, a freed block
 * is poisoned and kept out of use until JS_POOL_QUARANTINE bytes have been freed after it, and a
 * new block is filled with 0xa5: a read or write of a freed cell, an overrun and a field never
 * set are reported as they are for a block of the host's.
 *
 * Included by js_vm.c alone: the allocator's one choke point (realloc_impl) is the only caller.
 */
#ifndef LAMASSU_JS_POOL_H
#define LAMASSU_JS_POOL_H

#include "lamassu_internal.h"

#define JS_POOL_PAGE 2048u
/* A chunk is a quarter of the pages the pool already has, within these bounds: a small heap is
 * not charged for a large one's chunk, and a large heap does not ask the host page by page. Its
 * empty pages are bits of a 32-bit word, so JS_POOL_CHUNK_MAX is 32 at most. */
#define JS_POOL_CHUNK_MIN 4u
#define JS_POOL_CHUNK_MAX 32u
#define JS_POOL_QUARANTINE ((size_t)1 << 20)

/* The paths every allocation takes (a small block made or freed), inlined into realloc_impl as
 * they were before runs: called, they cost the allocation benchmarks 5 to 10%. */
#if defined(__GNUC__) || defined(__clang__)
#define JS_POOL_HOT inline __attribute__((always_inline))
#else
#define JS_POOL_HOT inline
#endif

typedef struct JsPoolChunk {
    struct JsPoolChunk *next, *prev; /* its list: vm->pool_bucket[list] or vm->pool_whole */
    void *base;                      /* what the host handed out: pool_chunk_bytes(pages) bytes */
    char *first;                     /* its first page */
    uint32_t pages;
    uint32_t empty; /* bit i: page i is empty */
    uint8_t list;   /* 0: none (no page empty), 1 to 32: pool_bucket[list], JS_POOL_WHOLE */
    bool idle;      /* every page was empty at the last collection, and none was taken since */
} JsPoolChunk;

#define JS_POOL_WHOLE 33u

typedef struct JsPoolPage {
    struct JsPoolPage *next, *prev; /* its class's vm->pool_avail list */
    JsPoolChunk *chunk;
    void *free;     /* blocks given back, linked through their first word */
    uint16_t fresh; /* offset of the part never handed out; a run: its pages */
    uint16_t used;  /* blocks in use */
    uint16_t cls;   /* blocks are 16 * cls bytes; 0: the page starts a run */
} JsPoolPage;

/* The first block's offset: the page header, rounded up so that every block is 16-aligned */
#define JS_POOL_HEAD ((sizeof(JsPoolPage) + 15u) & ~(size_t)15u)
/* The largest run */
#define JS_POOL_RUN_MAX ((size_t)JS_POOL_CHUNK_MAX * JS_POOL_PAGE - JS_POOL_HEAD)

#if JS_ASAN
void __asan_poison_memory_region(void const volatile *addr, size_t size);
void __asan_unpoison_memory_region(void const volatile *addr, size_t size);
#define JS_POOL_POISON(p, n) __asan_poison_memory_region((p), (n))
#define JS_POOL_UNPOISON(p, n) __asan_unpoison_memory_region((p), (n))
#else
#define JS_POOL_POISON(p, n) ((void)(p), (void)(n))
#define JS_POOL_UNPOISON(p, n) ((void)(p), (void)(n))
#endif

static size_t pool_class(size_t size) {
    return (size + 15u) >> 4;
}

static JsPoolPage *pool_page_of(const void *p) {
    return (JsPoolPage *)((uintptr_t)p & ~(uintptr_t)(JS_POOL_PAGE - 1u));
}

/* The pages a run of SIZE bytes takes */
static uint32_t pool_run_pages(size_t size) {
    return (uint32_t)((size + JS_POOL_HEAD + JS_POOL_PAGE - 1u) / JS_POOL_PAGE);
}

/* A run of SIZE bytes wastes no more than a quarter of its pages */
static bool pool_fits(size_t size) {
    return (size + JS_POOL_HEAD) * 4u >= (size_t)pool_run_pages(size) * JS_POOL_PAGE * 3u;
}

/* The bytes of the block at P that are its own (the pool's blocks only) */
#if JS_ASAN
static size_t pool_block_bytes(const void *p) {
    const JsPoolPage *pg = pool_page_of(p);
    return pg->cls ? (size_t)pg->cls << 4 : (size_t)pg->fresh * JS_POOL_PAGE - JS_POOL_HEAD;
}
#endif

/*
 * What the host is asked for to get PAGES pages: one page more, since the host's block starts
 * where it likes and the pages must start on a multiple of JS_POOL_PAGE. Whatever the start,
 * the block has room for the pages and, before or after them, for the chunk's header.
 */
static size_t pool_chunk_bytes(uint32_t pages) {
    return ((size_t)pages + 1u) * JS_POOL_PAGE;
}

static JsPoolPage *pool_chunk_page(const JsPoolChunk *ch, uint32_t i) {
    return (JsPoolPage *)(ch->first + (size_t)i * JS_POOL_PAGE);
}

static uint32_t pool_page_index(const JsPoolPage *pg) {
    return (uint32_t)(((const char *)pg - pg->chunk->first) / JS_POOL_PAGE);
}

/* ---- runs of empty pages: bits of a chunk's empty word ---- */

static uint32_t pool_all(uint32_t pages) {
    return pages >= 32u ? 0xFFFFFFFFu : (1u << pages) - 1u;
}

static uint32_t pool_bits(uint32_t from, uint32_t n) {
    return pool_all(n) << from;
}

/* The longest run of set bits in M */
static uint32_t pool_longest(uint32_t m) {
    uint32_t n = 0;
    while (m) {
        m &= m << 1;
        n++;
    }
    return n;
}

/* Where the shortest run of set bits in M that is K long or more starts (M has one) */
static uint32_t pool_fit(uint32_t m, uint32_t k) {
    uint64_t x = m;
    uint32_t at = 0, best = 0, best_len = 64;
    while (x) {
        uint32_t skip = (uint32_t)__builtin_ctzll(x);
        x >>= skip;
        at += skip;
        uint32_t len = (uint32_t)__builtin_ctzll(~x); /* x < 2^32: ~x has a bit */
        if (len >= k && len < best_len) {
            best = at;
            best_len = len;
        }
        x >>= len;
        at += len;
    }
    return best;
}

/* ---- chunk lists ---- */

static JsPoolChunk **pool_list_head(JsVm *vm, uint32_t list) {
    return list == JS_POOL_WHOLE ? &vm->pool_whole : &vm->pool_bucket[list];
}

static void pool_unlist(JsVm *vm, JsPoolChunk *ch) {
    if (!ch->list)
        return;
    JsPoolChunk **head = pool_list_head(vm, ch->list);
    if (ch->prev)
        ch->prev->next = ch->next;
    else
        *head = ch->next;
    if (ch->next)
        ch->next->prev = ch->prev;
    if (ch->list != JS_POOL_WHOLE && !vm->pool_bucket[ch->list])
        vm->pool_bucket_bits &= ~((uint64_t)1 << ch->list);
    ch->list = 0;
}

/* The chunk's empty pages have changed: it goes on the list they put it on. */
static void pool_relist(JsVm *vm, JsPoolChunk *ch) {
    uint32_t list = ch->empty == pool_all(ch->pages) ? JS_POOL_WHOLE : pool_longest(ch->empty);
    if (list == ch->list)
        return;
    pool_unlist(vm, ch);
    if (!list)
        return;
    JsPoolChunk **head = pool_list_head(vm, list);
    ch->prev = NULL;
    ch->next = *head;
    if (*head)
        (*head)->prev = ch;
    *head = ch;
    ch->list = (uint8_t)list;
    if (list != JS_POOL_WHOLE)
        vm->pool_bucket_bits |= (uint64_t)1 << list;
}

/* A chunk with K empty pages next to each other, and where they start: one already in use first,
 * the one whose longest run is shortest, then an empty one. */
static bool pool_find(const JsVm *vm, uint32_t k, JsPoolChunk **ch_out, uint32_t *at) {
    uint64_t bits = vm->pool_bucket_bits & ~(((uint64_t)1 << k) - 1u);
    if (bits) {
        JsPoolChunk *ch = vm->pool_bucket[__builtin_ctzll(bits)];
        *ch_out = ch;
        *at = pool_fit(ch->empty, k);
        return true;
    }
    for (JsPoolChunk *ch = vm->pool_whole; ch; ch = ch->next) {
        if (ch->pages >= k) {
            *ch_out = ch;
            *at = 0;
            return true;
        }
    }
    return false;
}

/* N pages from AT in CH are taken. */
static void pool_take_pages(JsVm *vm, JsPoolChunk *ch, uint32_t at, uint32_t n) {
    ch->empty &= ~pool_bits(at, n);
    vm->pool_spare -= (size_t)n * JS_POOL_PAGE;
    ch->idle = false;
    pool_relist(vm, ch);
}

/* N pages from AT in CH are empty again. */
static void pool_give_pages(JsVm *vm, JsPoolChunk *ch, uint32_t at, uint32_t n) {
    for (uint32_t i = at; i < at + n; i++) { /* a run's block covered the headers after its first */
        JS_POOL_UNPOISON(pool_chunk_page(ch, i), JS_POOL_HEAD);
        JS_POOL_POISON((char *)pool_chunk_page(ch, i) + JS_POOL_HEAD, JS_POOL_PAGE - JS_POOL_HEAD);
    }
    ch->empty |= pool_bits(at, n);
    vm->pool_spare += (size_t)n * JS_POOL_PAGE;
    pool_relist(vm, ch);
}

/* ---- the index: chunks by address ---- */

/* Where a chunk whose first page is at FIRST goes in the index */
static uint32_t pool_index_at(const JsVm *vm, const char *first) {
    uint32_t lo = 0, hi = vm->pool_index_n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if ((uintptr_t)vm->pool_index[mid]->first < (uintptr_t)first)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* The bytes a larger index would take, when one more chunk does not fit the one there is. It
 * does not shrink when chunks go back: that would be an allocation in the collector (js_pool_trim),
 * for a few bytes a chunk. pool_release gives it back with the last chunk. */
static size_t pool_index_need(const JsVm *vm) {
    if (vm->pool_index_n < vm->pool_index_cap)
        return 0;
    /* 512 bytes first: a large block like the chunks (32 bytes or more per chunk of a few KB) */
    return vm->pool_index_cap ? (size_t)vm->pool_index_cap * 2u * sizeof(JsPoolChunk *) : 512u;
}

/* A block of more than JS_POOL_MAX bytes at P is a run (else the host's). */
static bool pool_owns(const JsVm *vm, const void *p) {
    if (((uintptr_t)p & (JS_POOL_PAGE - 1u)) != JS_POOL_HEAD)
        return false;
    const char *pg = (const char *)pool_page_of(p);
    uint32_t i = pool_index_at(vm, pg);
    if (i < vm->pool_index_n && vm->pool_index[i]->first == pg)
        return true;
    if (!i)
        return false;
    const JsPoolChunk *ch = vm->pool_index[i - 1];
    return (uintptr_t)pg < (uintptr_t)(ch->first + (size_t)ch->pages * JS_POOL_PAGE);
}

/* ---- chunks ---- */

/* A new chunk from the host, its pages empty. */
static bool pool_grow(JsVm *vm) {
    uint32_t n = vm->pool_pages / 4;
    if (n < JS_POOL_CHUNK_MIN)
        n = JS_POOL_CHUNK_MIN;
    if (n > JS_POOL_CHUNK_MAX)
        n = JS_POOL_CHUNK_MAX;
    size_t index_bytes = pool_index_need(vm);
    if (vm->heap_limit) {
        /* Near the limit a chunk takes a quarter of what is left at most, so that the large
         * blocks still have room; one page (which the caller has checked fits) at least. */
        size_t room = vm->heap_limit > vm->bytes_held ? vm->heap_limit - vm->bytes_held : 0;
        room = room > index_bytes ? room - index_bytes : 0;
        while (n > 1 && pool_chunk_bytes(n) > room / 4)
            n >>= 1;
    }
    if (index_bytes) {
        JsPoolChunk **ix = vm->realloc_fn(vm->alloc_ud, NULL, 0, index_bytes);
        if (!ix)
            return false;
        if (vm->pool_index_n)
            memcpy(ix, vm->pool_index, vm->pool_index_n * sizeof *ix);
        if (vm->pool_index_cap)
            vm->realloc_fn(vm->alloc_ud, vm->pool_index, vm->pool_index_cap * sizeof *ix, 0);
        vm->bytes_held = vm->bytes_held - vm->pool_index_cap * sizeof *ix + index_bytes;
        vm->pool_index = ix;
        vm->pool_index_cap = (uint32_t)(index_bytes / sizeof *ix);
    }
    char *base = vm->realloc_fn(vm->alloc_ud, NULL, 0, pool_chunk_bytes(n));
    if (!base && n > 1) {
        n = 1;
        base = vm->realloc_fn(vm->alloc_ud, NULL, 0, pool_chunk_bytes(n));
    }
    if (!base)
        return false;
    /* The pages start at the first multiple of JS_POOL_PAGE, LEAD bytes in, which leaves
     * JS_POOL_PAGE - LEAD bytes after them. The header goes before them where it fits, and
     * otherwise after them, where more than JS_POOL_PAGE - sizeof(JsPoolChunk) bytes are left. */
    size_t lead = (size_t)(0u - (uintptr_t)base) & (JS_POOL_PAGE - 1u);
    char *first = base + lead;
    void *at = lead >= sizeof(JsPoolChunk) ? base : first + (size_t)n * JS_POOL_PAGE;
    JsPoolChunk *ch = at;
    ch->base = base;
    ch->first = first;
    ch->pages = n;
    ch->empty = pool_all(n);
    ch->list = 0;
    ch->idle = false;
    uint32_t i = pool_index_at(vm, first);
    memmove(vm->pool_index + i + 1, vm->pool_index + i, (vm->pool_index_n - i) * sizeof ch);
    vm->pool_index[i] = ch;
    vm->pool_index_n++;
    vm->pool_pages += n;
    vm->pool_spare += (size_t)n * JS_POOL_PAGE;
    vm->bytes_held += pool_chunk_bytes(n);
    for (uint32_t p = 0; p < n; p++)
        JS_POOL_POISON((char *)pool_chunk_page(ch, p) + JS_POOL_HEAD, JS_POOL_PAGE - JS_POOL_HEAD);
    pool_relist(vm, ch);
    return true;
}

/* A chunk whose pages are all empty, at I in the index, goes back to the host. */
static void pool_drop(JsVm *vm, uint32_t i) {
    JsPoolChunk *ch = vm->pool_index[i];
    void *base = ch->base;
    uint32_t pages = ch->pages;
    pool_unlist(vm, ch);
    memmove(vm->pool_index + i, vm->pool_index + i + 1, (vm->pool_index_n - i - 1) * sizeof ch);
    vm->pool_index_n--;
    vm->pool_pages -= pages;
    vm->pool_spare -= (size_t)__builtin_popcount(ch->empty) * JS_POOL_PAGE;
    vm->bytes_held -= pool_chunk_bytes(pages);
    JS_POOL_UNPOISON(base, pool_chunk_bytes(pages));
    vm->realloc_fn(vm->alloc_ud, base, pool_chunk_bytes(pages), 0); /* the header goes with it */
}

/* ---- blocks ---- */

/* A block of class CLS can be had without asking the host for anything. */
static bool pool_has_room(const JsVm *vm, size_t cls) {
    return vm->pool_avail[cls] || vm->pool_bucket_bits || vm->pool_whole;
}

static void pool_unlink(JsPoolPage **head, JsPoolPage *pg) {
    if (pg->prev)
        pg->prev->next = pg->next;
    else
        *head = pg->next;
    if (pg->next)
        pg->next->prev = pg->prev;
}

static void pool_push(JsPoolPage **head, JsPoolPage *pg) {
    pg->prev = NULL;
    pg->next = *head;
    if (*head)
        (*head)->prev = pg;
    *head = pg;
}

/* A page with no room left: nothing given back, and the untouched part shorter than a block. */
static bool pool_page_full(const JsPoolPage *pg) {
    return !pg->free && (size_t)pg->fresh + ((size_t)pg->cls << 4) > JS_POOL_PAGE;
}

/* An empty page for class CLS, first on its list; NULL when the host has no chunk to give.
 * Out of line: once a page's worth of blocks, and it searches. */
static JS_NOINLINE JsPoolPage *pool_new_page(JsVm *vm, size_t cls) {
    JsPoolChunk *ch;
    uint32_t at;
    if (!pool_find(vm, 1, &ch, &at)) {
        if (!pool_grow(vm) || !pool_find(vm, 1, &ch, &at))
            return NULL;
    }
    pool_take_pages(vm, ch, at, 1);
    JsPoolPage *pg = pool_chunk_page(ch, at);
    pg->chunk = ch;
    pg->free = NULL;
    pg->fresh = (uint16_t)JS_POOL_HEAD;
    pg->used = 0;
    pg->cls = (uint16_t)cls;
    pool_push(&vm->pool_avail[cls], pg);
    return pg;
}

/* A block for SIZE bytes (1 to JS_POOL_MAX); NULL when the host has no chunk to give. */
static JS_POOL_HOT void *pool_take(JsVm *vm, size_t size) {
    size_t cls = pool_class(size), bsz = cls << 4;
    JsPoolPage *pg = vm->pool_avail[cls];
    if (!pg && !(pg = pool_new_page(vm, cls)))
        return NULL;
    void *p = pg->free;
    if (p) {
        JS_POOL_UNPOISON(p, bsz);
        pg->free = *(void **)p;
    } else {
        p = (char *)pg + pg->fresh;
        pg->fresh = (uint16_t)(pg->fresh + bsz);
        JS_POOL_UNPOISON(p, bsz);
    }
    pg->used++;
    if (pool_page_full(pg))
        pool_unlink(&vm->pool_avail[cls], pg);
#if JS_ASAN
    memset(p, 0xa5, bsz);
    JS_POOL_POISON((char *)p + size, bsz - size);
#endif
    return p;
}

/* A run for SIZE bytes on the K pages from AT in CH */
static void *pool_run_take(JsVm *vm, JsPoolChunk *ch, uint32_t at, uint32_t k, size_t size) {
    pool_take_pages(vm, ch, at, k);
    JsPoolPage *pg = pool_chunk_page(ch, at);
    pg->chunk = ch;
    pg->free = NULL;
    pg->fresh = (uint16_t)k;
    pg->used = 1;
    pg->cls = 0;
    char *p = (char *)pg + JS_POOL_HEAD;
    for (uint32_t i = 1; i < k; i++) /* the pages after the first are the block's, headers and all */
        JS_POOL_UNPOISON(pool_chunk_page(ch, at + i), JS_POOL_HEAD);
    JS_POOL_UNPOISON(p, size);
#if JS_ASAN
    memset(p, 0xa5, size);
#endif
    return p;
}

/* The run's pages are empty again. */
static void pool_run_give(JsVm *vm, void *p) {
    JsPoolPage *pg = pool_page_of(p);
    JsPoolChunk *ch = pg->chunk;
    pool_give_pages(vm, ch, pool_page_index(pg), pg->fresh);
}

/* The run at P, of K pages, keeps N of them (N <= K, 1 at least), or takes the pages after it to
 * have N (they are empty: pool_run_room). */
static void pool_run_resize(JsVm *vm, void *p, uint32_t n) {
    JsPoolPage *pg = pool_page_of(p);
    JsPoolChunk *ch = pg->chunk;
    uint32_t at = pool_page_index(pg), k = pg->fresh;
    if (n < k)
        pool_give_pages(vm, ch, at + n, k - n);
    else if (n > k) {
        pool_take_pages(vm, ch, at + k, n - k);
        for (uint32_t i = k; i < n; i++)
            JS_POOL_UNPOISON(pool_chunk_page(ch, at + i), JS_POOL_HEAD);
    }
    pg->fresh = (uint16_t)n;
}

/* The run at P can have N pages where it is. */
static bool pool_run_room(const void *p, uint32_t n) {
    const JsPoolPage *pg = pool_page_of(p);
    const JsPoolChunk *ch = pg->chunk;
    uint32_t at = pool_page_index(pg), k = pg->fresh;
    if (n <= k)
        return true;
    return at + n <= ch->pages && (ch->empty & pool_bits(at + k, n - k)) == pool_bits(at + k, n - k);
}

/* The page PG of class CLS has no block in use: it goes back to its chunk. */
static JS_NOINLINE void pool_page_emptied(JsVm *vm, JsPoolPage *pg, size_t cls, bool was_full) {
    if (!was_full)
        pool_unlink(&vm->pool_avail[cls], pg);
    pool_give_pages(vm, pg->chunk, pool_page_index(pg), 1);
}

static JS_NOINLINE void pool_run_free(JsVm *vm, void *p) {
    pool_run_give(vm, p);
}

/* The block goes back to its page, and the page, emptied, to its chunk. */
static void pool_give(JsVm *vm, void *p) {
    JsPoolPage *pg = pool_page_of(p);
    size_t cls = pg->cls;
    if (JS_UNLIKELY(!cls)) {
        pool_run_free(vm, p);
        return;
    }
    bool was_full = pool_page_full(pg);
    JS_POOL_UNPOISON(p, sizeof(void *));
    *(void **)p = pg->free;
    JS_POOL_POISON(p, sizeof(void *));
    pg->free = p;
    if (--pg->used == 0)
        pool_page_emptied(vm, pg, cls, was_full);
    else if (was_full)
        pool_push(&vm->pool_avail[cls], pg);
}

#if JS_ASAN
/* The oldest block in quarantine goes back to its page. */
static void pool_quarantine_pop(JsVm *vm) {
    void *p = vm->pool_q_head;
    JS_POOL_UNPOISON(p, sizeof(void *));
    vm->pool_q_head = *(void **)p;
    JS_POOL_POISON(p, sizeof(void *));
    if (!vm->pool_q_head)
        vm->pool_q_tail = NULL;
    vm->pool_q_bytes -= pool_block_bytes(p);
    pool_give(vm, p);
}
#endif

/* Blocks waiting in quarantine go back to their pages now (the heap limit is in the way, or the
 * VM is going). Nothing to do without the address sanitizer: there is no quarantine. */
static void pool_flush(JsVm *vm) {
#if JS_ASAN
    while (vm->pool_q_head)
        pool_quarantine_pop(vm);
#else
    (void)vm;
#endif
}

/* The pool's block of SIZE bytes is free. */
static void pool_free(JsVm *vm, void *p, size_t size) {
#if JS_ASAN
    size_t bsz = pool_block_bytes(p);
    memset(p, 0xdd, size); /* reported when SIZE is more than the block was asked for */
    JS_POOL_UNPOISON(p, bsz);
    *(void **)p = NULL;
    JS_POOL_POISON(p, bsz);
    if (vm->pool_q_tail) {
        JS_POOL_UNPOISON(vm->pool_q_tail, sizeof(void *));
        *(void **)vm->pool_q_tail = p;
        JS_POOL_POISON(vm->pool_q_tail, sizeof(void *));
    } else {
        vm->pool_q_head = p;
    }
    vm->pool_q_tail = p;
    vm->pool_q_bytes += bsz;
    while (vm->pool_q_bytes > JS_POOL_QUARANTINE)
        pool_quarantine_pop(vm);
#else
    (void)size;
    pool_give(vm, p);
#endif
}

/* Every chunk with nothing in use goes back to the host; with no chunk left, the index. */
static void pool_release(JsVm *vm) {
    pool_flush(vm);
    for (uint32_t i = vm->pool_index_n; i-- > 0;) {
        JsPoolChunk *ch = vm->pool_index[i];
        if (ch->empty == pool_all(ch->pages))
            pool_drop(vm, i);
    }
    if (!vm->pool_index_n && vm->pool_index_cap) {
        vm->realloc_fn(vm->alloc_ud, vm->pool_index, vm->pool_index_cap * sizeof *vm->pool_index, 0);
        vm->bytes_held -= vm->pool_index_cap * sizeof *vm->pool_index;
        vm->pool_index = NULL;
        vm->pool_index_cap = 0;
    }
}

void js_pool_trim(JsVm *vm) {
    for (uint32_t i = vm->pool_index_n; i-- > 0;) {
        JsPoolChunk *ch = vm->pool_index[i];
        if (ch->empty != pool_all(ch->pages))
            ch->idle = false;
        else if (!ch->idle)
            ch->idle = true;
        else
            pool_drop(vm, i);
    }
}

/* ---- realloc ---- */

enum { POOL_NONE, POOL_SMALL, POOL_RUN, POOL_HOST };

/* Whose the block at PTR of SIZE bytes is */
static int pool_kind(const JsVm *vm, const void *ptr, size_t size) {
    if (!ptr)
        return POOL_NONE;
    if (size <= JS_POOL_MAX)
        return pool_page_of(ptr)->cls ? POOL_SMALL : POOL_RUN;
    return pool_owns(vm, ptr) ? POOL_RUN : POOL_HOST;
}

enum { PLAN_KEEP, PLAN_SMALL, PLAN_RUN, PLAN_HOST, PLAN_HOST_RESIZE };

typedef struct {
    int how;
    int kind;        /* the old block's */
    uint32_t pages;  /* PLAN_KEEP of a run: the pages it keeps; PLAN_RUN: the pages it takes */
    JsPoolChunk *ch; /* PLAN_RUN: where */
    uint32_t at;
    size_t need;     /* what the host has to hand out for it (pool_need) */
} PoolPlan;

/*
 * Where the block at PTR (NULL: a new one) of OLD_SIZE bytes goes to have NEW_SIZE (not 0), and
 * what the host has to hand out for it: nothing when the pool has the room, a chunk of one page
 * (and a larger index, if it needs one) when a small block has none, and for a host block its
 * size, or its growth. TIGHT: the heap limit refuses the host's memory, so a run is taken however
 * well it fits. pool_need measures a plan against the limit and pool_realloc carries it out, on
 * the same state.
 */
static PoolPlan pool_plan(const JsVm *vm, void *ptr, size_t old_size, size_t new_size, bool tight) {
    PoolPlan pl = {0};
    pl.kind = pool_kind(vm, ptr, old_size);
    if (new_size <= JS_POOL_MAX) {
        size_t want = pool_class(new_size);
        if (pl.kind == POOL_SMALL) {
            /* In its block while that is the right class for it. A block that has become too
             * large for its contents moves to a smaller one where the pool has one to give, and
             * stays otherwise: its page knows its class, whatever size it is freed with. */
            size_t have = pool_page_of(ptr)->cls;
            if (want == have || (want < have && !pool_has_room(vm, want))) {
                pl.how = PLAN_KEEP;
                return pl;
            }
        } else if (pl.kind == POOL_RUN && !pool_has_room(vm, want)) {
            pl.how = PLAN_KEEP; /* on its first page alone */
            pl.pages = 1;
            return pl;
        }
        pl.how = PLAN_SMALL;
        pl.need = pool_has_room(vm, want) ? 0 : pool_chunk_bytes(1) + pool_index_need(vm);
        return pl;
    }
    uint32_t k = new_size <= JS_POOL_RUN_MAX ? pool_run_pages(new_size) : 0;
    if (pl.kind == POOL_RUN && k && pool_run_room(ptr, k)) {
        pl.how = PLAN_KEEP;
        pl.pages = k;
        return pl;
    }
    if (k && (tight || pool_fits(new_size)) && pool_find(vm, k, &pl.ch, &pl.at)) {
        pl.how = PLAN_RUN;
        pl.pages = k;
        return pl;
    }
    if (pl.kind == POOL_HOST) {
        pl.how = PLAN_HOST_RESIZE;
        pl.need = new_size > old_size ? new_size - old_size : 0;
        return pl;
    }
    pl.how = PLAN_HOST;
    pl.need = new_size;
    return pl;
}

static size_t pool_need(const JsVm *vm, void *ptr, size_t old_size, size_t new_size, bool tight) {
    return pool_plan(vm, ptr, old_size, new_size, tight).need;
}

/*
 * realloc over the pool and the host: NEW_SIZE 0 frees, PTR NULL allocates. A failure leaves the
 * old block as it was. A large block made small has to move into the pool and so, alone among
 * the shrinks, can fail (with no room in the pool and none under the limit for a chunk).
 */
static JS_NOINLINE void *pool_realloc_any(JsVm *vm, void *ptr, size_t old_size, size_t new_size,
                                          bool tight) {
    if (!ptr)
        old_size = 0;
    if (!new_size) {
        int kind = pool_kind(vm, ptr, old_size);
        if (kind == POOL_HOST) {
            vm->realloc_fn(vm->alloc_ud, ptr, old_size, 0);
            vm->bytes_held -= old_size;
        } else if (kind != POOL_NONE) {
            pool_free(vm, ptr, old_size);
        }
        return NULL;
    }
    PoolPlan pl = pool_plan(vm, ptr, old_size, new_size, tight);
    void *np;
    switch (pl.how) {
    case PLAN_KEEP:
        if (pl.kind == POOL_RUN)
            pool_run_resize(vm, ptr, pl.pages);
#if JS_ASAN
        {
            size_t have = pool_block_bytes(ptr);
            JS_POOL_UNPOISON(ptr, have);
            if (new_size > old_size)
                memset((char *)ptr + old_size, 0xa5, new_size - old_size);
            JS_POOL_POISON((char *)ptr + new_size, have - new_size);
        }
#endif
        return ptr;
    case PLAN_HOST_RESIZE:
        np = vm->realloc_fn(vm->alloc_ud, ptr, old_size, new_size);
        if (np)
            vm->bytes_held = vm->bytes_held - old_size + new_size;
        return np;
    case PLAN_SMALL:
        np = pool_take(vm, new_size);
        break;
    case PLAN_RUN:
        np = pool_run_take(vm, pl.ch, pl.at, pl.pages, new_size);
        break;
    default:
        np = vm->realloc_fn(vm->alloc_ud, NULL, 0, new_size);
        if (np)
            vm->bytes_held += new_size;
        break;
    }
    if (!np)
        return NULL;
    if (ptr) {
        memcpy(np, ptr, old_size < new_size ? old_size : new_size);
        if (pl.kind == POOL_HOST) {
            vm->realloc_fn(vm->alloc_ud, ptr, old_size, 0);
            vm->bytes_held -= old_size;
        } else {
            pool_free(vm, ptr, old_size);
        }
    }
    return np;
}


static JS_POOL_HOT void *pool_realloc(JsVm *vm, void *ptr, size_t old_size, size_t new_size,
                                       bool tight) {
    /* most of what the VM asks for: a small block made, and one freed (pool_give tells a run) */
    if (!ptr) {
        if (new_size && new_size <= JS_POOL_MAX)
            return pool_take(vm, new_size);
    } else if (!new_size && old_size <= JS_POOL_MAX) {
        pool_free(vm, ptr, old_size);
        return NULL;
    }
    return pool_realloc_any(vm, ptr, old_size, new_size, tight);
}

#endif
