#include "lamassu_internal.h"

/*
 * The property map: a dense array of entries in insertion order, with a
 * hash index beside it. The order is not a nicety — a script's Object.keys
 * and JSON.stringify are specified to see string keys in the order they were
 * added (array-index keys first, ascending), and a host handing a tree of
 * properties across the boundary and back (mdy's transforms) relies on
 * getting it back as it was.
 * The index is open addressing over positions; a tombstoned entry keeps its
 * position so the probe chains through it stay whole, and a rebuild — on
 * growth, or when tombstones outnumber the live — packs the array down.
 *
 * A map with room for no more than JS_MAP_SMALL entries has no index at all:
 * its keys are interned, so finding one is a handful of pointer comparisons,
 * which costs no more than hashing into an index and saves the index's
 * allocation. Most objects a script makes — a point, a pair, an options
 * record — never grow past it, and an object's first property then costs one
 * allocation where it cost two.
 */

#define JS_MAP_SMALL 8u

void js_map_init(JsMap *m) {
    m->entries = NULL;
    m->index = NULL;
    m->count = 0;
    m->used = 0;
    m->capacity = 0;
    m->index_cap = 0;
    m->unsorted = false;
    m->by_name = false;
    m->gained = false;
}

/* Bytes of an entries allocation with room for CAP entries: the entries, then an attribute byte
 * for each (JS_MAP_ATTRS) */
static size_t entries_bytes(uint32_t cap) {
    return (size_t)cap * (sizeof(JsMapEntry) + 1);
}

void js_map_free(JsVm *vm, JsMap *m) {
    js_realloc_raw(vm, m->entries, entries_bytes(m->capacity), 0);
    js_realloc_raw(vm, m->index, (size_t)m->index_cap * sizeof *m->index, 0);
    js_map_init(m);
}

void js_map_clear(JsMap *m) {
    if (m->entries)
        memset(m->entries, 0, entries_bytes(m->capacity)); /* every attribute byte too */
    if (m->index)
        memset(m->index, 0xff, (size_t)m->index_cap * sizeof *m->index); /* JS_MAP_EMPTY */
    m->count = m->used = 0;
    m->unsorted = m->by_name = m->gained = false;
}

bool js_map_grown(const JsMap *m) {
    return m->index_cap || m->capacity > JS_MAP_SMALL / 2;
}

static JsMapEntry *js_map_find(const JsMap *m, const JsString *key) {
    if (!m->index_cap) { /* small, or empty: `used` is 0 to JS_MAP_SMALL */
        for (uint32_t k = 0; k < m->used; k++)
            if (m->entries[k].key == key)
                return &m->entries[k];
        return NULL;
    }
    uint32_t mask = m->index_cap - 1;
    uint32_t home = key->hash & mask, i = home;
    JsMapEntry *e = NULL;
    for (;;) {
        uint32_t at = m->index[i];
        if (at == JS_MAP_EMPTY)
            break;
        if (m->entries[at].key == key) {
            e = &m->entries[at];
            break;
        }
        i = (i + 1) & mask;
    }
    js_work_probes(home, i, mask); /* keys can be chosen to share a hash (lamassu_internal.h) */
    return e;
}

/* Rebuild with room for `ncap` entries: the live ones, packed, in order. The index comes with the
 * first capacity over JS_MAP_SMALL and stays from then on (a capacity never shrinks). */
static bool js_map_grow(JsVm *vm, JsMap *m, uint32_t ncap) {
    uint32_t nidx = ncap > JS_MAP_SMALL ? ncap * 2 : 0; /* load stays at or under a half */
    JsMapEntry *ne = js_realloc_raw(vm, NULL, 0, entries_bytes(ncap));
    if (!ne)
        return false;
    uint32_t *ni = NULL;
    if (nidx) {
        ni = js_realloc_raw(vm, NULL, 0, (size_t)nidx * sizeof *ni);
        if (!ni) {
            js_realloc_raw(vm, ne, entries_bytes(ncap), 0);
            return false;
        }
        memset(ni, 0xff, (size_t)nidx * sizeof *ni); /* every slot JS_MAP_EMPTY */
    }
    memset(ne, 0, entries_bytes(ncap)); /* every attribute byte 0 too */
    uint8_t *na = (uint8_t *)(ne + ncap);
    uint32_t mask = nidx - 1;
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->used; i++) {
        JsMapEntry *e = &m->entries[i];
        if (!e->key || e->key == JS_MAP_TOMBSTONE)
            continue;
        ne[n] = *e;
        na[n] = JS_MAP_ATTRS(m)[i];
        if (nidx) {
            uint32_t home = e->key->hash & mask, j = home;
            while (ni[j] != JS_MAP_EMPTY)
                j = (j + 1) & mask;
            js_work_probes(home, j, mask);
            ni[j] = n;
        }
        n++;
    }
    js_realloc_raw(vm, m->entries, entries_bytes(m->capacity), 0);
    js_realloc_raw(vm, m->index, (size_t)m->index_cap * sizeof *ni, 0);
    m->entries = ne;
    m->index = ni;
    m->capacity = ncap;
    m->index_cap = nidx;
    m->used = n;
    m->count = n;
    return true;
}

/* An array index as a property name: "0", or digits with no leading zero, below 2^32 - 1. */
static bool key_index(const JsString *k, uint32_t *out) {
    uint32_t n = k->length;
    if (n == 0 || n > 10 || k->units[0] < '0' || k->units[0] > '9' || (n > 1 && k->units[0] == '0'))
        return false;
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint16_t c = k->units[i];
        if (c < '0' || c > '9')
            return false;
        v = v * 10 + (uint64_t)(c - '0');
    }
    if (v > 4294967294u)
        return false;
    *out = (uint32_t)v;
    return true;
}

/* Whether key `ka`, inserted after `kb`, is enumerated before it: only an index key moves ahead of
 * what came first (of a name, or of a greater index), or in a module namespace a lesser name. A
 * sort by this is the enumeration order, the keys that are not indices staying as inserted. */
static bool key_before(const JsMap *m, const JsString *ka, const JsString *kb) {
    if (m->by_name) {
        uint32_t n = ka->length < kb->length ? ka->length : kb->length;
        for (uint32_t i = 0; i < n; i++)
            if (ka->units[i] != kb->units[i])
                return ka->units[i] < kb->units[i];
        return ka->length < kb->length;
    }
    uint32_t va, vb;
    if (!key_index(ka, &va))
        return false;
    return !key_index(kb, &vb) || va < vb;
}

/* Enumeration order of the entries at positions a and b: index keys first, by value; the rest by
 * position (insertion order). Total, since keys are distinct. */
static bool order_before(const JsMap *m, uint32_t a, uint32_t b) {
    if (m->by_name) /* a module namespace: export names in code-unit order */
        return key_before(m, m->entries[a].key, m->entries[b].key);
    uint32_t va, vb;
    bool ia = key_index(m->entries[a].key, &va), ib = key_index(m->entries[b].key, &vb);
    if (ia != ib)
        return ia;
    return ia ? va < vb : a < b;
}

static void sift_down(const JsMap *m, uint32_t *perm, uint32_t root, uint32_t n) {
    for (;;) {
        uint32_t child = 2 * root + 1;
        if (child >= n)
            return;
        if (child + 1 < n && order_before(m, perm[child], perm[child + 1]))
            child++;
        if (!order_before(m, perm[root], perm[child]))
            return;
        uint32_t t = perm[root];
        perm[root] = perm[child];
        perm[child] = t;
        root = child;
    }
}

/*
 * Put the entries in enumeration order. It allocates nothing — the hash index (at least twice the
 * entries) holds the permutation while the entries are sorted, then is rebuilt, and a small map,
 * which has no index, is sorted where it lies — so it can run from a host call that has no VM to
 * allocate with (js_object_key_at). Packs tombstones out as it goes.
 */
void js_map_sort_keys(JsMap *m) {
    if (!m->unsorted)
        return;
    m->unsorted = false;
    uint8_t *attrs = JS_MAP_ATTRS(m);
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->used; i++)
        if (m->entries[i].key && m->entries[i].key != JS_MAP_TOMBSTONE) {
            attrs[n] = attrs[i];
            m->entries[n++] = m->entries[i];
        }
    for (uint32_t i = n; i < m->used; i++) {
        m->entries[i].key = NULL;
        m->entries[i].value = js_undefined();
        attrs[i] = 0;
    }
    m->used = n;
    m->count = n;
    if (!m->index_cap) { /* small: a stable insertion sort of at most JS_MAP_SMALL entries */
        for (uint32_t i = 1; i < n; i++) {
            JsMapEntry e = m->entries[i];
            uint8_t e_attrs = attrs[i];
            uint32_t j = i;
            while (j > 0 && key_before(m, e.key, m->entries[j - 1].key)) {
                m->entries[j] = m->entries[j - 1];
                attrs[j] = attrs[j - 1];
                j--;
            }
            m->entries[j] = e;
            attrs[j] = e_attrs;
        }
        return;
    }
    uint32_t *perm = m->index; /* perm[k]: the position whose entry goes to k */
    for (uint32_t k = 0; k < n; k++)
        perm[k] = k;
    for (uint32_t i = n / 2; i-- > 0;)
        sift_down(m, perm, i, n);
    for (uint32_t end = n; end-- > 1;) {
        uint32_t t = perm[0];
        perm[0] = perm[end];
        perm[end] = t;
        sift_down(m, perm, 0, end);
    }
    for (uint32_t s = 0; s < n; s++) { /* apply it in place, a cycle at a time */
        if (perm[s] == s)
            continue;
        JsMapEntry first = m->entries[s];
        uint8_t first_attrs = attrs[s];
        uint32_t j = s;
        for (;;) {
            uint32_t src = perm[j];
            perm[j] = j;
            if (src == s) {
                m->entries[j] = first;
                attrs[j] = first_attrs;
                break;
            }
            m->entries[j] = m->entries[src];
            attrs[j] = attrs[src];
            j = src;
        }
    }
    memset(m->index, 0xff, (size_t)m->index_cap * sizeof *m->index);
    uint32_t mask = m->index_cap - 1;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t home = m->entries[k].key->hash & mask, j = home;
        while (m->index[j] != JS_MAP_EMPTY)
            j = (j + 1) & mask;
        js_work_probes(home, j, mask);
        m->index[j] = k;
    }
}

/*
 * js_map_set_safe (lamassu_internal.h) is js_map_set as a GC safe point, as making a cell is
 * (js_gc_safe_point): when the heap limit refuses the map's growth, a collection and one more
 * try (a refused js_map_set leaves the map as it was). This is the collection and the try,
 * and all of it under gc_stress. The key and the value are kept here; what M is part of, and
 * everything else the caller holds across the call, is rooted. js_map_set itself never
 * collects, and most of its callers could not stand it.
 */
bool js_map_set_slow(JsVm *vm, JsMap *m, JsString *key, JsValue value) {
    if (!vm->gc_stress && !vm->gc_wanted)
        return false; /* refused, and not by the heap limit */
    JsValue kv = js_value_from_cell(&key->gc);
    js_gc_protect(vm, &kv);
    js_gc_protect(vm, &value);
    js_gc_safe_point(vm);
    bool ok = vm->gc_stress && js_map_set(vm, m, key, value);
    if (!ok && js_gc_make_room(vm) && !(ok = js_map_set(vm, m, key, value)))
        js_gc_no_room(vm);
    js_gc_unprotect(vm, &value);
    js_gc_unprotect(vm, &kv);
    return ok;
}

bool js_map_set(JsVm *vm, JsMap *m, JsString *key, JsValue value) {
    JsMapEntry *have = js_map_find(m, key);
    if (have) {
        have->value = value;
        return true;
    }
    if (m->used == m->capacity) {
        /* Mostly tombstones? Pack in place rather than doubling. */
        uint32_t ncap = m->count + 1 > m->capacity / 2
                            ? (m->capacity ? m->capacity * 2 : JS_MAP_SMALL / 2)
                            : m->capacity;
        if (!js_map_grow(vm, m, ncap))
            return false;
    }
    /* In order, the last entry is the greatest: an index key stays in order only behind a smaller
     * one. (A tombstone there could hide anything, so it counts as out of order.) */
    uint32_t v, last;
    if (m->by_name && m->used)
        m->unsorted = true; /* rare (a namespace gains names once); sorted when next enumerated */
    if (!m->unsorted && m->used && key_index(key, &v)) {
        const JsString *lk = m->entries[m->used - 1].key;
        if (lk == JS_MAP_TOMBSTONE || !key_index(lk, &last) || last > v)
            m->unsorted = true;
    }
    if (m->index_cap) {
        uint32_t mask = m->index_cap - 1;
        uint32_t home = key->hash & mask, i = home;
        while (m->index[i] != JS_MAP_EMPTY)
            i = (i + 1) & mask;
        js_work_probes(home, i, mask);
        m->index[i] = m->used;
    }
    JsMapEntry *dst = &m->entries[m->used++];
    dst->key = key;
    dst->value = value;
    m->count++;
    m->gained = true;
    return true;
}

uint32_t js_map_position(const JsMap *m, const JsString *key) {
    JsMapEntry *e = js_map_find(m, key);
    return e ? (uint32_t)(e - m->entries) : JS_MAP_EMPTY;
}

JsValue js_map_get(const JsMap *m, const JsString *key, bool *found) {
    JsMapEntry *e = js_map_find(m, key);
    *found = e != NULL;
    return e ? e->value : js_undefined();
}

bool js_map_delete(JsMap *m, const JsString *key) {
    JsMapEntry *e = js_map_find(m, key);
    if (!e)
        return false;
    e->key = JS_MAP_TOMBSTONE;
    e->value = js_undefined();
    JS_MAP_ATTRS(m)[e - m->entries] = 0;
    m->count--;
    return true;
}

uint8_t js_map_get_attrs(const JsMap *m, const JsString *key) {
    JsMapEntry *e = js_map_find(m, key);
    return e ? JS_MAP_ATTRS(m)[e - m->entries] : 0;
}

bool js_map_add_attrs(JsMap *m, const JsString *key, uint8_t attrs) {
    JsMapEntry *e = js_map_find(m, key);
    if (!e)
        return false;
    JS_MAP_ATTRS(m)[e - m->entries] |= attrs;
    return true;
}

bool js_map_put_attrs(JsMap *m, const JsString *key, uint8_t attrs) {
    JsMapEntry *e = js_map_find(m, key);
    if (!e)
        return false;
    JS_MAP_ATTRS(m)[e - m->entries] = attrs;
    return true;
}

JsValue js_map_get_writable(const JsMap *m, const JsString *key, bool *found) {
    JsMapEntry *e = js_map_find(m, key);
    *found = e && !(JS_MAP_ATTRS(m)[e - m->entries] & JS_ATTR_READONLY);
    return *found ? e->value : js_undefined();
}
