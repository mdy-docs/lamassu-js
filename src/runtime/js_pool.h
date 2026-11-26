/*
 * The small-block pool: where the VM keeps its blocks of JS_POOL_MAX bytes or fewer.
 *
 * A script's heap is mostly small blocks (a cell, a property map's entries, an array's first
 * elements), and a general allocator pays for each of them with a header, a search and, freed
 * one at a time by the sweep, a coalesce. Here the host allocator is asked for chunks of pages
 * and for the large blocks only; a small block is the head of a list.
 *
 *   - A page is JS_POOL_PAGE bytes at an address that is a multiple of it, so a block finds its
 *     page by masking its own address. It serves one size class at a time: blocks of 16 * cls
 *     bytes, handed out from its untouched part and then from the list of those given back.
 *   - A page whose last block is given back goes on the empty list, and any class may take it.
 *   - A chunk is a run of pages from the host. One whose pages are all empty goes back to the
 *     host: at once when the heap limit is in the way of a request (pool_release), otherwise
 *     when it has stood empty from one collection to the next (js_pool_trim).
 *
 * The host therefore sees chunks and large blocks, each freed with its exact size as before, and
 * vm->bytes_held counts them: that is what heap_limit caps, so the limit bounds what the host
 * hands out, the pool's unused room included. vm->bytes_live goes on counting the bytes asked
 * for, which is what paces the collector.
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
 * not charged for a large one's chunk, and a large heap does not ask the host page by page. */
#define JS_POOL_CHUNK_MIN 4u
#define JS_POOL_CHUNK_MAX 32u
#define JS_POOL_QUARANTINE ((size_t)1 << 20)

typedef struct JsPoolChunk {
    struct JsPoolChunk *next, *prev; /* vm->pool_chunks */
    void *base;                      /* what the host handed out: pool_chunk_bytes(pages) bytes */
    uint32_t pages;
    uint32_t empty; /* of them, on the empty list */
    bool idle;      /* every page was empty at the last collection, and none was taken since */
} JsPoolChunk;

typedef struct JsPoolPage {
    struct JsPoolPage *next, *prev; /* its class's vm->pool_avail list, or vm->pool_empty */
    JsPoolChunk *chunk;
    void *free;     /* blocks given back, linked through their first word */
    uint16_t fresh; /* offset of the part never handed out */
    uint16_t used;  /* blocks in use */
    uint16_t cls;   /* blocks are 16 * cls bytes */
} JsPoolPage;

/* The first block's offset: the page header, rounded up so that every block is 16-aligned */
#define JS_POOL_HEAD ((sizeof(JsPoolPage) + 15u) & ~(size_t)15u)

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

/*
 * What the host is asked for to get PAGES pages: one page more, since the host's block starts
 * where it likes and the pages must start on a multiple of JS_POOL_PAGE. Whatever the start,
 * the block has room for the pages and, before or after them, for the chunk's header.
 */
static size_t pool_chunk_bytes(uint32_t pages) {
    return ((size_t)pages + 1u) * JS_POOL_PAGE;
}

static JsPoolPage *pool_chunk_page(const JsPoolChunk *ch, uint32_t i) {
    uintptr_t first = ((uintptr_t)ch->base + (JS_POOL_PAGE - 1u)) & ~(uintptr_t)(JS_POOL_PAGE - 1u);
    return (JsPoolPage *)(first + (uintptr_t)i * JS_POOL_PAGE);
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

/* A block of class CLS can be had without asking the host for anything. */
static bool pool_has_room(const JsVm *vm, size_t cls) {
    return vm->pool_avail[cls] || vm->pool_empty;
}

/* A page with no room left: nothing given back, and the untouched part shorter than a block. */
static bool pool_page_full(const JsPoolPage *pg) {
    return !pg->free && (size_t)pg->fresh + ((size_t)pg->cls << 4) > JS_POOL_PAGE;
}

/* A new chunk from the host, its pages on the empty list. */
static bool pool_grow(JsVm *vm) {
    uint32_t n = vm->pool_pages / 4;
    if (n < JS_POOL_CHUNK_MIN)
        n = JS_POOL_CHUNK_MIN;
    if (n > JS_POOL_CHUNK_MAX)
        n = JS_POOL_CHUNK_MAX;
    if (vm->heap_limit) {
        /* Near the limit a chunk takes a quarter of what is left at most, so that the large
         * blocks still have room; one page (which the caller has checked fits) at least. */
        size_t room = vm->heap_limit > vm->bytes_held ? vm->heap_limit - vm->bytes_held : 0;
        while (n > 1 && pool_chunk_bytes(n) > room / 4)
            n >>= 1;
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
    ch->pages = n;
    ch->empty = n;
    ch->idle = false;
    ch->prev = NULL;
    ch->next = vm->pool_chunks;
    if (ch->next)
        ch->next->prev = ch;
    vm->pool_chunks = ch;
    vm->pool_pages += n;
    vm->bytes_held += pool_chunk_bytes(n);
    for (uint32_t i = n; i-- > 0;) { /* the lowest page ends up first on the list */
        JsPoolPage *pg = pool_chunk_page(ch, i);
        pg->chunk = ch;
        pool_push(&vm->pool_empty, pg);
        JS_POOL_POISON((char *)pg + JS_POOL_HEAD, JS_POOL_PAGE - JS_POOL_HEAD);
    }
    return true;
}

/* A chunk whose pages are all empty goes back to the host. */
static void pool_drop(JsVm *vm, JsPoolChunk *ch) {
    void *base = ch->base;
    uint32_t pages = ch->pages;
    for (uint32_t i = 0; i < pages; i++)
        pool_unlink(&vm->pool_empty, pool_chunk_page(ch, i));
    if (ch->prev)
        ch->prev->next = ch->next;
    else
        vm->pool_chunks = ch->next;
    if (ch->next)
        ch->next->prev = ch->prev;
    vm->pool_pages -= pages;
    vm->bytes_held -= pool_chunk_bytes(pages);
    JS_POOL_UNPOISON(base, pool_chunk_bytes(pages));
    vm->realloc_fn(vm->alloc_ud, base, pool_chunk_bytes(pages), 0); /* the header goes with it */
}

/* A block for SIZE bytes (1 to JS_POOL_MAX); NULL when the host has no chunk to give. */
static void *pool_take(JsVm *vm, size_t size) {
    size_t cls = pool_class(size), bsz = cls << 4;
    JsPoolPage *pg = vm->pool_avail[cls];
    if (!pg) {
        if (!vm->pool_empty && !pool_grow(vm))
            return NULL;
        pg = vm->pool_empty;
        pool_unlink(&vm->pool_empty, pg);
        pg->chunk->empty--;
        pg->chunk->idle = false;
        pg->free = NULL;
        pg->fresh = (uint16_t)JS_POOL_HEAD;
        pg->used = 0;
        pg->cls = (uint16_t)cls;
        pool_push(&vm->pool_avail[cls], pg);
    }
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

/* The block goes back to its page, and the page, emptied, to the empty list. */
static void pool_give(JsVm *vm, void *p) {
    JsPoolPage *pg = pool_page_of(p);
    size_t cls = pg->cls;
    bool was_full = pool_page_full(pg);
    JS_POOL_UNPOISON(p, sizeof(void *));
    *(void **)p = pg->free;
    JS_POOL_POISON(p, sizeof(void *));
    pg->free = p;
    if (--pg->used == 0) {
        if (!was_full)
            pool_unlink(&vm->pool_avail[cls], pg);
        pool_push(&vm->pool_empty, pg);
        pg->chunk->empty++;
    } else if (was_full) {
        pool_push(&vm->pool_avail[cls], pg);
    }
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
    vm->pool_q_bytes -= (size_t)pool_page_of(p)->cls << 4;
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

/* The block of SIZE bytes is free. */
static void pool_free(JsVm *vm, void *p, size_t size) {
#if JS_ASAN
    size_t bsz = (size_t)pool_page_of(p)->cls << 4;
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

/* Every chunk with nothing in use goes back to the host. */
static void pool_release(JsVm *vm) {
    pool_flush(vm);
    for (JsPoolChunk *ch = vm->pool_chunks, *next; ch; ch = next) {
        next = ch->next;
        if (ch->empty == ch->pages)
            pool_drop(vm, ch);
    }
}

size_t js_pool_trim(JsVm *vm) {
    size_t empty = 0;
    for (JsPoolChunk *ch = vm->pool_chunks, *next; ch; ch = next) {
        next = ch->next;
        if (ch->empty != ch->pages)
            ch->idle = false;
        else if (!ch->idle)
            ch->idle = true;
        else {
            pool_drop(vm, ch);
            continue;
        }
        empty += (size_t)ch->empty * JS_POOL_PAGE;
    }
    return empty;
}

/*
 * What the host would have to hand out for the block at PTR (NULL: a new one) to go from
 * OLD_SIZE bytes to NEW_SIZE (not 0): nothing when the pool has the room, a chunk of one page
 * when it has not, and for a large block its size, or its growth. The heap limit is checked
 * against this before pool_realloc is called.
 */
static size_t pool_need(const JsVm *vm, const void *ptr, size_t old_size, size_t new_size) {
    bool old_small = ptr && old_size <= JS_POOL_MAX;
    if (new_size > JS_POOL_MAX) {
        if (ptr && !old_small)
            return new_size > old_size ? new_size - old_size : 0;
        return new_size;
    }
    size_t cls = pool_class(new_size);
    if (old_small && cls <= pool_page_of(ptr)->cls)
        return 0; /* stays where it is, or moves only where there is room */
    return pool_has_room(vm, cls) ? 0 : pool_chunk_bytes(1);
}

/*
 * realloc over the pool and the host: NEW_SIZE 0 frees, PTR NULL allocates. A failure leaves the
 * old block as it was. Blocks of the pool and of the host are told apart by their size, which is
 * why a large block made small has to move into the pool and so, alone among the shrinks, can
 * fail (with no room in the pool and none under the limit for a chunk).
 */
static void *pool_realloc(JsVm *vm, void *ptr, size_t old_size, size_t new_size) {
    if (!ptr)
        old_size = 0;
    bool old_small = ptr && old_size <= JS_POOL_MAX;
    bool new_small = new_size && new_size <= JS_POOL_MAX;
    if (!old_small && !new_small) {
        void *p = vm->realloc_fn(vm->alloc_ud, ptr, old_size, new_size);
        if (p || !new_size)
            vm->bytes_held = vm->bytes_held - old_size + new_size;
        return p;
    }
    if (!new_size) {
        pool_free(vm, ptr, old_size);
        return NULL;
    }
    if (old_small && new_small) {
        /* In its block while that is the right class for it. A block that has become too large
         * for its contents moves to a smaller one where the pool has one to give, and stays
         * otherwise: its page knows its class, whatever size it is freed with. */
        size_t have = pool_page_of(ptr)->cls, want = pool_class(new_size);
        if (want == have || (want < have && !pool_has_room(vm, want))) {
#if JS_ASAN
            JS_POOL_UNPOISON(ptr, have << 4);
            if (new_size > old_size)
                memset((char *)ptr + old_size, 0xa5, new_size - old_size);
            JS_POOL_POISON((char *)ptr + new_size, (have << 4) - new_size);
#endif
            return ptr;
        }
    }
    void *np;
    if (new_small) {
        np = pool_take(vm, new_size);
    } else {
        np = vm->realloc_fn(vm->alloc_ud, NULL, 0, new_size);
        if (np)
            vm->bytes_held += new_size;
    }
    if (!np)
        return NULL;
    if (ptr) {
        memcpy(np, ptr, old_size < new_size ? old_size : new_size);
        if (old_small) {
            pool_free(vm, ptr, old_size);
        } else {
            vm->realloc_fn(vm->alloc_ud, ptr, old_size, 0);
            vm->bytes_held -= old_size;
        }
    }
    return np;
}

#endif
