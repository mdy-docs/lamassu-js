#include "lamassu_internal.h"

/*
 * FNV-1a is a plain left-to-right fold with no length mixing and no
 * finalisation, so the hash of a ++ b is the fold of b's units continued from
 * the hash of a. js_concat_cells relies on that: it starts from the left
 * operand's existing hash instead of rehashing the whole result, which is what
 * made building a string a code unit at a time quadratic in its own length.
 */
uint32_t js_units_hash_from(uint32_t h, const uint16_t *units, size_t len) {
    for (size_t i = 0; i < len; i++) {
        h ^= units[i];
        h *= 16777619u;
    }
    return h;
}

uint32_t js_units_hash(const uint16_t *units, size_t len, uint32_t seed) {
    /* Seeded FNV-1a over code units. seed == 0 (the default) reproduces the
     * plain FNV hash exactly; a non-zero per-VM seed (set when the embedder
     * provides rng_seed) perturbs the basis so an attacker cannot precompute a
     * colliding key set — HashDoS hardening. */
    return js_units_hash_from(2166136261u ^ seed, units, len);
}

JsString *js_string_cell_new(JsVm *vm, const uint16_t *units, size_t len) {
    if (len > JS_MAX_STRING_UNITS) /* the backstop: callers that can grow a string check first */
        return NULL;
    JsGcCell *c = js_gc_new_cell(vm, JS_KIND_STRING,
                                 sizeof(JsString) + len * sizeof(uint16_t));
    if (!c)
        return NULL;
    JsString *s = (JsString *)c;
    s->length = (uint32_t)len;
    s->hash = js_units_hash(units, len, vm->hash_seed);
    js_work(len * JS_WORK_HASH);
    s->interned = false;
    if (len)
        memcpy(s->units, units, len * sizeof(uint16_t));
    return s;
}

JsValue js_string_new(JsVm *vm, const uint16_t *units, size_t len) {
    JsString *s = js_string_cell_new(vm, units, len);
    return s ? js_value_from_cell(&s->gc) : js_undefined();
}

const uint16_t *js_string_units(JsValue str, size_t *len) {
    if (!js_is_string(str)) {
        if (len)
            *len = 0;
        return NULL;
    }
    JsString *s = js_value_string(str);
    if (len)
        *len = s->length;
    return s->units;
}

size_t js_string_length(JsValue str) {
    return js_is_string(str) ? js_value_string(str)->length : 0;
}

/* STOP: the operators' comparison, which gives up between pieces once the budget is spent
 * (lamassu_internal.h) */
static bool string_equals(JsValue a, JsValue b, bool stop) {
    if (!js_is_string(a) || !js_is_string(b))
        return false;
    JsString *x = js_value_string(a);
    JsString *y = js_value_string(b);
    if (x == y)
        return true;
    if (x->hash != y->hash || x->length != y->length)
        return false;
    /* equal hashes and lengths: most likely equal, and the whole is compared */
    const uint16_t *p = x->units, *q = y->units;
    for (size_t left = x->length; left;) {
        size_t k = left < 8 * JS_WORK_PIECE ? left : 8 * JS_WORK_PIECE;
        if (x->length > 64) {
            js_work(k);
            if (stop && js_work_spent())
                return false;
        }
        if (memcmp(p, q, k * sizeof(uint16_t)) != 0)
            return false;
        p += k;
        q += k;
        left -= k;
    }
    return true;
}

bool js_string_equals(JsValue a, JsValue b) {
    return string_equals(a, b, false);
}

bool js_string_equals_op(JsValue a, JsValue b) {
    return string_equals(a, b, true);
}

size_t js_units_common(const uint16_t *a, const uint16_t *b, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t from = i, end = n - i > JS_WORK_PIECE ? i + JS_WORK_PIECE : n;
        while (i < end && a[i] == b[i])
            i++;
        if (i > 64 && js_work_over((i - from) + (i - from) / 2)) /* a unit compared: about 0.45 ns */
            break;
        if (i < end)
            break;
    }
    return i;
}

/* ---- atom table ---- */

JsString *js_atoms_find(JsVm *vm, const uint16_t *units, size_t len, uint32_t hash) {
    JsAtomTable *t = &vm->atoms;
    if (!t->capacity)
        return NULL;
    uint32_t mask = t->capacity - 1;
    uint32_t home = hash & mask, i = home;
    JsString *s;
    while ((s = t->slots[i]) != NULL &&
           (s == JS_MAP_TOMBSTONE || s->hash != hash || s->length != len ||
            memcmp(s->units, units, len * sizeof(uint16_t)) != 0))
        i = (i + 1) & mask;
    js_work_probes(home, i, mask); /* strings can be chosen to share a hash (lamassu_internal.h) */
    return s;
}

static bool js_atoms_grow(JsVm *vm, uint32_t ncap) {
    JsAtomTable *t = &vm->atoms;
    JsString **ns = js_realloc_raw(vm, NULL, 0, (size_t)ncap * sizeof *ns);
    if (!ns)
        return false;
    memset(ns, 0, (size_t)ncap * sizeof *ns);
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < t->capacity; i++) {
        JsString *s = t->slots[i];
        if (!s || s == JS_MAP_TOMBSTONE)
            continue;
        uint32_t home = s->hash & mask, j = home;
        while (ns[j])
            j = (j + 1) & mask;
        js_work_probes(home, j, mask);
        ns[j] = s;
    }
    js_realloc_raw(vm, t->slots, (size_t)t->capacity * sizeof *ns, 0);
    t->slots = ns;
    t->capacity = ncap;
    t->used = t->count;
    return true;
}

static bool js_atoms_insert(JsVm *vm, JsString *s) {
    JsAtomTable *t = &vm->atoms;
    if (t->used + 1 > t->capacity - t->capacity / 4) {
        uint32_t ncap = t->count + 1 > t->capacity * 3 / 8
                            ? (t->capacity ? t->capacity * 2 : 32)
                            : t->capacity;
        if (!js_atoms_grow(vm, ncap))
            return false;
    }
    uint32_t mask = t->capacity - 1;
    uint32_t home = s->hash & mask, i = home;
    while (t->slots[i] && t->slots[i] != JS_MAP_TOMBSTONE)
        i = (i + 1) & mask;
    js_work_probes(home, i, mask);
    if (t->slots[i] == NULL)
        t->used++;
    t->slots[i] = s;
    t->count++;
    return true;
}

JsValue js_atom(JsVm *vm, const uint16_t *units, size_t len) {
    uint32_t hash = js_units_hash(units, len, vm->hash_seed);
    JsString *found = js_atoms_find(vm, units, len, hash);
    if (found)
        return js_value_from_cell(&found->gc);
    JsString *s = js_string_cell_new(vm, units, len);
    if (!s)
        return js_undefined();
    if (!js_atoms_insert(vm, s))
        return js_undefined(); /* s stays uninterned garbage; next GC frees it */
    s->interned = true;
    return js_value_from_cell(&s->gc);
}

JsString *js_intern_cell(JsVm *vm, JsString *s) {
    if (s->interned)
        return s;
    JsString *found = js_atoms_find(vm, s->units, s->length, s->hash);
    if (found)
        return found;
    if (!js_atoms_insert(vm, s))
        return NULL;
    s->interned = true;
    return s;
}

/* js_intern_cell as a GC safe point where S is new to the table (js_gc_safe_point), for the key
 * of a property being set: when the heap limit refuses the table's growth, a collection and one
 * more try. S is kept here, and everything else the caller holds is rooted. A collection takes
 * strings out of the table and puts none in, so S is still new to it afterwards. */
JsString *js_intern_cell_safe(JsVm *vm, JsString *s) {
    if (s->interned)
        return s;
    JsString *found = js_atoms_find(vm, s->units, s->length, s->hash);
    if (found)
        return found;
    bool ok = !vm->gc_stress && js_atoms_insert(vm, s);
    if (!ok && (vm->gc_stress || vm->gc_wanted)) {
        JsValue sv = js_value_from_cell(&s->gc);
        js_gc_protect(vm, &sv);
        js_gc_safe_point(vm);
        if (vm->gc_stress)
            ok = js_atoms_insert(vm, s);
        if (!ok && js_gc_make_room(vm) && !(ok = js_atoms_insert(vm, s)))
            js_gc_no_room(vm);
        js_gc_unprotect(vm, &sv);
    }
    if (!ok)
        return NULL;
    s->interned = true;
    return s;
}

void js_atoms_remove(JsVm *vm, JsString *s) {
    JsAtomTable *t = &vm->atoms;
    if (!t->capacity)
        return;
    uint32_t mask = t->capacity - 1;
    uint32_t home = s->hash & mask, i = home;
    while (t->slots[i] != s && t->slots[i] != NULL)
        i = (i + 1) & mask;
    js_work_probes(home, i, mask);
    if (t->slots[i] == s) { /* else not present; nothing to do */
        t->slots[i] = JS_MAP_TOMBSTONE;
        t->count--;
    }
}

void js_atoms_free(JsVm *vm) {
    JsAtomTable *t = &vm->atoms;
    js_realloc_raw(vm, t->slots, (size_t)t->capacity * sizeof *t->slots, 0);
    t->slots = NULL;
    t->count = t->used = t->capacity = 0;
}
