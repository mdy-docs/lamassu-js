/*
 * WeakMap, WeakSet, WeakRef, FinalizationRegistry. See js_weak.h for how they meet the collector.
 */
#include "js_bytecode.h"
#include "js_error.h"
#include "js_iter.h"
#include "js_valindex.h"
#include "js_weak.h"

#define ARG(i) ((i) < argc ? args[i] : js_undefined())

static bool nthrow(JsContext *ctx, JsValue *r, const char *msg) {
    *r = js_error_from_ascii(ctx, msg); /* an Error: the one kept for a full heap at worst */
    return false;
}

/* CanBeHeldWeakly: an object (a function and a promise are objects); there are no symbols */
static bool weak_ok(JsValue v) {
    return js_is_object(v) || js_is_function(v) || js_is_promise(v);
}

static bool cell_marked(JsValue v) {
    return (js_value_cell(v)->mark & JS_MARK_LIVE) != 0;
}

/* ---- storage ---- */

/* Room for WANT entries in keys (and values, tokens where the kind has them) */
static bool weak_reserve(JsVm *vm, JsWeakObj *w, uint32_t want) {
    uint8_t k = w->obj.obj_kind;
    return js_valindex_reserve(vm, &w->keys, &w->cap, want) &&
           ((k != JS_OBJ_WEAKMAP && k != JS_OBJ_FINREG) || js_valindex_reserve(vm, &w->values, &w->vcap, want)) &&
           (k != JS_OBJ_FINREG || js_valindex_reserve(vm, &w->tokens, &w->tcap, want));
}

static int64_t weak_find(const JsWeakObj *w, JsValue key) {
    return js_valindex_find(w->index, w->index_cap, w->keys, key);
}

/* Room in the collector's table for one more weak map entry (js_weak.h) */
static bool eph_reserve(JsVm *vm) {
    if (vm->weak_entries < vm->eph_cap)
        return true;
    size_t ncap = vm->eph_cap ? vm->eph_cap * 2 : 16;
    JsEphemeron *ne = js_realloc_raw(vm, vm->eph, vm->eph_cap * sizeof *ne, ncap * sizeof *ne);
    if (!ne)
        return false;
    vm->eph = ne;
    vm->eph_cap = ncap;
    return true;
}

void js_weak_vm_free(JsVm *vm) {
    js_realloc_internal(vm, vm->eph, vm->eph_cap * sizeof *vm->eph, 0);
    vm->eph = NULL;
    vm->eph_cap = vm->eph_len = 0;
}

/* KEY, which W does not have, joins it with VALUE (ignored for a set). False on OOM, with W as
 * it was. Everything is read from W here, so it can be tried again after a collection, which
 * prunes W. */
static bool weak_append(JsVm *vm, JsWeakObj *w, JsValue key, JsValue value) {
    bool map = w->obj.obj_kind == JS_OBJ_WEAKMAP;
    if (map && !eph_reserve(vm))
        return false;
    if (!weak_reserve(vm, w, w->count + 1))
        return false;
    w->keys[w->count] = key;
    if (map)
        w->values[w->count] = value;
    w->count++;
    if (!js_valindex_add(vm, &w->index, &w->index_cap, w->keys, w->count, w->count - 1)) {
        w->count--;
        return false;
    }
    if (map)
        vm->weak_entries++;
    return true;
}

/* A weak map's or set's KEY, when it has it, gets VALUE (ignored for a set). False: it has no
 * such key. */
static bool weak_replace(JsWeakObj *w, JsValue key, JsValue value) {
    js_work(256); /* hashing and probing, as a Map's set (js_mapobj.c) */
    int64_t i = weak_find(w, key);
    if (i >= 0 && w->values)
        w->values[(uint32_t)i] = value;
    return i >= 0;
}

/* A weak map's or set's KEY gets VALUE (ignored for a set). False on OOM. Never collects: for
 * the tables the runtime keeps on the side, whose callers hold what they like. */
static bool weak_put(JsVm *vm, JsWeakObj *w, JsValue key, JsValue value) {
    return weak_replace(w, key, value) || weak_append(vm, w, key, value);
}

/* weak_put for the natives: a new key is a GC safe point, as a Map's is (mapobj_set): when the
 * heap limit refuses the table's growth, a collection and one more try. The table, the key and
 * the value are kept here, and everything else the caller holds is rooted. */
static bool weak_put_safe(JsVm *vm, JsWeakObj *w, JsValue key, JsValue value) {
    if (weak_replace(w, key, value))
        return true;
    bool ok = !vm->gc_stress && weak_append(vm, w, key, value);
    if (ok || (!vm->gc_stress && !vm->gc_wanted))
        return ok; /* done, or refused and not by the heap limit */
    JsValue wv = js_value_from_cell(&w->obj.gc);
    js_gc_protect(vm, &wv);
    js_gc_protect(vm, &key);
    js_gc_protect(vm, &value);
    js_gc_safe_point(vm);
    if (vm->gc_stress)
        ok = weak_append(vm, w, key, value);
    if (!ok && js_gc_make_room(vm) && !(ok = weak_append(vm, w, key, value)))
        js_gc_no_room(vm);
    js_gc_unprotect(vm, &value);
    js_gc_unprotect(vm, &key);
    js_gc_unprotect(vm, &wv);
    return ok;
}

/* Removes the entry at I, moving the last one into its place (there is no order to keep).
 * REINDEX keeps the index right as it goes, at the cost of a lookup (a prune rebuilds it once at
 * the end instead). Allocates nothing. */
static void weak_remove_at(JsVm *vm, JsWeakObj *w, uint32_t i, bool reindex) {
    if (w->obj.obj_kind == JS_OBJ_WEAKMAP)
        vm->weak_entries--;
    if (reindex)
        js_valindex_remove(w->index, w->index_cap, w->keys, i);
    uint32_t last = --w->count;
    if (i != last) {
        if (reindex)
            js_valindex_move(w->index, w->index_cap, w->keys, last, i);
        w->keys[i] = w->keys[last];
        if (w->values)
            w->values[i] = w->values[last];
        if (w->tokens)
            w->tokens[i] = w->tokens[last];
    }
}

static bool weak_alloc(JsContext *ctx, uint8_t kind, JsObject *proto, bool listed, JsValue *out) {
    JsGcCell *c = js_gc_new_cell(ctx->vm, JS_KIND_OBJECT, sizeof(JsWeakObj));
    if (!c)
        return false;
    JsWeakObj *w = (JsWeakObj *)c;
    w->obj.obj_kind = kind;
    w->obj.obj_flags = 0;
    w->obj.error_cause = 0;
    js_map_init(&w->obj.props);
    w->obj.elems = NULL;
    w->obj.elem_count = w->obj.elem_cap = 0;
    w->obj.proto = proto ? js_value_from_cell(&proto->gc) : js_undefined();
    w->keys = w->values = w->tokens = NULL;
    w->count = w->cap = w->vcap = w->tcap = 0;
    w->index = NULL;
    w->index_cap = 0;
    w->callback = js_undefined();
    w->target = js_undefined();
    w->pending = w->pending_tokens = NULL;
    w->pending_head = w->pending_count = w->pending_cap = w->pending_tcap = 0;
    w->weak_next = NULL;
    if (listed) {
        w->weak_next = ctx->vm->weak_list;
        ctx->vm->weak_list = w;
    }
    *out = js_value_from_cell(c);
    return true;
}

static bool this_weak(JsContext *ctx, JsValue tv, uint8_t kind, const char *cls, JsWeakObj **out, JsValue *r) {
    if (!js_is_object(tv) || js_value_object(tv)->obj_kind != kind)
        return (*r = js_error_receiver(ctx, cls, tv)), false;
    *out = (JsWeakObj *)js_value_object(tv);
    return true;
}

bool js_weak_side_set(JsContext *ctx, JsObject **table, JsValue key, JsValue value) {
    if (!*table) {
        JsValue tv;
        js_gc_protect(ctx->vm, &key);
        js_gc_protect(ctx->vm, &value);
        bool ok = weak_alloc(ctx, JS_OBJ_WEAKMAP, NULL, true, &tv);
        js_gc_unprotect(ctx->vm, &value);
        js_gc_unprotect(ctx->vm, &key);
        if (!ok)
            return false;
        *table = js_value_object(tv);
    }
    return weak_put(ctx->vm, (JsWeakObj *)*table, key, value);
}

bool js_weak_side_get(const JsObject *table, JsValue key, JsValue *out) {
    if (!table || !weak_ok(key))
        return false;
    const JsWeakObj *w = (const JsWeakObj *)table;
    int64_t i = weak_find(w, key);
    if (i < 0)
        return false;
    *out = w->values[(uint32_t)i];
    return true;
}

/* ---- the collector's side ---- */

void js_weak_mark(JsVm *vm, JsObject *o) {
    JsWeakObj *w = (JsWeakObj *)o;
    if (o->obj_kind == JS_OBJ_WEAKMAP) {
        /* the values of the keys found live before the map was; a key found later looks its
         * entries up (js_weak_arrived) */
        vm->gc_visits += 16 * (size_t)w->count;
        for (uint32_t i = 0; i < w->count; i++)
            if (cell_marked(w->keys[i]))
                js_gc_mark_value(vm, w->values[i]);
        return;
    }
    if (o->obj_kind != JS_OBJ_FINREG)
        return; /* keys and targets are weak */
    js_gc_mark_value(vm, w->callback);
    vm->gc_visits += (size_t)w->count + (w->pending_count - w->pending_head);
    for (uint32_t i = 0; i < w->count; i++)
        js_gc_mark_value(vm, w->values[i]); /* held values: strong */
    for (uint32_t i = w->pending_head; i < w->pending_count; i++)
        js_gc_mark_value(vm, w->pending[i]);
}

size_t js_weak_release(JsVm *vm, JsObject *o) {
    JsWeakObj *w = (JsWeakObj *)o;
    if (o->obj_kind == JS_OBJ_WEAKMAP)
        vm->weak_entries -= w->count;
    js_realloc_raw(vm, w->keys, (size_t)w->cap * sizeof(JsValue), 0);
    js_realloc_raw(vm, w->values, (size_t)w->vcap * sizeof(JsValue), 0);
    js_realloc_raw(vm, w->tokens, (size_t)w->tcap * sizeof(JsValue), 0);
    js_realloc_raw(vm, w->index, (size_t)w->index_cap * sizeof(int32_t), 0);
    js_realloc_raw(vm, w->pending, (size_t)w->pending_cap * sizeof(JsValue), 0);
    js_realloc_raw(vm, w->pending_tokens, (size_t)w->pending_tcap * sizeof(JsValue), 0);
    return sizeof(JsWeakObj);
}

/* Sorts E[0..N) by key, in place and in n log n whatever the order it comes in (a heap sort:
 * nothing can be allocated here, and the order is a script's to choose) */
static bool eph_less(const JsEphemeron *a, const JsEphemeron *b) {
    return (uintptr_t)a->key < (uintptr_t)b->key;
}

static void eph_sift(JsEphemeron *e, size_t i, size_t n) {
    JsEphemeron x = e[i];
    for (;;) {
        size_t c = 2 * i + 1;
        if (c >= n)
            break;
        if (c + 1 < n && eph_less(&e[c], &e[c + 1]))
            c++;
        if (!eph_less(&x, &e[c]))
            break;
        e[i] = e[c];
        i = c;
    }
    e[i] = x;
}

static void eph_sort(JsEphemeron *e, size_t n) {
    for (size_t i = n / 2; i-- > 0;)
        eph_sift(e, i, n);
    for (size_t m = n; m-- > 1;) {
        JsEphemeron x = e[0];
        e[0] = e[m];
        e[m] = x;
        eph_sift(e, 0, m);
    }
}

void js_weak_await(JsVm *vm) {
    size_t n = 0;
    for (JsWeakObj *w = vm->weak_list; w; w = w->weak_next) {
        if (w->obj.obj_kind != JS_OBJ_WEAKMAP)
            continue;
        bool live = (w->obj.gc.mark & JS_MARK_LIVE) != 0;
        vm->gc_visits += 16 * (size_t)w->count;
        for (uint32_t i = 0; i < w->count; i++) {
            JsValue v = w->values[i];
            if (!js_value_is_cell(v) || cell_marked(v))
                continue; /* nothing that a key would keep alive */
            JsGcCell *k = js_value_cell(w->keys[i]);
            if (k->mark & JS_MARK_LIVE) {
                if (live)
                    js_gc_mark_value(vm, v);
                continue; /* a map reached later marks it then (js_weak_mark) */
            }
            if (n == vm->eph_cap) {
                /* not while weak_put keeps the room; abandoned like a mark stack too small */
                vm->mark_overflow = true;
                return;
            }
            k->mark = JS_MARK_AWAITED;
            vm->eph[n].key = k;
            vm->eph[n].map = w;
            n++;
        }
    }
    vm->eph_len = n;
    eph_sort(vm->eph, n);
    /* the sort's steps, each about what a value looked at is */
    for (size_t m = n; m > 1; m >>= 1)
        vm->gc_visits += 2 * n;
}

void js_weak_arrived(JsVm *vm, JsGcCell *key) {
    const JsEphemeron *e = vm->eph;
    size_t lo = 0, hi = vm->eph_len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if ((uintptr_t)e[mid].key < (uintptr_t)key)
            lo = mid + 1;
        else
            hi = mid;
    }
    JsValue kv = js_value_from_cell(key);
    for (; lo < vm->eph_len && e[lo].key == key; lo++) {
        JsWeakObj *w = e[lo].map;
        vm->gc_visits += 4; /* the search's share, and the entry found again */
        if (!(w->obj.gc.mark & JS_MARK_LIVE))
            continue; /* if it is reached, it finds this key live (js_weak_mark) */
        int64_t i = weak_find(w, kv);
        if (i >= 0)
            js_gc_mark_value(vm, w->values[(uint32_t)i]);
    }
}

void js_weak_settle(JsVm *vm) {
    for (size_t i = 0; i < vm->eph_len; i++)
        if (vm->eph[i].key->mark == JS_MARK_AWAITED)
            vm->eph[i].key->mark = JS_MARK_NONE;
    vm->eph_len = 0;
}

void js_weak_prune(JsVm *vm) {
    JsWeakObj **link = &vm->weak_list;
    while (*link) {
        JsWeakObj *w = *link;
        if (!w->obj.gc.mark) { /* about to be freed itself */
            *link = w->weak_next;
            continue;
        }
        link = &w->weak_next;
        switch (w->obj.obj_kind) {
        case JS_OBJ_WEAKMAP:
        case JS_OBJ_WEAKSET: {
            uint32_t before = w->count;
            for (uint32_t i = w->count; i-- > 0;)
                if (!cell_marked(w->keys[i]))
                    weak_remove_at(vm, w, i, false);
            if (w->count != before)
                js_valindex_rebuild(w->index, w->index_cap, w->keys, w->count);
            break;
        }
        case JS_OBJ_WEAKREF:
            if (js_value_is_cell(w->target) && !cell_marked(w->target))
                w->target = js_undefined();
            break;
        case JS_OBJ_FINREG:
            for (uint32_t i = w->pending_head; i < w->pending_count; i++)
                if (js_value_is_cell(w->pending_tokens[i]) && !cell_marked(w->pending_tokens[i]))
                    w->pending_tokens[i] = js_undefined();
            for (uint32_t i = w->count; i-- > 0;) {
                if (js_value_is_cell(w->tokens[i]) && !cell_marked(w->tokens[i]))
                    w->tokens[i] = js_undefined();
                if (cell_marked(w->keys[i]))
                    continue;
                /* room reserved at register: count + pending_count never exceeds pending_cap */
                w->pending[w->pending_count] = w->values[i];
                w->pending_tokens[w->pending_count] = w->tokens[i];
                w->pending_count++;
                weak_remove_at(vm, w, i, false);
                if (js_is_function(w->callback))
                    vm->weak_cleanup_pending = true;
            }
            break;
        default:
            break;
        }
    }
}

bool js_weak_run_cleanups(JsContext *ctx) {
    JsVm *vm = ctx->vm;
    bool ran = false;
    vm->weak_cleanup_pending = false;
    for (;;) {
        JsWeakObj *w = vm->weak_list;
        while (w && !(w->obj.obj_kind == JS_OBJ_FINREG && w->pending_head < w->pending_count))
            w = w->weak_next;
        if (!w || vm->interrupt)
            return ran;
        JsValue wv = js_value_from_cell(&w->obj.gc), held = js_undefined(), res;
        js_gc_protect(vm, &wv);
        js_gc_protect(vm, &held);
        while (w->pending_head < w->pending_count && !vm->interrupt) {
            held = w->pending[w->pending_head++]; /* in the order they died */
            uint32_t left = w->pending_count - w->pending_head;
            if (left == 0) {
                w->pending_head = w->pending_count = 0;
            } else if (w->pending_head >= 64 && w->pending_head >= left) {
                /* the taken ones are half the list: the rest move down, each one once for
                 * every one taken, so the room register reserves stays in use */
                memmove(w->pending, w->pending + w->pending_head, left * sizeof(JsValue));
                memmove(w->pending_tokens, w->pending_tokens + w->pending_head, left * sizeof(JsValue));
                w->pending_head = 0;
                w->pending_count = left;
            }
            ran = true;
            /* an error the callback throws goes nowhere, as a job's does; the rest still run */
            if (!js_call(ctx, w->callback, js_undefined(), &held, 1, &res))
                (void)js_take_error(ctx);
        }
        js_gc_unprotect(vm, &held);
        js_gc_unprotect(vm, &wv);
    }
}

/* ---- WeakMap ---- */

static bool wm_set(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKMAP, "WeakMap", &w, r))
        return false;
    if (!weak_ok(ARG(0)))
        return nthrow(ctx, r, "TypeError: Invalid value used as weak map key");
    if (!weak_put_safe(ctx->vm, w, ARG(0), ARG(1)))
        return nthrow(ctx, r, "out of memory");
    *r = tv;
    return true;
}

static bool wm_get(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKMAP, "WeakMap", &w, r))
        return false;
    int64_t i = weak_ok(ARG(0)) ? weak_find(w, ARG(0)) : -1;
    *r = i >= 0 ? w->values[(uint32_t)i] : js_undefined();
    return true;
}

static bool wm_has(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKMAP, "WeakMap", &w, r))
        return false;
    *r = js_bool(weak_ok(ARG(0)) && weak_find(w, ARG(0)) >= 0);
    return true;
}

static bool wm_delete(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKMAP, "WeakMap", &w, r))
        return false;
    int64_t i = weak_ok(ARG(0)) ? weak_find(w, ARG(0)) : -1;
    if (i >= 0) {
        js_work(256); /* as a Map's delete: hashing and probing, and the last entry's move */
        weak_remove_at(ctx->vm, w, (uint32_t)i, true);
    }
    *r = js_bool(i >= 0);
    return true;
}

static bool wm_getOrInsert(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKMAP, "WeakMap", &w, r))
        return false;
    if (!weak_ok(ARG(0)))
        return nthrow(ctx, r, "TypeError: Invalid value used as weak map key");
    int64_t i = weak_find(w, ARG(0));
    if (i >= 0) {
        *r = w->values[(uint32_t)i];
        return true;
    }
    if (!weak_put_safe(ctx->vm, w, ARG(0), ARG(1)))
        return nthrow(ctx, r, "out of memory");
    *r = ARG(1);
    return true;
}

static bool wm_getOrInsertComputed(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKMAP, "WeakMap", &w, r))
        return false;
    if (!weak_ok(ARG(0)))
        return nthrow(ctx, r, "TypeError: Invalid value used as weak map key");
    if (!js_is_function(ARG(1)))
        return nthrow(ctx, r, "TypeError: WeakMap.prototype.getOrInsertComputed is not a function");
    int64_t i = weak_find(w, ARG(0));
    if (i >= 0) {
        *r = w->values[(uint32_t)i];
        return true;
    }
    JsValue wv = tv, key = ARG(0), val;
    js_gc_protect(ctx->vm, &wv);
    js_gc_protect(ctx->vm, &key);
    bool ok = js_call(ctx, ARG(1), js_undefined(), &key, 1, &val);
    if (ok) {
        js_gc_protect(ctx->vm, &val);
        if (!weak_put_safe(ctx->vm, w, key, val)) {
            js_gc_unprotect(ctx->vm, &val);
            val = js_error_from_ascii(ctx, "out of memory");
            ok = false;
        } else {
            js_gc_unprotect(ctx->vm, &val);
        }
    }
    js_gc_unprotect(ctx->vm, &key);
    js_gc_unprotect(ctx->vm, &wv);
    *r = val;
    return ok;
}

static bool g_WeakMap(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    (void)tv;
    if (!js_native_is_new(ctx))
        return nthrow(ctx, r, "TypeError: Constructor WeakMap requires 'new'");
    JsValue wv;
    if (!weak_alloc(ctx, JS_OBJ_WEAKMAP, ctx->weakmap_proto, true, &wv))
        return nthrow(ctx, r, "out of memory");
    if (!js_is_undefined(ARG(0)) && !js_is_null(ARG(0))) {
        js_gc_protect(ctx->vm, &wv);
        bool ok = js_collection_fill(ctx, wv, ARG(0), true, wm_set, r);
        js_gc_unprotect(ctx->vm, &wv);
        if (!ok)
            return false;
    }
    *r = wv;
    return true;
}

/* ---- WeakSet ---- */

static bool ws_add(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKSET, "WeakSet", &w, r))
        return false;
    if (!weak_ok(ARG(0)))
        return nthrow(ctx, r, "TypeError: Invalid value used in weak set");
    if (!weak_put_safe(ctx->vm, w, ARG(0), js_undefined()))
        return nthrow(ctx, r, "out of memory");
    *r = tv;
    return true;
}

static bool ws_has(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKSET, "WeakSet", &w, r))
        return false;
    *r = js_bool(weak_ok(ARG(0)) && weak_find(w, ARG(0)) >= 0);
    return true;
}

static bool ws_delete(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKSET, "WeakSet", &w, r))
        return false;
    int64_t i = weak_ok(ARG(0)) ? weak_find(w, ARG(0)) : -1;
    if (i >= 0) {
        js_work(256); /* as a Set's delete */
        weak_remove_at(ctx->vm, w, (uint32_t)i, true);
    }
    *r = js_bool(i >= 0);
    return true;
}

static bool g_WeakSet(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    (void)tv;
    if (!js_native_is_new(ctx))
        return nthrow(ctx, r, "TypeError: Constructor WeakSet requires 'new'");
    JsValue wv;
    if (!weak_alloc(ctx, JS_OBJ_WEAKSET, ctx->weakset_proto, true, &wv))
        return nthrow(ctx, r, "out of memory");
    if (!js_is_undefined(ARG(0)) && !js_is_null(ARG(0))) {
        js_gc_protect(ctx->vm, &wv);
        bool ok = js_collection_fill(ctx, wv, ARG(0), false, ws_add, r);
        js_gc_unprotect(ctx->vm, &wv);
        if (!ok)
            return false;
    }
    *r = wv;
    return true;
}

/* ---- WeakRef ---- */

/* AddToKeptObjects: TARGET stays alive to the end of the job. A GC safe point (weak_put_safe):
 * the two callers are natives, with a WeakRef they made kept. */
static bool keep_during_job(JsContext *ctx, JsValue target) {
    if (!ctx->weak_kept) {
        JsValue kv;
        js_gc_protect(ctx->vm, &target);
        bool ok = weak_alloc(ctx, JS_OBJ_WEAKSET, NULL, false, &kv);
        js_gc_unprotect(ctx->vm, &target);
        if (!ok)
            return false;
        ctx->weak_kept = js_value_object(kv);
    }
    return weak_put_safe(ctx->vm, (JsWeakObj *)ctx->weak_kept, target, js_undefined());
}

void js_weak_mark_kept(JsVm *vm, JsObject *kept) {
    JsWeakObj *w = (JsWeakObj *)kept;
    js_gc_mark_cell(vm, &kept->gc);
    vm->gc_visits += w->count;
    for (uint32_t i = 0; i < w->count; i++)
        js_gc_mark_value(vm, w->keys[i]);
}

void js_weak_clear_kept(JsContext *ctx) {
    JsWeakObj *w = (JsWeakObj *)ctx->weak_kept;
    if (!w || !w->count)
        return;
    w->count = 0;
    if (w->index_cap > 64) {
        /* a job that kept many: the storage goes back, so that emptying it is not paid for again
         * by every later job that keeps one */
        js_realloc_raw(ctx->vm, w->keys, (size_t)w->cap * sizeof(JsValue), 0);
        js_realloc_raw(ctx->vm, w->index, (size_t)w->index_cap * sizeof(int32_t), 0);
        w->keys = NULL;
        w->index = NULL;
        w->cap = w->index_cap = 0;
    } else {
        js_valindex_rebuild(w->index, w->index_cap, w->keys, 0);
    }
}

static bool g_WeakRef(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    (void)tv;
    if (!js_native_is_new(ctx))
        return nthrow(ctx, r, "TypeError: Constructor WeakRef requires 'new'");
    if (!weak_ok(ARG(0)))
        return nthrow(ctx, r, "TypeError: WeakRef: invalid target");
    JsValue wv;
    if (!weak_alloc(ctx, JS_OBJ_WEAKREF, ctx->weakref_proto, true, &wv))
        return nthrow(ctx, r, "out of memory");
    ((JsWeakObj *)js_value_object(wv))->target = ARG(0);
    js_gc_protect(ctx->vm, &wv);
    bool ok = keep_during_job(ctx, ARG(0));
    js_gc_unprotect(ctx->vm, &wv);
    if (!ok)
        return nthrow(ctx, r, "out of memory");
    *r = wv;
    return true;
}

static bool wr_deref(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    (void)args;
    (void)argc;
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_WEAKREF, "WeakRef", &w, r))
        return false;
    JsValue t = w->target;
    if (!js_is_undefined(t) && !keep_during_job(ctx, t))
        return nthrow(ctx, r, "out of memory");
    *r = t;
    return true;
}

/* ---- FinalizationRegistry ---- */

static bool g_FinalizationRegistry(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    (void)tv;
    if (!js_native_is_new(ctx))
        return nthrow(ctx, r, "TypeError: Constructor FinalizationRegistry requires 'new'");
    if (!js_is_function(ARG(0)))
        return nthrow(ctx, r, "TypeError: FinalizationRegistry: cleanup must be callable");
    JsValue wv;
    if (!weak_alloc(ctx, JS_OBJ_FINREG, ctx->finreg_proto, true, &wv))
        return nthrow(ctx, r, "out of memory");
    ((JsWeakObj *)js_value_object(wv))->callback = ARG(0);
    *r = wv;
    return true;
}

/* Room for one more registration: in the table, and in the pending list, which has room for
 * every registration so that the collector never allocates */
static bool fr_reserve(JsVm *vm, JsWeakObj *w) {
    uint32_t need = w->count + w->pending_count + 1;
    return js_valindex_reserve(vm, &w->pending, &w->pending_cap, need) &&
           js_valindex_reserve(vm, &w->pending_tokens, &w->pending_tcap, need) &&
           weak_reserve(vm, w, w->count + 1);
}

static bool fr_register(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_FINREG, "FinalizationRegistry", &w, r))
        return false;
    JsValue target = ARG(0), held = ARG(1), token = ARG(2);
    if (!weak_ok(target))
        return nthrow(ctx, r, "TypeError: FinalizationRegistry.prototype.register: invalid target");
    if (js_strict_equals(target, held))
        return nthrow(ctx, r, "TypeError: FinalizationRegistry.prototype.register: target and holdings must not be same");
    if (!weak_ok(token) && !js_is_undefined(token))
        return (*r = js_error_fmt(ctx, "TypeError: Invalid unregisterToken ('%v')", token)), false;
    /* A GC safe point (js_gc_safe_point): the registry and the three values are this native's
     * receiver and arguments. A collection moves the registrations whose targets died to the
     * pending list, so the room is worked out again after one. */
    js_gc_safe_point(ctx->vm);
    bool room = fr_reserve(ctx->vm, w);
    if (!room && js_gc_make_room(ctx->vm) && !(room = fr_reserve(ctx->vm, w)))
        js_gc_no_room(ctx->vm);
    if (!room)
        return nthrow(ctx, r, "out of memory");
    w->keys[w->count] = target;
    w->values[w->count] = held;
    w->tokens[w->count] = token;
    w->count++;
    *r = js_undefined();
    return true;
}

static bool fr_unregister(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r) {
    JsWeakObj *w;
    if (!this_weak(ctx, tv, JS_OBJ_FINREG, "FinalizationRegistry", &w, r))
        return false;
    JsValue token = ARG(0);
    if (!weak_ok(token))
        return (*r = js_error_fmt(ctx, "TypeError: Invalid unregisterToken ('%v')", token)), false;
    bool removed = false;
    /* Every registration is looked at, about 3 ns each. A token's registrations go together or
     * not at all, so the whole is counted first and not begun on a budget that cannot pay. */
    if (!js_work_ahead(((uint64_t)w->count + (w->pending_count - w->pending_head)) * 8))
        return nthrow(ctx, r, "out of memory");
    for (uint32_t i = w->count; i-- > 0;) {
        if (js_strict_equals(w->tokens[i], token)) {
            weak_remove_at(ctx->vm, w, i, false);
            removed = true;
        }
    }
    /* The dead whose callbacks have not run yet, which stay in the order they died in: the ones
     * kept move down in one pass. Each one removed used to move all that followed it, so a
     * token shared by every registration cost the square of their number. */
    uint32_t kept = 0;
    for (uint32_t i = w->pending_head; i < w->pending_count; i++) {
        if (js_strict_equals(w->pending_tokens[i], token)) {
            removed = true;
            continue;
        }
        w->pending[kept] = w->pending[i];
        w->pending_tokens[kept] = w->pending_tokens[i];
        kept++;
    }
    w->pending_head = 0;
    w->pending_count = kept;
    *r = js_bool(removed);
    return true;
}

/* ---- registration ---- */

static bool def_method(JsContext *ctx, JsObject *table, const char *name, JsNativeFn fn) {
    JsValue nf = js_native_new(ctx, name, fn, NULL);
    return js_is_function(nf) && js_object_set_ascii(ctx, table, name, nf);
}

typedef struct {
    const char *name;
    JsNativeFn fn;
} WeakMethod;

static bool def_class(JsContext *ctx, const char *name, JsNativeFn ctor_fn, JsObject **proto_slot,
                      const WeakMethod *methods, size_t n) {
    JsValue t = js_object_new(ctx);
    if (!js_is_object(t))
        return false;
    *proto_slot = js_value_object(t); /* rooted via the context now */
    JsValue ctor = js_native_new(ctx, name, ctor_fn, NULL);
    if (!js_is_function(ctor))
        return false;
    js_native_builtin_ctor(ctor, *proto_slot);
    if (!js_object_set_ascii(ctx, *proto_slot, "constructor", ctor)) /* first, as V8 lists it */
        return false;
    for (size_t i = 0; i < n; i++)
        if (!def_method(ctx, *proto_slot, methods[i].name, methods[i].fn))
            return false;
    return js_object_set_ascii(ctx, ctx->globals, name, ctor);
}

bool js_weak_builtins_init(JsContext *ctx) {
    static const WeakMethod wm[] = {
        {"delete", wm_delete}, {"get", wm_get}, {"set", wm_set}, {"has", wm_has},
        {"getOrInsert", wm_getOrInsert}, {"getOrInsertComputed", wm_getOrInsertComputed},
    };
    static const WeakMethod ws[] = {{"delete", ws_delete}, {"has", ws_has}, {"add", ws_add}};
    static const WeakMethod wr[] = {{"deref", wr_deref}};
    static const WeakMethod fr[] = {{"register", fr_register}, {"unregister", fr_unregister}};
    return def_class(ctx, "WeakMap", g_WeakMap, &ctx->weakmap_proto, wm, sizeof wm / sizeof wm[0]) &&
           def_class(ctx, "WeakSet", g_WeakSet, &ctx->weakset_proto, ws, sizeof ws / sizeof ws[0]) &&
           def_class(ctx, "WeakRef", g_WeakRef, &ctx->weakref_proto, wr, sizeof wr / sizeof wr[0]) &&
           def_class(ctx, "FinalizationRegistry", g_FinalizationRegistry, &ctx->finreg_proto, fr,
                     sizeof fr / sizeof fr[0]);
}
