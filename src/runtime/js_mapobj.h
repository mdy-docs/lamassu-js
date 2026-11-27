/*
 * The JS-level Map collection (distinct from JsMap in lamassu_internal.h,
 * which is the internal string-keyed map object property storage uses).
 * Always available, no libc dependency.
 *
 * Storage is a pair of parallel dense arrays in insertion order (what iteration walks), under a
 * hash index from key to position (js_valindex.h), so that get, has, set and delete are O(1). A
 * deleted entry leaves a tombstone at its position until the next compaction. Key equality is
 * SameValueZero: NaN equals NaN, +0 equals -0, strings compare by content (this engine doesn't
 * intern every string, only property keys), objects/functions by reference identity.
 *
 * A map is a JS_KIND_OBJECT cell with obj_kind == JS_OBJ_MAP whose cell
 * embeds the two arrays directly (mirrors JsRegExp/JsDateObject).
 */
#ifndef JS_MAPOBJ_H
#define JS_MAPOBJ_H

#include "lamassu_internal.h"

typedef struct JsMapObj {
    JsObject obj; /* obj_kind == JS_OBJ_MAP; props hold expandos only */
    JsValue *keys;   /* [0, used): a key, or JS_SPECIAL_GONE where one was deleted */
    JsValue *values; /* parallel to keys */
    uint32_t count;  /* the live entries: the map's size */
    uint32_t used;   /* the positions in use, tombstones included */
    uint32_t cap, vcap; /* room in keys, in values (each at least `used`) */
    /* Open-addressed hash index over `keys` (hash(key) -> position); makes
     * get/has/set/delete O(1). See js_valindex.h. NULL/0 until the first insert. */
    int32_t *index;
    uint32_t index_cap;
    JsIterList iters; /* its iterators not yet done (js_iter.h) */
} JsMapObj;

static inline bool js_mapobj_is(JsValue v) {
    return js_is_object(v) && js_value_object(v)->obj_kind == JS_OBJ_MAP;
}

/* GC hooks (js_gc.c). Release frees the owned key/value arrays and
 * returns the true cell size. */
void   js_mapobj_mark(JsVm *vm, JsObject *o);
size_t js_mapobj_release(JsVm *vm, JsObject *o);

/* Installs the Map global and a real, script-visible Map.prototype (every
 * instance's [[Prototype]] points there — see js_mapobj.c). Called from
 * js_builtins_init. */
bool js_mapobj_builtins_init(JsContext *ctx);

#endif /* JS_MAPOBJ_H */
