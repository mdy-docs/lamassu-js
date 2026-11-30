#include "js_bytecode.h"
#include "lamassu_internal.h"

JsValue js_object_new(JsContext *ctx) {
    JsGcCell *c = js_gc_new_cell(ctx->vm, JS_KIND_OBJECT, sizeof(JsObject));
    if (!c)
        return js_undefined();
    JsObject *o = (JsObject *)c;
    o->obj_kind = JS_OBJ_PLAIN;
    o->obj_flags = 0;
    js_map_init(&o->props);
    o->elems = NULL;
    o->elem_count = o->elem_cap = 0;
    /* Bootstrap case: while js_builtins_init is creating ctx->object_proto
     * itself, ctx->object_proto is still NULL here, so this correctly
     * produces the one object with no [[Prototype]] — matching real JS's
     * `Object.getPrototypeOf(Object.prototype) === null`. Every other call,
     * made after that assignment, chains to it normally. */
    o->proto = ctx->object_proto ? js_value_from_cell(&ctx->object_proto->gc) : js_undefined();
    return js_value_from_cell(c);
}

JsValue js_host_object_new(JsContext *ctx, const JsHostClass *cls, void *ptr, size_t external_bytes) {
    if (!cls)
        return js_undefined();
    JsGcCell *c = js_gc_new_cell(ctx->vm, JS_KIND_OBJECT, sizeof(JsHostObject));
    if (!c)
        return js_undefined();
    JsHostObject *h = (JsHostObject *)c;
    h->obj.obj_kind = JS_OBJ_HOST;
    h->obj.obj_flags = 0;
    h->obj.error_cause = 0;
    js_map_init(&h->obj.props);
    h->obj.elems = NULL;
    h->obj.elem_count = h->obj.elem_cap = 0;
    h->obj.proto = ctx->object_proto ? js_value_from_cell(&ctx->object_proto->gc) : js_undefined();
    h->cls = cls;
    h->ptr = ptr;
    h->external_bytes = external_bytes;
    ctx->vm->external_bytes += external_bytes;
    return js_value_from_cell(c);
}

static JsHostObject *host_of(JsValue v, const JsHostClass *cls) {
    if (!js_is_object(v) || !cls)
        return NULL;
    JsObject *o = js_value_object(v);
    if (o->obj_kind != JS_OBJ_HOST || ((JsHostObject *)o)->cls != cls)
        return NULL;
    return (JsHostObject *)o;
}

void *js_host_object_ptr(JsValue v, const JsHostClass *cls) {
    JsHostObject *h = host_of(v, cls);
    return h ? h->ptr : NULL;
}

bool js_host_object_set_external(JsVm *vm, JsValue v, const JsHostClass *cls, size_t external_bytes) {
    JsHostObject *h = host_of(v, cls);
    if (!h)
        return false;
    vm->external_bytes = vm->external_bytes - h->external_bytes + external_bytes;
    h->external_bytes = external_bytes;
    return true;
}

size_t js_gc_external_bytes(const JsVm *vm) { return vm->external_bytes; }

/* Called by js_gc_free_cell: runs the class finalizer once and returns the cell's size. */
size_t js_host_object_release(JsVm *vm, JsObject *o) {
    JsHostObject *h = (JsHostObject *)o;
    vm->external_bytes -= h->external_bytes;
    h->external_bytes = 0;
    if (h->cls && h->cls->finalize)
        h->cls->finalize(h->ptr, h->cls->userdata);
    h->ptr = NULL;
    return sizeof(JsHostObject);
}

JsObject *js_array_new_cell(JsContext *ctx, uint32_t reserve) {
    JsVm *vm = ctx->vm;
    JsGcCell *c = js_gc_new_cell(vm, JS_KIND_OBJECT, sizeof(JsObject));
    if (!c)
        return NULL;
    JsObject *o = (JsObject *)c;
    o->obj_kind = JS_OBJ_ARRAY;
    o->obj_flags = 0;
    js_map_init(&o->props);
    o->elems = NULL;
    o->elem_count = o->elem_cap = 0;
    o->proto = ctx->array_proto ? js_value_from_cell(&ctx->array_proto->gc) : js_undefined();
    if (reserve > JS_MAX_ARRAY_LENGTH) /* no array holds that many: the callers check first */
        return NULL;
    if (reserve) {
        if (!vm->gc_stress)
            o->elems = js_realloc_raw(vm, NULL, 0, (size_t)reserve * sizeof(JsValue));
        if (!o->elems && (vm->gc_stress || vm->gc_wanted)) {
            /* a safe point: the array is a cell like any other by now, and nothing holds it yet */
            JsValue av = js_value_from_cell(&o->gc);
            js_gc_protect(vm, &av);
            o->elems = js_realloc_safe(vm, NULL, 0, (size_t)reserve * sizeof(JsValue));
            js_gc_unprotect(vm, &av);
        }
        if (!o->elems)
            return NULL;
        o->elem_cap = reserve;
    }
    return o;
}

/* Room for WANT elements in ARR. SAFE: the block may be collected for (js_realloc_safe), which
 * only a caller at a safe point asks. */
static bool js_array_reserve(JsVm *vm, JsObject *arr, uint32_t want, bool safe) {
    if (want <= arr->elem_cap)
        return true;
    if (want > JS_MAX_ARRAY_LENGTH)
        return false;
    uint32_t ncap = arr->elem_cap ? arr->elem_cap * 2 : 8; /* elem_cap <= 2**27: no wrap */
    while (ncap < want)
        ncap *= 2;
    if (ncap > JS_MAX_ARRAY_LENGTH)
        ncap = JS_MAX_ARRAY_LENGTH;
    size_t old_size = (size_t)arr->elem_cap * sizeof(JsValue), new_size = (size_t)ncap * sizeof(JsValue);
    JsValue *ne = safe ? js_realloc_safe(vm, arr->elems, old_size, new_size)
                       : js_realloc_raw(vm, arr->elems, old_size, new_size);
    if (!ne)
        return false;
    arr->elems = ne;
    arr->elem_cap = ncap;
    return true;
}

/* These two never collect: a caller may hold the array, the value and anything else in C locals
 * only, and most do. Past the heap limit they fail though a collection would have made room;
 * the _safe pair below is for the callers that can stand one. */
bool js_array_append(JsVm *vm, JsObject *arr, JsValue v) {
    if (!js_array_reserve(vm, arr, arr->elem_count + 1, false))
        return false;
    arr->elems[arr->elem_count++] = v;
    return true;
}

/* The slots of ARR from its end up to IDX, undefined (there are no holes), with room for them
 * made. Charged as guest work before it is done: room the array already had (a length set back
 * up after it was cut) is otherwise a fill of up to 2**27 slots for one instruction. A fill the
 * budget cannot pay for is not done, as the allocator does not make a block whose charge would
 * spend it: the fiber throws the budget's error. Out of line: an append has no gap. */
static JS_NOINLINE bool array_fill_gap(JsObject *arr, uint32_t idx) {
    if (!js_work_ahead((uint64_t)(idx - arr->elem_count) * sizeof(JsValue)))
        return false;
    for (uint32_t i = arr->elem_count; i < idx; i++)
        arr->elems[i] = js_undefined();
    return true;
}

static bool array_set_index(JsVm *vm, JsObject *arr, uint32_t idx, JsValue v, bool safe) {
    if (idx < arr->elem_count) {
        arr->elems[idx] = v;
        return true;
    }
    if (!js_array_reserve(vm, arr, idx + 1, safe))
        return false;
    if (idx > arr->elem_count && !array_fill_gap(arr, idx))
        return false;
    arr->elems[idx] = v;
    arr->elem_count = idx + 1;
    return true;
}

bool js_array_set_index(JsVm *vm, JsObject *arr, uint32_t idx, JsValue v) {
    return array_set_index(vm, arr, idx, v, false);
}

/*
 * The same two as GC safe points, as making a cell is (js_gc_safe_point): when the heap limit
 * refuses the growth, a collection and one more try. The array and the value are kept here;
 * everything else the caller holds across the call is rooted. With room already there it is one
 * comparison more.
 */
bool js_array_append_safe(JsVm *vm, JsObject *arr, JsValue v) {
    if (arr->elem_count < arr->elem_cap && !vm->gc_stress) {
        arr->elems[arr->elem_count++] = v;
        return true;
    }
    return js_array_set_index_safe(vm, arr, arr->elem_count, v);
}

bool js_array_set_index_safe(JsVm *vm, JsObject *arr, uint32_t idx, JsValue v) {
    bool done = !vm->gc_stress && array_set_index(vm, arr, idx, v, false);
    if (done || (!vm->gc_stress && !vm->gc_wanted))
        return done; /* or refused and not by the heap limit */
    JsValue av = js_value_from_cell(&arr->gc);
    js_gc_protect(vm, &av);
    js_gc_protect(vm, &v);
    js_gc_safe_point(vm);
    bool ok = array_set_index(vm, arr, idx, v, true);
    js_gc_unprotect(vm, &v);
    js_gc_unprotect(vm, &av);
    return ok;
}

/*
 * Canonical atom for a read-only key lookup: an uninterned key string with
 * no canonical twin cannot name an existing property.
 */
static JsString *js_object_key_lookup(JsVm *vm, JsValue key) {
    if (!js_is_string(key))
        return NULL;
    JsString *s = js_value_string(key);
    if (s->interned)
        return s;
    return js_atoms_find(vm, s->units, s->length, s->hash);
}

JsValue js_object_get(JsVm *vm, JsValue obj, JsValue key) {
    if (!js_is_object(obj))
        return js_undefined();
    JsString *k = js_object_key_lookup(vm, key);
    if (!k)
        return js_undefined();
    bool found;
    JsValue v = js_map_get(&js_value_object(obj)->props, k, &found);
    /* a namespace's let/const export before its declaration has run: the TDZ marker never
     * leaves the engine, so the host sees it as not there yet */
    if (v.bits == JS_SPECIAL_TDZ)
        return js_undefined();
    if (js_is_accessor(v)) {
        /* an accessor property: there is no context here to run its getter in, so the host sees
         * what the `__proto__` accessor reads and undefined for any other (an error's `stack`:
         * js_error_stack gives its frames) */
        if (js_accessor_getter(v) != JS_ACC_PROTO_GET)
            return js_undefined();
        JsValue p = js_value_object(obj)->proto;
        return js_is_undefined(p) ? js_null() : p;
    }
    return v;
}

bool js_object_set(JsVm *vm, JsValue obj, JsValue key, JsValue value) {
    if (!js_is_object(obj) || !js_is_string(key))
        return false;
    /* The host API honours freeze/seal as well. A host that froze an object to
     * keep guest code out would otherwise be able to defeat its own guarantee
     * by accident, and natives share this entry point with guest writes. */
    JsObject *o = js_value_object(obj);
    if (o->obj_flags & (JS_OBJ_FROZEN | JS_OBJ_NAMESPACE))
        return false;
    if (o->obj_flags & (JS_OBJ_NO_ADD | JS_OBJ_ATTRS)) {
        bool found = false;
        JsString *ek = js_atoms_find(vm, js_value_string(key)->units,
                                     js_value_string(key)->length,
                                     js_value_string(key)->hash);
        if (ek)
            js_map_get(&o->props, ek, &found);
        if (found ? (js_map_get_attrs(&o->props, ek) & JS_ATTR_READONLY) != 0
                  : (o->obj_flags & JS_OBJ_NO_ADD) != 0)
            return false;
    }
    js_gc_maybe(vm); /* safe point: obj/key/value are caller-rooted */
    JsString *k = js_intern_cell_safe(vm, js_value_string(key));
    if (!k)
        return false;
    return js_map_set_safe(vm, &js_value_object(obj)->props, k, value);
}

bool js_object_delete(JsVm *vm, JsValue obj, JsValue key) {
    if (!js_is_object(obj))
        return false;
    JsObject *o = js_value_object(obj);
    JsString *k = js_object_key_lookup(vm, key);
    if (!k)
        return false;
    if (js_obj_attrs(o, js_map_get_attrs(&o->props, k)) & JS_ATTR_FIXED)
        return false;
    if (o->obj_flags & JS_OBJ_NAMESPACE)
        return false;
    return js_map_delete(&o->props, k); /* made again, a hidden key enumerates */
}

size_t js_object_size(JsValue obj) {
    if (!js_is_object(obj))
        return 0;
    const JsObject *o = js_value_object(obj);
    size_t n = o->props.count;
    for (uint32_t i = 0; i < o->props.used; i++) {
        const JsString *k = o->props.entries[i].key;
        if (k && k != JS_MAP_TOMBSTONE && js_prop_hidden_at(o, i))
            n--;
    }
    return n;
}

/*
 * The nth own property name — the same walk the interpreter does for
 * Object.keys, so a host and a script enumerating the same object see the
 * same order (index keys ascending, then insertion order). Live slots only:
 * an empty one and a tombstone are skipped.
 */
JsValue js_object_key_at(JsValue obj, size_t index) {
    if (!js_is_object(obj))
        return js_undefined();
    const JsObject *o = js_value_object(obj);
    JsMap *m = &js_value_object(obj)->props;
    js_map_sort_keys(m);
    size_t seen = 0;
    for (uint32_t i = 0; i < m->capacity; i++) {
        JsString *k = m->entries[i].key;
        if (!k || k == JS_MAP_TOMBSTONE || js_prop_hidden_at(o, i))
            continue;
        if (seen == index)
            return js_value_from_cell(&k->gc);
        seen++;
    }
    return js_undefined();
}

/* ---- the host's view of an array ----
 *
 * An array's elements and its length live in `elems`/`elem_count`, not in the
 * property map, so js_object_get and js_object_size are blind to both. These
 * are the same storage the interpreter uses, reached the same way — no
 * [[Prototype]] walk, no `length` setter, no holes.
 */

bool js_is_array(JsValue v) {
    return js_is_object(v) && js_value_object(v)->obj_kind == JS_OBJ_ARRAY;
}

JsValue js_array_new(JsContext *ctx, uint32_t reserve) {
    JsObject *o = js_array_new_cell(ctx, reserve);
    return o ? js_value_from_cell(&o->gc) : js_undefined();
}

uint32_t js_array_length(JsValue arr) {
    return js_is_array(arr) ? js_value_object(arr)->elem_count : 0;
}

JsValue js_array_get(JsValue arr, uint32_t index) {
    if (!js_is_array(arr))
        return js_undefined();
    JsObject *o = js_value_object(arr);
    return index < o->elem_count ? o->elems[index] : js_undefined();
}

bool js_array_set(JsVm *vm, JsValue arr, uint32_t index, JsValue value) {
    if (!js_is_array(arr))
        return false;
    JsObject *o = js_value_object(arr);
    /* Frozen and sealed mean the same here as they do for a property: a host
     * that locked an array to keep guest code out must not be able to defeat
     * its own guarantee by reaching past the property path. Sealed still
     * allows writing an element that already exists. */
    if (o->obj_flags & JS_OBJ_FROZEN)
        return false;
    if ((o->obj_flags & JS_OBJ_NO_ADD) && index >= o->elem_count)
        return false;
    /* The longest array (JS_MAX_ARRAY_LENGTH): every slot up to `index` is made */
    if (index >= JS_MAX_ARRAY_LENGTH)
        return false;
    return js_array_set_index(vm, o, index, value); /* which never collects */
}

bool js_array_push(JsVm *vm, JsValue arr, JsValue value) {
    if (!js_is_array(arr))
        return false;
    JsObject *o = js_value_object(arr);
    if (o->obj_flags & JS_OBJ_NO_ADD)
        return false;
    return js_array_append(vm, o, value);
}
