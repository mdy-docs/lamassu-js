/*
 * Value-keyed hash index for the JS Map and Set collections.
 *
 * Map/Set keep their entries in dense, insertion-ordered arrays (required for
 * spec iteration order and used directly by forEach/snapshotting). On top of
 * that ordered storage this header layers an open-addressed hash *index*:
 * hash(key) -> position in the ordered array. It turns get/has/set membership
 * tests from an O(n) linear scan into O(1) amortized, so a bulk build
 * (`for (…) m.set(i, i)`) is O(n) rather than O(n^2).
 *
 * The index stores positions, never pointers, so growing the ordered arrays
 * (a realloc that keeps positions) leaves it valid.
 *
 * A delete is O(1) as well. The index gives the entry up (js_valindex_remove,
 * which closes the gap in its probe run), and in a Map or a Set the ordered
 * arrays keep the position as a tombstone (JS_SPECIAL_GONE) so that insertion
 * order and every iterator's position stand; the tombstones are squeezed out,
 * and the storage shrunk, once they outnumber the live entries, which costs
 * each delete a constant on average. The weak collections have no order to
 * keep: they move their last entry into the gap (js_valindex_move).
 *
 * Key equality is SameValueZero and the hash matches it: NaN hashes to one
 * value (all NaNs are equal), -0 and +0 hash alike (they are equal), strings
 * hash by content (this engine does not intern every string), and everything
 * else by its bit pattern (reference/fixed-pattern identity).
 *
 * A bit pattern is mixed before it is used (js_bits_hash), and the index takes
 * its slot from the mix's top bits (js_valindex_home): the patterns' own bits
 * say next to nothing wherever they are taken from. A cell's address is a
 * multiple of 16 that the pool hands out in runs, and a small integer's double
 * has its low 40 bits and more at zero, so unmixed keys shared a few home slots
 * and the linear probe walked their runs. No script can see the hash: a
 * collection's order is its insertions'. It can still choose keys that share
 * one (the mix runs backwards as easily as forwards, and a string's hash is its
 * own), so the slots a probe passes are charged (js_work_probes).
 */
#ifndef JS_VALINDEX_H
#define JS_VALINDEX_H

#include "lamassu_internal.h"
#include "js_bigint.h"
#include <string.h>

/* SameValueZero: like ===, but NaN equals NaN and +0 equals -0; strings by
 * content, everything else by raw bits. */
static inline bool js_same_value_zero(JsValue a, JsValue b) {
    if (js_is_number(a) && js_is_number(b)) {
        double da = js_get_number(a), db = js_get_number(b);
        if (da != da)
            return db != db; /* NaN */
        return da == db;     /* also true for +0 == -0 */
    }
    if (js_is_string(a) && js_is_string(b))
        return js_string_equals(a, b);
    if (js_is_bigint(a) && js_is_bigint(b))
        return js_bigint_equal(js_value_bigint(a), js_value_bigint(b));
    return js_same_value(a, b);
}

/* Under SameValueZero -0 and +0 are the same key; the spec stores the
 * normalized +0 so Map/Set iteration never surfaces a -0 key. */
static inline JsValue js_normalize_map_key(JsValue k) {
    if (js_is_number(k) && js_get_number(k) == 0.0)
        return js_number(0.0); /* collapse -0 to +0 */
    return k;
}

/* What a deleted entry leaves at its position in a Map's keys or a Set's items until the next
 * compaction: internal, never a key and never handed to a script. It holds no pointer. */
#define JS_SPECIAL_GONE (JS_TAG_SPECIAL | 5)
static inline bool js_is_gone(JsValue v) { return v.bits == JS_SPECIAL_GONE; }
static inline JsValue js_gone(void) {
    JsValue v;
    v.bits = JS_SPECIAL_GONE;
    return v;
}

/* 64 bits to 32: the halves folded together and the top half of one multiply by 2^64 over the
 * golden ratio (Fibonacci hashing). A product's top bits stand on every bit under them, so a
 * table must take its slot from the top of this (js_valindex_home), never the bottom: the same
 * product's bits 32 and up, which this once handed over for their low end, had the integers 0 to
 * 19,999 36 slots from home on average, and its top bits have them 3, the worst of any keys
 * tried (integers, halves, tenths, multiples of 65,536, dates, cells allocated in a row, from a
 * thousand keys to three million), with a mean of 0.7 over them all. A random function has them
 * 0.65 and no worse than 1.6, which is what MurmurHash3's finalizer gave here at two multiplies
 * and three shifts. What the one multiply gives for that is homes that step evenly where the
 * keys do, which a table too large for the cache feels: a million integers counted up, or a
 * million objects made in a row, are set and read back a fifth quicker than under the finalizer
 * (140 ns each against 180), and keys in no order the same. Ten to thirty thousand integers,
 * the sizes the 3 above comes from, are 5% slower. */
static inline uint32_t js_bits_hash(uint64_t b) {
    b ^= b >> 32;
    return (uint32_t)((b * UINT64_C(0x9E3779B97F4A7C15)) >> 32);
}

/* The hash of a key that is not a string, to take the top bits of */
static inline uint32_t js_value_hash(JsValue v) {
    if (js_is_number(v)) {
        double d = js_get_number(v);
        if (d != d)
            return UINT32_C(0x7ff80000); /* every NaN hashes alike */
        if (d == 0.0)
            d = 0.0; /* normalize -0 to +0 (they compare equal) */
        uint64_t bits;
        memcpy(&bits, &d, sizeof bits);
        return js_bits_hash(bits);
    }
    if (js_is_bigint(v)) /* its hash's low bits stand on its digits' low bits alone: 1n << 40n, 2n << 40n */
        return js_bits_hash(js_bigint_hash(js_value_bigint(v)));
    return js_bits_hash(v.bits);
}

/* KEY's home slot in an index of INDEX_CAP slots, a power of two and never under 8
 * (js_valindex_add): each hash's good end. A string's is FNV-1a, which is good at the bottom:
 * its last unit reaches no higher than the prime's top bit, the 24th, so short strings that
 * differ at the end stand together at the top (5,000 of them 145 slots from home). The rest are
 * js_bits_hash's products, good at the top. */
static inline uint32_t js_valindex_home(JsValue key, uint32_t index_cap) {
    if (js_is_string(key))
        return js_value_string(key)->hash & (index_cap - 1);
    return js_value_hash(key) >> (__builtin_clz(index_cap) + 1);
}

/* Position of key among keys[0..], or -1. Slots hold a position or -1 (empty);
 * linear probing terminates at the first empty slot. */
static inline int64_t js_valindex_find(const int32_t *index, uint32_t index_cap,
                                       const JsValue *keys, JsValue key) {
    if (!index_cap)
        return -1;
    uint32_t mask = index_cap - 1;
    uint32_t home = js_valindex_home(key, index_cap), i = home;
    int32_t pos;
    while ((pos = index[i]) >= 0 && !js_same_value_zero(keys[(uint32_t)pos], key))
        i = (i + 1) & mask;
    js_work_probes(home, i, mask);
    return pos < 0 ? -1 : pos;
}

/* Inserts keys[pos] -> pos into an index known to have a free slot. */
static inline void js_valindex_put(int32_t *index, uint32_t index_cap,
                                   const JsValue *keys, uint32_t pos) {
    uint32_t mask = index_cap - 1;
    uint32_t home = js_valindex_home(keys[pos], index_cap), i = home;
    while (index[i] >= 0)
        i = (i + 1) & mask;
    js_work_probes(home, i, mask);
    index[i] = (int32_t)pos;
}

/* The slot that holds POS (keys[POS] is still the key it was indexed under). */
static inline uint32_t js_valindex_slot(const int32_t *index, uint32_t index_cap,
                                        const JsValue *keys, uint32_t pos) {
    uint32_t mask = index_cap - 1;
    uint32_t home = js_valindex_home(keys[pos], index_cap), i = home;
    while (index[i] != (int32_t)pos)
        i = (i + 1) & mask;
    js_work_probes(home, i, mask);
    return i;
}

/* Takes POS out of the index, before keys[POS] is overwritten. The entries that follow it in its
 * probe run move back over the gap wherever their own hash allows (deletion by backward shift),
 * so a run never holds a hole and js_valindex_find's stop at the first empty slot stays right.
 * The cost is the length of the run, as a lookup's is. */
static inline void js_valindex_remove(int32_t *index, uint32_t index_cap, const JsValue *keys,
                                      uint32_t pos) {
    uint32_t mask = index_cap - 1;
    uint32_t i = js_valindex_slot(index, index_cap, keys, pos);
    for (;;) {
        index[i] = -1;
        uint32_t j = i;
        for (;;) {
            j = (j + 1) & mask;
            if (index[j] < 0) {
                js_work_probes(i, j, mask);
                return;
            }
            uint32_t k = js_valindex_home(keys[(uint32_t)index[j]], index_cap);
            /* an entry whose home K lies in (i, j] cyclically is reachable where it is */
            if (i <= j ? (i < k && k <= j) : (i < k || k <= j))
                continue;
            break;
        }
        js_work_probes(i, j, mask);
        index[i] = index[j];
        i = j;
    }
}

/* The entry at FROM is about to be moved to position TO (whose own entry is already out of the
 * index): the slot that named FROM names TO. */
static inline void js_valindex_move(int32_t *index, uint32_t index_cap, const JsValue *keys,
                                    uint32_t from, uint32_t to) {
    index[js_valindex_slot(index, index_cap, keys, from)] = (int32_t)to;
}

/* Clears the index and reinserts the live entries of keys[0..used). Used by js_valindex_add when
 * it grows, by a compaction, and by a collection's prune of a weak table. */
static inline void js_valindex_rebuild(int32_t *index, uint32_t index_cap,
                                       const JsValue *keys, uint32_t used) {
    if (!index_cap)
        return;
    memset(index, 0xFF, (size_t)index_cap * sizeof(int32_t)); /* all -1 */
    for (uint32_t p = 0; p < used; p++)
        if (!js_is_gone(keys[p]))
            js_valindex_put(index, index_cap, keys, p);
}

/*
 * Records keys[newpos] in the index: the entry just appended, the last of keys[0..used). Grows
 * and rehashes when the positions would pass a 75% load factor; otherwise a single O(1) insert.
 * The table is sized by positions, tombstones included, though it holds the live entries only:
 * that keeps a slot for every position, which a compaction uses, and the load below 75%.
 * Returns false only on allocation failure.
 */
static inline bool js_valindex_add(JsVm *vm, int32_t **index, uint32_t *index_cap,
                                   const JsValue *keys, uint32_t used, uint32_t newpos) {
    if (!*index || used > *index_cap - *index_cap / 4) {
        uint32_t ncap = *index_cap ? *index_cap : 8;
        while (used > ncap - ncap / 4)
            ncap *= 2;
        int32_t *ni = js_realloc_raw(vm, *index, (size_t)*index_cap * sizeof(int32_t),
                                     (size_t)ncap * sizeof(int32_t));
        if (!ni)
            return false;
        *index = ni;
        *index_cap = ncap;
        js_valindex_rebuild(ni, ncap, keys, used); /* inserts newpos too */
        return true;
    }
    js_valindex_put(*index, *index_cap, keys, newpos);
    return true;
}

/* A collection's iterators follow a compaction (js_iter.c): MOVED[p] is where position p went,
 * for p below USED, and COUNT is where the end went. */
void js_iter_on_compact(const JsIterList *iters, const int32_t *moved, uint32_t used, uint32_t count);

/* The work (lamassu_internal.h) of moving the positions of ITERS, a walk of the list: about 5 ns
 * an iterator */
static inline uint64_t js_valindex_iters_work(const JsIterList *iters) {
    return (uint64_t)iters->count * 16;
}

/* More tombstones than live entries, and enough of them to be worth a pass: time to compact. A
 * delete that leaves this true calls js_valindex_compact, which is then paid for by the deletes
 * that made the tombstones: a constant each. */
static inline bool js_valindex_sparse(uint32_t count, uint32_t used) {
    return used - count > count && used - count >= 8;
}

/* Room for WANT values in *A, which has room for *CAP: doubled until it does. Each array of a
 * collection records its own capacity, since one can grow where the next is refused, and a block
 * is given back by the size it was last given (the pool takes that size at its word). */
static inline bool js_valindex_reserve(JsVm *vm, JsValue **a, uint32_t *cap, uint32_t want) {
    if (want <= *cap)
        return true;
    uint32_t ncap = *cap ? *cap * 2 : 8;
    while (ncap < want)
        ncap *= 2;
    JsValue *na = js_realloc_raw(vm, *a, (size_t)*cap * sizeof(JsValue), (size_t)ncap * sizeof(JsValue));
    if (!na)
        return false;
    *a = na;
    *cap = ncap;
    return true;
}

/* *A, holding COUNT values, halved while less than a quarter of it is used. A refusal (a block
 * moving into the pool can be refused) leaves the larger block, which is as good. */
static inline void js_valindex_shrink(JsVm *vm, JsValue **a, uint32_t *cap, uint32_t count) {
    uint32_t ncap = *cap;
    while (ncap > 8 && count <= ncap / 4)
        ncap /= 2;
    if (ncap == *cap)
        return;
    JsValue *na = js_realloc_raw(vm, *a, (size_t)*cap * sizeof(JsValue), (size_t)ncap * sizeof(JsValue));
    if (na) {
        *a = na;
        *cap = ncap;
    }
}

/*
 * Squeezes the tombstones out of (*keys)[0..*used) (and out of VALUES, where the collection has
 * them), keeping the order, and moves ITERS, the collection's iterators, to where their
 * positions went. It is a pass over the whole collection and over its iterators, so it is done
 * whole or not at all (lamassu_internal.h: js_work_ahead): where the budget cannot pay for it
 * the tombstones stay, which costs nothing but their room, until a delete finds that it can. Storage
 * that is now less than a quarter used is halved until it is not, so that a collection that was
 * once large does not go on costing its largest size to rebuild or to clear. The index is sized
 * by positions, not by live entries (js_valindex_add), so it has a slot for every position: it
 * serves as the table of moves before it is rebuilt.
 */
static inline void js_valindex_compact(JsVm *vm, const JsIterList *iters, JsValue **keys, uint32_t *kcap,
                                       JsValue **values, uint32_t *vcap, uint32_t *used,
                                       int32_t **index, uint32_t *index_cap) {
    JsValue *k = *keys, *v = values ? *values : NULL;
    int32_t *moved = *index;
    uint32_t n = *used, q = 0;
    /* the pass and the index's rebuild, and the iterators */
    if (!js_work_ahead((uint64_t)n * 24 + js_valindex_iters_work(iters)))
        return;
    for (uint32_t p = 0; p < n; p++) {
        moved[p] = (int32_t)q;
        if (js_is_gone(k[p]))
            continue;
        if (q != p) {
            k[q] = k[p];
            if (v)
                v[q] = v[p];
        }
        q++;
    }
    if (iters->head)
        js_iter_on_compact(iters, moved, n, q);
    *used = q;
    js_valindex_shrink(vm, keys, kcap, q);
    if (values)
        js_valindex_shrink(vm, values, vcap, q);
    uint32_t nicap = *index_cap;
    while (nicap > 8 && q <= nicap / 4)
        nicap /= 2;
    if (nicap != *index_cap) {
        int32_t *ni = js_realloc_raw(vm, *index, (size_t)*index_cap * sizeof(int32_t),
                                     (size_t)nicap * sizeof(int32_t));
        if (ni) {
            *index = ni;
            *index_cap = nicap;
        }
    }
    js_valindex_rebuild(*index, *index_cap, *keys, q);
}

/* An emptied collection's storage: given back when it is large (emptying the index is otherwise
 * a pass over it at every clear, whatever the collection holds by then), kept when small. */
static inline void js_valindex_clear(JsVm *vm, JsValue **keys, uint32_t *kcap, JsValue **values,
                                     uint32_t *vcap, int32_t **index, uint32_t *index_cap) {
    if (*index_cap <= 64) {
        js_valindex_rebuild(*index, *index_cap, *keys, 0);
        return;
    }
    js_realloc_raw(vm, *keys, (size_t)*kcap * sizeof(JsValue), 0);
    *keys = NULL;
    *kcap = 0;
    if (values) {
        js_realloc_raw(vm, *values, (size_t)*vcap * sizeof(JsValue), 0);
        *values = NULL;
        *vcap = 0;
    }
    js_realloc_raw(vm, *index, (size_t)*index_cap * sizeof(int32_t), 0);
    *index = NULL;
    *index_cap = 0;
}

#endif /* JS_VALINDEX_H */
