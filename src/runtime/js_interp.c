#include "js_bigint.h"
#include <stddef.h>
#include <string.h>
#include "js_bytecode.h"
#include "js_error.h"
#include "js_date.h"
#include "js_mapobj.h"
#include "js_setobj.h"
#include "js_iter.h"
#ifdef LAMASSU_HAS_REGEX
#include "js_regexp.h"
#endif

/*
 * Bytecode interpreter. All execution state lives in a JsFiber (a GC cell
 * rooted via ctx->fiber), never on the C stack — so any opcode may allocate
 * and trigger collection safely, and later phases get suspension for free.
 *
 * Semantics notes:
 * - % is the exact remainder (js_fmod), ** is Math.pow (js_pow_op).
 * - delete on array elements writes undefined instead of making a hole.
 */

#define JS_MAX_REENTRY 200

/* A property access's outcome. JS_PROP_OOM is any failure whose error is pending in the context
 * (js_take_error): out of memory, or a key's conversion that threw. */
typedef enum { JS_PROP_OK, JS_PROP_OOM, JS_PROP_TYPE_ERROR } JsPropStatus;

/* ---- small helpers ---- */

JsString *js_ascii_cell(JsVm *vm, const char *s) {
    uint16_t units[128];
    size_t n = 0;
    while (s[n] && n < 128) {
        units[n] = (uint16_t)(unsigned char)s[n];
        n++;
    }
    return js_string_cell_new(vm, units, n);
}

static bool units_is_ascii_str(const JsString *s, const char *ascii) {
    for (uint32_t i = 0; i < s->length; i++) {
        if (ascii[i] == '\0' || s->units[i] != (uint16_t)(unsigned char)ascii[i])
            return false;
    }
    return ascii[s->length] == '\0';
}

bool js_to_boolean(JsValue v) {
    if (js_is_number(v)) {
        double d = js_get_number(v);
        return d == d && d != 0.0;
    }
    if (js_is_string(v))
        return js_value_string(v)->length != 0;
    if (v.bits == JS_SPECIAL_TRUE)
        return true;
    if (v.bits == JS_SPECIAL_FALSE || js_is_undefined(v) || js_is_null(v))
        return false;
    if (JS_UNLIKELY(js_is_bigint(v)))
        return !js_bigint_is_zero(js_value_bigint(v));
    return true; /* objects, functions */
}

static bool is_nullish(JsValue v) { return js_is_undefined(v) || js_is_null(v); }
static bool is_array(JsValue v) {
    return js_is_object(v) && js_value_object(v)->obj_kind == JS_OBJ_ARRAY;
}

/* ---- conversions (ECMA-262 7.1) ---- */

static inline bool is_object_type(JsValue v);
static JsPropStatus get_property(JsContext *ctx, JsValue base, JsValue key, JsValue *out);
bool js_native_is_object_valueof(JsValue fn); /* js_builtins.c */

void js_set_error(JsContext *ctx, JsValue error) { ctx->pending_error = error; }

JsValue js_take_error(JsContext *ctx) {
    JsValue e = ctx->pending_error;
    ctx->pending_error = js_undefined();
    return js_is_undefined(e) ? js_oom_error(ctx) : e;
}

static bool fail_oom(JsContext *ctx) {
    ctx->pending_error = js_oom_error(ctx);
    return false;
}

static bool fail_ascii(JsContext *ctx, const char *msg) {
    ctx->pending_error = js_error_from_ascii(ctx, msg);
    return false;
}

JsString *js_primitive_to_string(JsContext *ctx, JsValue v) {
    JsVm *vm = ctx->vm;
    if (js_is_string(v))
        return js_value_string(v);
    if (js_is_number(v))
        return js_number_to_string(vm, js_get_number(v));
    if (js_is_null(v))
        return js_ascii_cell(vm, "null");
    if (v.bits == JS_SPECIAL_TRUE)
        return js_ascii_cell(vm, "true");
    if (v.bits == JS_SPECIAL_FALSE)
        return js_ascii_cell(vm, "false");
    if (js_is_bigint(v))
        return js_bigint_to_string(ctx, js_value_bigint(v), 10);
    return js_ascii_cell(vm, "undefined");
}

/* js_primitive_to_string with the failure always pending: out of memory when it left none */
static JsString *primitive_to_string(JsContext *ctx, JsValue v) {
    JsString *s = js_primitive_to_string(ctx, v);
    if (!s && js_is_undefined(ctx->pending_error))
        fail_oom(ctx);
    return s;
}

double js_primitive_to_number(JsValue v) {
    if (js_is_number(v))
        return js_get_number(v);
    if (js_is_null(v) || v.bits == JS_SPECIAL_FALSE)
        return 0.0;
    if (v.bits == JS_SPECIAL_TRUE)
        return 1.0;
    if (js_is_string(v)) {
        JsString *s = js_value_string(v);
        return js_units_to_number(s->units, s->length);
    }
    return __builtin_nan(""); /* undefined */
}

/*
 * ToPrimitive (7.1.1) with OrdinaryToPrimitive (7.1.1.1): valueOf then toString, or toString first
 * for the string hint, each looked up through the prototype chain and called when it is a
 * function; the first primitive result wins, and neither giving one is a TypeError. A Date's default
 * hint is string (its @@toPrimitive, the only one there is without symbols). Object.prototype.valueOf
 * gives the object back, so it is skipped without a call. The calls nest on the C stack (a builtin
 * toString converting an element converts again), so they count against the interpreter's
 * re-entry limit.
 */
bool js_to_primitive(JsContext *ctx, JsValue v, int hint, JsValue *out) {
    if (!is_object_type(v)) {
        *out = v;
        return true;
    }
    if (hint == JS_HINT_DEFAULT && js_is_object(v) && js_value_object(v)->obj_kind == JS_OBJ_DATE)
        hint = JS_HINT_STRING;
    if (ctx->reentry_depth >= JS_MAX_REENTRY)
        return fail_ascii(ctx, "RangeError: Maximum call stack size exceeded");
    JsVm *vm = ctx->vm;
    static const uint16_t vo[] = {'v', 'a', 'l', 'u', 'e', 'O', 'f'};
    static const uint16_t ts[] = {'t', 'o', 'S', 't', 'r', 'i', 'n', 'g'};
    JsValue m = js_undefined(), res = js_undefined();
    js_gc_protect(vm, &v);
    js_gc_protect(vm, &m);
    js_gc_protect(vm, &res);
    ctx->reentry_depth++;
    bool ok = false, done = false;
    for (int i = 0; i < 2 && !done; i++) {
        bool want_ts = (hint == JS_HINT_STRING) == (i == 0);
        JsValue key = want_ts ? js_atom(vm, ts, 8) : js_atom(vm, vo, 7);
        m = js_undefined();
        if (!js_is_string(key) || !js_get_property(ctx, v, key, &m)) { /* a namespace's export may throw */
            if (js_is_undefined(ctx->pending_error))
                ctx->pending_error = js_oom_error(ctx);
            done = true;
            break;
        }
        if (!js_is_function(m) || js_native_is_object_valueof(m))
            continue;
        if (!js_call(ctx, m, v, NULL, 0, &res)) {
            ctx->pending_error = res;
            done = true;
            break;
        }
        if (!is_object_type(res)) {
            *out = res;
            ok = done = true;
        }
    }
    ctx->reentry_depth--;
    js_gc_unprotect(vm, &res);
    js_gc_unprotect(vm, &m);
    js_gc_unprotect(vm, &v);
    if (!done)
        return fail_ascii(ctx, "TypeError: Cannot convert object to primitive value");
    return ok;
}

/* [[Get]] for a native: get_property, with an accessor's getter run on BASE, so no native sees
 * a marker. A module namespace's export that is not yet initialized is the ReferenceError here:
 * in V8's words for [[Get]], or (OWN) for the [[GetOwnProperty]] that Object.assign and a
 * descriptor make first. False with the error pending. */
static bool native_get(JsContext *ctx, JsValue base, JsValue key, JsValue *out, bool own) {
    *out = js_undefined();
    JsPropStatus st = get_property(ctx, base, key, out);
    if (JS_UNLIKELY(js_is_marker(*out))) {
        if (out->bits == JS_SPECIAL_TDZ) {
            *out = js_undefined();
            js_set_error(ctx, js_error_fmt(ctx, own ? "ReferenceError: %v is not defined"
                                                    : "ReferenceError: Cannot access '%v' before initialization", key));
            return false;
        }
        JsValue v; /* an accessor, the receiver's own or one up its chain: its getter runs */
        if (!js_accessor_read(ctx, *out, base, &v)) {
            *out = js_undefined();
            js_set_error(ctx, v);
            return false;
        }
        *out = v;
    }
    if (st == JS_PROP_OK)
        return true;
    if (st == JS_PROP_TYPE_ERROR)
        return fail_ascii(ctx, "TypeError: Cannot convert undefined or null to object");
    return false;
}

bool js_get_property(JsContext *ctx, JsValue base, JsValue key, JsValue *out) {
    return native_get(ctx, base, key, out, false);
}

bool js_get_own_property(JsContext *ctx, JsValue base, JsValue key, JsValue *out) {
    return native_get(ctx, base, key, out, true);
}

bool js_native_keep(JsContext *ctx, JsValue v) {
    JsNativeAct *a = ctx->native_act;
    if (!js_is_string(v) && !is_object_type(v))
        return true; /* not a cell */
    if (!a || a->nkeep == JS_NATIVE_KEEP_MAX)
        return fail_oom(ctx); /* fails closed: a value it cannot root is never used */
    a->keep[a->nkeep++] = v;
    return true;
}

bool js_native_is_new(const JsContext *ctx) {
    return ctx->native_act && ctx->native_act->is_new;
}

JsString *js_native_string(JsContext *ctx, JsValue v) {
    JsString *s = js_op_to_string(ctx, v);
    if (s && s != (js_is_string(v) ? js_value_string(v) : NULL) &&
        !js_native_keep(ctx, js_value_from_cell(&s->gc)))
        return NULL;
    return s;
}

JsString *js_op_to_string(JsContext *ctx, JsValue v) {
    if (js_is_string(v))
        return js_value_string(v);
    JsValue p;
    if (!js_to_primitive(ctx, v, JS_HINT_STRING, &p))
        return NULL;
    return primitive_to_string(ctx, p);
}

/* After js_primitive_to_number(P) for what keeps the number (a native's argument, an operand
 * whose result is stored): a long string's text is work, and where reading it spent the budget
 * there is no number to keep (js_units_to_number). False, the error pending: the instruction
 * fails, and the budget's error is what it throws. */
static inline bool number_read(JsContext *ctx, JsValue p) {
    if (JS_UNLIKELY(js_is_string(p) && js_work_spent()))
        return fail_oom(ctx);
    return true;
}

bool js_op_to_number(JsContext *ctx, JsValue v, double *out) {
    if (js_is_number(v)) {
        *out = js_get_number(v);
        return true;
    }
    JsValue p;
    if (!js_to_primitive(ctx, v, JS_HINT_NUMBER, &p)) {
        *out = __builtin_nan("");
        return false;
    }
    if (js_is_bigint(p)) {
        *out = __builtin_nan("");
        return fail_ascii(ctx, "TypeError: Cannot convert a BigInt value to a number");
    }
    *out = js_primitive_to_number(p);
    return number_read(ctx, p);
}

bool js_strict_equals(JsValue a, JsValue b) {
    if (js_is_number(a) && js_is_number(b))
        return js_get_number(a) == js_get_number(b);
    if (js_is_string(a) && js_is_string(b))
        return js_string_equals_op(a, b);
    if (JS_UNLIKELY(js_is_bigint(a)) && js_is_bigint(b))
        return js_bigint_equal(js_value_bigint(a), js_value_bigint(b));
    return a.bits == b.bits;
}

/* a BigInt against a number, string or boolean for == (A the BigInt): 1, 0 */
static int bigint_loose_eq(JsContext *ctx, JsValue a, JsValue b) {
    if (js_is_bool(b))
        b = js_number(js_get_bool(b) ? 1 : 0);
    if (js_is_number(b))
        return js_bigint_cmp_double(js_value_bigint(a), js_get_number(b)) == 0;
    if (js_is_string(b)) { /* StringToBigInt: no BigInt, not equal */
        bool bad;
        JsValue av = a;
        js_gc_protect(ctx->vm, &av);
        JsBigInt *n = js_bigint_from_string(ctx, js_value_string(b), &bad);
        js_gc_unprotect(ctx->vm, &av);
        if (!n && bad) /* not a BigInt's text: unequal */
            return 0;
        if (!n) { /* the budget or the interrupt (its digits are charged), else out of memory */
            if (js_is_undefined(ctx->pending_error))
                fail_oom(ctx);
            return -1;
        }
        return js_bigint_equal(js_value_bigint(av), n);
    }
    return 0;
}

/* IsLooselyEqual (7.2.14). 1 or 0, or -1 when converting an object failed (error pending). */
__attribute__((noinline)) static int loose_eq_values(JsContext *ctx, JsValue a, JsValue b) {
    for (int guard = 0; guard < 4; guard++) {
        if (is_nullish(a) || is_nullish(b))
            return is_nullish(a) && is_nullish(b);
        bool an = js_is_number(a), bn = js_is_number(b);
        bool as = js_is_string(a), bs = js_is_string(b);
        if (an && bn)
            return js_get_number(a) == js_get_number(b);
        if (as && bs)
            return js_string_equals_op(a, b);
        bool acell = is_object_type(a), bcell = is_object_type(b);
        if (acell && bcell)
            return a.bits == b.bits;
        if (js_is_bigint(a) && js_is_bigint(b))
            return js_bigint_equal(js_value_bigint(a), js_value_bigint(b));
        if (js_is_bigint(a) && !bcell)
            return bigint_loose_eq(ctx, a, b);
        if (js_is_bigint(b) && !acell)
            return bigint_loose_eq(ctx, b, a);
        if (js_is_bool(a)) {
            a = js_number(js_get_bool(a) ? 1 : 0);
            continue;
        }
        if (js_is_bool(b)) {
            b = js_number(js_get_bool(b) ? 1 : 0);
            continue;
        }
        if (an && bs)
            return js_get_number(a) == js_primitive_to_number(b);
        if (as && bn)
            return js_primitive_to_number(a) == js_get_number(b);
        /* an object against a number or string: its primitive, default hint (a and b are the
         * caller's rooted operands; the primitive replaces one of them) */
        if (acell) {
            if (!js_to_primitive(ctx, a, JS_HINT_DEFAULT, &a))
                return -1;
            continue;
        }
        if (bcell) {
            if (!js_to_primitive(ctx, b, JS_HINT_DEFAULT, &b))
                return -1;
            continue;
        }
        return 0;
    }
    return 0;
}

/* IsLessThan (7.2.13) after both operands' ToPrimitive (number hint), left first.
 * -1: a<b, 0: equal, 1: a>b, 2: unordered (NaN), 3: a conversion failed (error pending).
 * The caller roots a and b; a primitive made from an object is rooted here while b converts. */
__attribute__((noinline)) static int js_compare_values(JsContext *ctx, JsValue a, JsValue b) {
    if (is_object_type(a) || is_object_type(b)) {
        JsValue pa = a, pb = b;
        if (!js_to_primitive(ctx, a, JS_HINT_NUMBER, &pa))
            return 3;
        js_gc_protect(ctx->vm, &pa);
        bool ok = js_to_primitive(ctx, b, JS_HINT_NUMBER, &pb);
        js_gc_unprotect(ctx->vm, &pa);
        if (!ok)
            return 3;
        a = pa;
        b = pb;
    }
    if (js_is_string(a) && js_is_string(b)) {
        JsString *x = js_value_string(a), *y = js_value_string(b);
        uint32_t n = x->length < y->length ? x->length : y->length;
        uint32_t i = (uint32_t)js_units_common(x->units, y->units, n);
        if (i < n)
            return x->units[i] < y->units[i] ? -1 : 1;
        return x->length == y->length ? 0 : (x->length < y->length ? -1 : 1);
    }
    if (js_is_bigint(a) || js_is_bigint(b)) { /* compared as mathematical values */
        if (js_is_bigint(a) && js_is_bigint(b))
            return js_bigint_cmp(js_value_bigint(a), js_value_bigint(b));
        bool flip = !js_is_bigint(a);
        JsValue big = flip ? b : a, other = flip ? a : b;
        int c;
        if (js_is_string(other)) { /* StringToBigInt; none: unordered */
            bool bad;
            js_gc_protect(ctx->vm, &big);
            JsBigInt *n = js_bigint_from_string(ctx, js_value_string(other), &bad);
            js_gc_unprotect(ctx->vm, &big);
            if (!n)
                return bad ? 2 : 3;
            c = js_bigint_cmp(js_value_bigint(big), n);
        } else {
            c = js_bigint_cmp_double(js_value_bigint(big), js_primitive_to_number(other));
        }
        return c == 2 ? 2 : flip ? -c : c;
    }
    double da = js_primitive_to_number(a);
    double db = js_primitive_to_number(b);
    if (da != da || db != db)
        return 2;
    if (da < db)
        return -1;
    return da == db ? 0 : 1;
}

static int number_operands(JsContext *ctx, JsFiber *fb, uint32_t ip, double *a, double *b);

/* MOD and POW on the stack's two operands, out of the dispatch loop: two calls of their own
 * there moved its register allocation (array_sum, which has neither, ran 6% slower). False
 * with the conversion's error pending. */
static JS_NOINLINE bool mod_pow_op(JsContext *ctx, JsFiber *fb, uint32_t ip, uint8_t op) {
    double a, b;
    JsValue x = fb->stack[fb->sp - 2], y = fb->stack[fb->sp - 1];
    if (js_is_number(x) && js_is_number(y)) {
        a = js_get_number(x);
        b = js_get_number(y);
    } else {
        int k = number_operands(ctx, fb, ip, &a, &b);
        if (k != 1)
            return k != 0; /* 0 thrown; else done there (BigInt) */
    }
    fb->sp--;
    fb->stack[fb->sp - 1] = js_number(op == JS_OP_MOD ? js_fmod(a, b) : js_pow_op(a, b));
    return true;
}

/* X ** Y and Math.pow(X, Y), one function as in V8 (`2 ** -1074 === Math.pow(2, -1074)`). C's pow
 * answers 1 for `1 ** NaN` and `(-1) ** Infinity`; Number::exponentiate (and V8) answer NaN for an
 * exponent that is NaN, and for a base of 1 or -1 with an infinite one. */
double js_pow_op(double base, double e) {
    if (e != e || ((base == 1.0 || base == -1.0) && e - e != 0.0))
        return __builtin_nan("");
    return js_k_pow(base, e);
}

/* ---- property access ---- */

static bool value_to_index(JsValue v, uint32_t *idx) {
    if (!js_is_number(v))
        return false;
    double d = js_get_number(v);
    /* bounds-check before the cast: (uint32_t)d is UB for d outside
     * [0, UINT32_MAX], e.g. arr[1e20] or arr[-1]. 0xFFFFFFFF is excluded by
     * the strict '<' (not a valid array index, matching real JS). */
    if (!(d >= 0 && d < 4294967295.0))
        return false;
    uint32_t u = (uint32_t)d;
    if ((double)u != d)
        return false;
    *idx = u;
    return true;
}

static bool units_to_index(const uint16_t *units, uint32_t len, uint32_t *idx) {
    if (len == 0 || len > 10)
        return false;
    if (units[0] == '0' && len > 1)
        return false;
    uint64_t v = 0;
    for (uint32_t i = 0; i < len; i++) {
        if (units[i] < '0' || units[i] > '9')
            return false;
        v = v * 10 + (uint64_t)(units[i] - '0');
    }
    if (v >= 0xFFFFFFFF)
        return false;
    *idx = (uint32_t)v;
    return true;
}

static bool key_to_index(JsValue key, uint32_t *idx) {
    if (value_to_index(key, idx))
        return true;
    if (js_is_string(key)) {
        JsString *s = js_value_string(key);
        return units_to_index(s->units, s->length, idx);
    }
    if (js_is_bigint(key)) { /* a key is its string, and `1n` is "1": the element, as 1 is */
        const JsBigInt *b = js_value_bigint(key);
        uint32_t v = b->len ? b->d[0] : 0;
        if (b->neg || b->len > 1 || v == 0xFFFFFFFF)
            return false;
        *idx = v;
        return true;
    }
    return false;
}

/* Canonical interned key; NULL on OOM. */
static JsString *to_prop_key(JsContext *ctx, JsValue key) {
    JsVm *vm = ctx->vm;
    JsString *s;
    if (js_is_string(key))
        s = js_value_string(key);
    else {
        s = js_op_to_string(ctx, key); /* ToPropertyKey: an object's toString may run */
        if (!s)
            return NULL;
    }
    return js_intern_cell(vm, s);
}

/*
 * The key a read looks a property up with, without allocating. Every property map is keyed by
 * interned strings, and an atom lives as long as some map (or anything else) holds it, so a key
 * whose characters are in no atom is a key no object has. Reads used to make the key anyway:
 * `obj[3]` built the string "3" each time (a cell, garbage at once), and a key no object had was
 * then put into the atom table. Now a number's digits are formatted on the stack and an
 * uninterned string's characters looked up as they are; only an object key, whose toString may
 * run, is converted as before.
 */
JS_NOINLINE JsString *js_lookup_key(JsContext *ctx, JsValue key, bool *absent) {
    JsVm *vm = ctx->vm;
    *absent = false;
    JsString *s, *found;
    if (js_is_string(key)) {
        s = js_value_string(key);
        if (s->interned)
            return s;
        found = js_atoms_find(vm, s->units, s->length, s->hash);
    } else if (js_is_number(key)) {
        uint16_t u[JS_NUMBER_UNITS_MAX];
        size_t n = js_number_units(js_get_number(key), u);
        found = js_atoms_find(vm, u, n, js_units_hash(u, n, vm->hash_seed));
    } else {
        s = js_op_to_string(ctx, key); /* ToPropertyKey: an object's toString may run */
        if (!s)
            return NULL;
        found = s->interned ? s : js_atoms_find(vm, s->units, s->length, s->hash);
    }
    if (!found)
        *absent = true;
    return found;
}

/* js_lookup_key with the common case in line: a key already interned (every name the compiler
 * saw is), so a read of `o.x` pays nothing for the rest. */
static inline JsString *lookup_key(JsContext *ctx, JsValue key, bool *absent) {
    if (js_is_string(key) && js_value_string(key)->interned) {
        *absent = false;
        return js_value_string(key);
    }
    return js_lookup_key(ctx, key, absent);
}

/* to_prop_key for the key of a property about to be set, where a new key makes the table of
 * interned strings grow: a GC safe point (js_intern_cell_safe). The base and the value are the
 * caller's, rooted. */
static JsString *to_prop_key_set(JsContext *ctx, JsValue key) {
    JsString *s = js_is_string(key) ? js_value_string(key) : js_op_to_string(ctx, key);
    return s ? js_intern_cell_safe(ctx->vm, s) : NULL;
}

static JsString *single_unit_string(JsVm *vm, uint16_t u) {
    return js_string_cell_new(vm, &u, 1);
}

/* Whether V is an object to the language (typeof "object" or "function", not null): functions and
 * promises are their own kinds of cell here */
static inline bool is_object_type(JsValue v) {
    return js_is_object(v) || js_is_function(v) || js_is_promise(v);
}

/* ---- a function's `prototype` ----
 *
 * As in V8: a constructor has `prototype` as its own property (not enumerable, not deletable,
 * writable with any value, read-only on a builtin constructor or a frozen function), made the
 * first time it is read or `new` needs it. A function that is no constructor (an arrow, a method,
 * an async function, a builtin function, a function from bind()) has none, and `prototype` is an
 * ordinary property of it, which a script may add. */

/* The target of a function from bind() (unwrapped to the innermost), else V itself */
static JsValue bind_target(JsValue v) {
    while (js_is_function(v) && js_value_cell(v)->kind == JS_KIND_NATIVE &&
           ((JsNative *)js_value_cell(v))->is_bound &&
           ((JsNative *)js_value_cell(v))->bound_fn == js_bind_call)
        v = js_value_object(((JsNative *)js_value_cell(v))->bound)->elems[0];
    return v;
}

/* Whether C has its own `prototype`: a constructor, other than one from bind() */
static bool has_own_prototype(const JsGcCell *c) {
    if (c->kind == JS_KIND_CLOSURE)
        return !(((const JsClosure *)c)->fn->fn_flags & (JS_FN_ARROW | JS_FN_ASYNC | JS_FN_METHOD));
    if (c->kind == JS_KIND_NATIVE)
        return ((const JsNative *)c)->ctor != JS_CTOR_NONE;
    return false;
}

bool js_function_has_own_prototype(JsValue fn) {
    return js_is_function(fn) && has_own_prototype(js_value_cell(fn));
}

bool js_is_constructor(JsValue v) {
    v = bind_target(v);
    return js_is_function(v) && has_own_prototype(js_value_cell(v));
}

/* C's `prototype` (has_own_prototype(C)), made on first use: an object whose `constructor`, not
 * enumerable, is C. C must be rooted. False on OOM. */
static bool function_prototype(JsContext *ctx, JsGcCell *c, JsValue *out) {
    JsValue *slot = c->kind == JS_KIND_CLOSURE ? &((JsClosure *)c)->prototype
                                               : &((JsNative *)c)->prototype;
    bool *made = c->kind == JS_KIND_CLOSURE ? &((JsClosure *)c)->proto_made
                                            : &((JsNative *)c)->proto_made;
    if (!*made) {
        JsValue pv = js_object_new(ctx);
        if (!js_is_object(pv))
            return false;
        *slot = pv; /* reachable through C from here */
        *made = true;
        if (!js_object_set_hidden(ctx, js_value_object(pv), "constructor", js_value_from_cell(c))) {
            *slot = js_undefined();
            *made = false;
            return false;
        }
    }
    *out = *slot;
    return true;
}

/* The [[Prototype]] `new C` gives the object it makes: C.prototype when that is an object, else
 * Object.prototype (V8's, for `F.prototype = 5`). C must be rooted. NULL on OOM. */
static JsValue construct_proto(JsContext *ctx, JsGcCell *c) {
    JsValue p;
    if (!function_prototype(ctx, c, &p))
        return js_undefined();
    return is_object_type(p) ? p : js_value_from_cell(&ctx->object_proto->gc);
}

/* Whether a script may not assign C's own `prototype`: a builtin constructor's, or a frozen
 * function's */
static bool prototype_read_only(JsContext *ctx, JsValue fn) {
    JsGcCell *c = js_value_cell(fn);
    if (c->kind == JS_KIND_NATIVE && (((JsNative *)c)->ctor == JS_CTOR_FACTORY || ((JsNative *)c)->proto_readonly))
        return true;
    if (c->kind == JS_KIND_CLOSURE && ((JsClosure *)c)->proto_readonly)
        return true;
    JsObject *own = js_cell_props(ctx, fn, false);
    return own && (own->obj_flags & JS_OBJ_FROZEN);
}

static bool is_prototype_key(JsValue key) {
    return js_is_string(key) && units_is_ascii_str(js_value_string(key), "prototype");
}

void js_native_builtin_ctor(JsValue ctor, JsObject *proto) {
    JsNative *nf = (JsNative *)js_value_cell(ctor);
    nf->ctor = JS_CTOR_FACTORY;
    if (proto) {
        nf->prototype = js_value_from_cell(&proto->gc);
        nf->proto_made = true;
    }
}

bool js_native_set_constructor(JsContext *ctx, JsValue fn, bool constructor) {
    (void)ctx;
    if (!js_is_function(fn) || js_value_cell(fn)->kind != JS_KIND_NATIVE)
        return false;
    JsNative *nf = (JsNative *)js_value_cell(fn);
    if (nf->builtin || nf->is_bound)
        return false;
    nf->ctor = constructor ? JS_CTOR_ORDINARY : JS_CTOR_NONE;
    if (!constructor) {
        nf->prototype = js_undefined();
        nf->proto_made = false;
    }
    return true;
}

bool js_native_is_construct_call(JsContext *ctx) {
    return ctx && ctx->native_act && ctx->native_act->is_new;
}


/* Builtin method lookup on the hidden per-type tables: *FOUND says whether TABLE has KEY, since
 * a property that holds undefined is still one, and ends the search. */
static JsPropStatus method_lookup(JsContext *ctx, JsObject *table, JsValue key,
                                  JsValue *out, bool *found) {
    *found = false;
    if (!table || !js_is_string(key))
        return JS_PROP_OK;
    bool absent;
    JsString *k = lookup_key(ctx, key, &absent);
    if (!k)
        return absent ? JS_PROP_OK : JS_PROP_OOM;
    JsValue v = js_map_get(&table->props, k, found);
    if (*found)
        *out = v;
    return JS_PROP_OK;
}

/* A primitive's (or function's, or promise's) method: its table, which is the constructor's
 * prototype, then Object.prototype, the table's own [[Prototype]] as in V8 (`(1).hasOwnProperty`,
 * `f.valueOf`). The tables are fixed objects, so the chain is just these two. */
static JsPropStatus proto_table_lookup(JsContext *ctx, JsObject *table, JsValue key, JsValue *out) {
    JsValue v = js_undefined();
    if (JS_UNLIKELY(!js_is_string(key))) { /* (5)[0], 'ab'[-1]: the property its string names */
        bool absent;
        JsString *k = lookup_key(ctx, key, &absent);
        if (!k && !absent)
            return JS_PROP_OOM;
        if (k) /* else no table has it: the key stays as it is, for a prototype a script set */
            key = js_value_from_cell(&k->gc); /* interned (and held weakly, as every atom is) */
    }
    bool found;
    JsPropStatus st = method_lookup(ctx, table, key, &v, &found);
    if (st == JS_PROP_OK && !found && table) {
        /* then the table's own [[Prototype]] (Object.prototype unless a script set another);
         * Function.prototype keeps its own on the function it is */
        JsValue next = table == ctx->function_methods && ctx->function_proto
                           ? ctx->function_proto->own_proto : table->proto;
        if (js_is_object(next) && js_value_object(next) == ctx->object_proto)
            st = method_lookup(ctx, ctx->object_proto, key, &v, &found);
        else if (js_is_object(next) || js_is_function(next) || js_is_promise(next))
            st = get_property(ctx, next, key, &v);
    }
    if (st == JS_PROP_OK && (found || !js_is_undefined(v)))
        *out = v;
    return st;
}

/* A function's or promise's [[Prototype]] slot, with its flag in *SET; NULL for other cells */
static JsValue *cell_proto_slot(JsGcCell *c, bool **set) {
    switch (c->kind) {
    case JS_KIND_CLOSURE:
        *set = &((JsClosure *)c)->proto_set;
        return &((JsClosure *)c)->own_proto;
    case JS_KIND_NATIVE:
        *set = &((JsNative *)c)->proto_set;
        return &((JsNative *)c)->own_proto;
    case JS_KIND_PROMISE:
        *set = &((JsPromise *)c)->proto_set;
        return &((JsPromise *)c)->own_proto;
    default:
        return NULL;
    }
}

JsValue js_get_proto(JsContext *ctx, JsValue v) {
    if (js_is_object(v)) {
        JsValue p = js_value_object(v)->proto;
        return is_object_type(p) ? p : js_null();
    }
    if (js_is_function(v) || js_is_promise(v)) {
        JsGcCell *c = js_value_cell(v);
        bool *set;
        JsValue *slot = cell_proto_slot(c, &set);
        if (slot && *set)
            return is_object_type(*slot) ? *slot : js_null();
        if (c->kind == JS_KIND_PROMISE)
            return js_value_from_cell(&ctx->promise_methods->gc);
        if (c->kind == JS_KIND_NATIVE && ((JsNative *)c)->parent)
            return js_value_from_cell(&((JsNative *)c)->parent->gc);
        if (c->kind == JS_KIND_CLOSURE && (((JsClosure *)c)->fn->fn_flags & JS_FN_ASYNC) &&
            ctx->async_function_proto)
            return js_value_from_cell(&ctx->async_function_proto->gc);
        return ctx->function_proto ? js_value_from_cell(&ctx->function_proto->gc) : js_null();
    }
    JsObject *t = js_is_number(v) ? ctx->number_methods : js_is_string(v) ? ctx->string_methods
                  : js_is_bool(v) ? ctx->boolean_methods : js_is_bigint(v) ? ctx->bigint_methods : NULL;
    return t ? js_value_from_cell(&t->gc) : js_null();
}

int js_set_proto(JsContext *ctx, JsValue v, JsValue proto) {
    if (js_get_proto(ctx, v).bits == proto.bits)
        return 0; /* the same: allowed even when it is not extensible */
    if (js_is_object(v) && js_value_object(v) == ctx->object_proto)
        return 3; /* an immutable prototype exotic object, as V8's */
    JsObject *flags_of = js_is_object(v) ? js_value_object(v) : js_cell_props(ctx, v, false);
    if (flags_of && (flags_of->obj_flags & JS_OBJ_NO_ADD))
        return 1;
    uint32_t links = 0;
    for (JsValue p = proto; is_object_type(p); p = js_get_proto(ctx, p)) {
        if (p.bits == v.bits)
            return 2;
        if (js_work_step(&links, JS_WORK_LINK))
            return 4;
    }
    js_work((uint64_t)links * JS_WORK_LINK);
    JsValue np = is_object_type(proto) ? proto : js_undefined();
    if (js_is_object(v)) {
        js_object_set_proto(js_value_object(v), np);
    } else {
        bool *set;
        JsValue *slot = cell_proto_slot(js_value_cell(v), &set);
        if (slot) {
            *slot = np;
            *set = true;
        }
    }
    return 0;
}

/* The own-property object of a function value (closure or native) or a promise: what a script
 * wrote onto it. With create, made on first use (NULL then means out of memory); without, NULL if
 * it has none. */
JsObject *js_cell_props(JsContext *ctx, JsValue fn, bool create) {
    if (!js_has_cell_props(fn))
        return NULL;
    JsGcCell *c = js_value_cell(fn);
    JsObject **slot = c->kind == JS_KIND_CLOSURE ? &((JsClosure *)c)->props
                      : c->kind == JS_KIND_NATIVE ? &((JsNative *)c)->props
                      : c->kind == JS_KIND_PROMISE ? &((JsPromise *)c)->props : NULL;
    if (!slot)
        return NULL;
    if (!*slot && create) {
        JsValue o = js_object_new(ctx); /* fn is the caller's (rooted) value; cells do not move */
        if (!js_is_object(o))
            return NULL;
        *slot = js_value_object(o);
    }
    return *slot;
}

JsString *js_function_name(JsValue fn) {
    if (!js_is_function(fn))
        return NULL;
    JsGcCell *c = js_value_cell(fn);
    if (c->kind == JS_KIND_CLOSURE)
        return ((JsClosure *)c)->name ? ((JsClosure *)c)->name : ((JsClosure *)c)->fn->name;
    if (c->kind == JS_KIND_NATIVE)
        return ((JsNative *)c)->name_deleted ? NULL : ((JsNative *)c)->name;
    return ((JsFunctionCell *)c)->name;
}

/* Function.prototype.toString, as V8 gives it: a function's own source text, from `function`,
 * `async`, its first parameter or its method key to its last token; for a built-in or a host
 * function, `function NAME() { [native code] }` with the name it was made with; for a bound
 * function, `function () { [native code] }`. NULL only on OOM. */
JsString *js_function_source(JsContext *ctx, JsValue fn) {
    JsGcCell *c = js_value_cell(fn);
    JsFunctionCell *f = c->kind == JS_KIND_CLOSURE ? ((JsClosure *)c)->fn
                        : c->kind == JS_KIND_FUNCTION ? (JsFunctionCell *)c : NULL;
    if (f && f->source && f->src_end > f->src_start && f->src_end <= f->source->length)
        return js_string_cell_new(ctx->vm, f->source->units + f->src_start, f->src_end - f->src_start);
    const JsString *name = NULL;
    if (f)
        name = f->name;
    else if (c->kind == JS_KIND_NATIVE && !(((JsNative *)c)->is_bound &&
                                           ((JsNative *)c)->bound_fn == js_bind_call))
        name = ((JsNative *)c)->name;
    static const char pre[] = "function ", post[] = "() { [native code] }";
    size_t np = sizeof pre - 1, nq = sizeof post - 1, nn = name ? name->length : 0;
    size_t n = np + nn + nq;
    uint16_t stackbuf[128];
    uint16_t *u = n <= 128 ? stackbuf : js_realloc_raw(ctx->vm, NULL, 0, n * sizeof *u);
    if (!u)
        return NULL;
    for (size_t i = 0; i < np; i++)
        u[i] = (uint16_t)pre[i];
    for (size_t i = 0; i < nn; i++)
        u[np + i] = name->units[i];
    for (size_t i = 0; i < nq; i++)
        u[np + nn + i] = (uint16_t)post[i];
    JsString *s = js_string_cell_new(ctx->vm, u, n); /* the name is copied out first: may collect */
    if (u != stackbuf)
        js_realloc_raw(ctx->vm, u, n * sizeof *u, 0);
    return s;
}

uint32_t js_function_length(JsValue fn) {
    if (!js_is_function(fn))
        return 0;
    JsGcCell *c = js_value_cell(fn);
    if (c->kind == JS_KIND_CLOSURE)
        return ((JsClosure *)c)->length_deleted ? 0 : ((JsClosure *)c)->fn->length;
    if (c->kind == JS_KIND_NATIVE)
        return ((JsNative *)c)->length;
    return ((JsFunctionCell *)c)->length;
}

/* `name`: a read-only own property of every function, as in V8 */
static bool is_name_key(JsValue key) {
    return js_is_string(key) && units_is_ascii_str(js_value_string(key), "name");
}

/* `length`: likewise */
static bool is_length_key(JsValue key) {
    return js_is_string(key) && units_is_ascii_str(js_value_string(key), "length");
}

/* fn[k] or p[k] for a key that is not a string (f[0]): read with its canonical string key, as an
 * object's own properties are keyed. The interned key stays alive in the intern table. */
JS_COLD static JsPropStatus cell_get_key(JsContext *ctx, JsValue base, JsValue key, JsValue *out) {
    bool absent;
    JsString *k = lookup_key(ctx, key, &absent);
    if (k)
        return get_property(ctx, base, js_value_from_cell(&k->gc), out);
    if (!absent)
        return JS_PROP_OOM;
    /* not a property of its own (no map has the key): its [[Prototype]]'s, with the key as it is,
     * since an array there answers an index from its elements */
    *out = js_undefined();
    JsValue up = js_get_proto(ctx, base);
    return is_nullish(up) ? JS_PROP_OK : get_property(ctx, up, key, out);
}

/* A promise's property: what a script wrote onto it, then Promise.prototype's and
 * Object.prototype's, or, when a script gave it another [[Prototype]], nothing more: that one
 * is in *UP (else undefined) and the lookup goes on there. Out of line: promises are rarely
 * property bases. */
JS_COLD static JsPropStatus promise_get(JsContext *ctx, JsValue p, JsValue key, JsValue *out,
                                        JsValue *up) {
    *up = js_undefined();
    if (!js_is_string(key))
        return cell_get_key(ctx, p, key, out);
    JsObject *own = js_cell_props(ctx, p, false);
    if (own) {
        bool found;
        JsPropStatus st = method_lookup(ctx, own, key, out, &found);
        if (st != JS_PROP_OK || found)
            return st;
    }
    JsPromise *pr = (JsPromise *)js_value_cell(p);
    if (pr->proto_set) {
        *up = pr->own_proto;
        return JS_PROP_OK;
    }
    return proto_table_lookup(ctx, ctx->promise_methods, key, out);
}

static JsPropStatus cell_prop_set(JsContext *ctx, JsValue base, JsValue key, JsValue val,
                                  const char **errmsg);

/* The attributes of K (interned) among a builtin's own statics; 0 when it is not one */
static uint8_t static_attrs(JsGcCell *c, JsString *k) {
    if (c->kind != JS_KIND_NATIVE || !((JsNative *)c)->statics)
        return 0;
    JsObject *st = ((JsNative *)c)->statics;
    return (st->obj_flags & JS_OBJ_ATTRS) ? js_map_get_attrs(&st->props, k) : 0;
}

/* Removes the interned key K from a builtin's own statics, if it is one: they and the
 * properties a script writes stay disjoint, so a static that is deleted or redefined
 * (Object.defineProperty) is gone from them (Object.getOwnPropertyNames lists each name once, as
 * V8); an assignment writes it where it is. Allocates nothing. */
JS_COLD static void drop_static(JsGcCell *c, JsString *k) {
    if (c->kind == JS_KIND_NATIVE && ((JsNative *)c)->statics)
        js_map_delete(&((JsNative *)c)->statics->props, k);
}

/* A function's `name` or `length` (KEY) as Object.defineProperty redefined it: kept among its own
 * properties, where it shadows the one the function has by nature. True when there is one (its
 * value in *OUT, unless OUT is NULL). Allocates nothing: KEY is an atom. */
JS_NOINLINE static bool function_defined_special(JsContext *ctx, JsValue fn, JsValue key, JsValue *out) {
    JsObject *own = js_cell_props(ctx, fn, false);
    if (!own || !own->props.count)
        return false;
    JsString *k = js_value_string(key);
    if (!k->interned && !(k = js_atoms_find(ctx->vm, k->units, k->length, k->hash)))
        return false;
    bool found;
    JsValue v = js_map_get(&own->props, k, &found);
    if (found && out)
        *out = v;
    return found;
}

static uint8_t own_prop_attrs(JsContext *ctx, JsObject *o, JsValue key);

/* `delete fn[key]`, out of the dispatch loop: 0 done, 1 refused (*err the TypeError), 2 OOM.
 * name and length are configurable: deleting one leaves Function.prototype's, "" or 0. */
JS_COLD static int delete_function_prop(JsContext *ctx, JsValue fn, JsValue key, JsValue *err) {
    if (is_object_type(key)) { /* ToPropertyKey: its toString may run (fn and key are rooted) */
        JsString *ks = js_op_to_string(ctx, key);
        if (!ks)
            return 2;
        JsValue kv = js_value_from_cell(&ks->gc);
        js_gc_protect(ctx->vm, &kv);
        int r = delete_function_prop(ctx, fn, kv, err);
        js_gc_unprotect(ctx->vm, &kv);
        return r;
    }
    JsObject *own = js_cell_props(ctx, fn, false);
    bool isfn = js_is_function(fn); /* else a promise: only its own properties */
    bool special = isfn && (is_name_key(key) || is_length_key(key));
    JsGcCell *fc0 = js_value_cell(fn);
    bool refused = isfn && has_own_prototype(fc0) && is_prototype_key(key); /* not configurable */
    if (!refused && own && (own->obj_flags & (JS_OBJ_SEALED | JS_OBJ_FROZEN | JS_OBJ_ATTRS))) {
        /* sealed, frozen or made not configurable: only a property it has */
        JsString *k = to_prop_key(ctx, key);
        if (!k)
            return 2;
        bool found = false;
        js_map_get(&own->props, k, &found);
        uint8_t attrs = found ? js_map_get_attrs(&own->props, k) : 0;
        found = found || special;
        if (!found && fc0->kind == JS_KIND_NATIVE && ((JsNative *)fc0)->statics)
            js_map_get(&((JsNative *)fc0)->statics->props, k, &found);
        refused = found && (js_obj_attrs(own, attrs) & JS_ATTR_FIXED);
    }
    if (!refused && fc0->kind == JS_KIND_NATIVE && ((JsNative *)fc0)->statics &&
        (((JsNative *)fc0)->statics->obj_flags & JS_OBJ_ATTRS)) {
        JsString *k = to_prop_key(ctx, key);
        if (!k)
            return 2;
        refused = (static_attrs(fc0, k) & JS_ATTR_FIXED) != 0;
    }
    if (refused) {
        *err = js_error_fmt(ctx, "TypeError: Cannot delete property '%v' of %v", key, fn);
        return 1;
    }
    JsGcCell *fc = js_value_cell(fn);
    if (special && own) { /* a name or length Object.defineProperty gave it goes too */
        JsString *k = to_prop_key(ctx, key);
        if (!k)
            return 2;
        js_map_delete(&own->props, k);
    }
    if (special && is_length_key(key)) {
        if (fc->kind == JS_KIND_CLOSURE)
            ((JsClosure *)fc)->length_deleted = true;
        else if (fc->kind == JS_KIND_NATIVE) {
            ((JsNative *)fc)->length = 0;
            ((JsNative *)fc)->length_deleted = true;
        }
        return 0;
    }
    if (special) {
        JsString *empty = js_ascii_cell(ctx->vm, ""); /* fn is on the caller's stack: rooted */
        if (!empty)
            return 2;
        if (fc->kind == JS_KIND_CLOSURE) {
            ((JsClosure *)fc)->name = empty;
            ((JsClosure *)fc)->name_deleted = true;
        }
        else if (fc->kind == JS_KIND_NATIVE)
            ((JsNative *)fc)->name_deleted = true;
        return 0;
    }
    JsNative *nf = fc->kind == JS_KIND_NATIVE ? (JsNative *)fc : NULL;
    if (own || (nf && nf->statics)) {
        JsString *k = to_prop_key(ctx, key);
        if (!k)
            return 2;
        if (own)
            js_map_delete(&own->props, k);
        drop_static(fc, k);
    }
    return 0;
}

/* A module namespace's let/const export reads as JS_SPECIAL_TDZ until its declaration has run
 * (also through a prototype chain): every caller that hands the value to a script checks it. */
/* A regexp's `lastIndex`: the one own property an object keeps outside its property map (and
 * that is not an array's). What V8 has as accessors (a Map's size, a regexp's source, an error's
 * stack) are accessor entries in a property map here too, found as any other property. True when
 * KEY is it: *ST says how the read went. Out of line, so the inlined get_property stays small. */
#ifdef LAMASSU_HAS_REGEX
__attribute__((noinline)) static bool special_prop_get(JsContext *ctx, JsObject *o, JsValue key,
                                                       JsValue *out, JsPropStatus *st) {
    bool handled = false;
    *st = js_regexp_prop_get(ctx, o, key, out, &handled) ? JS_PROP_OK : JS_PROP_OOM;
    return handled || *st != JS_PROP_OK;
}
#endif

/* The own properties of a prototype PO that live outside its property map, for a read that
 * reaches it through an inheritor: an array's elements and `length`, a regexp's `lastIndex`
 * (data properties in V8 too, so they are inherited as any other). True when KEY is one: *ST
 * says how the read went. */
__attribute__((noinline)) static bool exotic_proto_get(JsContext *ctx, JsObject *po, JsValue key,
                                                       JsValue *out, JsPropStatus *st) {
    *st = JS_PROP_OK;
    if (po->obj_kind == JS_OBJ_ARRAY) {
        uint32_t idx;
        if (key_to_index(key, &idx)) {
            if (idx >= po->elem_count)
                return false;
            *out = po->elems[idx];
            return true;
        }
        if (is_length_key(key)) {
            *out = js_number(po->elem_count);
            return true;
        }
        return false;
    }
#ifdef LAMASSU_HAS_REGEX
    if (po->obj_kind == JS_OBJ_REGEXP && js_is_string(key) &&
        units_is_ascii_str(js_value_string(key), "lastIndex")) {
        bool handled = false;
        if (!js_regexp_prop_get(ctx, po, key, out, &handled))
            *st = JS_PROP_OOM;
        return true;
    }
#endif
    return false;
}

/* HasProperty's share of the same: KEY is one of PO's own properties outside its map */
__attribute__((noinline)) static bool exotic_proto_has(JsObject *po, JsValue key) {
    if (po->obj_kind == JS_OBJ_ARRAY) {
        uint32_t idx;
        if (key_to_index(key, &idx))
            return idx < po->elem_count;
        return is_length_key(key);
    }
    return po->obj_kind == JS_OBJ_REGEXP && js_is_string(key) &&
           units_is_ascii_str(js_value_string(key), "lastIndex");
}

__attribute__((noinline)) static JsPropStatus parent_ctor_lookup(JsContext *ctx, JsNative *p, JsValue key,
                                                               JsValue *out, JsValue *up);

/*
 * ToPropertyKey (7.1.19) of a key that is an object, for an access on a base that has properties:
 * its toString runs (hint string) and the access goes on with the string. Only after the base is
 * known not to be null or undefined, as in V8 (`null[k]` is a TypeError before k converts), and on
 * every access (`o[k] += 1` converts it twice, as V8). Out of line: the property paths are hot. The
 * base and key are the caller's, rooted.
 */
static JsPropStatus get_property(JsContext *ctx, JsValue base, JsValue key, JsValue *out);
static JsPropStatus set_property(JsContext *ctx, JsValue base, JsValue key, JsValue val,
                                 const char **errmsg);
static JsPropStatus has_property(JsContext *ctx, JsValue base, JsValue key, bool *out);

static JsValue set_error(JsContext *ctx, const char *msg, JsValue base, JsValue key);

/* [[Set]] as an assignment does it, for natives: false with the TypeError pending when the write
 * is refused, or on OOM. BASE, KEY and VAL are rooted by the caller. */
bool js_set_property(JsContext *ctx, JsValue base, JsValue key, JsValue val) {
    const char *msg = NULL;
    JsPropStatus st = set_property(ctx, base, key, val, &msg);
    if (st == JS_PROP_TYPE_ERROR) {
        js_set_error(ctx, set_error(ctx, msg, base, key));
        return false;
    }
    return st == JS_PROP_OK;
}

__attribute__((noinline)) static bool object_key(JsContext *ctx, JsValue key, JsValue *skey) {
    JsString *s = js_op_to_string(ctx, key);
    if (!s)
        return false;
    *skey = js_value_from_cell(&s->gc);
    js_gc_protect(ctx->vm, skey);
    return true;
}

__attribute__((noinline)) static JsPropStatus get_property_object_key(JsContext *ctx, JsValue base,
                                                                      JsValue key, JsValue *out) {
    JsValue sk;
    if (!object_key(ctx, key, &sk))
        return JS_PROP_OOM;
    JsPropStatus st = get_property(ctx, base, sk, out);
    js_gc_unprotect(ctx->vm, &sk);
    return st;
}

__attribute__((noinline)) static JsPropStatus set_property_object_key(JsContext *ctx, JsValue base,
                                                                      JsValue key, JsValue val,
                                                                      const char **errmsg) {
    JsValue sk;
    if (!object_key(ctx, key, &sk))
        return JS_PROP_OOM;
    JsPropStatus st = set_property(ctx, base, sk, val, errmsg);
    js_gc_unprotect(ctx->vm, &sk);
    return st;
}

__attribute__((noinline)) static JsPropStatus has_property_object_key(JsContext *ctx, JsValue base,
                                                                      JsValue key, bool *out) {
    JsValue sk;
    if (!object_key(ctx, key, &sk))
        return JS_PROP_OOM;
    JsPropStatus st = has_property(ctx, base, sk, out);
    js_gc_unprotect(ctx->vm, &sk);
    return st;
}

/* The lookup goes on at P, the [[Prototype]] of what it has reached when that is a function or
 * a promise or has one for its own (null, undefined here: there is no more, and nothing was
 * found). Not a call: a chain is as long as a script makes it, and the stack is not. */
#define GET_UP(p)                         \
    do {                                  \
        JsValue up_ = (p);                \
        if (!is_object_type(up_))         \
            return JS_PROP_OK;            \
        if (js_chain_hold(&hops))         \
            return JS_PROP_OOM;           \
        base = up_;                       \
        goto again;                       \
    } while (0)

static JsPropStatus get_property(JsContext *ctx, JsValue base, JsValue key,
                                 JsValue *out) {
    JsVm *vm = ctx->vm;
    uint32_t hops = 0;
again:
    *out = js_undefined();
    if (is_nullish(base))
        return JS_PROP_TYPE_ERROR;
    if (JS_UNLIKELY(is_object_type(key)))
        return get_property_object_key(ctx, base, key, out);

    if (js_is_string(base)) {
        JsString *s = js_value_string(base);
        uint32_t idx;
        if (key_to_index(key, &idx) && idx < s->length) {
            JsString *c = single_unit_string(vm, s->units[idx]);
            if (!c)
                return JS_PROP_OOM;
            *out = js_value_from_cell(&c->gc);
            return JS_PROP_OK;
        } /* an index past the end is String.prototype's to answer, as any other key */
        if (js_is_string(key) && units_is_ascii_str(js_value_string(key), "length")) {
            *out = js_number(s->length);
            return JS_PROP_OK;
        }
        return proto_table_lookup(ctx, ctx->string_methods, key, out);
    }
    if (js_is_object(base)) {
        JsObject *o = js_value_object(base);
#ifdef LAMASSU_HAS_REGEX
        if (JS_UNLIKELY(o->obj_kind == JS_OBJ_REGEXP)) {
            JsPropStatus st;
            if (special_prop_get(ctx, o, key, out, &st))
                return st;
        }
#endif
        if (o->obj_kind == JS_OBJ_ARRAY) {
            uint32_t idx;
            if (key_to_index(key, &idx)) {
                if (idx < o->elem_count) {
                    *out = o->elems[idx];
                    return JS_PROP_OK;
                }
                /* sparse fallback below */
            } else if (js_is_string(key) &&
                       units_is_ascii_str(js_value_string(key), "length")) {
                *out = js_number(o->elem_count);
                return JS_PROP_OK;
            }
        }
        bool absent, found = false;
        JsString *k = lookup_key(ctx, key, &absent); /* absent: no map has it, nothing made */
        if (!k && !absent)
            return JS_PROP_OOM;
        JsValue v = k ? js_map_get(&o->props, k, &found) : js_undefined();
        if (found) {
            *out = v;
            return JS_PROP_OK;
        }
        /* own prop miss: walk the [[Prototype]] chain. This is the ONLY
         * path builtin instance methods (Array/RegExp/Date/Map/Set) reach
         * their methods through — X.prototype is a real, script-visible
         * object and instances' .proto was set to it at allocation, same
         * mechanism `new Foo()` uses for user-defined constructors. */
        JsValue proto = o->proto;
        for (uint32_t depth = 0; js_is_object(proto);) {
            JsObject *po = js_value_object(proto);
            if (JS_UNLIKELY(po->obj_kind != JS_OBJ_PLAIN)) { /* an array as a prototype, ... */
                JsPropStatus st;
                if (exotic_proto_get(ctx, po, key, out, &st))
                    return st;
            }
            bool pfound = false;
            JsValue pv = k ? js_map_get(&po->props, k, &pfound) : js_undefined();
            if (pfound) {
                *out = pv;
                return JS_PROP_OK;
            }
            proto = po->proto;
            if (js_chain_step(&depth))
                return JS_PROP_OOM;
        }
        if (JS_UNLIKELY(js_is_function(proto) || js_is_promise(proto)))
            GET_UP(proto); /* Object.create(fn) */
        return JS_PROP_OK;
    }
    if (js_is_number(base))
        return proto_table_lookup(ctx, ctx->number_methods, key, out);
    if (js_is_promise(base)) {
        JsValue up;
        JsPropStatus st = promise_get(ctx, base, key, out, &up);
        if (st != JS_PROP_OK)
            return st;
        GET_UP(up);
    }
    if (js_is_function(base)) {
        if (JS_UNLIKELY(!js_is_string(key)))
            return cell_get_key(ctx, base, key, out);
        JsGcCell *c = js_value_cell(base);
        if (has_own_prototype(c) && is_prototype_key(key))
            return function_prototype(ctx, c, out) ? JS_PROP_OK : JS_PROP_OOM;
        if (JS_UNLIKELY(is_name_key(key) || is_length_key(key))) {
            if (function_defined_special(ctx, base, key, out))
                return JS_PROP_OK;
            /* deleted: its prototype's, as any other inherited property (Function.prototype's
             * "" and 0 unless a script gave the function another prototype) */
            if (JS_UNLIKELY(!js_function_has_own_special(base, is_name_key(key))))
                GET_UP(js_get_proto(ctx, base));
        }
        if (is_name_key(key)) {
            JsString *nm = js_function_name(base);
            if (!nm) {
                nm = js_ascii_cell(vm, "");
                if (!nm)
                    return JS_PROP_OOM;
            }
            *out = js_value_from_cell(&nm->gc);
            return JS_PROP_OK;
        }
        if (is_length_key(key)) {
            *out = js_number(js_function_length(base));
            return JS_PROP_OK;
        }
        JsObject *own = js_cell_props(ctx, base, false);
        if (own) {
            bool found;
            JsPropStatus st = method_lookup(ctx, own, key, out, &found);
            if (st != JS_PROP_OK || found)
                return st;
        }
        if (c->kind == JS_KIND_NATIVE && ((JsNative *)c)->statics) {
            bool found;
            JsPropStatus st = method_lookup(ctx, ((JsNative *)c)->statics, key, out, &found);
            if (st != JS_PROP_OK || found)
                return st;
        }
        /* a bare compiled function (JS_KIND_FUNCTION) is tagged a function too and has no slot */
        if (JS_UNLIKELY(c->kind == JS_KIND_CLOSURE ? ((JsClosure *)c)->proto_set
                        : c->kind == JS_KIND_NATIVE && ((JsNative *)c)->proto_set))
            GET_UP(c->kind == JS_KIND_CLOSURE ? ((JsClosure *)c)->own_proto : ((JsNative *)c)->own_proto);
        if (JS_UNLIKELY(c->kind == JS_KIND_CLOSURE && (((JsClosure *)c)->fn->fn_flags & JS_FN_ASYNC)))
            GET_UP(js_value_from_cell(&ctx->async_function_proto->gc));
        if (c->kind == JS_KIND_NATIVE && ((JsNative *)c)->parent) {
            JsValue up;
            JsPropStatus st = parent_ctor_lookup(ctx, ((JsNative *)c)->parent, key, out, &up);
            if (st != JS_PROP_OK)
                return st;
            GET_UP(up);
        }
        /* Function.prototype methods (call), shared by closures and natives */
        return proto_table_lookup(ctx, ctx->function_methods, key, out);
    }
    if (js_is_bool(base))
        return proto_table_lookup(ctx, ctx->boolean_methods, key, out);
    if (js_is_bigint(base))
        return proto_table_lookup(ctx, ctx->bigint_methods, key, out);
    return JS_PROP_OK;
}

/*
 * Own-property presence, for seal/freeze. A sealed object still accepts writes
 * to properties it already has, so refusing a write means first deciding
 * whether the key is new — and for an array that question is about the element
 * range, not the property map.
 */
static bool own_prop_present(JsContext *ctx, JsObject *o, JsValue key) {
    uint32_t idx;
    if (o->obj_kind == JS_OBJ_ARRAY && key_to_index(key, &idx))
        return idx < o->elem_count;
    if (o->obj_kind == JS_OBJ_ARRAY && js_is_string(key) && units_is_ascii_str(js_value_string(key), "length"))
        return true;
#ifdef LAMASSU_HAS_REGEX
    if (o->obj_kind == JS_OBJ_REGEXP && js_is_string(key) && units_is_ascii_str(js_value_string(key), "lastIndex"))
        return true;
#endif
    bool absent, found = false;
    JsString *k = lookup_key(ctx, key, &absent);
    if (k)
        js_map_get(&o->props, k, &found);
    return found;
}

/*
 * The single gate every guest property write passes through, so freeze cannot
 * be enforced in one path and forgotten in another. Array index writes and
 * `length` assignment reach here too. The in-place array mutators in
 * js_builtins.c write a->elems directly and are gated separately.
 */
/* Refused writes, worded as V8 words them in strict code. set_property hands back one of these
 * templates, which set_error fills in with the base and the key (by identity: any other message
 * is thrown as it is). */
static const char SET_NULLISH[] = "TypeError: Cannot set properties of %v (setting '%v')";
static const char SET_READ_ONLY[] = "TypeError: Cannot assign to read only property '%v' of %s '%v'";
static const char SET_NOT_EXTENSIBLE[] = "TypeError: Cannot add property %v, object is not extensible";
static const char SET_PRIMITIVE[] = "TypeError: Cannot create property '%v' on %s '%v'";
static const char SET_NAMESPACE[] = "TypeError: Cannot assign to property '%v' of [object Module]";
/* Not a message: write_blocked's word for "KEY is an accessor of the object's own", which
 * chain_write then runs the setter of */
static const char SET_ACCESSOR[] = "TypeError: Cannot set property";
/* Not a message either: KEY is not the object's own and its [[Prototype]] is a function or a
 * promise, so chain_write looks there for a setter or a read-only property; when it finds
 * neither, the write goes ahead */
static const char SET_INHERITED[] = "TypeError: Cannot set inherited property";

/* typeof BASE as V8 puts it in these messages */
static const char *set_error_type(JsValue base) {
    return js_is_function(base) ? "function" : js_is_string(base) ? "string" : js_is_number(base) ? "number"
           : js_is_bool(base) ? "boolean" : js_is_bigint(base) ? "bigint" : "object";
}

static JsValue set_error(JsContext *ctx, const char *msg, JsValue base, JsValue key) {
    if (msg == SET_NULLISH)
        return js_message_names(ctx, key) ? js_error_fmt(ctx, msg, base, key)
                                          : js_error_fmt(ctx, "TypeError: Cannot set properties of %v", base);
    if (msg == SET_READ_ONLY)
        return js_error_fmt(ctx, msg, key, set_error_type(base), base);
    if (msg == SET_NOT_EXTENSIBLE || msg == SET_NAMESPACE)
        return js_error_fmt(ctx, msg, key);
    if (msg == SET_PRIMITIVE)
        return js_error_fmt(ctx, msg, key, set_error_type(base), base);
    return js_error_from_ascii(ctx, msg);
}

/* KEY's own attributes on O (a map property's byte; an array's elements and `length` have none),
 * O's integrity applied. 0 when O does not have it. */
static uint8_t own_prop_attrs(JsContext *ctx, JsObject *o, JsValue key) {
    uint8_t a = 0;
    if (o->obj_flags & JS_OBJ_ATTRS) { /* any key: a number names the property its digits do */
        bool absent;
        JsString *k = lookup_key(ctx, key, &absent);
        if (k)
            a = js_map_get_attrs(&o->props, k);
    }
    return js_obj_attrs(o, a);
}

JS_NOINLINE static const char *write_blocked_slow(JsContext *ctx, JsObject *o, JsValue key) {
    if (o->obj_flags & JS_OBJ_NAMESPACE)
        return SET_NAMESPACE; /* a module's exports change only through its own bindings */
    if (!own_prop_present(ctx, o, key))
        return (o->obj_flags & JS_OBJ_NO_ADD) ? SET_NOT_EXTENSIBLE
               : (o->obj_flags & JS_OBJ_PROTO_CELL) ? SET_INHERITED : NULL;
    uint8_t a = 0;
    if (o->obj_flags & JS_OBJ_ATTRS) { /* any key: a number names the property its digits do */
        bool absent;
        JsString *k = lookup_key(ctx, key, &absent);
        if (k) {
            bool found;
            if (js_is_accessor(js_map_get(&o->props, k, &found)))
                return SET_ACCESSOR; /* before read-only: a frozen error's `stack` is still set */
            a = js_map_get_attrs(&o->props, k);
        }
    }
    if (js_obj_attrs(o, a) & JS_ATTR_READONLY)
        return SET_READ_ONLY;
#ifdef LAMASSU_HAS_REGEX
    if (o->obj_kind == JS_OBJ_REGEXP && js_regexp_last_index_readonly(o) && js_is_string(key) &&
        units_is_ascii_str(js_value_string(key), "lastIndex"))
        return SET_READ_ONLY; /* Object.defineProperty made it so: its attribute is in the cell */
#endif
    return NULL;
}

static inline const char *write_blocked(JsContext *ctx, JsObject *o, JsValue key) {
    if (!o->obj_flags)
        return NULL; /* the overwhelmingly common case: one predictable branch */
    return write_blocked_slow(ctx, o, key);
}

/* Whether a [[Set]] on O may be something other than a write of O's own property: some object
 * on its [[Prototype]] chain may have a read-only property or an accessor (a frozen prototype,
 * one Object.defineProperty marked, a builtin prototype with accessors as Map.prototype), or the
 * chain goes on from one of them through a function or a promise (JS_OBJ_PROTO_CELL; O's own
 * such prototype is write_blocked's SET_INHERITED). A few loads; chain_write then looks. */
static inline bool chain_may_be_read_only(const JsObject *o) {
    JsValue p = o->proto;
    uint32_t depth = 0;
    for (; js_is_object(p); p = js_value_object(p)->proto) {
        if (JS_UNLIKELY(js_value_object(p)->obj_flags &
                        (JS_OBJ_FROZEN | JS_OBJ_ATTRS | JS_OBJ_PROTO_CELL)))
            return true;
        if (js_chain_step(&depth))
            return true; /* the budget is spent: chain_write says so */
    }
    return false;
}

bool js_chain_may_be_read_only(const JsObject *o) {
    return chain_may_be_read_only(o);
}

static bool chain_write(JsContext *ctx, JsValue base, JsValue key, JsValue val, const char **errmsg,
                        JsPropStatus *st);
/* chain_write for the object O, out of line: set_property's path for an object then keeps O in
 * a register and nothing else of the base */
JS_NOINLINE static bool object_chain_write(JsContext *ctx, JsObject *o, JsValue key, JsValue val,
                                           const char **errmsg, JsPropStatus *st) {
    return chain_write(ctx, js_value_from_cell(&o->gc), key, val, errmsg, st);
}

/* base[key] = val on a function or a promise (not a function's prototype, name or length): its
 * own-property object, made on first write. A property it already has there is simply written;
 * anything else is what [[Set]] finds first: an accessor (its own, a builtin's static as
 * RegExp.input, or one up the chain as Function.prototype's `arguments`), whose setter runs, or
 * a read-only property (Number.EPSILON, a frozen prototype's), which refuses. Out of line: these
 * writes are rare next to an object's. */
JS_NOINLINE static JsPropStatus cell_prop_set(JsContext *ctx, JsValue base, JsValue key, JsValue val,
                                              const char **errmsg) {
    JsObject *own = js_cell_props(ctx, base, true);
    if (!own)
        return JS_PROP_OOM;
    const char *blocked = write_blocked(ctx, own, key);
    if (blocked && blocked != SET_ACCESSOR && blocked != SET_NOT_EXTENSIBLE) {
        *errmsg = blocked;
        return JS_PROP_TYPE_ERROR;
    }
    JsString *k = to_prop_key_set(ctx, key); /* a safe point, as js_cell_props above is */
    if (!k)
        return JS_PROP_OOM;
    bool has = false;
    if (!blocked && js_is_accessor(js_map_get(&own->props, k, &has)))
        has = false;
    if (!has) {
        JsPropStatus st;
        if (chain_write(ctx, base, js_value_from_cell(&k->gc), val, errmsg, &st))
            return st;
        /* a builtin's static is written where it is: it keeps its place and stays hidden */
        JsNative *nf = js_is_function(base) && js_value_cell(base)->kind == JS_KIND_NATIVE
                           ? (JsNative *)js_value_cell(base) : NULL;
        if (nf && nf->statics) {
            js_map_get(&nf->statics->props, k, &has);
            if (has)
                return js_map_set(ctx->vm, &nf->statics->props, k, val) ? JS_PROP_OK : JS_PROP_OOM;
        }
        if (blocked) {
            *errmsg = blocked;
            return JS_PROP_TYPE_ERROR;
        }
    }
    if (!js_map_set_safe(ctx->vm, &own->props, k, val)) /* OWN is BASE's, which the caller roots */
        return JS_PROP_OOM;
    return JS_PROP_OK;
}

bool js_is_proto_key(JsValue key) {
    return js_value_string(key)->length == 9 && units_is_ascii_str(js_value_string(key), "__proto__");
}

static JsPropStatus set_property(JsContext *ctx, JsValue base, JsValue key,
                                 JsValue val, const char **errmsg) {
    JsVm *vm = ctx->vm;
    if (is_nullish(base)) {
        *errmsg = SET_NULLISH;
        return JS_PROP_TYPE_ERROR;
    }
    if (JS_UNLIKELY(is_object_type(key)))
        return set_property_object_key(ctx, base, key, val, errmsg);
    if (JS_UNLIKELY(js_is_string(key) && js_value_string(key)->length == 9) && js_is_proto_key(key)) {
        JsPropStatus st; /* the accessor, unless something shadows it or the chain misses it */
        if (chain_write(ctx, base, key, val, errmsg, &st))
            return st;
    }
    if (js_is_function(base)) {
        JsGcCell *c = js_value_cell(base);
        if (has_own_prototype(c) && is_prototype_key(key)) {
            if (prototype_read_only(ctx, base)) {
                *errmsg = SET_READ_ONLY;
                return JS_PROP_TYPE_ERROR;
            }
            if (c->kind == JS_KIND_CLOSURE) {
                ((JsClosure *)c)->prototype = val;
                ((JsClosure *)c)->proto_made = true;
            } else {
                ((JsNative *)c)->prototype = val;
                ((JsNative *)c)->proto_made = true;
            }
            return JS_PROP_OK;
        }
        if ((is_name_key(key) || is_length_key(key)) && !function_defined_special(ctx, base, key, NULL) &&
            js_function_has_own_special(base, is_name_key(key))) {
            *errmsg = SET_READ_ONLY;
            return JS_PROP_TYPE_ERROR;
        }
        /* any other key: the function's own properties (statics, constants, caches) */
        return cell_prop_set(ctx, base, key, val, errmsg);
    }
    if (!js_is_object(base)) {
        if (js_is_promise(base))
            return cell_prop_set(ctx, base, key, val, errmsg);
        JsPropStatus st; /* a primitive: a setter or a read-only property up its chain, else refused */
        if (chain_write(ctx, base, key, val, errmsg, &st))
            return st;
        *errmsg = SET_PRIMITIVE;
        return JS_PROP_TYPE_ERROR;
    }
    JsObject *o = js_value_object(base);
    const char *blocked = write_blocked(ctx, o, key);
    if (blocked) {
        /* an accessor of its own: its setter. Not extensible and KEY is not its own: a setter or
         * a read-only property up the chain comes first, as [[Set]] finds them first. */
        JsPropStatus st;
        if ((blocked == SET_ACCESSOR || blocked == SET_NOT_EXTENSIBLE || blocked == SET_INHERITED) &&
            object_chain_write(ctx, o, key, val, errmsg, &st))
            return st;
        if (blocked != SET_INHERITED) {
            *errmsg = blocked;
            return JS_PROP_TYPE_ERROR;
        }
    }
#ifdef LAMASSU_HAS_REGEX
    if (o->obj_kind == JS_OBJ_REGEXP) {
        if (js_regexp_prop_set(o, key, val))
            return JS_PROP_OK;
    }
#endif
    if (JS_UNLIKELY(chain_may_be_read_only(o))) {
        JsPropStatus st;
        if (object_chain_write(ctx, o, key, val, errmsg, &st))
            return st;
    }
    if (o->obj_kind == JS_OBJ_ARRAY) {
        uint32_t idx;
        if (key_to_index(key, &idx)) {
            /* Past the end the gap is filled (no holes: JS_MAX_ARRAY_LENGTH), so the length is
             * what V8's is; an index past the longest array is its RangeError, not a named
             * property the length, push and the iterators would not see. */
            if (idx >= JS_MAX_ARRAY_LENGTH) {
                *errmsg = "RangeError: Invalid array length";
                return JS_PROP_TYPE_ERROR;
            }
            if (!js_array_set_index_safe(vm, o, idx, val))
                return JS_PROP_OOM;
            return JS_PROP_OK;
        } else if (js_is_string(key) &&
                   units_is_ascii_str(js_value_string(key), "length")) {
            /* ArraySetLength (10.4.2.4) converts twice, ToUint32 and ToNumber, as V8 does: a
             * valueOf runs twice. val is the caller's rooted operand. */
            double d, d2;
            if (!js_op_to_number(ctx, val, &d) || !js_op_to_number(ctx, val, &d2))
                return JS_PROP_OOM;
            (void)d2;
            /* bounds-check before the cast: (uint32_t)d is UB for d outside
             * [0, UINT32_MAX], e.g. arr.length = -1 or arr.length = 1e20 */
            if (!(d >= 0 && d < 4294967296.0)) {
                *errmsg = "RangeError: Invalid array length";
                return JS_PROP_TYPE_ERROR;
            }
            uint32_t n = (uint32_t)d;
            if ((double)n != d) {
                *errmsg = "RangeError: Invalid array length";
                return JS_PROP_TYPE_ERROR;
            }
            if (n <= o->elem_count) {
                o->elem_count = n;
                return JS_PROP_OK;
            }
            if (n > JS_MAX_ARRAY_LENGTH) {
                *errmsg = "RangeError: Invalid array length";
                return JS_PROP_TYPE_ERROR;
            }
            if (!js_array_set_index_safe(vm, o, n - 1, js_undefined()))
                return JS_PROP_OOM;
            return JS_PROP_OK;
        }
    }
    JsString *k = to_prop_key_set(ctx, key);
    if (!k)
        return JS_PROP_OOM;
    if (!js_map_set_safe(vm, &o->props, k, val)) /* base, key and val are the caller's, rooted */
        return JS_PROP_OOM;
    return JS_PROP_OK;
}

/* An object literal's property, onto the fresh plain object BASE: CreateDataProperty, which looks
 * at nothing on the prototype chain (a read-only inherited property does not stop it). The key
 * converts as an assignment's does. BASE, KEY and VAL are the caller's, rooted. */
JS_NOINLINE static JsPropStatus define_literal_prop(JsContext *ctx, JsValue base, JsValue key,
                                                    JsValue val, const char **errmsg) {
    if (JS_UNLIKELY(!js_is_object(base) || (js_value_object(base)->obj_flags & ~JS_OBJ_PROTO_CELL)))
        /* not a literal's fresh object (corrupt bytecode): an assignment */
        return set_property(ctx, base, key, val, errmsg);
    if (is_object_type(key)) {
        JsValue sk;
        if (!object_key(ctx, key, &sk))
            return JS_PROP_OOM;
        JsPropStatus st = define_literal_prop(ctx, base, sk, val, errmsg);
        js_gc_unprotect(ctx->vm, &sk);
        return st;
    }
    JsString *k = to_prop_key_set(ctx, key);
    if (!k || !js_map_set_safe(ctx->vm, &js_value_object(base)->props, k, val))
        return JS_PROP_OOM;
    return JS_PROP_OK;
}

static JsPropStatus cell_has_property(JsContext *ctx, JsValue base, JsValue key, bool *out);

static JsPropStatus has_property(JsContext *ctx, JsValue base, JsValue key,
                                 bool *out) {
    *out = false;
    if (JS_UNLIKELY(is_object_type(key)) && is_object_type(base))
        return has_property_object_key(ctx, base, key, out);
    if (js_has_cell_props(base))
        return cell_has_property(ctx, base, key, out);
    if (!js_is_object(base))
        return JS_PROP_TYPE_ERROR;
    JsObject *o = js_value_object(base);
#ifdef LAMASSU_HAS_REGEX
    if (o->obj_kind == JS_OBJ_REGEXP) { /* lastIndex, which lives outside the property map */
        bool handled = false;
        JsValue tmp;
        if (!js_regexp_prop_get(ctx, o, key, &tmp, &handled))
            return JS_PROP_OOM;
        if (handled) {
            *out = true;
            return JS_PROP_OK;
        }
    }
#endif
    if (o->obj_kind == JS_OBJ_ARRAY) {
        uint32_t idx;
        if (key_to_index(key, &idx) && idx < o->elem_count) {
            *out = true;
            return JS_PROP_OK;
        }
        if (js_is_string(key) && units_is_ascii_str(js_value_string(key), "length")) {
            *out = true;
            return JS_PROP_OK;
        }
    }
    bool absent, found = false;
    JsString *k = lookup_key(ctx, key, &absent); /* absent: no map has it, nothing made */
    if (!k && !absent)
        return JS_PROP_OOM;
    if (k)
        js_map_get(&o->props, k, &found);
    if (found) {
        *out = true;
        return JS_PROP_OK;
    }
    JsValue proto = o->proto;
    for (uint32_t depth = 0; js_is_object(proto);) {
        JsObject *po = js_value_object(proto);
        if (JS_UNLIKELY(po->obj_kind != JS_OBJ_PLAIN) && exotic_proto_has(po, key)) {
            *out = true;
            return JS_PROP_OK;
        }
        if (k)
            js_map_get(&po->props, k, &found);
        if (found) {
            *out = true;
            return JS_PROP_OK;
        }
        proto = po->proto;
        if (js_chain_step(&depth))
            return JS_PROP_OOM;
    }
    if (js_is_function(proto) || js_is_promise(proto)) /* the chain goes on through one */
        return cell_has_property(ctx, proto, k ? js_value_from_cell(&k->gc) : key, out);
    return JS_PROP_OK;
}

bool js_spread_into_object(JsContext *ctx, JsObject *dst, JsValue src, JsString **uninit) {
    JsVm *vm = ctx->vm;
    JsValue recv = src; /* what an enumerable `__proto__` accessor of its own reads the prototype of */
    *uninit = NULL;
    if (js_has_cell_props(src)) { /* a function's or promise's own properties */
        JsObject *own = js_cell_props(ctx, src, false);
        if (!own)
            return true;
        src = js_value_from_cell(&own->gc);
    }
    if (!js_is_object(src) && !js_is_string(src))
        return true; /* primitives spread to nothing */
    if (js_is_string(src)) {
        JsString *s = js_value_string(src);
        for (uint32_t i = 0; i < s->length; i++) {
            JsString *c = single_unit_string(vm, s->units[i]);
            if (!c)
                return false;
            /* Root the freshly-made unit string across the key allocation
             * below (js_number_to_string can collect it otherwise). */
            JsValue cv = js_value_from_cell(&c->gc);
            js_gc_protect(vm, &cv);
            JsString *num = js_number_to_string(vm, i);
            JsString *k = num ? js_intern_cell_safe(vm, num) : NULL;
            bool ok = k && js_map_set_safe(vm, &dst->props, k, cv);
            js_gc_unprotect(vm, &cv);
            if (!ok)
                return false;
        }
        return true;
    }
    JsObject *o = js_value_object(src);
    if (o->obj_kind == JS_OBJ_ARRAY) {
        for (uint32_t i = 0; i < o->elem_count; i++) {
            JsString *num = js_number_to_string(vm, i);
            JsString *k = num ? js_intern_cell_safe(vm, num) : NULL;
            if (!k || !js_map_set_safe(vm, &dst->props, k, o->elems[i]))
                return false;
        }
    }
    js_map_sort_keys(&o->props);
    for (uint32_t i = 0; i < o->props.capacity; i++) {
        JsMapEntry *e = &o->props.entries[i];
        if (e->key && e->key != JS_MAP_TOMBSTONE && !js_prop_hidden_at(o, i)) {
            if (JS_UNLIKELY(js_is_marker(e->value))) {
                if (e->value.bits == JS_SPECIAL_TDZ) { /* a namespace's uninitialized export */
                    *uninit = e->key;
                    return false;
                }
                JsString *ek = e->key; /* interned; the getter may allocate, never touches O */
                JsValue pv;
                if (!js_prop_value(ctx, recv, e->value, &pv))
                    return false; /* the getter threw: pending */
                js_gc_protect(vm, &pv);
                bool ok = js_map_set_safe(vm, &dst->props, ek, pv);
                js_gc_unprotect(vm, &pv);
                if (!ok)
                    return false;
                continue;
            }
            /* a safe point (DST and SRC are the caller's, on the stack): a collection leaves O's
             * table as it is, so the walk goes on from E */
            if (!js_map_set_safe(vm, &dst->props, e->key, e->value))
                return false;
        }
    }
    return true;
}

/* ---- string ops ---- */

JsString *js_concat_cells(JsVm *vm, const JsString *a, const JsString *b) {
    if ((uint64_t)a->length + b->length > JS_MAX_STRING_UNITS)
        return NULL;
    uint32_t len = a->length + b->length;
    JsGcCell *c = js_gc_new_cell(vm, JS_KIND_STRING,
                                 sizeof(JsString) + (size_t)len * sizeof(uint16_t));
    if (!c)
        return NULL;
    JsString *s = (JsString *)c;
    s->length = len;
    s->interned = false;
    if (a->length)
        memcpy(s->units, a->units, (size_t)a->length * sizeof(uint16_t));
    if (b->length)
        memcpy(s->units + a->length, b->units, (size_t)b->length * sizeof(uint16_t));
    /* Continue the left operand's fold over b rather than rehashing a ++ b:
     * the result is bit-identical (see js_units_hash_from), and building a
     * string by repeated append stops paying for its whole length each time. */
    s->hash = js_units_hash_from(a->hash, b->units, b->length);
    js_work((uint64_t)b->length * JS_WORK_HASH);
    return s;
}

/* ---- the slow paths of operators, out of line (see RT_THROW_PENDING on why the loop must not
 * grow): operands that are not all numbers, where ToPrimitive can run guest code. Each
 * works on the fiber's top slots, rooted there, first records IP (just past the opcode) as the
 * frame's position, since guest valueOf/toString may run and its stack trace reads it, and
 * returns false with the error pending (RT_THROW_PENDING). ---- */

static inline void slow_path_at(JsFiber *fb, uint32_t ip) { fb->frames[fb->frame_count - 1].ip = ip; }

/* `+` (13.15.3): each operand's ToPrimitive (default hint, left first), then concatenation when
 * either is a string, else addition. The result replaces both operands. */
__attribute__((noinline)) static bool add_slow(JsContext *ctx, JsFiber *fb, uint32_t ip) {
    slow_path_at(fb, ip);
    JsVm *vm = ctx->vm;
    uint32_t ia = fb->sp - 2, ib = fb->sp - 1;
    JsValue p;
    if (is_object_type(fb->stack[ia])) {
        if (!js_to_primitive(ctx, fb->stack[ia], JS_HINT_DEFAULT, &p))
            return false;
        fb->stack[ia] = p;
    }
    if (is_object_type(fb->stack[ib])) {
        if (!js_to_primitive(ctx, fb->stack[ib], JS_HINT_DEFAULT, &p))
            return false;
        fb->stack[ib] = p;
    }
    JsValue a = fb->stack[ia], b = fb->stack[ib];
    if (js_is_string(a) || js_is_string(b)) {
        JsString *sa = primitive_to_string(ctx, a);
        if (!sa)
            return false;
        fb->stack[ia] = js_value_from_cell(&sa->gc);
        JsString *sb = primitive_to_string(ctx, b);
        if (!sb)
            return false;
        fb->stack[ib] = js_value_from_cell(&sb->gc);
        JsString *r = js_concat_cells(vm, sa, sb);
        if (!r)
            return (uint64_t)sa->length + sb->length > JS_MAX_STRING_UNITS
                       ? fail_ascii(ctx, JS_STRING_LENGTH_ERROR) : fail_oom(ctx);
        fb->sp--;
        fb->stack[fb->sp - 1] = js_value_from_cell(&r->gc);
        return true;
    }
    if (JS_UNLIKELY(js_is_bigint(a) || js_is_bigint(b))) {
        if (!js_is_bigint(a) || !js_is_bigint(b))
            return fail_ascii(ctx, "TypeError: Cannot mix BigInt and other types, use explicit conversions");
        JsBigInt *r = js_bigint_binary(ctx, JS_OP_ADD, js_value_bigint(a), js_value_bigint(b));
        if (!r)
            return js_is_undefined(ctx->pending_error) ? fail_oom(ctx) : false;
        fb->sp--;
        fb->stack[fb->sp - 1] = js_value_from_cell(&r->gc);
        return true;
    }
    double x = js_primitive_to_number(a) + js_primitive_to_number(b);
    if (!number_read(ctx, a) || !number_read(ctx, b))
        return false;
    fb->sp--;
    fb->stack[fb->sp - 1] = js_number(x);
    return true;
}

/* ++ / -- on a value that is not a number: ToNumeric (an object's primitive, number hint), then
 * one added or taken away in its own type; POST leaves the ToNumeric value under the result. */
__attribute__((noinline)) static bool update_slow(JsContext *ctx, JsFiber *fb, uint32_t ip, bool post,
                                                  uint8_t dec) {
    slow_path_at(fb, ip);
    JsValue v = fb->stack[fb->sp - 1];
    if (is_object_type(v)) {
        if (!js_to_primitive(ctx, v, JS_HINT_NUMBER, &v))
            return false;
        fb->stack[fb->sp - 1] = v; /* rooted there */
    }
    JsValue nv;
    if (js_is_bigint(v)) {
        JsBigInt one = {{0}, 1, 1, false};
        JsBigInt *o1 = js_realloc_safe(ctx->vm, NULL, 0, sizeof one + sizeof(uint32_t)); /* V is on the stack */
        if (!o1)
            return fail_oom(ctx);
        *o1 = one;
        o1->d[0] = 1;
        JsBigInt *r = js_bigint_binary(ctx, dec ? JS_OP_SUB : JS_OP_ADD, js_value_bigint(fb->stack[fb->sp - 1]), o1);
        js_realloc_raw(ctx->vm, o1, sizeof one + sizeof(uint32_t), 0);
        if (!r)
            return js_is_undefined(ctx->pending_error) ? fail_oom(ctx) : false;
        nv = js_value_from_cell(&r->gc);
    } else {
        double d = js_primitive_to_number(v);
        if (!number_read(ctx, v))
            return false;
        fb->stack[fb->sp - 1] = js_number(d); /* the old value, ToNumeric */
        nv = js_number(d + (dec ? -1.0 : 1.0));
    }
    if (post)
        fb->stack[fb->sp++] = nv;
    else
        fb->stack[fb->sp - 1] = nv;
    return true;
}

/* INC_LOCAL / DEC_LOCAL on a value that is not a number (the local at stack index SLOT): a binding
 * still in its TDZ throws as GET_LOCAL's read would, else update_slow with the value pushed, its
 * result stored back. Out of line, for run_fiber. */
JS_COLD static void fiber_throw_tdz(JsContext *ctx, JsFiber *fb, const JsFunctionCell *fn, uint32_t ip);
JS_COLD static bool update_local_slow(JsContext *ctx, JsFiber *fb, const JsFunctionCell *fn,
                                      uint32_t op_ip, uint32_t ip, uint32_t slot, uint8_t dec) {
    JsValue v = fb->stack[slot];
    if (v.bits == JS_SPECIAL_TDZ) {
        fiber_throw_tdz(ctx, fb, fn, op_ip);
        return false;
    }
    fb->stack[fb->sp++] = v; /* within the frame's headroom (max_stack's 8) */
    if (!update_slow(ctx, fb, ip, false, dec)) {
        fb->error = js_take_error(ctx);
        fb->failed = true;
        return false;
    }
    fb->stack[slot] = fb->stack[--fb->sp];
    return true;
}

/* ToNumber of the top two operands, left first. */
/* The operands of a binary arithmetic or bitwise op that are not both numbers: 1 with their
 * ToNumber in *A and *B, 2 when the op was done here (BigInt operands: the result replaces them),
 * 0 with the error pending. */
JS_COLD static int number_operands(JsContext *ctx, JsFiber *fb, uint32_t ip,
                                                      double *a, double *b) {
    slow_path_at(fb, ip);
    /* ToNumeric of each, left first (an object's primitive replaces it, rooted on the stack) */
    for (uint32_t i = fb->sp - 2; i < fb->sp; i++) {
        JsValue p;
        if (is_object_type(fb->stack[i])) {
            if (!js_to_primitive(ctx, fb->stack[i], JS_HINT_NUMBER, &p))
                return 0;
            fb->stack[i] = p;
        }
    }
    JsValue x = fb->stack[fb->sp - 2], y = fb->stack[fb->sp - 1];
    if (!js_is_bigint(x) && !js_is_bigint(y)) {
        *a = js_primitive_to_number(x);
        *b = js_primitive_to_number(y);
        return number_read(ctx, x) && number_read(ctx, y);
    }
    if (!js_is_bigint(x) || !js_is_bigint(y))
        return fail_ascii(ctx, "TypeError: Cannot mix BigInt and other types, use explicit conversions");
    const JsFrame *fr = &fb->frames[fb->frame_count - 1];
    uint8_t op = fr->closure->fn->code[ip - 1]; /* the op this is the slow path of */
    JsBigInt *r = js_bigint_binary(ctx, op, js_value_bigint(x), js_value_bigint(y));
    if (!r)
        return js_is_undefined(ctx->pending_error) ? fail_oom(ctx) : 0;
    fb->sp--;
    fb->stack[fb->sp - 1] = js_value_from_cell(&r->gc);
    return 2;
}

/* ToNumber of the top operand: 1, 2 when the op was done here (a BigInt), 0 with the error
 * pending. */
JS_COLD static int number_operand(JsContext *ctx, JsFiber *fb, uint32_t ip,
                                                     double *d) {
    slow_path_at(fb, ip);
    JsValue v = fb->stack[fb->sp - 1];
    if (is_object_type(v)) {
        if (!js_to_primitive(ctx, v, JS_HINT_NUMBER, &v))
            return 0;
        fb->stack[fb->sp - 1] = v;
    }
    if (!js_is_bigint(v)) {
        *d = js_primitive_to_number(v);
        return number_read(ctx, v);
    }
    const JsFrame *fr = &fb->frames[fb->frame_count - 1];
    uint8_t op = fr->closure->fn->code[ip - 1];
    if (op == JS_OP_POS)
        return fail_ascii(ctx, "TypeError: Cannot convert a BigInt value to a number");
    JsBigInt *r = js_bigint_unary(ctx, op, js_value_bigint(v));
    if (!r)
        return js_is_undefined(ctx->pending_error) ? fail_oom(ctx) : 0;
    fb->stack[fb->sp - 1] = js_value_from_cell(&r->gc);
    return 2;
}

/* == on the top two operands: 1 or 0, or -1 with the error pending */
JS_COLD static int eq_slow(JsContext *ctx, JsFiber *fb, uint32_t ip) {
    slow_path_at(fb, ip);
    return loose_eq_values(ctx, fb->stack[fb->sp - 2], fb->stack[fb->sp - 1]);
}

/* < and friends on the top two operands: js_compare_values's answer, 3 with the error pending */
JS_COLD static int compare_slow(JsContext *ctx, JsFiber *fb, uint32_t ip) {
    slow_path_at(fb, ip);
    return js_compare_values(ctx, fb->stack[fb->sp - 2], fb->stack[fb->sp - 1]);
}




/* ---- the dispatch loop ---- */

static uint32_t lookup_pos(const JsFunctionCell *fn, uint32_t ip) {
    uint32_t pos = 0;
    for (uint32_t i = 0; i < fn->line_count; i++) {
        if (fn->lines[i].off > ip)
            break;
        pos = fn->lines[i].pos;
    }
    return pos;
}

static void frame_record(JsStackFrame *out, const JsFrame *fr, uint32_t ip) {
    const JsFunctionCell *fn = fr->closure->fn;
    out->specifier = fn->module && fn->module->specifier
                         ? js_value_from_cell(&fn->module->specifier->gc)
                         : js_undefined();
    JsString *name = fr->closure->name ? fr->closure->name : fn->name;
    out->function = name ? js_value_from_cell(&name->gc) : js_undefined();
    out->pos = lookup_pos(fn, ip);
}

/*
 * Frames of fb and of the fibers it was re-entered from, innermost first.
 * Every frame's saved ip points just past the instruction in flight — the
 * raise macros store op_ip + 1 for the top frame so it reads the same way as
 * a caller's ip saved at CALL — hence ip - 1 lands inside that instruction
 * and lookup_pos finds its position.
 */
static uint32_t capture_trace(const JsFiber *fb, JsStackFrame *out, uint32_t max) {
    uint32_t n = 0;
    for (const JsFiber *f = fb; f && n < max; f = f->caller)
        for (uint32_t i = f->frame_count; i > 0 && n < max; i--) {
            const JsFrame *fr = &f->frames[i - 1];
            frame_record(&out[n++], fr, fr->ip > 0 ? fr->ip - 1 : 0);
        }
    return n;
}

/* Calls the native NF from FIBER's top frame (or from the host when FIBER is NULL), recording
 * the call for js_native_userdata and for a stack trace's builtin frames. Out of line: its
 * record on the C stack would otherwise sit in the interpreter loop's frame. */
__attribute__((noinline)) static bool call_native(JsContext *ctx, JsFiber *fiber, JsNative *nf,
                                                  JsValue this_val, const JsValue *args, int argc,
                                                  bool is_new, JsValue *res) {
    JsNative *outer_native = ctx->running_native;
    ctx->running_native = nf;
    js_work(JS_WORK_NATIVE);
    JsNativeAct act;
    act.outer = ctx->native_act;
    act.nf = nf;
    act.this_val = is_new ? js_undefined() : this_val;
    act.args = args;
    act.argc = argc > 0 ? (uint32_t)argc : 0;
    act.fiber = fiber;
    act.frame_count = fiber ? fiber->frame_count : 0;
    act.is_new = is_new;
    act.nkeep = 0;
    ctx->native_act = &act;
    bool ok = nf->is_bound ? nf->bound_fn(ctx, nf->bound, this_val, args, argc, res)
                           : nf->fn(ctx, this_val, args, argc, res);
    ctx->native_act = act.outer;
    ctx->running_native = outer_native;
    if (ok) /* whatever it ran and failed, it took care of: the script goes on */
        ctx->raise_fresh = false;
    return ok;
}

/* The object `new C` makes for `this`: an ordinary object whose [[Prototype]] is construct_proto's.
 * C must be rooted. Undefined on OOM. */
__attribute__((noinline)) static JsValue construct_this(JsContext *ctx, JsGcCell *c) {
    JsValue proto = construct_proto(ctx, c); /* C.prototype, reachable from rooted C */
    if (js_is_undefined(proto))
        return js_undefined();
    JsValue instv = js_object_new(ctx);
    if (js_is_object(instv))
        js_object_set_proto(js_value_object(instv), proto);
    return instv;
}

/* `new` on a native constructor; its arguments at stack[nb...], the slot for `this` at nb - 1. A
 * builtin one (Array, Map, Error, ...) makes its own object: String/Number/Boolean return their
 * primitive, as there are no wrapper objects. A host's is called with `this` made as a script
 * function's is, and gives it unless the native returns an object. */
__attribute__((noinline)) static bool construct_native(JsContext *ctx, JsFiber *fb, JsNative *nf,
                                                       uint32_t nb, uint32_t argc, JsValue *res) {
    if (nf->ctor == JS_CTOR_ORDINARY) {
        JsValue thisv = construct_this(ctx, &nf->gc); /* nf is the callee, on the stack */
        if (!js_is_object(thisv)) {
            *res = js_oom_error(ctx);
            return false;
        }
        fb->stack[nb - 1] = thisv;
    }
    if (!call_native(ctx, fb, nf, fb->stack[nb - 1], &fb->stack[nb], (int)argc, true, res))
        return false;
    if (nf->ctor == JS_CTOR_ORDINARY && !is_object_type(*res))
        *res = fb->stack[nb - 1];
    return true;
}

/* A raise, before any frame is popped: where it was raised (js_context_error_stack), and the
 * frames of an error the interpreter made for it, now that the instruction's position is
 * recorded. Out of line, to keep the interpreter loop small. */
__attribute__((noinline)) static void record_raise(JsContext *ctx, JsFiber *fb) {
    fb->trace_count = capture_trace(fb, fb->trace, JS_TRACE_MAX);
    if (!js_error_capture_pending(ctx, fb->error)) {
        fb->error = js_oom_error(ctx);
        js_error_capture_pending(ctx, fb->error); /* into the room it came with: cannot fail */
    }
}

/* `delete o[key]` on an object neither sealed nor frozen. False on OOM. */
/* `delete o[key]` (O is the object B): false with an error pending when it is refused, or on OOM.
 * Sealing exists to stop the shape changing, so a sealed or frozen object refuses to delete a
 * property it has, and deleting one it lacks is true, as in V8; an array's `length` is never
 * deletable. The refusal is raised here, so the dispatch loop's case keeps its one call. */
__attribute__((noinline)) static bool delete_object_prop(JsContext *ctx, JsObject *o, JsValue b, JsValue key) {
    if (is_object_type(key)) { /* ToPropertyKey: its toString may run (o and key are rooted) */
        JsString *ks = js_op_to_string(ctx, key);
        if (!ks)
            return false;
        JsValue kv = js_value_from_cell(&ks->gc);
        js_gc_protect(ctx->vm, &kv);
        bool r = delete_object_prop(ctx, o, b, kv);
        js_gc_unprotect(ctx->vm, &kv);
        return r;
    }
    if ((o->obj_kind == JS_OBJ_ARRAY && js_is_string(key) &&
         units_is_ascii_str(js_value_string(key), "length")) ||
        (o->obj_kind == JS_OBJ_REGEXP && js_is_string(key) &&
         units_is_ascii_str(js_value_string(key), "lastIndex")) || /* not configurable either */
        ((o->obj_flags & (JS_OBJ_SEALED | JS_OBJ_FROZEN | JS_OBJ_ATTRS)) &&
         own_prop_present(ctx, o, key) && (own_prop_attrs(ctx, o, key) & JS_ATTR_FIXED))) {
        js_set_error(ctx, js_error_fmt(ctx, "TypeError: Cannot delete property '%v' of %v", key, b));
        return false;
    }
    uint32_t idx;
    if (o->obj_kind == JS_OBJ_ARRAY && value_to_index(key, &idx)) {
        if (idx < o->elem_count)
            o->elems[idx] = js_undefined();
        return true;
    }
    JsString *k = to_prop_key(ctx, key);
    if (!k)
        return false;
    js_map_delete(&o->props, k); /* made again, a hidden key enumerates */
    return true;
}

/* `V instanceof C`, as V8 runs it (there is no Symbol.hasInstance): C must be a function; a bound
 * one stands for its target; true when C.prototype is on V's prototype chain (js_get_proto's,
 * through functions and promises too). 1 or 0, or -1 with *ERR the TypeError. */
__attribute__((noinline)) static int instance_of(JsContext *ctx, JsValue v, JsValue c, JsValue *err) {
    if (!js_is_object(c) && !js_is_function(c) && !js_is_promise(c)) {
        *err = js_error_from_ascii(ctx, "TypeError: Right-hand side of 'instanceof' is not an object");
        return -1;
    }
    if (!js_is_function(c)) {
        *err = js_error_from_ascii(ctx, "TypeError: Right-hand side of 'instanceof' is not callable");
        return -1;
    }
    while (js_value_cell(c)->kind == JS_KIND_NATIVE && ((JsNative *)js_value_cell(c))->is_bound &&
           ((JsNative *)js_value_cell(c))->bound_fn == js_bind_call)
        c = js_value_object(((JsNative *)js_value_cell(c))->bound)->elems[0];
    if (!js_is_object(v) && !js_is_function(v) && !js_is_promise(v))
        return 0; /* a primitive is no instance */
    static const uint16_t kp[] = {'p', 'r', 'o', 't', 'o', 't', 'y', 'p', 'e'};
    js_gc_protect(ctx->vm, &c);
    JsValue key = js_atom(ctx->vm, kp, 9);
    JsValue proto = js_undefined();
    JsPropStatus st = js_is_string(key) && js_get_property(ctx, c, key, &proto) ? JS_PROP_OK : JS_PROP_OOM;
    js_gc_unprotect(ctx->vm, &c);
    if (st == JS_PROP_OOM) {
        *err = js_take_error(ctx);
        return -1;
    }
    if (!is_object_type(proto)) {
        *err = js_error_fmt(ctx, "TypeError: Function has non-object prototype '%v' in instanceof check", proto);
        return -1;
    }
    uint32_t depth = 0;
    for (JsValue p = js_get_proto(ctx, v); is_object_type(p); p = js_get_proto(ctx, p)) {
        if (p.bits == proto.bits)
            return 1;
        if (js_chain_step(&depth)) {
            *err = js_oom_error(ctx);
            return -1;
        }
    }
    return 0;
}

/* ---- e.stack: the frames an error is made in (js_error.c turns them into text) ---- */


/* Whether the code running now is a native (rather than the interpreter, which raises its own
 * errors before it has recorded the instruction's position): the innermost native call was made
 * from the frame the current fiber is on. */
bool js_in_native(const JsContext *ctx) {
    const JsNativeAct *a = ctx->native_act;
    return a && a->fiber == ctx->fiber && a->frame_count == (ctx->fiber ? ctx->fiber->frame_count : 0);
}

typedef struct {
    JsErrorFrame *out;
    uint32_t n, limit;
    JsValue skip; /* a function: frames up to and including its call are left out */
    bool skipping;
} FrameSink;

static void sink_add(FrameSink *k, JsValue fn, JsValue receiver, uint32_t pos, uint8_t flags) {
    if (k->skipping) {
        if (js_same_value(fn, k->skip))
            k->skipping = false;
        return;
    }
    if (k->n < k->limit)
        k->out[k->n++] = (JsErrorFrame){fn, receiver, pos, flags};
}

static void sink_frame(FrameSink *k, const JsFiber *f, const JsFrame *fr, uint8_t flags) {
    const JsFunctionCell *fn = fr->closure->fn;
    JsValue receiver = fr->base >= 1 ? f->stack[fr->base - 1] : js_undefined();
    sink_add(k, js_value_from_cell(&fr->closure->gc), receiver,
             lookup_pos(fn, fr->ip > 0 ? fr->ip - 1 : 0),
             (uint8_t)(flags | (fr->is_construct ? JS_EF_CONSTRUCT : 0)));
}

/* A native's frame, as V8 shows a builtin's (`at Array.map (<anonymous>)`): the engine's own
 * natives only, not a bound function's trampoline nor a host's natives. */
static void sink_native(FrameSink *k, const JsNativeAct *a) {
    const JsNative *nf = a->nf;
    if (!nf->builtin || (nf->is_bound && nf->bound_fn == js_bind_call)) {
        if (k->skipping && js_same_value(js_value_from_cell((JsGcCell *)&nf->gc), k->skip))
            k->skipping = false;
        return;
    }
    sink_add(k, js_value_from_cell((JsGcCell *)&nf->gc), a->this_val, 0,
             a->is_new ? JS_EF_CONSTRUCT : 0);
}

/*
 * The frames running now, innermost first: each fiber's frames with the natives called from
 * them in between, out through the fibers natives re-entered from; then, as V8 does, the async
 * functions waiting on the outermost one (an `await` of its promise), and on them in turn.
 * Returns how many were written to OUT (at most LIMIT).
 */
uint32_t js_capture_frames(JsContext *ctx, JsErrorFrame *out, uint32_t limit, JsValue skip) {
    FrameSink k = {out, 0, limit, skip, js_is_function(skip)};
    const JsNativeAct *a = ctx->native_act;
    const JsFiber *last = NULL;
    for (const JsFiber *f = ctx->fiber; f; f = f->caller) {
        for (uint32_t i = f->frame_count; i > 0; i--) {
            while (a && a->fiber == f && a->frame_count >= i) {
                sink_native(&k, a);
                a = a->outer;
            }
            sink_frame(&k, f, &f->frames[i - 1], 0);
        }
        last = f;
    }
    for (; a; a = a->outer) /* natives the host called */
        sink_native(&k, a);
    /* async callers: the fiber awaiting this one's promise, then the one awaiting that */
    for (uint32_t guard = 0; last && last->result_promise && guard < 1000; guard++) {
        const JsFiber *waiting = NULL;
        for (const JsReaction *r = last->result_promise->reactions; r; r = r->next)
            if (r->kind == 1 && r->fiber && r->fiber->frame_count) {
                waiting = r->fiber;
                break;
            }
        if (!waiting)
            break;
        sink_frame(&k, waiting, &waiting->frames[waiting->frame_count - 1], JS_EF_ASYNC);
        last = waiting;
    }
    return k.n;
}

size_t js_context_stack(JsContext *ctx, JsStackFrame *out, size_t max) {
    if (!ctx->fiber || !out)
        return 0;
    return capture_trace(ctx->fiber, out, max > JS_TRACE_MAX ? JS_TRACE_MAX : (uint32_t)max);
}

size_t js_context_error_stack(const JsContext *ctx, JsStackFrame *out, size_t max) {
    size_t n = ctx->error_trace_count < max ? ctx->error_trace_count : max;
    if (out)
        memcpy(out, ctx->error_trace, n * sizeof *out);
    return n;
}

/*
 * The context's trace as a cell a rejection can keep: the one made of it already, or a new one.
 * NULL when the trace has no frames, and when there is no memory for it (the rejection then has
 * no place, which is all that is lost). It does not collect: a promise is settled with values
 * nothing may root yet.
 */
JsTrace *js_raise_trace(JsContext *ctx) {
    uint32_t n = ctx->error_trace_count;
    if (ctx->raise_trace || !n)
        return ctx->raise_trace;
    JsTrace *t = (JsTrace *)js_gc_new_cell_quiet(ctx->vm, JS_KIND_TRACE, sizeof *t + (size_t)n * sizeof t->frames[0]);
    if (!t)
        return NULL;
    t->count = n;
    memcpy(t->frames, ctx->error_trace, (size_t)n * sizeof t->frames[0]);
    ctx->raise_trace = t;
    return t;
}

/* Engine-raised errors are Error objects (js_error.h); the "Name: " prefix of
 * the message selects the subclass. Falls back to the bare string on OOM. */
/* RT_THROW. Its "out of memory" sites follow the calls that fail on out of memory, and those calls
 * also fail when a conversion inside them threw (an object key's toString, a template's ${x}):
 * that error is pending, and it is the one raised. Keeping that decision here, rather than a
 * separate raise in each opcode, leaves the dispatch loop's code as it was: see run_fiber. */
static void fiber_throw(JsContext *ctx, JsFiber *fb, const char *ascii_msg) {
    if (!js_is_undefined(ctx->pending_error) && strcmp(ascii_msg, "out of memory") == 0)
        fb->error = js_take_error(ctx);
    else
        fb->error = js_error_from_ascii(ctx, ascii_msg);
    fb->failed = true;
}

/*
 * Builds "<prefix><name><suffix>" as one string. The message is assembled in
 * a heap buffer (only the final js_string_cell_new allocates a GC cell), so
 * there are no unrooted intermediate strings to be freed by a GC that fires
 * mid-build — a bug that only surfaces once the heap is large enough to
 * collect during error formatting.
 */
static void fiber_throw_units(JsContext *ctx, JsFiber *fb, const char *prefix,
                              const uint16_t *units, uint32_t len, const char *suffix) {
    JsVm *vm = ctx->vm;
    size_t plen = 0, slen = 0;
    while (prefix[plen])
        plen++;
    while (suffix[slen])
        slen++;
    size_t total = plen + len + slen;
    if (total > JS_MAX_STRING_UNITS) { /* a message past the string length limit: V8's RangeError */
        fiber_throw(ctx, fb, JS_STRING_LENGTH_ERROR);
        return;
    }
    /* a safe point, as the string's cell below is: UNITS are the running function's (a note's
     * text, a name in its constant pool), which its frame keeps */
    uint16_t *buf = js_realloc_safe(vm, NULL, 0, total * sizeof(uint16_t));
    if (!buf) {
        fiber_throw(ctx, fb, prefix);
        return;
    }
    size_t n = 0;
    for (size_t i = 0; i < plen; i++)
        buf[n++] = (uint16_t)(unsigned char)prefix[i];
    for (uint32_t i = 0; i < len; i++)
        buf[n++] = units[i];
    for (size_t i = 0; i < slen; i++)
        buf[n++] = (uint16_t)(unsigned char)suffix[i];
    JsString *s = js_string_cell_new(vm, buf, (uint32_t)total);
    js_realloc_raw(vm, buf, total * sizeof(uint16_t), 0);
    fb->error = s ? js_error_from_cell(ctx, s) : js_oom_error(ctx);
    fb->failed = true;
}

/* NAME is a name in the running function's constant pool, as fiber_throw_units wants its units:
 * the frame keeps it through the safe point, so nothing is kept here, and the dispatch loop,
 * which this is inlined into, stays as it was. */
static void fiber_throw_name(JsContext *ctx, JsFiber *fb, const char *prefix,
                             const JsString *name, const char *suffix) {
    fiber_throw_units(ctx, fb, prefix, name->units, name->length, suffix);
}

/* The text the compiler recorded for the instruction at IP (a callee, an iterated or destructured
 * expression, a binding's name), or false when it recorded none. An empty text still counts. */
static bool find_note(const JsFunctionCell *fn, uint32_t ip, const uint16_t **units, uint32_t *len) {
    uint32_t lo = 0, hi = fn->callee_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (fn->callees[mid].off < ip) lo = mid + 1; else hi = mid;
    }
    if (lo < fn->callee_count && fn->callees[lo].off == ip) {
        *len = fn->callees[lo].len;
        /* an empty text (the only kind a function may have) has no buffer behind it */
        *units = *len ? fn->callee_text + fn->callees[lo].start : NULL;
        return true;
    }
    return false;
}

static void fiber_throw_value(JsFiber *fb, JsValue error) {
    fb->error = error;
    fb->failed = true;
}

/* An assignment to the global NAME that js_map_get_writable refused: the global object does not
 * have it, or has it read-only (undefined, NaN, Infinity, one Object.defineProperty made so) or
 * as an accessor (kept read-only in the map so that the write comes here). The SET_GLOBAL case
 * keeps the shape it had before read-only globals: the loop is sensitive. True when the write
 * was done after all: the name finds an accessor, the global object's own or one it inherits
 * (`__proto__`), whose setter runs with the global object as its receiver, as in V8. A name the
 * global object only inherits is otherwise not a binding to assign to (V8's ReferenceError),
 * unless it is read-only up there (its TypeError). */
JS_NOINLINE static bool global_write_fail(JsContext *ctx, JsFiber *fb, JsString *name, JsValue val) {
    JsValue g = js_value_from_cell(&ctx->globals->gc), key = js_value_from_cell(&name->gc);
    JsPropStatus st = JS_PROP_OK;
    const char *msg = NULL;
    if (!chain_write(ctx, g, key, val, &msg, &st))
        fiber_throw_name(ctx, fb, "ReferenceError: ", name, " is not defined");
    else if (st == JS_PROP_OK)
        return true;
    else if (st == JS_PROP_TYPE_ERROR)
        fiber_throw_value(fb, js_error_fmt(ctx, "TypeError: Cannot assign to read only property '%S' of object '#<Object>'", name));
    else
        fiber_throw(ctx, fb, "out of memory"); /* or what the setter threw: pending */
    return false;
}

/* A global name the global object does not have of its own (or has as an accessor):
 * what its prototype chain has, as V8's global scope reads through the global object (`toString`,
 * `constructor`, `__proto__`, or what a script put on Object.prototype). 1 with the value, 0 when
 * there is none, -1 on OOM. */
JS_NOINLINE static int global_inherited_get(JsContext *ctx, JsString *name, JsValue *out) {
    JsValue g = js_value_from_cell(&ctx->globals->gc), key = js_value_from_cell(&name->gc);
    bool has = false;
    if (has_property(ctx, g, key, &has) != JS_PROP_OK || (has && get_property(ctx, g, key, out) != JS_PROP_OK))
        return -1;
    if (has) {
        JsValue v;
        if (!js_prop_value(ctx, g, *out, &v))
            return -1; /* the getter threw: pending */
        *out = v;
    }
    return has;
}


/* "<text><what>" with the instruction's recorded text (s.fillet, foo, a[0]), else with the value
 * as V8 shows it: "TypeError: o.f is not a function", "TypeError: 5 is not iterable". */
static void fiber_throw_operand(JsContext *ctx, JsFiber *fb, const JsFunctionCell *fn, uint32_t ip,
                                JsValue value, const char *what) {
    const uint16_t *u;
    uint32_t len;
    if (find_note(fn, ip, &u, &len) && len) {
        fiber_throw_units(ctx, fb, "TypeError: ", u, len, what);
        return;
    }
    JsValue e = js_error_fmt(ctx, "TypeError: %v%s", value, what);
    fiber_throw_value(fb, e);
}

static void fiber_throw_callee(JsContext *ctx, JsFiber *fb, const JsFunctionCell *fn, uint32_t ip,
                               JsValue callee, const char *what) {
    fiber_throw_operand(ctx, fb, fn, ip, callee, what);
}

/* ---- iteration beyond strings and arrays (js_iter.h), out of the dispatch loop ---- */

/* The Array Iterator's (STRING: the String Iterator's) `next` is the engine's own. Out of the
 * dispatch loop: the watch's code inline there slows the whole loop down. */
static JS_NOINLINE bool iter_next_intact(JsContext *ctx, bool string) {
    return js_intact(ctx, string ? JS_INTACT_STRING_ITER_NEXT : JS_INTACT_ARRAY_ITER_NEXT);
}

/* An array whose [[Prototype]] is still Array.prototype, while the Array Iterator's `next` is the
 * engine's own: iterated by its elements with no further question. Any other array asks
 * js_iter_open, which follows its chain and calls a `next` a script put there. */
static inline bool is_plain_array(JsContext *ctx, JsValue v) {
    if (!is_array(v))
        return false;
    JsValue p = js_value_object(v)->proto;
    return js_is_object(p) && js_value_object(p) == ctx->array_proto && iter_next_intact(ctx, false);
}

/* A string, while the String Iterator's `next` is the engine's own: iterated by its code points */
static inline bool is_plain_string(JsContext *ctx, JsValue v) {
    return js_is_string(v) && iter_next_intact(ctx, true);
}

/* ITER_NEW for anything but a plain string or a plain array: a Map or a Set becomes an iterator
 * over its entries or values, an iterator object is its own iterable, and so does an array or a
 * string once a script has replaced the `next` it is stepped with; anything else is "x is not
 * iterable". False raised. */
JS_COLD static bool iter_open_slow(JsContext *ctx, JsFiber *fb, const JsFunctionCell *fn, uint32_t ip,
                                   JsValue *slot) {
    JsIterCursor c;
    int rc = js_iter_open(ctx, *slot, &c);
    if (rc > 0) {
        *slot = c.src;
        return true;
    }
    const uint16_t *u;
    uint32_t len;
    if (rc < 0)
        fiber_throw_value(fb, js_take_error(ctx)); /* what opening it threw, or out of memory */
    else if (find_note(fn, ip, &u, &len) && len == 1 && u[0] == 0)
        fiber_throw_value(fb, js_iter_not_iterable(ctx, *slot)); /* no text: V8's by type */
    else
        fiber_throw_operand(ctx, fb, fn, ip, *slot, " is not iterable");
    return false;
}

/* The next value of the iterator in IT_SLOT at position *IDX_SLOT (as ITER_NEW left them): 1
 * and *out, 0 done (*out undefined, and the position stays done), -1 raised. The position is only
 * a string's or an array's; an iterator object keeps its own. */
JS_COLD static int iter_next_slow(JsContext *ctx, JsFiber *fb, JsValue *it_slot, JsValue *idx_slot,
                                  JsValue *out) {
    JsValue src = *it_slot;
    uint32_t i;
    if (!(js_is_string(src) || js_iterobj_is(src) || is_array(src)) || !value_to_index(*idx_slot, &i)) {
        fiber_throw(ctx, fb, "internal error: bad iterator operands");
        return -1;
    }
    JsIterCursor c = {src, i};
    int rc = js_iter_next(ctx, &c, out);
    *idx_slot = js_number((double)c.i); /* done after a throw too: nothing left to close */
    if (rc < 0) {
        fiber_throw_value(fb, *out);
        return -1;
    }
    if (rc == 0)
        *out = js_undefined();
    return rc;
}

/* ITER_REST: what is left of the iterator, as a new array; the position ends done. NULL raised. */
JS_COLD static JsObject *iter_rest_slow(JsContext *ctx, JsFiber *fb, JsValue *it_slot, JsValue *idx_slot) {
    JsVm *vm = ctx->vm;
    JsObject *out = js_array_new_cell(ctx, 0);
    if (!out) {
        fiber_throw(ctx, fb, "out of memory");
        return NULL;
    }
    JsValue outv = js_value_from_cell(&out->gc);
    js_gc_protect(vm, &outv);
    JsValue v;
    int rc;
    while ((rc = iter_next_slow(ctx, fb, it_slot, idx_slot, &v)) > 0) {
        if (!js_array_append_safe(vm, out, v)) {
            fiber_throw(ctx, fb, "out of memory");
            rc = -1;
            break;
        }
    }
    js_gc_unprotect(vm, &outv);
    return rc < 0 ? NULL : out;
}

/* ITER_STEP on the stack's [it i]: pushes the next value, undefined once done. False raised. */
static JS_NOINLINE bool iter_step(JsContext *ctx, JsFiber *fb) {
    JsValue *it = &fb->stack[fb->sp - 2], *idx = &fb->stack[fb->sp - 1];
    uint32_t i;
    if (is_array(*it) && value_to_index(*idx, &i)) {
        JsObject *a = js_value_object(*it);
        if (i < a->elem_count) {
            *idx = js_number((double)(i + 1));
            fb->stack[fb->sp++] = a->elems[i];
        } else {
            *idx = js_number((double)JS_ITER_DONE_INDEX);
            fb->stack[fb->sp++] = js_undefined();
        }
        return true;
    }
    JsValue v;
    if (iter_next_slow(ctx, fb, it, idx, &v) < 0)
        return false;
    fb->stack[fb->sp++] = v;
    return true;
}

/* ITER_REST on the stack's [it i]: pushes what is left as a new array. False raised. */
static JS_NOINLINE bool iter_rest(JsContext *ctx, JsFiber *fb) {
    JsObject *rest = iter_rest_slow(ctx, fb, &fb->stack[fb->sp - 2], &fb->stack[fb->sp - 1]);
    if (!rest)
        return false;
    fb->stack[fb->sp++] = js_value_from_cell(&rest->gc);
    return true;
}

/* ITER_CLOSE / ITER_CLOSE_THROW / ITER_CLOSE_KEEP: IteratorClose of IT (as ITER_NEW left it)
 * at position IDX, unless that is done. THROWING: an exception is leaving, which stays the one
 * thrown. False raised. */
JS_COLD static bool iter_close(JsContext *ctx, JsFiber *fb, JsValue it, JsValue idx, bool throwing) {
    uint32_t i = 0;
    if (!value_to_index(idx, &i)) {
        fiber_throw(ctx, fb, "internal error: bad iterator operands");
        return false;
    }
    if (i == JS_ITER_DONE_INDEX)
        return true;
    if (!(js_is_string(it) || is_array(it) || js_iterobj_is(it))) {
        fiber_throw(ctx, fb, "internal error: bad iterator operands");
        return false;
    }
    JsIterCursor c = {it, i}; /* a string's or an array's own cursor: closed where it stopped */
    JsValue err;
    if (js_iter_close(ctx, &c, throwing, true, &err))
        return true;
    fiber_throw_value(fb, err);
    return false;
}

/* The three close ops, out of the dispatch loop (cases of their own there cost the loop's
 * register allocation a fifth of its speed): ITER_CLOSE [it i] -> [], ITER_CLOSE_THROW
 * [it i exc] -> [exc] and ITER_CLOSE_KEEP [it i v] -> [v]. False raised. */
static JS_NOINLINE bool iter_close_op(JsContext *ctx, JsFiber *fb, uint8_t op) {
    JsValue *top = &fb->stack[fb->sp - 1];
    if (op == JS_OP_ITER_CLOSE) {
        /* both stay on the stack, rooted, while return() runs */
        if (!iter_close(ctx, fb, top[-1], top[0], false))
            return false;
        fb->sp -= 2;
        return true;
    }
    if (!iter_close(ctx, fb, top[-2], top[-1], op == JS_OP_ITER_CLOSE_THROW))
        return false;
    fb->stack[fb->sp - 3] = fb->stack[fb->sp - 1];
    fb->sp -= 2;
    return true;
}

/* "<text><what>" with TEXT (LEN units) when there is one, else with VALUE as V8 shows it */
static void fiber_throw_text(JsContext *ctx, JsFiber *fb, const uint16_t *text, uint32_t len,
                             JsValue value, const char *what) {
    if (len)
        fiber_throw_units(ctx, fb, "TypeError: ", text, len, what);
    else
        fiber_throw_value(fb, js_error_fmt(ctx, "TypeError: %v%s", value, what));
}

/* ARRAY_SPREAD (or a call's ARGS_SPREAD, CALL) of a Map, a Set, an iterator object, or an array
 * or a string that is not plain (above), onto the array ARR. CALLEE: the call's callee (a call's
 * spread only). False raised. */
JS_COLD static bool spread_slow(JsContext *ctx, JsFiber *fb, const JsFunctionCell *fn, uint32_t ip,
                                JsObject *arr, JsValue src, bool call, JsValue callee) {
    JsVm *vm = ctx->vm;
    /* the texts the compiler recorded: a call's spread has the callee's first (note_spread_arg) */
    const uint16_t *u = NULL, *cu = NULL;
    uint32_t len = 0, clen = 0;
    if (find_note(fn, ip, &u, &len) && call && len && u[0] < len) {
        clen = u[0];
        cu = u + 1;
        u += 1 + clen;
        len -= 1 + clen;
    } else if (call) {
        len = 0;
    }
    JsIterCursor c;
    int rc = js_iter_open(ctx, src, &c);
    if (rc <= 0) {
        if (rc < 0)
            fiber_throw_value(fb, js_take_error(ctx)); /* what opening it threw, or out of memory */
        else if (!call)
            fiber_throw_text(ctx, fb, u, len, src, " is not iterable");
        else if (js_is_undefined(src)) /* V8's spread call words these two its own way */
            fiber_throw_text(ctx, fb, u, len, src, " is not iterable (cannot read property undefined)");
        else if (js_is_null(src))
            fiber_throw_text(ctx, fb, u, len, src, " is not iterable (cannot read property null)");
        else
            fiber_throw(ctx, fb, "TypeError: Spread syntax requires ...iterable[Symbol.iterator] to be a function");
        return false;
    }
    if (js_iter_next_uncallable(&c)) {
        /* V8 words this after the expression around the spread: the array's element (`a is not
         * iterable`) or the call's callee (`f is not a function`) */
        if (call)
            fiber_throw_text(ctx, fb, cu, clen, callee, " is not a function");
        else
            fiber_throw_text(ctx, fb, u, len, src, " is not iterable");
        return false;
    }
    js_gc_protect(vm, &c.src); /* a Map's or Set's new iterator is held nowhere else */
    JsValue v;
    while ((rc = js_iter_next(ctx, &c, &v)) > 0) {
        if (!js_array_append_safe(vm, arr, v)) {
            fiber_throw(ctx, fb, "out of memory");
            break;
        }
    }
    js_gc_unprotect(vm, &c.src);
    if (rc < 0)
        fiber_throw_value(fb, v);
    return rc == 0;
}

/* V8's ReferenceError for a let/const read before its declaration ran, named when the compiler
 * recorded the name for this read. */
JS_COLD static void fiber_throw_tdz(JsContext *ctx, JsFiber *fb, const JsFunctionCell *fn, uint32_t ip) {
    const uint16_t *u;
    uint32_t len;
    if (find_note(fn, ip, &u, &len) && len)
        fiber_throw_units(ctx, fb, "ReferenceError: Cannot access '", u, len, "' before initialization");
    else
        fiber_throw(ctx, fb, "ReferenceError: Cannot access a variable before initialization");
}

/* A read of a namespace's export (or a module binding) still in the TDZ, named by `name`. */
static void fiber_throw_value(JsFiber *fb, JsValue error);
JS_COLD static void fiber_throw_uninit(JsContext *ctx, JsFiber *fb, JsValue name);

/* A property read that found a marker rather than a value: an accessor (BASE's own or one up
 * its chain), whose getter runs with BASE as its receiver, or a module namespace's export that
 * is not initialized yet. False with the error thrown on FB. Out of line, for run_fiber. */
JS_NOINLINE static bool marker_read(JsContext *ctx, JsFiber *fb, JsValue base, JsValue key, JsValue *out) {
    if (out->bits == JS_SPECIAL_TDZ) {
        fiber_throw_uninit(ctx, fb, key);
        return false;
    }
    JsValue v;
    if (js_accessor_read(ctx, *out, base, &v)) {
        *out = v;
        return true;
    }
    fiber_throw_value(fb, v);
    return false;
}

JS_COLD static void fiber_throw_uninit(JsContext *ctx, JsFiber *fb, JsValue name) {
    fiber_throw_value(fb, js_error_fmt(ctx, "ReferenceError: Cannot access '%v' before initialization", name));
}

/* A module binding in the TDZ: named by the compiler's note (the local name, which is what
 * the source says) or else by the export's own name. */
JS_COLD static void fiber_throw_tdz_binding(JsContext *ctx, JsFiber *fb, const JsFunctionCell *fn,
                                    uint32_t ip, JsString *name) {
    const uint16_t *u;
    uint32_t len;
    if (find_note(fn, ip, &u, &len) && len)
        fiber_throw_units(ctx, fb, "ReferenceError: Cannot access '", u, len, "' before initialization");
    else
        fiber_throw_uninit(ctx, fb, js_value_from_cell(&name->gc));
}

/* A property read from null or undefined: "Cannot read properties of null (reading 'x')", or
 * at a destructuring's first read (which the compiler marks with a note, empty when the source
 * has no readable form) "Cannot destructure property 'x' of 'o' as it is undefined." */
static void fiber_throw_read(JsContext *ctx, JsFiber *fb, const JsFunctionCell *fn, uint32_t ip,
                             JsValue base, JsValue key) {
    const uint16_t *u;
    uint32_t len;
    JsValue e;
    if (find_note(fn, ip, &u, &len)) {
        if (len && u[0] == 0) { /* the whole value is named, no property (note_whole) */
            JsVm *vm = ctx->vm;
            JsString *src = len > 1 ? js_string_cell_new(vm, u + 1, len - 1) : NULL;
            JsValue sv = src ? js_value_from_cell(&src->gc) : base;
            js_gc_protect(vm, &sv);
            e = js_error_fmt(ctx, "TypeError: Cannot destructure '%v' as it is %v.", sv, base);
            js_gc_unprotect(vm, &sv);
        } else if (len) {
            JsVm *vm = ctx->vm;
            JsString *src = js_string_cell_new(vm, u, len);
            JsValue sv = src ? js_value_from_cell(&src->gc) : js_undefined();
            js_gc_protect(vm, &sv);
            e = src ? js_error_fmt(ctx, "TypeError: Cannot destructure property '%v' of '%v' as it is %v.",
                                   key, sv, base)
                    : js_oom_error(ctx);
            js_gc_unprotect(vm, &sv);
        } else { /* no text to name it by: V8 names it by its type */
            e = js_error_fmt(ctx, "TypeError: Cannot destructure property '%v' of '%t' as it is %v.",
                             key, base, base);
        }
    } else {
        e = js_message_names(ctx, key)
                ? js_error_fmt(ctx, "TypeError: Cannot read properties of %v (reading '%v')", base, key)
                : js_error_fmt(ctx, "TypeError: Cannot read properties of %v", base);
    }
    fiber_throw_value(fb, e);
}

/* ---- closures, upvalues, natives ---- */

#define JS_MAX_FRAMES 2000

/* Upper bound on a spread call/new's argument count. A JsValue-per-arg array
 * this large is unreachable in practice (~128 MB), but the cap keeps argc well
 * inside int range (so the (int)argc handed to natives can't truncate to a
 * negative) and keeps fb->sp + argc from overflowing uint32. */
#define JS_MAX_CALL_ARGS (1u << 24)

/* Bound on nested interpreter entries. A native (e.g. Array.prototype.forEach)
 * that calls back into a JS closure re-enters run_fiber on the C stack with a
 * fresh fiber, so the per-fiber JS_MAX_FRAMES limit cannot see the depth. This
 * caps the real C-stack recursion; kept well under JS_MAX_FRAMES since each
 * level here also nests a full native + interpreter C frame. */

static JsClosure *closure_new(JsVm *vm, JsFunctionCell *fn) {
    size_t sz = sizeof(JsClosure) + (size_t)fn->n_upvals * sizeof(JsUpvalue *);
    JsGcCell *c = js_gc_new_cell(vm, JS_KIND_CLOSURE, sz);
    if (!c)
        return NULL;
    JsClosure *cl = (JsClosure *)c;
    cl->fn = fn;
    cl->this_val = js_undefined();
    cl->has_this = false;
    cl->prototype = js_undefined();
    cl->proto_made = false;
    cl->proto_readonly = false;
    cl->props = NULL;
    cl->name = NULL;
    cl->own_proto = js_undefined();
    cl->proto_set = false;
    cl->length_deleted = false;
    cl->name_deleted = false;
    cl->n_upvals = fn->n_upvals;
    for (uint16_t i = 0; i < fn->n_upvals; i++)
        cl->upvals[i] = NULL;
    return cl;
}

/* A fiber's open upvalues are a list sorted by slot, highest first: a frame's own are at the head,
 * above every frame below it, so capturing one looks only as far as its slot, and closing a
 * frame's (a return, a loop iteration, a block a closure was made in) stops at the first one
 * below the frame. Unsorted, both walked every upvalue the fiber had open, which made each call
 * and each iteration cost in proportion to the variables closures captured further down. */
static JsUpvalue *upvalue_capture(JsVm *vm, JsFiber *fb, uint32_t slot) {
    JsUpvalue **link = &fb->open_upvals;
    while (*link && (*link)->slot > slot)
        link = &(*link)->next_open;
    if (*link && (*link)->slot == slot)
        return *link;
    JsGcCell *c = js_gc_new_cell(vm, JS_KIND_UPVALUE, sizeof(JsUpvalue));
    if (!c)
        return NULL;
    JsUpvalue *uv = (JsUpvalue *)c;
    uv->fiber = fb;
    uv->slot = slot;
    uv->open = true;
    uv->closed = js_undefined();
    /* found again: the list is the collector's to read, not to change, but nothing is lost by
     * not relying on that */
    link = &fb->open_upvals;
    while (*link && (*link)->slot > slot)
        link = &(*link)->next_open;
    uv->next_open = *link;
    *link = uv;
    return uv;
}

static void upvalues_close_from(JsFiber *fb, uint32_t floor) {
    JsUpvalue *uv;
    while ((uv = fb->open_upvals) && uv->slot >= floor) {
        uv->closed = fb->stack[uv->slot];
        uv->open = false;
        fb->open_upvals = uv->next_open;
        uv->next_open = NULL;
    }
}

void *js_native_userdata(JsContext *ctx) { return ctx->running_native ? ctx->running_native->ud : NULL; }

JsValue js_native_new(JsContext *ctx, const char *name, JsNativeFn fn, void *ud) {
    JsVm *vm = ctx->vm;
    JsString *nm = name ? js_ascii_cell(vm, name) : NULL;
    if (name && !nm)
        return js_undefined();
    /* nm is unreferenced across the next allocation; re-fetch after. */
    JsValue nmv = nm ? js_value_from_cell(&nm->gc) : js_undefined();
    js_gc_protect(vm, &nmv);
    JsGcCell *c = js_gc_new_cell(vm, JS_KIND_NATIVE, sizeof(JsNative));
    js_gc_unprotect(vm, &nmv);
    if (!c)
        return js_undefined();
    JsNative *nf = (JsNative *)c;
    nf->fn = fn;
    nf->bound_fn = NULL;
    nf->ud = ud;
    nf->name = js_is_string(nmv) ? js_value_string(nmv) : NULL;
    nf->statics = NULL;
    nf->own_proto = js_undefined();
    nf->proto_set = false;
    nf->props = NULL;
    nf->prototype = js_undefined();
    nf->proto_made = false;
    nf->proto_readonly = false;
    nf->bound = js_undefined();
    nf->is_bound = false;
    nf->name_deleted = false;
    nf->length_deleted = false;
    nf->builtin = !ctx->builtins_ready;
    nf->ctor = nf->builtin ? JS_CTOR_NONE : JS_CTOR_ORDINARY;
    nf->length = 0;
    nf->parent = NULL;
    return js_value_from_cell(c);
}

/* Bound native: js_bytecode.h declares this for the promise module. */
JsValue js_bound_native_new(JsContext *ctx, JsBoundFn fn, JsValue bound) {
    JsVm *vm = ctx->vm;
    js_gc_protect(vm, &bound);
    JsGcCell *c = js_gc_new_cell(vm, JS_KIND_NATIVE, sizeof(JsNative));
    js_gc_unprotect(vm, &bound);
    if (!c)
        return js_undefined();
    JsNative *nf = (JsNative *)c;
    nf->fn = NULL;
    nf->bound_fn = fn;
    nf->ud = NULL;
    nf->name = NULL;
    nf->statics = NULL;
    nf->own_proto = js_undefined();
    nf->proto_set = false;
    nf->props = NULL;
    nf->prototype = js_undefined();
    nf->proto_made = false;
    nf->proto_readonly = false;
    nf->bound = bound;
    nf->is_bound = true;
    nf->name_deleted = false;
    nf->length_deleted = false;
    nf->builtin = !ctx->builtins_ready;
    nf->ctor = JS_CTOR_NONE;
    nf->length = 0;
    nf->parent = NULL;
    return js_value_from_cell(c);
}

static bool object_set_ascii(JsContext *ctx, JsObject *obj, const char *key, JsValue v, uint8_t attrs) {
    JsVm *vm = ctx->vm;
    js_gc_protect(vm, &v);
    JsString *k = js_ascii_cell(vm, key);
    JsString *ik = k ? js_intern_cell_safe(vm, k) : NULL;
    js_gc_unprotect(vm, &v);
    /* safe points, as the key's cell above is: OBJ is the caller's, rooted. Every error object's
     * `stack` and `message` come through here, so a refusal with garbage standing collects
     * instead of turning the error being made into "out of memory". */
    if (!ik || !js_map_set_safe(vm, &obj->props, ik, v))
        return false;
    if (attrs)
        js_map_add_attrs(&obj->props, ik, attrs);
    return true;
}

bool js_object_set_ascii(JsContext *ctx, JsObject *obj, const char *key, JsValue v) {
    return object_set_ascii(ctx, obj, key, v, 0);
}

bool js_object_set_hidden(JsContext *ctx, JsObject *obj, const char *key, JsValue v) {
    return object_set_ascii(ctx, obj, key, v, JS_ATTR_HIDDEN);
}

bool js_object_set_accessor(JsContext *ctx, JsObject *obj, const char *key, unsigned getter, unsigned setter) {
    if (!object_set_ascii(ctx, obj, key, js_accessor(getter, setter), JS_ATTR_HIDDEN))
        return false;
    obj->obj_flags |= JS_OBJ_ATTRS; /* so that a write to it, or through an inheritor, looks */
    return true;
}

void js_context_set_userdata(JsContext *ctx, void *ud) {
    if (ctx) ctx->host_ud = ud;
}

void *js_context_userdata(JsContext *ctx) {
    return ctx ? ctx->host_ud : NULL;
}

bool js_register_native(JsContext *ctx, const uint16_t *name, size_t name_len,
                        JsNativeFn fn, void *userdata) {
    JsVm *vm = ctx->vm;
    JsValue key = js_atom(vm, name, name_len);
    if (!js_is_string(key))
        return false;
    js_gc_protect(vm, &key);
    JsGcCell *c = js_gc_new_cell(vm, JS_KIND_NATIVE, sizeof(JsNative));
    js_gc_unprotect(vm, &key);
    if (!c)
        return false;
    JsNative *nf = (JsNative *)c;
    nf->fn = fn;
    nf->bound_fn = NULL;
    nf->ud = userdata;
    nf->statics = NULL;
    nf->own_proto = js_undefined();
    nf->proto_set = false;
    nf->props = NULL;
    nf->prototype = js_undefined();
    nf->proto_made = false;
    nf->proto_readonly = false;
    nf->name = js_value_string(key);
    nf->bound = js_undefined();
    nf->is_bound = false;
    nf->name_deleted = false;
    nf->length_deleted = false;
    nf->builtin = !ctx->builtins_ready;
    nf->ctor = nf->builtin ? JS_CTOR_NONE : JS_CTOR_ORDINARY;
    nf->length = 0;
    nf->parent = NULL;
    return js_map_set(vm, &ctx->globals->props, js_value_string(key),
                      js_value_from_cell(c));
}

/* ---- fiber stack / frame growth ---- */

static bool stack_ensure(JsVm *vm, JsFiber *fb, uint32_t need) {
    if (need <= fb->stack_cap)
        return true;
    uint32_t ncap = fb->stack_cap ? fb->stack_cap * 2 : 64;
    while (ncap < need)
        ncap *= 2;
    JsValue *ns = js_realloc_raw(vm, fb->stack, (size_t)fb->stack_cap * sizeof(JsValue),
                                 (size_t)ncap * sizeof(JsValue));
    if (!ns)
        return false;
    fb->stack = ns;
    fb->stack_cap = ncap;
    return true;
}

/*
 * Room for a call: NEED stack slots and one more frame, as a GC safe point as making a cell is
 * (js_gc_safe_point: when the heap limit refuses either block, a collection and one more try).
 * FB is rooted (running, or kept by who made it), and the callee, its this and its arguments
 * are on its stack below sp. Nothing of FB has changed when it fails.
 */
JS_COLD static bool call_grow(JsVm *vm, JsFiber *fb, uint32_t need) {
    js_gc_safe_point(vm);
    if (need > fb->stack_cap) {
        uint32_t ncap = fb->stack_cap ? fb->stack_cap * 2 : 64;
        while (ncap < need)
            ncap *= 2;
        JsValue *ns = js_realloc_safe(vm, fb->stack, (size_t)fb->stack_cap * sizeof(JsValue),
                                      (size_t)ncap * sizeof(JsValue));
        if (!ns)
            return false;
        fb->stack = ns;
        fb->stack_cap = ncap;
    }
    if (fb->frame_count == fb->frame_cap) {
        uint32_t ncap = fb->frame_cap ? fb->frame_cap * 2 : 8;
        JsFrame *nf = js_realloc_safe(vm, fb->frames, (size_t)fb->frame_cap * sizeof(JsFrame),
                                      (size_t)ncap * sizeof(JsFrame));
        if (!nf)
            return false;
        fb->frames = nf;
        fb->frame_cap = ncap;
    }
    return true;
}

/* With the room there, which is nearly every call, it is three comparisons. */
static inline bool call_ensure(JsVm *vm, JsFiber *fb, uint32_t need) {
    if (need <= fb->stack_cap && fb->frame_count < fb->frame_cap && !vm->gc_stress)
        return true;
    return call_grow(vm, fb, need);
}

/*
 * Binds args at stack[base..base+argc) into the callee's locals and pushes
 * a frame. Layout: callee at base-2, this at base-1. Returns 0 on success,
 * -1 on OOM, -2 on stack overflow (caller throws the right error).
 */
static int frame_setup(JsContext *ctx, JsFiber *fb, JsClosure *cl, uint32_t base,
                       uint32_t argc, bool is_construct) {
    JsVm *vm = ctx->vm;
    JsFunctionCell *fn = cl->fn;
    if (fb->frame_count + fb->depth_base >= JS_MAX_FRAMES)
        return -2;
    /* the frame's room too, here where the arguments are all below sp: further down the rest
     * array and `arguments` sit above it */
    if (!call_ensure(vm, fb, base + fn->n_locals + fn->max_stack + 8))
        return -1;
    bool has_rest = (fn->fn_flags & JS_FN_HAS_REST) != 0;
    bool uses_args = (fn->fn_flags & JS_FN_USES_ARGUMENTS) != 0;
    uint32_t fixed = has_rest ? (uint32_t)fn->n_params - 1 : fn->n_params;

    /* `arguments`: a plain array of every actual arg (this subset's deliberate
     * choice — the iterator opcode only knows arrays, so for-of and spread
     * work without an Arguments exotic). Built first, while the args are
     * still intact on the stack, and rooted across the rest-array allocation
     * below since nothing else holds it yet. */
    JsValue args_val = js_undefined();
    if (uses_args) {
        JsObject *args = js_array_new_cell(ctx, argc);
        if (!args)
            return -1;
        for (uint32_t i = 0; i < argc; i++)
            args->elems[i] = fb->stack[base + i];
        args->elem_count = argc;
        args_val = js_value_from_cell(&args->gc);
    }
    JsObject *rest = NULL;
    if (has_rest) {
        if (uses_args)
            js_gc_protect(vm, &args_val);
        uint32_t rn = argc > fixed ? argc - fixed : 0;
        rest = js_array_new_cell(ctx, rn);
        if (uses_args)
            js_gc_unprotect(vm, &args_val);
        if (!rest)
            return -1;
        for (uint32_t i = 0; i < rn; i++)
            rest->elems[i] = fb->stack[base + fixed + i];
        rest->elem_count = rn;
    }
    /* missing fixed params -> undefined */
    for (uint32_t i = argc; i < fixed; i++)
        fb->stack[base + i] = js_undefined();
    if (has_rest)
        fb->stack[base + fixed] = js_value_from_cell(&rest->gc);
    /* clear declared (non-param) locals (this also wipes surplus args) */
    for (uint32_t i = fn->n_params; i < fn->n_locals; i++)
        fb->stack[base + i] = js_undefined();
    if (uses_args)
        fb->stack[base + fn->n_params] = args_val;
    if (JS_UNLIKELY(fn->fn_flags & JS_FN_NEW_TARGET)) /* its hidden new.target local, after arguments */
        fb->stack[base + fn->n_params + 1] = is_construct ? js_value_from_cell(&cl->gc) : js_undefined();

    JsFrame *fr = &fb->frames[fb->frame_count++]; /* call_ensure made the room */
    fr->closure = cl;
    fr->ip = 0;
    fr->base = base;
    fr->is_construct = is_construct;
    fb->sp = base + fn->n_locals;
    return 0;
}

/* ---- the dispatch loop ---- */

/* async-call helper: runs cl on its own fiber, returns a result promise */
static bool call_async(JsContext *ctx, JsClosure *cl, JsValue this_val,
                       const JsValue *args, int argc, JsValue *out);

/* Aligned so its speed does not depend on code elsewhere: the loop's branch targets sit at fixed
 * offsets from here, and when its start fell on a 16-byte rather than a 64-byte boundary, because
 * an unrelated file grew, the benchmarks lost up to 22%. */
static JS_NOINLINE JsFiber *async_inline_start(JsContext *ctx, JsFiber *parent, JsClosure *cl,
                                               JsValue this_val, const JsValue *args, uint32_t argc,
                                               const char **err);
static JS_NOINLINE JsFiber *async_inline_leave(JsContext *ctx, JsFiber *child, int how, JsValue v);

__attribute__((aligned(64))) static JsRunStatus run_fiber(JsContext *ctx, JsFiber *fb, JsValue *result) {
    JsVm *vm = ctx->vm;

#define S (fb->stack)
#define PUSH(v) (S[fb->sp++] = (v))
#define POPV() (S[--fb->sp])
#define PEEK(n) (S[fb->sp - 1 - (uint32_t)(n)])

run:; /* (re)load the top frame */
    {
        JsFrame *fr = &fb->frames[fb->frame_count - 1];
        JsClosure *cl = fr->closure;
        JsFunctionCell *fn = cl->fn;
        const uint8_t *code = fn->code;
        JsValue *K = fn->consts;
        uint32_t base = fr->base;
        uint32_t ip = fr->ip;
        uint32_t op_ip = ip;
        /* a resume-with-rejection sets failed before re-entering */
        if (fb->failed)
            goto on_error;

#define READ_U16() (ip += 2, (uint16_t)(code[ip - 2] | ((uint16_t)code[ip - 1] << 8)))
#define READ_U32()                                                              \
    (ip += 4, (uint32_t)code[ip - 4] | ((uint32_t)code[ip - 3] << 8) |          \
                  ((uint32_t)code[ip - 2] << 16) | ((uint32_t)code[ip - 1] << 24))
#define RT_THROW(msg)                                                           \
    do {                                                                        \
        fiber_throw(ctx, fb, (msg));                                            \
        fb->err_pos = lookup_pos(fn, op_ip);                                    \
        fb->frames[fb->frame_count - 1].ip = op_ip + 1;                         \
        goto on_error;                                                          \
    } while (0)
#define RT_RAISE()                                                              \
    do {                                                                        \
        fb->err_pos = lookup_pos(fn, op_ip);                                    \
        fb->frames[fb->frame_count - 1].ip = op_ip + 1;                         \
        goto on_error;                                                          \
    } while (0)

/* Raise what a conversion left pending (js_take_error), from an opcode without operands (ip is then
 * op_ip + 1): the shared exit after the loop.
 *
 * The loop's speed hangs on which of its hot values (fb, ip, code, ...) the register allocator
 * keeps in the five callee-saved registers across its calls, a whole-function decision that small
 * edits anywhere in it can flip: adding ToPrimitive first cost the benchmarks 25-55%, with the hot
 * handlers' code unchanged, because the loop head then reloaded fb, ip and four more values from
 * the stack at every instruction. So conversions add almost nothing here: the operators' slow
 * paths are calls (add_slow, number_operands, ...), object keys convert inside the property
 * functions, and the property opcodes' existing "out of memory" raises take a pending conversion
 * error (fiber_throw). Measure against the previous build after any change to this loop. */
#define RT_THROW_PENDING() goto throw_pending

        for (;;) {
            /* Fuel and interrupt are one check because both mean "stop now".
             * Fuel re-arms to 1 and the interrupt flag stays set, so each is
             * sticky: the handler a guest jumps to throws again on its own
             * first instruction, and no try/catch can absorb the stop and keep
             * running. Neither clears itself — fuel is re-armed by
             * js_context_set_fuel, the flag by js_vm_clear_interrupt.
             *
             * The count is of a slice of the budget (JsVm.slice), so 0 is most often a
             * slice's end: the loop is left with nothing done and advance_fiber enters it
             * again at this instruction, on the next slice. Nothing is called for that here:
             * what this function's cold paths call is the register allocator's business too
             * (RT_THROW_PENDING above). */
            if (--fb->fuel == 0 || vm->interrupt) {
                if (vm->interrupt) {
                    fb->fuel++; /* not our budget that ran out; leave it intact */
                    RT_THROW(JS_MSG_INTERRUPT);
                }
                if (ctx->fuel_rest) { /* more of the turn: advance_fiber gives the next slice */
                    fb->frames[fb->frame_count - 1].ip = ip;
                    return JS_RUN_AGAIN;
                }
                fb->fuel = 1;
                RT_THROW(JS_MSG_BUDGET);
            }
            op_ip = ip;
            JsOp op = (JsOp)code[ip++];
            switch (op) {
            case JS_OP_NOP:
                break;
            case JS_OP_CONST:
                PUSH(K[READ_U16()]);
                break;
            case JS_OP_UNDEFINED: PUSH(js_undefined()); break;
            case JS_OP_NULL: PUSH(js_null()); break;
            case JS_OP_TRUE: PUSH(js_bool(true)); break;
            case JS_OP_FALSE: PUSH(js_bool(false)); break;
            case JS_OP_POP: fb->sp--; break;
            case JS_OP_DUP: {
                JsValue v = PEEK(0);
                PUSH(v);
                break;
            }
            case JS_OP_DUP2: {
                JsValue a = PEEK(1), b = PEEK(0);
                PUSH(a);
                PUSH(b);
                break;
            }
            case JS_OP_SWAP: {
                JsValue a = PEEK(1), b = PEEK(0);
                PEEK(1) = b;
                PEEK(0) = a;
                break;
            }
            case JS_OP_ROT3: {
                JsValue a = PEEK(2), b = PEEK(1), c = PEEK(0);
                PEEK(2) = b;
                PEEK(1) = c;
                PEEK(0) = a;
                break;
            }
            case JS_OP_GET_LOCAL: {
                uint16_t slot = READ_U16();
                JsValue v = S[base + slot];
                if (v.bits == JS_SPECIAL_TDZ) {
                    fiber_throw_tdz(ctx, fb, fn, op_ip);
                    RT_RAISE();
                }
                PUSH(v);
                break;
            }
            case JS_OP_SET_LOCAL:
                S[base + READ_U16()] = PEEK(0);
                break;
            case JS_OP_SET_LOCAL_POP: {
                uint16_t slot = READ_U16();
                S[base + slot] = PEEK(0);
                fb->sp--;
                break;
            }
            case JS_OP_INC_LOCAL: case JS_OP_DEC_LOCAL: {
                uint32_t slot = base + READ_U16();
                JsValue v = S[slot];
                if (js_is_number(v)) {
                    S[slot] = js_number(js_get_number(v) + (op == JS_OP_INC_LOCAL ? 1.0 : -1.0));
                    break;
                }
                if (!update_local_slow(ctx, fb, fn, op_ip, ip, slot, op == JS_OP_DEC_LOCAL))
                    RT_RAISE();
                break;
            }
            case JS_OP_SET_LOCAL_CHECKED: {
                uint16_t slot = READ_U16();
                if (S[base + slot].bits == JS_SPECIAL_TDZ) {
                    fiber_throw_tdz(ctx, fb, fn, op_ip);
                    RT_RAISE();
                }
                S[base + slot] = PEEK(0);
                break;
            }
            case JS_OP_TDZ:
                S[base + READ_U16()].bits = JS_SPECIAL_TDZ;
                break;
            case JS_OP_GET_UPVAL: {
                JsUpvalue *uv = cl->upvals[READ_U16()];
                /* an open upvalue aliases the stack of the fiber that owns
                 * it, which may differ from fb during a nested call */
                JsValue v = uv->open ? uv->fiber->stack[uv->slot] : uv->closed;
                if (v.bits == JS_SPECIAL_TDZ) {
                    fiber_throw_tdz(ctx, fb, fn, op_ip);
                    RT_RAISE();
                }
                PUSH(v);
                break;
            }
            case JS_OP_SET_UPVAL: {
                JsUpvalue *uv = cl->upvals[READ_U16()];
                if (uv->open)
                    uv->fiber->stack[uv->slot] = PEEK(0);
                else
                    uv->closed = PEEK(0);
                break;
            }
            case JS_OP_SET_UPVAL_CHECKED: {
                JsUpvalue *uv = cl->upvals[READ_U16()];
                JsValue *cell = uv->open ? &uv->fiber->stack[uv->slot] : &uv->closed;
                if (cell->bits == JS_SPECIAL_TDZ) {
                    fiber_throw_tdz(ctx, fb, fn, op_ip);
                    RT_RAISE();
                }
                *cell = PEEK(0);
                break;
            }
            case JS_OP_CLOSE_UPVALS:
                upvalues_close_from(fb, base + READ_U16());
                break;
            case JS_OP_GET_THIS:
                PUSH(cl->has_this ? cl->this_val : S[base - 1]);
                break;
            case JS_OP_GET_CALLEE:
                PUSH(S[base - 2]);
                break;
            case JS_OP_GET_GLOBAL:
            case JS_OP_GET_GLOBAL_SOFT: {
                JsString *name = js_value_string(K[READ_U16()]);
                bool found;
                JsValue v = js_map_get(&ctx->globals->props, name, &found);
                if (JS_UNLIKELY(!found || js_is_accessor(v))) {
                    int got = global_inherited_get(ctx, name, &v);
                    if (got < 0)
                        RT_THROW("out of memory");
                    if (!got) {
                        if (op == JS_OP_GET_GLOBAL_SOFT) {
                            PUSH(js_undefined());
                            break;
                        }
                        fiber_throw_name(ctx, fb, "ReferenceError: ", name, " is not defined");
                        RT_RAISE();
                    }
                }
                PUSH(v);
                break;
            }
            case JS_OP_SET_GLOBAL: {
                JsString *name = js_value_string(K[READ_U16()]);
                bool found;
                js_map_get_writable(&ctx->globals->props, name, &found);
                if (!found) {
                    if (global_write_fail(ctx, fb, name, PEEK(0)))
                        break;
                    RT_RAISE();
                }
                if (!js_map_set(vm, &ctx->globals->props, name, PEEK(0)))
                    RT_THROW("out of memory");
                break;
            }
            case JS_OP_GET_LEXICAL:
            case JS_OP_GET_LEXICAL_SOFT: {
                JsString *name = js_value_string(K[READ_U16()]);
                bool found = false;
                JsValue v = js_undefined();
                if (ctx->repl_scope)
                    v = js_map_get(&ctx->repl_scope->props, name, &found);
                if (found) {
                    if (v.bits == JS_SPECIAL_TDZ) {
                        fiber_throw_name(ctx, fb, "ReferenceError: Cannot access '", name, "' before initialization");
                        RT_RAISE();
                    }
                    PUSH(v);
                    break;
                }
                v = js_map_get(&ctx->globals->props, name, &found);
                if (JS_UNLIKELY(!found || js_is_accessor(v))) {
                    int got = global_inherited_get(ctx, name, &v);
                    if (got < 0)
                        RT_THROW("out of memory");
                    if (!got) {
                        if (op == JS_OP_GET_LEXICAL_SOFT) {
                            PUSH(js_undefined());
                            break;
                        }
                        fiber_throw_name(ctx, fb, "ReferenceError: ", name, " is not defined");
                        RT_RAISE();
                    }
                }
                PUSH(v);
                break;
            }
            case JS_OP_SET_LEXICAL: {
                JsString *name = js_value_string(K[READ_U16()]);
                bool found = false;
                if (ctx->repl_scope)
                    js_map_get(&ctx->repl_scope->props, name, &found);
                if (found) {
                    bool is_const = false;
                    if (ctx->repl_const)
                        js_map_get(&ctx->repl_const->props, name, &is_const);
                    if (is_const)
                        RT_THROW("TypeError: Assignment to constant variable.");
                    if (!js_map_set(vm, &ctx->repl_scope->props, name, PEEK(0)))
                        RT_THROW("out of memory");
                    break;
                }
                js_map_get_writable(&ctx->globals->props, name, &found);
                if (!found) {
                    if (global_write_fail(ctx, fb, name, PEEK(0)))
                        break;
                    RT_RAISE();
                }
                if (!js_map_set(vm, &ctx->globals->props, name, PEEK(0)))
                    RT_THROW("out of memory");
                break;
            }
            case JS_OP_DEFINE_LEXICAL: {
                JsString *name = js_value_string(K[READ_U16()]);
                uint8_t is_const = code[ip++];
                if (!ctx->repl_scope) {
                    JsValue s = js_object_new(ctx); /* fiber-rooted; nothing to lose on GC */
                    if (!js_is_object(s))
                        RT_THROW("out of memory");
                    ctx->repl_scope = js_value_object(s);
                }
                if (!js_map_set(vm, &ctx->repl_scope->props, name, PEEK(0)))
                    RT_THROW("out of memory");
                if (is_const) {
                    if (!ctx->repl_const) {
                        JsValue s = js_object_new(ctx);
                        if (!js_is_object(s))
                            RT_THROW("out of memory");
                        ctx->repl_const = js_value_object(s);
                    }
                    if (!js_map_set(vm, &ctx->repl_const->props, name, js_bool(true)))
                        RT_THROW("out of memory");
                } else if (ctx->repl_const) {
                    js_map_delete(&ctx->repl_const->props, name); /* re-decl as non-const */
                }
                break;
            }
            case JS_OP_ADD: {
                JsValue a = PEEK(1), b = PEEK(0);
                if (js_is_number(a) && js_is_number(b)) {
                    fb->sp--;
                    PEEK(0) = js_number(js_get_number(a) + js_get_number(b));
                    break;
                }
                if (!add_slow(ctx, fb, ip))
                    RT_THROW_PENDING();
                break;
            }
            case JS_OP_MOD: case JS_OP_POW:
                if (!mod_pow_op(ctx, fb, ip, op))
                    RT_THROW_PENDING();
                break;
            case JS_OP_SUB: case JS_OP_MUL: case JS_OP_DIV: {
                double a, b;
                if (js_is_number(PEEK(1)) && js_is_number(PEEK(0))) {
                    a = js_get_number(PEEK(1));
                    b = js_get_number(PEEK(0));
                } else {
                    int k = number_operands(ctx, fb, ip, &a, &b);
                    if (k != 1) {
                        if (!k)
                            RT_THROW_PENDING();
                        break; /* done there (BigInt) */
                    }
                }
                double r;
                switch (op) {
                case JS_OP_SUB: r = a - b; break;
                case JS_OP_MUL: r = a * b; break;
                default: r = a / b; break;
                }
                fb->sp--;
                PEEK(0) = js_number(r);
                break;
            }
            case JS_OP_UPDATE: case JS_OP_UPDATE_POST: {
                uint8_t dec = code[ip++];
                JsValue v = PEEK(0);
                if (js_is_number(v)) {
                    JsValue nv = js_number(js_get_number(v) + (dec ? -1.0 : 1.0));
                    if (op == JS_OP_UPDATE_POST)
                        PUSH(nv);
                    else
                        PEEK(0) = nv;
                    break;
                }
                if (!update_slow(ctx, fb, ip, op == JS_OP_UPDATE_POST, dec))
                    RT_THROW_PENDING();
                break;
            }
            case JS_OP_NEG: case JS_OP_POS: case JS_OP_BITNOT: {
                double d;
                if (js_is_number(PEEK(0))) {
                    d = js_get_number(PEEK(0));
                } else {
                    int k = number_operand(ctx, fb, ip, &d);
                    if (k != 1) {
                        if (!k)
                            RT_THROW_PENDING();
                        break; /* done there (BigInt) */
                    }
                }
                PEEK(0) = js_number(op == JS_OP_NEG ? -d : op == JS_OP_POS ? d : ~js_to_int32(d));
                break;
            }
            case JS_OP_NOT:
                PEEK(0) = js_bool(!js_to_boolean(PEEK(0)));
                break;
            case JS_OP_BITAND: case JS_OP_BITOR: case JS_OP_BITXOR:
            case JS_OP_SHL: case JS_OP_SHR: case JS_OP_USHR: {
                double da, db;
                if (js_is_number(PEEK(1)) && js_is_number(PEEK(0))) {
                    da = js_get_number(PEEK(1));
                    db = js_get_number(PEEK(0));
                } else {
                    int k = number_operands(ctx, fb, ip, &da, &db);
                    if (k != 1) {
                        if (!k)
                            RT_THROW_PENDING();
                        break; /* done there (BigInt) */
                    }
                }
                fb->sp--;
                double r;
                switch (op) {
                case JS_OP_BITAND: r = js_to_int32(da) & js_to_int32(db); break;
                case JS_OP_BITOR: r = js_to_int32(da) | js_to_int32(db); break;
                case JS_OP_BITXOR: r = js_to_int32(da) ^ js_to_int32(db); break;
                case JS_OP_SHL:
                    r = (double)(int32_t)((uint32_t)js_to_int32(da) << (js_to_uint32(db) & 31));
                    break;
                case JS_OP_SHR: r = js_to_int32(da) >> (js_to_uint32(db) & 31); break;
                default: r = js_to_uint32(da) >> (js_to_uint32(db) & 31); break;
                }
                PEEK(0) = js_number(r);
                break;
            }
            case JS_OP_EQ: case JS_OP_NEQ: {
                int eq;
                if (js_is_number(PEEK(1)) && js_is_number(PEEK(0))) {
                    eq = js_get_number(PEEK(1)) == js_get_number(PEEK(0));
                } else if ((eq = eq_slow(ctx, fb, ip)) < 0) {
                    RT_THROW_PENDING();
                }
                fb->sp--;
                PEEK(0) = js_bool(op == JS_OP_EQ ? eq : !eq);
                break;
            }
            case JS_OP_STRICT_EQ: case JS_OP_STRICT_NEQ: {
                bool eq = js_strict_equals(PEEK(1), PEEK(0));
                fb->sp--;
                PEEK(0) = js_bool(op == JS_OP_STRICT_EQ ? eq : !eq);
                break;
            }
            case JS_OP_LT: case JS_OP_GT: case JS_OP_LE: case JS_OP_GE: {
                int c;
                if (js_is_number(PEEK(1)) && js_is_number(PEEK(0))) {
                    double x = js_get_number(PEEK(1)), y = js_get_number(PEEK(0));
                    c = x != x || y != y ? 2 : x < y ? -1 : x == y ? 0 : 1;
                } else if ((c = compare_slow(ctx, fb, ip)) == 3) {
                    RT_THROW_PENDING();
                }
                fb->sp--;
                bool r;
                switch (op) {
                case JS_OP_LT: r = c == -1; break;
                case JS_OP_GT: r = c == 1; break;
                case JS_OP_LE: r = c == -1 || c == 0; break;
                default: r = c == 1 || c == 0; break;
                }
                PEEK(0) = js_bool(c == 2 ? false : r);
                break;
            }
            case JS_OP_IN: {
                bool has;
                JsPropStatus st = has_property(ctx, PEEK(0), PEEK(1), &has);
                if (st == JS_PROP_TYPE_ERROR) {
                    fiber_throw_value(fb, js_error_fmt(ctx, "TypeError: Cannot use 'in' operator to search for '%v' in %v",
                                                       PEEK(1), PEEK(0)));
                    RT_RAISE();
                }
                if (st == JS_PROP_OOM)
                    RT_THROW("out of memory");
                fb->sp--;
                PEEK(0) = js_bool(has);
                break;
            }
            case JS_OP_INSTANCEOF: {
                JsValue ierr;
                int is = instance_of(ctx, PEEK(1), PEEK(0), &ierr);
                if (is < 0) {
                    fiber_throw_value(fb, ierr);
                    RT_RAISE();
                }
                fb->sp--;
                PEEK(0) = js_bool(is == 1);
                break;
            }
            case JS_OP_TYPEOF: {
                JsValue v = PEEK(0);
                int t;
                if (js_is_number(v)) t = JS_TYPEOF_NUMBER;
                else if (js_is_string(v)) t = JS_TYPEOF_STRING;
                else if (js_is_bool(v)) t = JS_TYPEOF_BOOLEAN;
                else if (js_is_undefined(v)) t = JS_TYPEOF_UNDEFINED;
                else if (js_is_function(v)) t = JS_TYPEOF_FUNCTION;
                else if (js_is_bigint(v)) t = JS_TYPEOF_BIGINT;
                else t = JS_TYPEOF_OBJECT;
                PEEK(0) = js_value_from_cell(&ctx->typeof_strs[t]->gc); /* made with the context */
                break;
            }
            case JS_OP_TO_STRING: {
                fr->ip = ip; /* a template's ${x}: its toString may run, and read the frame */
                JsString *s = js_op_to_string(ctx, PEEK(0));
                if (!s)
                    RT_THROW("out of memory");
                PEEK(0) = js_value_from_cell(&s->gc);
                break;
            }
            case JS_OP_JUMP:
                ip = READ_U32();
                break;
            case JS_OP_JUMP_IF_FALSE: {
                uint32_t t = READ_U32();
                if (!js_to_boolean(POPV()))
                    ip = t;
                break;
            }
            case JS_OP_JUMP_IF_TRUE: {
                uint32_t t = READ_U32();
                if (js_to_boolean(POPV()))
                    ip = t;
                break;
            }
            case JS_OP_JF_PEEK: {
                uint32_t t = READ_U32();
                if (!js_to_boolean(PEEK(0)))
                    ip = t;
                break;
            }
            case JS_OP_JT_PEEK: {
                uint32_t t = READ_U32();
                if (js_to_boolean(PEEK(0)))
                    ip = t;
                break;
            }
            case JS_OP_JNN_PEEK: {
                uint32_t t = READ_U32();
                if (!is_nullish(PEEK(0)))
                    ip = t;
                break;
            }
            case JS_OP_OPT_CHAIN: {
                uint32_t t = READ_U32();
                if (is_nullish(PEEK(0))) {
                    PEEK(0) = js_undefined();
                    ip = t;
                }
                break;
            }
            case JS_OP_OPT_CALL_CHECK: {
                uint32_t t = READ_U32();
                if (is_nullish(PEEK(1))) { /* callee under this: undefined is the call's result */
                    fb->sp--;
                    PEEK(0) = js_undefined();
                    ip = t;
                }
                break;
            }
            case JS_OP_CASE: {
                uint32_t t = READ_U32();
                JsValue test = POPV();
                if (js_strict_equals(test, PEEK(0))) {
                    fb->sp--;
                    ip = t;
                }
                break;
            }
            case JS_OP_NEW_OBJECT: {
                JsValue no = js_object_new(ctx);
                if (!js_is_object(no))
                    RT_THROW("out of memory");
                PUSH(no);
                break;
            }
            case JS_OP_NEW_REGEXP: {
                uint16_t csrc = READ_U16();
                uint16_t cflags = READ_U16();
#ifdef LAMASSU_HAS_REGEX
                /* pattern/flag atoms stay alive as consts of the running fn */
                JsString *src = js_value_string(K[csrc]);
                JsString *flg = js_value_string(K[cflags]);
                fr->ip = ip; /* GC-safe point: construction allocates */
                const char *em = NULL;
                JsValue re = js_regexp_new(ctx, src->units, src->length,
                                           flg->units, flg->length, &em);
                if (!js_is_object(re)) {
                    fiber_throw_value(fb, js_regexp_error(ctx, em ? em : "out of memory", src->units, src->length,
                                                          flg->units, flg->length));
                    RT_RAISE();
                }
                PUSH(re);
#else
                (void)csrc;
                (void)cflags;
                RT_THROW("SyntaxError: regex support is not compiled into this build");
#endif
                break;
            }
            case JS_OP_NEW_ARRAY: {
                uint16_t count = READ_U16();
                JsObject *a = js_array_new_cell(ctx, count);
                if (!a)
                    RT_THROW("out of memory");
                for (uint16_t i = 0; i < count; i++)
                    a->elems[i] = S[fb->sp - count + i];
                a->elem_count = count;
                fb->sp -= count;
                PUSH(js_value_from_cell(&a->gc));
                break;
            }
            case JS_OP_ARRAY_APPEND: {
                /* PEEK(1) is the array under construction. The compiler always
                 * emits this after NEW_ARRAY, but validated-yet-hostile
                 * bytecode (a depth-preserving swap of NEW_ARRAY for another
                 * +1 op) could put a non-array here; guard the cast so loaded
                 * bytecode can never turn a bad type into a wild pointer. */
                if (!is_array(PEEK(1)))
                    RT_THROW("internal error: array builder on non-array");
                JsObject *a = js_value_object(PEEK(1));
                if (!js_array_append_safe(vm, a, PEEK(0)))
                    RT_THROW("out of memory");
                fb->sp--;
                break;
            }
            case JS_OP_ARRAY_SPREAD:
            case JS_OP_ARGS_SPREAD: {
                JsValue src = PEEK(0);
                if (!is_array(PEEK(1)))
                    RT_THROW("internal error: array builder on non-array");
                JsObject *a = js_value_object(PEEK(1));
                if (is_plain_array(ctx, src)) {
                    JsObject *s = js_value_object(src);
                    for (uint32_t i = 0; i < s->elem_count; i++) {
                        if (!js_array_append_safe(vm, a, s->elems[i]))
                            RT_THROW("out of memory");
                    }
                } else if (is_plain_string(ctx, src)) {
                    JsString *s = js_value_string(src);
                    for (uint32_t i = 0; i < s->length;) {
                        uint32_t n = 1;
                        if (s->units[i] >= 0xD800 && s->units[i] <= 0xDBFF &&
                            i + 1 < s->length && s->units[i + 1] >= 0xDC00 &&
                            s->units[i + 1] <= 0xDFFF)
                            n = 2;
                        JsString *c = js_string_cell_new(vm, s->units + i, n);
                        if (!c || !js_array_append_safe(vm, a, js_value_from_cell(&c->gc)))
                            RT_THROW("out of memory");
                        i += n;
                    }
                } else {
                    fr->ip = ip; /* GC-safe point before allocating */
                    /* a call's stack is [callee this args src] (compile_args) */
                    bool call = op == JS_OP_ARGS_SPREAD;
                    if (!spread_slow(ctx, fb, fn, op_ip, a, src, call, call ? PEEK(3) : js_undefined()))
                        RT_RAISE();
                }
                fb->sp--;
                break;
            }
            case JS_OP_OBJ_SPREAD: {
                if (!js_is_object(PEEK(1)))
                    RT_THROW("internal error: object builder on non-object");
                JsObject *dst = js_value_object(PEEK(1));
                JsString *uninit;
                if (!js_spread_into_object(ctx, dst, PEEK(0), &uninit)) {
                    if (!uninit)
                        RT_THROW("out of memory");
                    fiber_throw_value(fb, js_error_fmt(ctx, "ReferenceError: %S is not defined", uninit));
                    RT_RAISE();
                }
                fb->sp--;
                break;
            }
            case JS_OP_SET_PROTO: {
                if (!js_is_object(PEEK(1)))
                    RT_THROW("internal error: object builder on non-object");
                /* the literal's object is new: nothing can keep it from taking a prototype, or
                 * be below it (js_set_proto refuses both all the same, for bytecode that lies) */
                if (is_object_type(PEEK(0)) || js_is_null(PEEK(0)))
                    (void)js_set_proto(ctx, PEEK(1), PEEK(0));
                fb->sp--;
                break;
            }
            case JS_OP_DEFINE_PROP: {
                const char *msg;
                JsPropStatus st = define_literal_prop(ctx, PEEK(2), PEEK(1), PEEK(0), &msg);
                if (st == JS_PROP_OOM)
                    RT_THROW("out of memory");
                if (st == JS_PROP_TYPE_ERROR) {
                    fiber_throw_value(fb, set_error(ctx, msg, PEEK(2), PEEK(1)));
                    RT_RAISE();
                }
                fb->sp -= 2;
                break;
            }
            case JS_OP_GET_PROP: {
                JsValue out;
                JsPropStatus st = get_property(ctx, PEEK(1), PEEK(0), &out);
                if (st == JS_PROP_OOM)
                    RT_THROW("out of memory");
                if (JS_UNLIKELY(js_is_marker(out)) && !marker_read(ctx, fb, PEEK(1), PEEK(0), &out))
                    RT_RAISE();
                if (st == JS_PROP_TYPE_ERROR) {
                    fiber_throw_read(ctx, fb, fn, op_ip, PEEK(1), PEEK(0));
                    RT_RAISE();
                }
                fb->sp--;
                PEEK(0) = out;
                break;
            }
            case JS_OP_GET_PROP_ATOM: {
                JsValue key = K[READ_U16()];
                JsValue out;
                JsPropStatus st = get_property(ctx, PEEK(0), key, &out);
                if (st == JS_PROP_OOM)
                    RT_THROW("out of memory");
                if (JS_UNLIKELY(js_is_marker(out)) && !marker_read(ctx, fb, PEEK(0), key, &out))
                    RT_RAISE();
                if (st == JS_PROP_TYPE_ERROR) {
                    fiber_throw_read(ctx, fb, fn, op_ip, PEEK(0), key);
                    RT_RAISE();
                }
                PEEK(0) = out;
                break;
            }
            case JS_OP_SET_PROP: {
                const char *msg;
                JsPropStatus st = set_property(ctx, PEEK(2), PEEK(1), PEEK(0), &msg);
                if (st == JS_PROP_OOM)
                    RT_THROW("out of memory");
                if (st == JS_PROP_TYPE_ERROR) {
                    fiber_throw_value(fb, set_error(ctx, msg, PEEK(2), PEEK(1)));
                    RT_RAISE();
                }
                JsValue v = PEEK(0);
                fb->sp -= 2;
                PEEK(0) = v;
                break;
            }
            case JS_OP_SET_PROP_ATOM: {
                JsValue key = K[READ_U16()];
                const char *msg;
                JsPropStatus st = set_property(ctx, PEEK(1), key, PEEK(0), &msg);
                if (st == JS_PROP_OOM)
                    RT_THROW("out of memory");
                if (st == JS_PROP_TYPE_ERROR) {
                    fiber_throw_value(fb, set_error(ctx, msg, PEEK(1), key));
                    RT_RAISE();
                }
                JsValue v = PEEK(0);
                fb->sp--;
                PEEK(0) = v;
                break;
            }
            case JS_OP_DELETE_PROP: {
                JsValue key = PEEK(0), b = PEEK(1);
                if (js_is_object(b)) {
                    /* false: refused (sealed/frozen) or OOM, its error pending */
                    if (!delete_object_prop(ctx, js_value_object(b), b, key))
                        RT_THROW("out of memory");
                } else if (js_has_cell_props(b)) {
                    JsValue derr;
                    int dst = delete_function_prop(ctx, b, key, &derr);
                    if (dst == 1) {
                        fiber_throw_value(fb, derr);
                        RT_RAISE();
                    }
                    if (dst == 2)
                        RT_THROW("out of memory");
                } else if (is_nullish(b)) {
                    RT_THROW("TypeError: Cannot convert undefined or null to object");
                }
                fb->sp -= 2;
                PUSH(js_bool(true));
                break;
            }
            case JS_OP_ITER_NEW: {
                JsValue it = PEEK(0);
                if (!is_plain_string(ctx, it) && !is_plain_array(ctx, it)) {
                    fr->ip = ip; /* GC-safe point before allocating an iterator */
                    if (!iter_open_slow(ctx, fb, fn, op_ip, &PEEK(0)))
                        RT_RAISE();
                }
                PUSH(js_number(0));
                break;
            }
            case JS_OP_ITER_NEXT: {
                uint32_t done_target = READ_U32();
                JsValue it = PEEK(1);
                /* PEEK(0) is the iterator index the compiler always keeps a
                 * small non-negative integer; guard the cast against
                 * hostile bytecode the same way as ARRAY_APPEND above. */
                uint32_t i;
                if (!value_to_index(PEEK(0), &i))
                    RT_THROW("internal error: bad iterator index operand");
                if (js_is_string(it)) {
                    JsString *s = js_value_string(it);
                    if (i >= s->length) {
                        fb->sp -= 2;
                        ip = done_target;
                        break;
                    }
                    uint32_t n = 1;
                    if (s->units[i] >= 0xD800 && s->units[i] <= 0xDBFF &&
                        i + 1 < s->length && s->units[i + 1] >= 0xDC00 &&
                        s->units[i + 1] <= 0xDFFF)
                        n = 2;
                    JsString *c = js_string_cell_new(vm, s->units + i, n);
                    if (!c)
                        RT_THROW("out of memory");
                    PEEK(0) = js_number((double)(i + n));
                    PUSH(js_value_from_cell(&c->gc));
                } else if (is_array(it)) {
                    JsObject *a = js_value_object(it);
                    if (i >= a->elem_count) {
                        fb->sp -= 2;
                        ip = done_target;
                        break;
                    }
                    PEEK(0) = js_number((double)(i + 1));
                    PUSH(a->elems[i]);
                } else {
                    /* an iterator object (ITER_NEW made one of a Map or a Set) */
                    fr->ip = ip;
                    JsValue v;
                    int rc = iter_next_slow(ctx, fb, &PEEK(1), &PEEK(0), &v);
                    if (rc < 0)
                        RT_RAISE();
                    if (rc == 0) {
                        fb->sp -= 2;
                        ip = done_target;
                        break;
                    }
                    PUSH(v);
                }
                break;
            }
            case JS_OP_ITER_STEP: {
                /* destructuring's next element: undefined once done, and done stays done */
                fr->ip = ip;
                if (!iter_step(ctx, fb))
                    RT_RAISE();
                break;
            }
            case JS_OP_ITER_REST: {
                fr->ip = ip;
                if (!iter_rest(ctx, fb))
                    RT_RAISE();
                break;
            }
            case JS_OP_ITER_CLOSE:
            case JS_OP_ITER_CLOSE_THROW:
            case JS_OP_ITER_CLOSE_KEEP: {
                fr->ip = ip;
                if (!iter_close_op(ctx, fb, op))
                    RT_RAISE();
                break;
            }
            case JS_OP_CLOSURE: {
                uint16_t cidx = READ_U16();
                uint8_t flags = code[ip++];
                JsFunctionCell *proto = js_value_function(K[cidx]);
                fr->ip = ip; /* GC-safe point before allocations */
                JsClosure *ncl = closure_new(vm, proto); /* upvals[] are NULL */
                if (!ncl)
                    RT_THROW("out of memory");
                /* Root ncl on the operand stack before capturing upvalues:
                 * upvalue_capture is a GC safe point, and ncl is otherwise
                 * unreachable. (Its NULL upvals are skipped by the tracer.) */
                PUSH(js_value_from_cell(&ncl->gc));
                if (flags & 1) { /* arrow: capture lexical this */
                    ncl->has_this = true;
                    ncl->this_val = cl->has_this ? cl->this_val : S[base - 1];
                }
                for (uint16_t i = 0; i < proto->n_upvals; i++) {
                    if (proto->upvals[i].from_local) {
                        JsUpvalue *uv = upvalue_capture(vm, fb, base + proto->upvals[i].idx);
                        if (!uv)
                            RT_THROW("out of memory");
                        ncl->upvals[i] = uv;
                    } else {
                        ncl->upvals[i] = cl->upvals[proto->upvals[i].idx];
                    }
                }
                break;
            }
            case JS_OP_CALL:
            case JS_OP_CALL_VARARGS: {
                uint32_t argc;
                if (op == JS_OP_CALL) {
                    argc = code[ip++];
                } else {
                    JsValue arrv = PEEK(0);
                    /* the args array is compiler-built; guard for hostile
                     * bytecode that reaches CALL_VARARGS without one */
                    if (!is_array(arrv))
                        RT_THROW("internal error: varargs call on non-array");
                    JsObject *arr = js_value_object(arrv);
                    argc = arr->elem_count;
                    if (argc > JS_MAX_CALL_ARGS)
                        RT_THROW("RangeError: too many function arguments");
                    fb->sp--; /* drop the array */
                    if (!stack_ensure(vm, fb, fb->sp + argc + 8))
                        RT_THROW("out of memory");
                    for (uint32_t i = 0; i < argc; i++)
                        S[fb->sp++] = arr->elems[i];
                }
                uint32_t nb = fb->sp - argc; /* new base: callee=nb-2, this=nb-1 */
                JsValue callee = S[nb - 2];
                if (js_is_function(callee)) {
                    JsGcCell *cc = js_value_cell(callee);
                    if (cc->kind == JS_KIND_NATIVE) {
                        JsNative *nf = (JsNative *)cc;
                        fr->ip = ip;
                        JsValue res;
                        bool ok = call_native(ctx, fb, nf, S[nb - 1], &S[nb], (int)argc, false, &res);
                        fb->sp = nb - 2;
                        if (!ok) {
                            fb->error = res;
                            fb->failed = true;
                            RT_RAISE();
                        }
                        PUSH(res);
                        break;
                    }
                    if (cc->kind == JS_KIND_CLOSURE) {
                        JsClosure *callee_cl = (JsClosure *)cc;
                        fr->ip = ip;
                        if (callee_cl->fn->fn_flags & JS_FN_ASYNC) {
                            /* async call: its own fiber and promise, run here in this loop
                             * until it awaits, returns or throws (async_inline_leave), and
                             * this frame then goes on with the promise */
                            const char *err;
                            JsFiber *child = async_inline_start(ctx, fb, callee_cl, S[nb - 1], &S[nb],
                                                                argc, &err);
                            if (!child)
                                RT_THROW(err);
                            fb->sp = nb - 2; /* the child has its arguments */
                            fb = child;
                            goto run;
                        }
                        int rc = frame_setup(ctx, fb, callee_cl, nb, argc, false);
                        if (rc == -1)
                            RT_THROW("out of memory");
                        if (rc == -2)
                            RT_THROW("RangeError: Maximum call stack size exceeded");
                        goto run;
                    }
                }
                fiber_throw_callee(ctx, fb, fn, op_ip, callee, " is not a function");
                RT_RAISE();
            }
            case JS_OP_NEW:
            case JS_OP_NEW_VARARGS: {
                uint32_t argc;
                if (op == JS_OP_NEW) {
                    argc = code[ip++];
                } else {
                    JsValue arrv = PEEK(0);
                    if (!is_array(arrv))
                        RT_THROW("internal error: varargs new on non-array");
                    JsObject *arr = js_value_object(arrv);
                    argc = arr->elem_count;
                    if (argc > JS_MAX_CALL_ARGS)
                        RT_THROW("RangeError: too many function arguments");
                    fb->sp--; /* drop the array */
                    if (!stack_ensure(vm, fb, fb->sp + argc + 8))
                        RT_THROW("out of memory");
                    for (uint32_t i = 0; i < argc; i++)
                        S[fb->sp++] = arr->elems[i];
                }
                uint32_t nb = fb->sp - argc; /* callee=nb-2, this(placeholder)=nb-1 */
                JsValue callee = S[nb - 2];
                /* `new` on a function from bind() constructs its target with the preset arguments
                 * first; the bound this is ignored, as the language specifies. Bound twice: unwrap
                 * again (each layer's presets go in front of the next one's). */
                while (js_is_function(callee) && js_value_cell(callee)->kind == JS_KIND_NATIVE &&
                       ((JsNative *)js_value_cell(callee))->is_bound &&
                       ((JsNative *)js_value_cell(callee))->bound_fn == js_bind_call) {
                    JsObject *b = js_value_object(((JsNative *)js_value_cell(callee))->bound);
                    uint32_t extra = b->elem_count - 2;
                    if (argc + extra > JS_MAX_CALL_ARGS)
                        RT_THROW("RangeError: too many function arguments");
                    if (!stack_ensure(vm, fb, fb->sp + extra + 8))
                        RT_THROW("out of memory");
                    for (uint32_t i = argc; i-- > 0;)
                        S[nb + extra + i] = S[nb + i];
                    for (uint32_t i = 0; i < extra; i++)
                        S[nb + i] = b->elems[2 + i];
                    fb->sp += extra;
                    argc += extra;
                    callee = b->elems[0];
                    S[nb - 2] = callee;
                }
                if (!js_is_function(callee))
                    { fiber_throw_callee(ctx, fb, fn, op_ip, callee, " is not a constructor"); RT_RAISE(); }
                JsGcCell *cc = js_value_cell(callee);
                if (cc->kind == JS_KIND_NATIVE) {
                    if (((JsNative *)cc)->ctor == JS_CTOR_NONE)
                        { fiber_throw_callee(ctx, fb, fn, op_ip, callee, " is not a constructor"); RT_RAISE(); }
                    fr->ip = ip;
                    JsValue res;
                    /* A builtin makes its own object: called straight from here. (Routing it
                     * through construct_native too cost 15-20% on every benchmark, the loop's
                     * register allocation being sensitive to its call sites.) */
                    bool ok = ((JsNative *)cc)->ctor == JS_CTOR_ORDINARY
                        ? construct_native(ctx, fb, (JsNative *)cc, nb, argc, &res)
                        : call_native(ctx, fb, (JsNative *)cc, S[nb - 1], &S[nb], (int)argc, true, &res);
                    fb->sp = nb - 2;
                    if (!ok) {
                        fb->error = res;
                        fb->failed = true;
                        RT_RAISE();
                    }
                    PUSH(res);
                    break;
                }
                if (cc->kind != JS_KIND_CLOSURE)
                    { fiber_throw_callee(ctx, fb, fn, op_ip, callee, " is not a constructor"); RT_RAISE(); }
                JsClosure *ctor = (JsClosure *)cc;
                if (ctor->fn->fn_flags & (JS_FN_ARROW | JS_FN_ASYNC | JS_FN_METHOD))
                    { fiber_throw_callee(ctx, fb, fn, op_ip, callee, " is not a constructor"); RT_RAISE(); }
                fr->ip = ip; /* GC-safe point before allocations below */
                JsValue instv = construct_this(ctx, cc);
                if (!js_is_object(instv))
                    RT_THROW("out of memory");
                S[nb - 1] = instv; /* this */
                int rc = frame_setup(ctx, fb, ctor, nb, argc, true);
                if (rc == -1)
                    RT_THROW("out of memory");
                if (rc == -2)
                    RT_THROW("RangeError: Maximum call stack size exceeded");
                goto run;
            }
            case JS_OP_TRY_PUSH: {
                uint32_t target = READ_U32();
                if (fb->try_count == fb->try_cap) {
                    uint32_t ncap = fb->try_cap ? fb->try_cap * 2 : 8;
                    /* a GC safe point, as any instruction that makes a cell */
                    JsTryEntry *nt = js_realloc_safe(vm, fb->trys,
                                                    (size_t)fb->try_cap * sizeof(JsTryEntry),
                                                    (size_t)ncap * sizeof(JsTryEntry));
                    if (!nt)
                        RT_THROW("out of memory");
                    fb->trys = nt;
                    fb->try_cap = ncap;
                }
                fb->trys[fb->try_count].frame_count = fb->frame_count;
                fb->trys[fb->try_count].sp = fb->sp;
                fb->trys[fb->try_count].target = target;
                fb->try_count++;
                break;
            }
            case JS_OP_TRY_POP:
                /* The verifier proves try-stack balance, so this can only fire
                 * on a bug in it — but the cost of being wrong is an unsigned
                 * underflow that turns fb->trys[] into a wild pointer whose
                 * contents become `sp` and `ip`, so it is checked anyway. */
                if (fb->try_count == 0)
                    RT_THROW("internal error: try stack underflow");
                fb->try_count--;
                break;
            case JS_OP_GOSUB: {
                uint32_t target = READ_U32();
                if (!stack_ensure(vm, fb, fb->sp + 2))
                    RT_THROW("out of memory");
                PUSH(js_number((double)ip)); /* return address */
                ip = target;
                break;
            }
            case JS_OP_RET_SUB: {
                /* The popped value is the return address a matching GOSUB
                 * pushed. The loader's structural verifier proves stack
                 * *shape* around GOSUB/RET_SUB's subroutine polymorphism,
                 * not that this runtime value is actually a legitimate
                 * previously-pushed ip — so both the cast and the jump
                 * target need guarding, unlike GOSUB's own target (a static
                 * bytecode field, already validated at load time).
                 *
                 * "On an instruction boundary" is not enough. It admits a jump
                 * to any instruction at any operand depth — including code the
                 * verifier's fixpoint never reached, which was therefore never
                 * depth-checked and never counted towards max_stack. Landing
                 * high also leaves stale JsValues below the new top: slots the
                 * GC stopped tracing at the old sp, so they may name cells it
                 * has already freed. Both are avoided by demanding the pair the
                 * verifier actually proved — a GOSUB resume point, reached at
                 * one of the depths recorded for it. */
                uint32_t ret;
                if (!value_to_index(POPV(), &ret) || ret >= fn->code_len)
                    RT_THROW("internal error: bad subroutine return address");
                if (fn->insn_boundary) {
                    if (!(fn->insn_boundary[ret] & JSBC_B_GOSUB_RET))
                        RT_THROW("internal error: bad subroutine return address");
                    uint32_t depth = fb->sp - base - fn->n_locals;
                    bool ok_depth = false;
                    for (uint32_t i = 0; i < fn->gosub_ret_count; i++)
                        if (fn->gosub_rets[2 * i] == ret &&
                            fn->gosub_rets[2 * i + 1] == depth) {
                            ok_depth = true;
                            break;
                        }
                    if (!ok_depth)
                        RT_THROW("internal error: bad subroutine return depth");
                }
                ip = ret;
                break;
            }
            case JS_OP_DYNAMIC_IMPORT: {
                /* Kick off (or join) a module load and push its promise —
                 * shaped like a native returning js_promise_new(), NOT like
                 * AWAIT: the current fiber keeps running. */
                fr->ip = ip;
                fb->err_pos = lookup_pos(fn, op_ip);
                JsValue promise = js_module_dynamic_import(ctx, fn->module, PEEK(0));
                if (!js_is_promise(promise))
                    RT_THROW("out of memory");
                fb->stack[fb->sp - 1] = promise; /* replace the specifier */
                break;
            }
            case JS_OP_AWAIT: {
                /* Leave the awaited value on the stack (keeps it rooted);
                 * resume replaces it with the settled value or throws. */
                JsValue awaited = PEEK(0);
                fr->ip = ip; /* resume just after AWAIT */
                fb->err_pos = lookup_pos(fn, op_ip);
                int waiting = js_promise_await_value(ctx, awaited, fb);
                if (waiting > 0) {
                    if (fb->inline_parent) { /* back to the caller, with the promise */
                        fb = async_inline_leave(ctx, fb, 0, js_undefined());
                        goto run;
                    }
                    return JS_RUN_SUSPENDED;
                }
                if (waiting < 0)
                    RT_THROW("out of memory");
                fb->failed = true; /* reading the promise's `constructor` threw: fb->error */
                RT_RAISE();
            }
            case JS_OP_GET_EXPORT: {
                JsString *name = js_value_string(K[READ_U16()]);
                bool found;
                JsValue v = js_map_get(&fn->module->exports->props, name, &found);
                if (v.bits == JS_SPECIAL_TDZ) {
                    fiber_throw_tdz_binding(ctx, fb, fn, op_ip, name);
                    RT_RAISE();
                }
                PUSH(found ? v : js_undefined());
                break;
            }
            case JS_OP_SET_EXPORT:
            case JS_OP_INIT_EXPORT: {
                JsString *name = js_value_string(K[READ_U16()]);
                if (op == JS_OP_SET_EXPORT) {
                    bool found;
                    JsValue old = js_map_get(&fn->module->exports->props, name, &found);
                    if (old.bits == JS_SPECIAL_TDZ) {
                        fiber_throw_tdz_binding(ctx, fb, fn, op_ip, name);
                        RT_RAISE();
                    }
                }
                if (!js_map_set(vm, &fn->module->exports->props, name, PEEK(0)))
                    RT_THROW("out of memory");
                if (fn->module->mirror_count) /* the namespaces that re-export it */
                    js_module_export_written(vm, fn->module, name, PEEK(0));
                break;
            }
            case JS_OP_SET_FUNCTION_NAME: {
                /* the compiler emits this only after an anonymous function definition, so the
                 * value is a fresh closure with no name of its own */
                JsValue f = PEEK(0);
                if (js_is_function(f) && js_value_cell(f)->kind == JS_KIND_CLOSURE) {
                    /* a computed key converts here, once: DEFINE_PROP then finds the string */
                    JsString *nm = js_op_to_string(ctx, PEEK(1));
                    if (!nm)
                        RT_THROW("out of memory");
                    PEEK(1) = js_value_from_cell(&nm->gc);
                    ((JsClosure *)js_value_cell(PEEK(0)))->name = nm;
                }
                break;
            }
            case JS_OP_MODULE_READY:
                /* the loader is instantiating this body: its functions exist, so park until
                 * every module in the graph has reached this point */
                if (fb->stop_at_ready && fb->frame_count == 1) {
                    fb->stop_at_ready = false;
                    fr->ip = ip;
                    return JS_RUN_READY;
                }
                break;
            case JS_OP_GET_IMPORT: {
                JsModuleImport *imp = &fn->module->imports[READ_U16()];
                /* imported_name is legitimately NULL for a side-effect-only or
                 * namespace import, which GET_IMPORT is never emitted against
                 * — but a tampered module buffer can pair the two, and
                 * js_map_get dereferences the key to hash it. The verifier
                 * bounds the import INDEX; the record's shape is checked here. */
                if (!imp->source || !imp->source->exports ||
                    (!imp->imported_name && !imp->requested))
                    RT_THROW("ReferenceError: module binding is not available");
                if (!imp->imported_name) { /* linking found the name to be a module's namespace */
                    PUSH(js_value_from_cell(&imp->source->exports->gc));
                    break;
                }
                bool found;
                JsValue v = js_map_get(&imp->source->exports->props, imp->imported_name,
                                       &found);
                if (v.bits == JS_SPECIAL_TDZ) {
                    /* named as this module imports it, as V8 does (linking bound the import
                     * to the module and name that own the binding) */
                    fiber_throw_tdz_binding(ctx, fb, fn, op_ip,
                                            imp->requested ? imp->requested : imp->imported_name);
                    RT_RAISE();
                }
                PUSH(found ? v : js_undefined());
                break;
            }
            case JS_OP_IMPORT_NS: {
                JsModuleImport *imp = &fn->module->imports[READ_U16()];
                if (!imp->source || !imp->source->exports)
                    RT_THROW("ReferenceError: module namespace is not available");
                PUSH(js_value_from_cell(&imp->source->exports->gc));
                break;
            }
            case JS_OP_THROW_CONST_ASSIGN:
                RT_THROW("TypeError: Assignment to constant variable.");
            case JS_OP_THROW:
                fb->error = POPV();
                fb->failed = true;
                RT_RAISE();
            case JS_OP_RETURN: {
                JsValue ret = POPV();
                /* `new`: a return value that is not an object (functions and promises are)
                 * is discarded in favor of the constructed `this` (still live at base-1). */
                if (fr->is_construct && !is_object_type(ret))
                    ret = S[base - 1];
                upvalues_close_from(fb, base);
                /* drop try entries owned by this frame */
                while (fb->try_count && fb->trys[fb->try_count - 1].frame_count >= fb->frame_count)
                    fb->try_count--;
                fb->frame_count--;
                if (fb->frame_count == 0) {
                    if (fb->inline_parent) { /* resolved, and back to the caller */
                        fb = async_inline_leave(ctx, fb, 1, ret);
                        goto run;
                    }
                    *result = ret;
                    return JS_RUN_DONE;
                }
                S[base - 2] = ret;
                fb->sp = base - 1;
                goto run;
            }
            default:
                RT_THROW("internal error: bad opcode");
            }
        }
    throw_pending: /* RT_THROW_PENDING: only from an opcode without operands */
        fb->error = js_take_error(ctx);
        fb->failed = true;
        fb->err_pos = lookup_pos(fn, ip - 1);
        fb->frames[fb->frame_count - 1].ip = ip;
        goto on_error;
    }

on_error:
    /* A budget a native's work spent (work_spent): whatever the native then reported (most often
     * the out of memory the allocator's refusal made) is the budget's error, as it would have
     * been had the work been an instruction; allocation is allowed again for the unwinding. */
    if (JS_UNLIKELY(ctx->work_spent)) {
        ctx->work_spent = false;
        fb->error = js_error_from_ascii(ctx, JS_MSG_BUDGET);
        fb->fuel = 1;
    }
    /* Before any frame is popped: where the exception was raised, for
     * js_context_error_stack. A resume-with-rejection arrives here with the
     * top frame's ip just past its AWAIT, which reads the same way. */
    record_raise(ctx, fb);
    while (fb->try_count > 0) {
        JsTryEntry t = fb->trys[fb->try_count - 1];
        while (fb->frame_count > t.frame_count) {
            uint32_t b = fb->frames[fb->frame_count - 1].base;
            upvalues_close_from(fb, b);
            while (fb->try_count &&
                   fb->trys[fb->try_count - 1].frame_count >= fb->frame_count)
                fb->try_count--;
            fb->frame_count--;
        }
        /* pop the handler entry itself */
        fb->try_count--;
        if (!stack_ensure(vm, fb, t.sp + 1)) {
            /* cannot even install the handler; propagate */
            continue;
        }
        fb->sp = t.sp;
        S[fb->sp++] = fb->error;
        /* the handler's now, and no longer the fiber's: kept, a caught error lived as long as the
         * fiber or until its next raise, and with it all its frames name (the array a refused
         * push was to, a heap's worth once out of memory) */
        fb->error = js_undefined();
        fb->failed = false;
        fb->frames[fb->frame_count - 1].ip = t.target;
        ctx->raise_fresh = false; /* caught: what the script throws from here on is another raise */
        goto run;
    }
    *result = fb->error;
    ctx->error_pos = fb->err_pos;
    /* The raise the context's trace is of, going on out through a second fiber — the fiber a
     * native re-entered from, or an awaiting fiber resumed with the rejection — extends the
     * trace outward instead of replacing it, so the frames read: where it was thrown, then who
     * was waiting. Any other is a raise of its own, whatever value it has: two throws of the
     * same number are not one error. */
    if (ctx->raise_fresh && ctx->error_trace_count > 0 &&
        js_same_value(ctx->error_trace_value, fb->error)) {
        uint32_t room = JS_TRACE_MAX - ctx->error_trace_count;
        uint32_t add = fb->trace_count < room ? fb->trace_count : room;
        memcpy(ctx->error_trace + ctx->error_trace_count, fb->trace, add * sizeof fb->trace[0]);
        ctx->error_trace_count += add;
    } else {
        ctx->error_trace_count = fb->trace_count;
        memcpy(ctx->error_trace, fb->trace, fb->trace_count * sizeof fb->trace[0]);
    }
    ctx->raise_trace = NULL; /* the trace has changed: the cell made of it is no longer it */
    ctx->error_trace_value = fb->error;
    ctx->raise_fresh = true;
    if (JS_UNLIKELY(ctx->work_spent)) { /* spent by the unwinding's own work, as on_error says */
        ctx->work_spent = false;
        fb->error = js_error_from_ascii(ctx, JS_MSG_BUDGET);
        fb->fuel = 1;
    }
    if (fb->inline_parent) { /* rejected, and back to the caller */
        fb = async_inline_leave(ctx, fb, 2, fb->error);
        goto run;
    }
    return JS_RUN_ERROR;

#undef S
#undef PUSH
#undef POPV
#undef PEEK
#undef READ_U16
#undef READ_U32
#undef RT_THROW
#undef RT_RAISE
}

/* ---- fiber entry ---- */

/* The dispatch loop is called through this, which no optimiser can see through. Each entry has
 * to be a call of its own for a WebAssembly engine to take it as the moment to switch to the
 * loop's optimised code (JsVm.slice); run_fiber has one caller, so the compiler or the wasm
 * linker's optimiser would otherwise inline it there, and the loop that re-enters it would
 * stay inside one call. */
static JsRunStatus (*const volatile run_fiber_entry)(JsContext *, JsFiber *, JsValue *) = run_fiber;

/* The fuel a fiber starts (or restarts) with: the caller's remainder, as spawn_fiber explains. */
static uint64_t fiber_start_fuel(JsContext *ctx) {
    if (ctx->fiber)
        return ctx->fiber->fuel;
    if (!ctx->fuel)
        return UINT64_MAX;
    return ctx->fuel_left ? ctx->fuel_left : 1;
}

/* Puts FB, a synchronous call's fiber that has finished (ST), in the context's pool for the next
 * spawn_fiber, when nothing can still reach it: no upvalue still open on its stack (an error that
 * left frames unwound can), no promise, not async, not the running fiber, not grown far past a
 * call's needs. Emptied first, so the pool holds nothing alive. */
static void fiber_recycle(JsContext *ctx, JsFiber *fb, JsRunStatus st) {
    if ((st != JS_RUN_DONE && st != JS_RUN_ERROR) || fb->open_upvals || fb->result_promise ||
        fb->is_async || fb->inline_parent || ctx->fiber == fb || ctx->fiber_pool_n == JS_FIBER_POOL ||
        fb->stack_cap > 4096 || fb->frame_cap > 256 || fb->try_cap > 64)
        return;
    fb->sp = 0;
    fb->frame_count = 0;
    fb->try_count = 0;
    fb->trace_count = 0;
    fb->caller = NULL;
    fb->error = js_undefined();
    ctx->fiber_pool[ctx->fiber_pool_n++] = fb;
}

/* Allocates a fiber and sets up frame 0 for a call; NULL + *err set on OOM. */
static JsFiber *spawn_fiber(JsContext *ctx, JsClosure *cl, JsValue this_val,
                            const JsValue *args, int argc, bool construct, const char **err) {
    JsVm *vm = ctx->vm;
    *err = NULL;

    /* cl and this are kept until they are on the new fiber's stack: making the fiber is a GC
     * safe point, and so is making its stack. Not when a finished fiber's buffers have the
     * room, which is every call a native makes after its first: nothing is made then. args are
     * the caller's, rooted: its fiber's stack, or what a native keeps. */
    JsGcCell *fc;
    JsFiber *fb;
    JsValue cl_val = js_value_from_cell(&cl->gc);
    uint32_t need = (uint32_t)(2 + argc) + cl->fn->n_locals + cl->fn->max_stack + 8;
    bool keep = vm->gc_stress || !ctx->fiber_pool_n ||
                need > ctx->fiber_pool[ctx->fiber_pool_n - 1]->stack_cap ||
                !ctx->fiber_pool[ctx->fiber_pool_n - 1]->frame_cap;
    if (keep) {
        js_gc_protect(vm, &cl_val);
        js_gc_protect(vm, &this_val);
    }
    if (ctx->fiber_pool_n) { /* a finished one: its buffers kept, everything else as new */
        fb = ctx->fiber_pool[--ctx->fiber_pool_n];
        fc = &fb->gc;
        JsValue *stack = fb->stack;
        JsFrame *frames = fb->frames;
        JsTryEntry *trys = fb->trys;
        uint32_t stack_cap = fb->stack_cap, frame_cap = fb->frame_cap, try_cap = fb->try_cap;
        memset((char *)fb + sizeof(JsGcCell), 0, sizeof *fb - sizeof(JsGcCell));
        fb->stack = stack;
        fb->frames = frames;
        fb->trys = trys;
        fb->stack_cap = stack_cap;
        fb->frame_cap = frame_cap;
        fb->try_cap = try_cap;
    } else {
        fc = js_gc_new_cell(vm, JS_KIND_FIBER, sizeof(JsFiber));
        if (!fc) { /* no pooled fiber: kept */
            js_gc_unprotect(vm, &this_val);
            js_gc_unprotect(vm, &cl_val);
            *err = "out of memory";
            return NULL;
        }
        fb = (JsFiber *)fc;
        memset((char *)fb + sizeof(JsGcCell), 0, sizeof *fb - sizeof(JsGcCell));
    }
    fb->error = js_undefined();

    /*
     * Root the new fiber for the rest of setup. Until the caller installs it as
     * ctx->fiber it is reachable from nothing (one from the pool is no longer in it), and the
     * work below allocates: its stack is made at a safe point (call_ensure), and frame_setup
     * builds the rest-parameter array outright. Collecting here frees the fiber whose
     * stack frame_setup is in the middle of filling in — `async function
     * f(...args) {}` was enough to turn that into a use-after-free.
     */
    JsValue fb_val = js_value_from_cell(fc);
    js_gc_protect(vm, &fb_val);
    JsFiber *result = NULL;
    bool room = call_ensure(vm, fb, need);
    if (keep) {
        js_gc_unprotect(vm, &this_val);
        js_gc_unprotect(vm, &cl_val);
    }
    if (!room) {
        *err = "out of memory";
        goto done;
    }
    fb->stack[0] = cl_val;
    fb->stack[1] = this_val;
    for (int i = 0; i < argc; i++)
        fb->stack[2 + i] = args[i];
    fb->sp = (uint32_t)(2 + argc);
    int rc = frame_setup(ctx, fb, cl, 2, (uint32_t)argc, construct);
    if (rc != 0) {
        *err = rc == -2 ? "RangeError: Maximum call stack size exceeded" : "out of memory";
        goto done;
    }
    /* Fuel is a shared budget, not a per-fiber allowance: a fiber spawned by a
     * native re-entering the interpreter inherits the caller's *remaining*
     * fuel so a script cannot refill the budget by making nested calls.
     *
     * A top-level fiber (no current fiber) draws from ctx->fuel_left rather
     * than ctx->fuel, because every microtask the job queue runs arrives here
     * as a top-level fiber too. Charging those to ctx->fuel would hand each one
     * a full tank, and `function f(){ Promise.resolve().then(f); }` would then
     * run forever under any budget. A remainder of 0 means the turn is spent:
     * start at 1 so the very first instruction throws (0 would underflow into
     * an unlimited budget).
     *
     * Read last: the setup above allocates, and work it counts that comes to be charged there
     * (a stack for a hundred thousand arguments) is charged to the fuel this starts from. Read
     * before, the fiber started with what the caller had had, and handed that back. */
    fb->fuel = fiber_start_fuel(ctx);
    result = fb;
done:
    js_gc_unprotect(vm, &fb_val);
    return result;
}

/* A call into CTX from outside its dispatch loop starts here, before the callee's fiber is made:
 * from here on the work counted is CTX's. Before, it is not: the host's own when no run is going
 * on (compiling, building its objects), which nobody is charged for, or another context's,
 * whose native is calling into this one and which gets its count back at the end. The fiber's
 * setup used to be counted before the change (advance_fiber's, which a fiber resumed by a job
 * still goes by), so a call from the host had it for nothing and a call from another context
 * left it on the caller's budget. */
typedef struct WorkScope {
    JsContext *outer;
    uint64_t debt;
} WorkScope;

static void work_enter(JsContext *ctx, WorkScope *ws) {
    ws->outer = js_running_ctx;
    ws->debt = 0;
    if (ws->outer != ctx) {
        ws->debt = js_work_debt;
        js_work_debt = 0;
        js_running_ctx = ctx;
    }
    js_work(JS_WORK_ENTER);
}

static void work_leave(JsContext *ctx, WorkScope *ws) {
    if (ws->outer == ctx)
        return;
    js_work_settle(); /* what a fiber that never ran left counted */
    js_running_ctx = ws->outer;
    js_work_debt = ws->outer ? ws->debt : 0;
    if (!ws->outer) /* the run is over, as advance_fiber has it */
        ctx->work_spent = false;
}

/* An async call from the interpreter loop: the callee gets a fiber and a promise, and becomes
 * the fiber that loop runs, PARENT's frames and its own counting together toward
 * JS_MAX_FRAMES. Nothing nests on the C stack, so async recursion goes as deep as synchronous
 * recursion, where a call through advance_fiber stopped at JS_MAX_REENTRY. NULL with *ERR
 * (out of memory; V8's RangeError when PARENT's chain is already as deep as that, which is
 * thrown in the caller, as a call that does not fit throws in V8). */
static JS_NOINLINE JsFiber *async_inline_start(JsContext *ctx, JsFiber *parent, JsClosure *cl,
                                               JsValue this_val, const JsValue *args, uint32_t argc,
                                               const char **err) {
    JsVm *vm = ctx->vm;
    if (parent->depth_base + parent->frame_count >= JS_MAX_FRAMES) {
        *err = "RangeError: Maximum call stack size exceeded";
        return NULL;
    }
    JsPromise *p = js_promise_alloc(ctx);
    if (!p) {
        *err = "out of memory";
        return NULL;
    }
    JsValue pv = js_value_from_cell(&p->gc);
    js_gc_protect(vm, &pv);
    /* ctx->fiber is PARENT: the arguments are rooted on its stack, and the child starts with
     * its fuel */
    JsFiber *child = spawn_fiber(ctx, cl, this_val, args, (int)argc, false, err);
    if (child) {
        child->result_promise = js_value_promise(pv);
        child->is_async = true;
        child->depth_base = parent->depth_base + parent->frame_count;
        child->inline_parent = parent;
        child->caller = parent;
        ctx->fiber = child; /* roots it, and PARENT through it */
        ctx->raise_fresh = false;
    }
    js_gc_unprotect(vm, &pv);
    return child;
}

/* The inline async fiber CHILD stops running in its caller's loop: HOW 0 it awaits, 1 it
 * returned V (its promise resolved with it), 2 it threw V (rejected). As advance_fiber and
 * call_async leave it: the caller is the running fiber again, with the fuel left, and goes on
 * with the promise on its stack (where the call's callee was). */
static JS_NOINLINE JsFiber *async_inline_leave(JsContext *ctx, JsFiber *child, int how, JsValue v) {
    JsFiber *parent = child->inline_parent;
    JsPromise *p = child->result_promise;
    js_gc_protect(ctx->vm, &v); /* off every stack now */
    if (how == 1)
        js_promise_resolve_with(ctx, p, v);
    else if (how == 2)
        js_promise_reject(ctx, p, v);
    js_gc_unprotect(ctx->vm, &v);
    child->inline_parent = NULL;
    child->depth_base = 0;
    parent->fuel = child->fuel;
    ctx->fiber = parent;
    parent->stack[parent->sp++] = js_value_from_cell(&p->gc);
    ctx->raise_fresh = false; /* what it threw is in the promise: the caller goes on */
    return parent;
}

/*
 * Runs (or resumes) a fiber to its next yield point. Manages ctx->fiber and
 * settles the fiber's result promise when it finishes.
 */
static JsRunStatus advance_fiber(JsContext *ctx, JsFiber *fb, JsValue *out) {
    JsFiber *saved = ctx->fiber;
    fb->caller = saved;
    ctx->fiber = fb; /* roots fb across any allocation below */
    if (!fb->failed) /* script code runs: a raise before it is over (resumed with a rejection, it
                      * is that rejection's raise going on, when the job says so) */
        ctx->raise_fresh = false;
    JsRunStatus st;
    /* Bound nested interpreter entries so native-mediated recursion (a native
     * calling back into JS) cannot exhaust the C stack — the per-fiber frame
     * limit can't see across the fresh fibers each re-entry spawns. */
    if (ctx->reentry_depth >= JS_MAX_REENTRY) {
        fb->error = js_error_from_ascii(ctx, "RangeError: Maximum call stack size exceeded");
        fb->failed = true;
        *out = fb->error;
        st = JS_RUN_ERROR;
    } else {
        JsContext *outer = js_running_ctx;
        /* The work counted so far is not this context's: the host's own (compiling, building
         * its objects) when no run is going on, which nobody is charged for, or another
         * context's, whose native called into this one and which gets its count back. Left in,
         * it was charged to whichever fiber ran next, so that what a script cost depended on
         * what the thread had done before it. */
        uint64_t outer_debt = outer == ctx ? 0 : js_work_debt;
        if (outer != ctx)
            js_work_debt = 0;
        js_running_ctx = ctx;
        ctx->reentry_depth++;
        /* A top-level fiber arrives with the whole of what the turn has left: it keeps a slice
         * and the context the rest, which the fibers started under it draw on as it does. */
        if (!saved && fb->fuel > ctx->vm->slice) {
            ctx->fuel_rest = fb->fuel - ctx->vm->slice;
            fb->fuel = ctx->vm->slice;
        }
        /* Entered again at each slice's end. The fiber running then may be an async callee that
         * FB's loop took on (async_inline_start): the loop goes on with whichever is running. */
        JsFiber *cur = fb;
        while ((st = run_fiber_entry(ctx, cur, out)) == JS_RUN_AGAIN) {
            /* The running fiber's count reached 0 at an instruction, with more of the turn left
             * (the loop throws the budget's error itself when there is none): it has the next
             * slice, and one more for that instruction, which is counted a second time when the
             * loop is entered again. So the count stays exact. */
            cur = ctx->fiber;
            uint64_t take = ctx->fuel_rest < ctx->vm->slice ? ctx->fuel_rest : ctx->vm->slice;
            ctx->fuel_rest -= take;
            cur->fuel = take + 1;
        }
        ctx->reentry_depth--;
        js_work_settle(); /* this fiber's work, before its fuel goes back */
        if (!saved) {
            fb->fuel += ctx->fuel_rest;
            ctx->fuel_rest = 0;
        }
        js_running_ctx = outer;
        if (outer != ctx) /* under a unit of this context's is dropped with it */
            js_work_debt = outer ? outer_debt : 0;
        if (!outer) /* the run is over: whatever it left spent, the host's allocations are its own */
            ctx->work_spent = false;
    }
    ctx->fiber = saved;
    /* Return the fiber's remaining fuel to its caller so the shared budget
     * keeps decreasing across the whole call tree — or, at top level, back to
     * the context, so the microtasks this run queued inherit what is left
     * instead of restarting from the full budget. */
    if (saved)
        saved->fuel = fb->fuel;
    else if (ctx->fuel)
        ctx->fuel_left = fb->fuel;
    if (fb->result_promise) {
        if (st == JS_RUN_DONE)
            js_promise_resolve_with(ctx, fb->result_promise, *out);
        else if (st == JS_RUN_ERROR)
            js_promise_reject(ctx, fb->result_promise, fb->error);
    }
    return st;
}

static bool call_async(JsContext *ctx, JsClosure *cl, JsValue this_val,
                       const JsValue *args, int argc, JsValue *out) {
    JsVm *vm = ctx->vm;
    JsPromise *p = js_promise_alloc(ctx);
    if (!p)
        return false;
    JsValue pv = js_value_from_cell(&p->gc);
    js_gc_protect(vm, &pv); /* keep the result promise alive across spawn/run */
    const char *err;
    WorkScope ws;
    work_enter(ctx, &ws);
    JsFiber *fb = spawn_fiber(ctx, cl, this_val, args, argc, false, &err);
    if (!fb) {
        work_leave(ctx, &ws);
        js_gc_unprotect(vm, &pv);
        return false;
    }
    fb->result_promise = js_value_promise(pv);
    fb->is_async = true;
    JsValue tmp;
    advance_fiber(ctx, fb, &tmp); /* settles pv if it completes now; else parks */
    work_leave(ctx, &ws);
    ctx->raise_fresh = false; /* what it threw is in the promise: the caller goes on */
    js_gc_unprotect(vm, &pv);
    *out = pv;
    return true;
}

void js_resume_fiber(JsContext *ctx, JsFiber *fb, JsValue value, bool is_throw) {
    if (is_throw) {
        fb->sp--; /* drop the awaited operand left on the stack by AWAIT */
        fb->error = value;
        fb->failed = true;
    } else {
        fb->stack[fb->sp - 1] = value; /* replace operand with the settled value */
    }
    /* On what the turn has left now, as a fiber that starts does: the fuel it parked with is
     * from before the jobs that ran since (and, handed back to the turn when it stops again,
     * undid what they spent), or from another turn and another budget altogether. */
    fb->fuel = fiber_start_fuel(ctx);
    JsValue tmp;
    advance_fiber(ctx, fb, &tmp);
}

/* Synchronous call: cl must not be async. Returns false with *result=error. */
static bool run_closure(JsContext *ctx, JsClosure *cl, JsValue this_val,
                        const JsValue *args, int argc, bool construct, JsValue *result) {
    /* RESULT may be the very slot that roots an argument (`item = f(item)` in a native), so it is
     * not written until the fiber has the arguments: spawning allocates, and a collection there
     * with the slot already cleared freed the argument under the callee. */
    const char *err;
    WorkScope ws;
    work_enter(ctx, &ws);
    JsFiber *fb = spawn_fiber(ctx, cl, this_val, args, argc, construct, &err);
    if (!fb) {
        work_leave(ctx, &ws);
        JsString *s = js_ascii_cell(ctx->vm, err);
        *result = s ? js_value_from_cell(&s->gc) : js_undefined();
        return false;
    }
    *result = js_undefined();
    JsRunStatus st = advance_fiber(ctx, fb, result);
    fiber_recycle(ctx, fb, st);
    work_leave(ctx, &ws);
    return st == JS_RUN_DONE;
}

bool js_interp_run(JsContext *ctx, JsFunctionCell *fn, JsValue *result) {
    JsClosure *cl = closure_new(ctx->vm, fn);
    if (!cl) {
        *result = js_undefined();
        return false;
    }
    return run_closure(ctx, cl, js_undefined(), NULL, 0, false, result);
}

bool js_call(JsContext *ctx, JsValue fn, JsValue this_val, const JsValue *args,
             int argc, JsValue *result) {
    if (!js_is_function(fn)) {
        JsString *s = js_ascii_cell(ctx->vm, "TypeError: value is not a function");
        *result = s ? js_value_from_cell(&s->gc) : js_undefined();
        return false;
    }
    JsGcCell *c = js_value_cell(fn);
    if (c->kind == JS_KIND_NATIVE) {
        JsNative *nf = (JsNative *)c;
        /* a native calling a native, with no instruction between them to pay or to stop: the
         * call is counted, and is not made once the budget is spent */
        if (js_work_over(JS_WORK_CALL - JS_WORK_NATIVE)) { /* call_native counts the rest */
            *result = js_oom_error(ctx);
            return false;
        }
        return call_native(ctx, ctx->fiber, nf, this_val, args, argc, false, result);
    }
    JsClosure *cl;
    if (c->kind == JS_KIND_CLOSURE) {
        cl = (JsClosure *)c;
    } else {
        cl = closure_new(ctx->vm, (JsFunctionCell *)c); /* bare prototype: wrap */
        if (!cl) {
            *result = js_undefined();
            return false;
        }
    }
    /* Calling an async function yields a promise, not a synchronous result. */
    if (cl->fn->fn_flags & JS_FN_ASYNC)
        return call_async(ctx, cl, this_val, args, argc, result);
    return run_closure(ctx, cl, this_val, args, argc, false, result);
}

/* Construct(F, args) for natives: what `new F(...args)` gives. F and ARGS are rooted by the
 * caller. False thrown, *result the error. */
bool js_construct(JsContext *ctx, JsValue fn, const JsValue *args, int argc, JsValue *result) {
    JsVm *vm = ctx->vm;
    JsValue *own = NULL; /* the arguments behind a bound function's presets: copies of values the
                          * bound functions hold, and FN holds those */
    size_t own_n = 0;
    bool ok = false;
    if (argc < 0)
        argc = 0;
    while (js_is_function(fn) && js_value_cell(fn)->kind == JS_KIND_NATIVE &&
           ((JsNative *)js_value_cell(fn))->is_bound &&
           ((JsNative *)js_value_cell(fn))->bound_fn == js_bind_call) {
        JsObject *b = js_value_object(((JsNative *)js_value_cell(fn))->bound);
        uint32_t extra = b->elem_count - 2;
        if (extra) {
            JsValue *na = (uint32_t)argc + extra > JS_MAX_CALL_ARGS ? NULL
                          : js_realloc_safe(vm, NULL, 0, ((size_t)argc + extra) * sizeof(JsValue)); /* a GC safe point */
            if (!na) {
                *result = (uint32_t)argc + extra > JS_MAX_CALL_ARGS
                              ? js_error_from_ascii(ctx, "RangeError: too many function arguments")
                              : js_oom_error(ctx);
                goto done;
            }
            memcpy(na, b->elems + 2, extra * sizeof(JsValue));
            if (argc)
                memcpy(na + extra, args, (size_t)argc * sizeof(JsValue));
            js_realloc_raw(vm, own, own_n * sizeof(JsValue), 0);
            own = na;
            own_n = (size_t)argc + extra;
            args = na;
            argc += (int)extra;
        }
        fn = b->elems[0];
    }
    if (!js_is_constructor(fn)) {
        *result = js_error_fmt(ctx, "TypeError: %v is not a constructor", fn);
        goto done;
    }
    JsGcCell *c = js_value_cell(fn);
    if (c->kind == JS_KIND_NATIVE && ((JsNative *)c)->ctor != JS_CTOR_ORDINARY) {
        /* a builtin makes its own object */
        ok = call_native(ctx, ctx->fiber, (JsNative *)c, js_undefined(), args, argc, true, result);
        goto done;
    }
    JsValue thisv = construct_this(ctx, c);
    if (!js_is_object(thisv)) {
        *result = js_oom_error(ctx);
        goto done;
    }
    js_gc_protect(vm, &thisv);
    if (c->kind == JS_KIND_NATIVE) {
        ok = call_native(ctx, ctx->fiber, (JsNative *)c, thisv, args, argc, true, result);
        if (ok && !is_object_type(*result))
            *result = thisv;
    } else {
        /* the frame is a construct frame: its return gives `this` unless it returns an object */
        ok = run_closure(ctx, (JsClosure *)c, thisv, args, argc, true, result);
    }
    js_gc_unprotect(vm, &thisv);
done:
    js_realloc_raw(vm, own, own_n * sizeof(JsValue), 0);
    return ok;
}

static const char SPECIES_NOT_CTOR[] = "TypeError: object.constructor[Symbol.species] is not a constructor";

/* C[Symbol.species] is C: C is, or inherits from, one of the constructors V8 gives the getter
 * (which answers `this`). Anything else has none. */
static bool has_species(JsContext *ctx, JsValue c) {
    uint32_t depth = 0;
    for (JsValue p = c; is_object_type(p); p = js_get_proto(ctx, p)) {
        for (int i = 0; i < JS_SPECIES__COUNT; i++) {
            if (ctx->species_ctors[i] && js_is_function(p) && js_value_cell(p) == &ctx->species_ctors[i]->gc)
                return true;
        }
        if (js_chain_step(&depth))
            break;
    }
    return false;
}

/*
 * SpeciesConstructor(O, DFLT) (7.3.22) for a builtin constructor DFLT, without Symbol: the
 * [Symbol.species] V8 would read from O.constructor is the getter Array, Map, Set, Promise and
 * RegExp have, which gives its receiver. So the species is O.constructor itself when that is one
 * of the five or inherits from one (a function whose prototype a script set to RegExp), and
 * there is none (the default) for any other object. 0: construct the default. 1: *out is the
 * constructor to use, unrooted. -1: thrown, *out the error. O is rooted by the caller.
 */
int js_species(JsContext *ctx, JsValue o, const JsNative *dflt, JsValue *out) {
    JsString *k = js_ascii_cell(ctx->vm, "constructor");
    JsValue c;
    if (!k)
        return (*out = js_oom_error(ctx)), -1;
    if (!js_get_property(ctx, o, js_value_from_cell(&k->gc), &c))
        return (*out = js_take_error(ctx)), -1;
    if (js_is_undefined(c))
        return 0;
    if (!is_object_type(c))
        return (*out = js_error_from_ascii(ctx, "TypeError: The .constructor property is not an object")), -1;
    if (js_value_cell(c) == &dflt->gc)
        return 0;
    if (!has_species(ctx, c))
        return 0;
    if (!js_is_constructor(c))
        return (*out = js_error_from_ascii(ctx, SPECIES_NOT_CTOR)), -1;
    *out = c;
    return 1;
}

/* ArraySpeciesCreate's choice for the array O (23.1.3.x, steps 3-7), with the same three answers:
 * 0 a plain array. Unlike SpeciesConstructor, a `constructor` that is not an object is not
 * refused for that, but for being no constructor (null and 5 alike). */
int js_array_species(JsContext *ctx, JsValue o, JsValue *out) {
    JsString *k = js_ascii_cell(ctx->vm, "constructor");
    JsValue c;
    if (!k)
        return (*out = js_oom_error(ctx)), -1;
    if (!js_get_property(ctx, o, js_value_from_cell(&k->gc), &c))
        return (*out = js_take_error(ctx)), -1;
    if (js_is_undefined(c))
        return 0;
    if (is_object_type(c)) {
        const JsNative *array = ctx->species_ctors[JS_SPECIES_ARRAY];
        if ((array && js_value_cell(c) == &array->gc) || !has_species(ctx, c))
            return 0; /* Array itself, or its [Symbol.species] is undefined */
    }
    if (!js_is_constructor(c))
        return (*out = js_error_from_ascii(ctx, SPECIES_NOT_CTOR)), -1;
    *out = c;
    return 1;
}

bool js_intact_watch(JsContext *ctx, unsigned id, JsObject *holder, const char *name) {
    JsString *k = js_ascii_cell(ctx->vm, name);
    k = k ? js_intern_cell(ctx->vm, k) : NULL;
    uint32_t pos = k ? js_map_position(&holder->props, k) : JS_MAP_EMPTY;
    if (pos == JS_MAP_EMPTY)
        return false;
    JsIntact *w = &ctx->intact[id];
    w->holder = holder;
    w->value = holder->props.entries[pos].value;
    w->pos = pos;
    w->key = k; /* last: the collector marks a watch once it has its key */
    return true;
}

/* js_intact when the property is not where it was: the map was rebuilt, or the property was
 * deleted (and perhaps made again) */
JS_COLD bool js_intact_moved(JsContext *ctx, unsigned id) {
    JsIntact *w = &ctx->intact[id];
    uint32_t pos = js_map_position(&w->holder->props, w->key);
    if (pos == JS_MAP_EMPTY)
        return false;
    w->pos = pos;
    return w->holder->props.entries[pos].value.bits == w->value.bits;
}

/* ---- public API ---- */

/* js_compile_module / js_compile_module_repl are the FRONTEND's entry points
 * and live in src/frontend/js_compile_api.c — they were only ever here because
 * this file happened to own the public-API banner. Everything below runs
 * already-compiled code and needs no parser. */

JsFiber *js_module_instantiate_body(JsContext *ctx, JsFunctionCell *body, JsValue *error) {
    JsVm *vm = ctx->vm;
    *error = js_undefined();
    JsClosure *cl = closure_new(vm, body);
    JsFiber *fb = NULL;
    const char *err = "out of memory";
    if (cl)
        fb = spawn_fiber(ctx, cl, js_undefined(), NULL, 0, false, &err);
    if (!fb) {
        JsString *s = js_ascii_cell(vm, err);
        *error = s ? js_value_from_cell(&s->gc) : js_undefined();
        return NULL;
    }
    fb->is_async = (body->fn_flags & JS_FN_ASYNC) != 0; /* top-level await */
    fb->stop_at_ready = true;
    JsValue fbv = js_value_from_cell(&fb->gc);
    js_gc_protect(vm, &fbv);
    JsValue out;
    JsRunStatus st = advance_fiber(ctx, fb, &out);
    js_gc_unprotect(vm, &fbv);
    fb->caller = NULL; /* parked: nothing to return to until evaluation resumes it */
    if (st == JS_RUN_READY)
        return fb;
    /* the prologue only makes functions, so this is OOM or the frame limit; a body compiled
     * before JS_OP_MODULE_READY existed cannot load (the bytecode version is checked) */
    *error = st == JS_RUN_ERROR ? fb->error : js_undefined();
    if (st != JS_RUN_ERROR) {
        JsString *s = js_ascii_cell(vm, "internal error: module body ran past instantiation");
        *error = s ? js_value_from_cell(&s->gc) : js_undefined();
    }
    return NULL;
}

JsValue js_module_finish_body(JsContext *ctx, JsFiber *fb) {
    JsVm *vm = ctx->vm;
    JsValue fbv = js_value_from_cell(&fb->gc);
    js_gc_protect(vm, &fbv);
    JsPromise *p = js_promise_alloc(ctx);
    if (!p) {
        js_gc_unprotect(vm, &fbv);
        return js_undefined();
    }
    JsValue pv = js_value_from_cell(&p->gc);
    js_gc_protect(vm, &pv);
    /* the module machinery's own promise, which no script sees: what it is rejected with goes
     * on to the promise of the evaluation, and that one is the host's to hear of */
    p->handled = true;
    /* the time since it parked belongs to whoever runs it now */
    fb->fuel = fiber_start_fuel(ctx);
    JsValue out;
    if (fb->is_async) {
        /* top-level await: the promise may still be pending, the suspended fiber kept alive by
         * its AWAIT reaction */
        fb->result_promise = p;
        advance_fiber(ctx, fb, &out);
    } else {
        /* run to completion and settle */
        JsRunStatus st = advance_fiber(ctx, fb, &out);
        if (st == JS_RUN_DONE)
            js_promise_fulfill(ctx, js_value_promise(pv), out);
        else
            js_promise_reject(ctx, js_value_promise(pv), fb->error);
    }
    JsValue result = pv;
    js_gc_unprotect(vm, &pv);
    js_gc_unprotect(vm, &fbv);
    return result;
}

JsValue js_run_module(JsContext *ctx, JsValue fnv) {
    JsVm *vm = ctx->vm;
    if (!js_is_function(fnv))
        return js_undefined();
    JsFunctionCell *fn = js_value_function(fnv);
    JsClosure *cl = closure_new(vm, fn);
    if (!cl)
        return js_undefined();
    bool is_async = (fn->fn_flags & JS_FN_ASYNC) != 0; /* top-level await */

    if (!is_async) {
        /* Sync module: run to completion, drain microtasks it scheduled
         * (e.g. Promise.resolve().then(...) at top level), and wrap the
         * outcome in an already-settled promise. The promise is made first: a body that ran
         * out of memory may leave the heap full of what its error still holds (the closures
         * its frames name), and the error must still reach the host. */
        JsValue clv = js_value_from_cell(&cl->gc);
        js_gc_protect(vm, &clv);
        JsPromise *p = js_promise_alloc(ctx);
        js_gc_unprotect(vm, &clv);
        if (!p)
            return js_undefined();
        JsValue pv = js_value_from_cell(&p->gc);
        js_gc_protect(vm, &pv);
        JsValue result;
        bool ok = run_closure(ctx, (JsClosure *)js_value_cell(clv), js_undefined(), NULL, 0, false, &result);
        /* where the body threw, kept before the jobs raise anything of their own (a cell, held
         * as a value only to root it) */
        JsTrace *thrown = !ok && ctx->raise_fresh ? js_raise_trace(ctx) : NULL;
        JsValue held = thrown ? js_value_from_cell(&thrown->gc) : js_undefined();
        js_gc_protect(vm, &result); /* the jobs allocate: the completion value must survive them */
        js_gc_protect(vm, &held);
        js_run_jobs(ctx);
        js_gc_unprotect(vm, &held);
        js_gc_unprotect(vm, &result);
        js_gc_unprotect(vm, &pv);
        if (ok) {
            js_promise_fulfill(ctx, p, result);
        } else {
            p->trace = thrown;
            js_promise_reject(ctx, p, result);
        }
        return js_value_from_cell(&p->gc);
    }

    /* TLA module: drive as an async fiber, drain the jobs available now, and
     * return the result promise in whatever state it reached — a promise
     * still pending here is genuinely waiting on the host, which keeps the
     * suspended fiber alive through this promise's AWAIT reaction and
     * settles it on a later js_run_jobs() turn. */
    JsValue clv = js_value_from_cell(&cl->gc);
    js_gc_protect(vm, &clv); /* root cl before the promise allocation GCs */
    JsPromise *p = js_promise_alloc(ctx);
    if (!p) {
        js_gc_unprotect(vm, &clv);
        return js_undefined();
    }
    JsValue pv = js_value_from_cell(&p->gc);
    js_gc_protect(vm, &pv);
    const char *err;
    JsFiber *fb = spawn_fiber(ctx, (JsClosure *)js_value_cell(clv), js_undefined(),
                              NULL, 0, false, &err);
    if (!fb) {
        js_gc_unprotect(vm, &clv);
        JsString *s = js_ascii_cell(vm, err);
        js_promise_reject(ctx, js_value_promise(pv),
                          s ? js_value_from_cell(&s->gc) : js_undefined());
        JsValue out = pv;
        js_gc_unprotect(vm, &pv);
        return out;
    }
    fb->result_promise = js_value_promise(pv);
    fb->is_async = true;
    JsValue tmp;
    advance_fiber(ctx, fb, &tmp);
    js_run_jobs(ctx);
    js_gc_unprotect(vm, &clv);
    JsValue out = pv;
    js_gc_unprotect(vm, &pv);
    return out;
}

JsValue js_to_string(JsContext *ctx, JsValue v) {
    JsString *s = js_op_to_string(ctx, v);
    if (!s)
        ctx->pending_error = js_undefined(); /* the host asked for display: drop what it threw */
    return s ? js_value_from_cell(&s->gc) : js_undefined();
}

/* ---- builtin lengths ---- */

#include "js_builtin_lengths.h"

/* The object a builtin's owner names: a global, a global's static, or a prototype — the method
 * table a primitive's methods come from, or the constructor's real prototype object. */
static bool lengths_owner(JsContext *ctx, const char *owner, JsValue *out) {
    *out = js_value_from_cell(&ctx->globals->gc);
    if (!*owner)
        return true;
    static const struct { const char *name; size_t off; } tables[] = {
        {"String.prototype", offsetof(JsContext, string_methods)},
        {"Number.prototype", offsetof(JsContext, number_methods)},
        {"Boolean.prototype", offsetof(JsContext, boolean_methods)},
        {"Function.prototype", offsetof(JsContext, function_methods)},
        {"Promise.prototype", offsetof(JsContext, promise_methods)},
        {"Object.prototype", offsetof(JsContext, object_proto)},
    };
    for (size_t i = 0; i < sizeof tables / sizeof tables[0]; i++) {
        if (strcmp(owner, tables[i].name) == 0) {
            JsObject *o = *(JsObject **)((char *)ctx + tables[i].off);
            *out = o ? js_value_from_cell(&o->gc) : js_undefined();
            return true;
        }
    }
    const char *dot = strchr(owner, '.');
    size_t n = dot ? (size_t)(dot - owner) : strlen(owner);
    uint16_t u[32];
    if (n > 32)
        return true;
    for (size_t i = 0; i < n; i++)
        u[i] = (uint16_t)owner[i];
    JsValue k = js_atom(ctx->vm, u, n);
    if (!js_is_string(k))
        return false;
    if (get_property(ctx, *out, k, out) == JS_PROP_OOM)
        return false;
    if (dot) {
        JsValue pk = js_atom(ctx->vm, (const uint16_t[]){'p','r','o','t','o','t','y','p','e'}, 9);
        if (!js_is_string(pk) || get_property(ctx, *out, pk, out) == JS_PROP_OOM)
            return false;
    }
    return true;
}

bool js_builtin_lengths_apply(JsContext *ctx) {
    for (size_t i = 0; i < sizeof js_builtin_lengths / sizeof js_builtin_lengths[0]; i++) {
        const JsBuiltinLength *e = &js_builtin_lengths[i];
        JsValue owner;
        if (!lengths_owner(ctx, e->owner, &owner))
            return false;
        if (js_is_undefined(owner))
            continue;
        uint16_t u[32];
        size_t n = strlen(e->name);
        if (n > 32)
            continue;
        for (size_t j = 0; j < n; j++)
            u[j] = (uint16_t)e->name[j];
        JsValue k = js_atom(ctx->vm, u, n);
        if (!js_is_string(k))
            return false;
        JsValue f;
        if (get_property(ctx, owner, k, &f) == JS_PROP_OOM)
            return false;
        if (js_is_function(f) && js_value_cell(f)->kind == JS_KIND_NATIVE)
            ((JsNative *)js_value_cell(f))->length = e->length;
    }
    return true;
}

/* What a constructor inherits from the one that is its [[Prototype]] (TypeError from Error): that
 * one's own properties and statics, up its chain, then Function.prototype's and Object.prototype's. Out of line: it is
 * the cold end of a function property read. */
__attribute__((noinline)) static JsPropStatus parent_ctor_lookup(JsContext *ctx, JsNative *p, JsValue key,
                                                               JsValue *out, JsValue *up) {
    *up = js_undefined();
    for (; p; p = p->parent) { /* the engine's own constructors: a few */
        if (p->props) {
            bool found;
            JsPropStatus st = method_lookup(ctx, p->props, key, out, &found);
            if (st != JS_PROP_OK || found)
                return st;
        }
        if (p->statics) {
            bool found;
            JsPropStatus st = method_lookup(ctx, p->statics, key, out, &found);
            if (st != JS_PROP_OK || found)
                return st;
        }
        if (p->proto_set) { /* a script gave this one another [[Prototype]]: on from there */
            *up = p->own_proto;
            return JS_PROP_OK;
        }
    }
    return proto_table_lookup(ctx, ctx->function_methods, key, out);
}

/* Whether FN (a function) still has the name (NAME) or length it has by nature: not deleted */
bool js_function_has_own_special(JsValue fn, bool name) {
    JsGcCell *c = js_value_cell(fn);
    if (c->kind == JS_KIND_CLOSURE)
        return name ? !((JsClosure *)c)->name_deleted : !((JsClosure *)c)->length_deleted;
    if (c->kind == JS_KIND_NATIVE)
        return name ? !((JsNative *)c)->name_deleted : !((JsNative *)c)->length_deleted;
    return true;
}

/* ---- property descriptors (Object.defineProperty, Object.getOwnPropertyDescriptor) ----
 *
 * An own property lives in one of several places: the property map (with its attribute byte), an
 * array's elements, or a property some kind of value has by nature (a function's name, length
 * and prototype, a builtin's statics, an array's length, a regexp's lastIndex, a string's
 * characters and length). An accessor is a map property whose value is the marker naming its
 * getter and setter. own_prop_find says which, and with what attributes, the
 * object's integrity applied; js_define_own_property validates a descriptor against that as the
 * spec's ValidateAndApplyPropertyDescriptor does and writes the result where it belongs. */

typedef enum {
    OWN_NONE, OWN_MAP, OWN_ELEMENT, OWN_ARRAY_LENGTH, OWN_FN_NAME, OWN_FN_LENGTH, OWN_FN_PROTO,
    OWN_STATIC, OWN_STR_INDEX, OWN_STR_LENGTH, OWN_LAST_INDEX
} OwnKind;

/* The object whose map holds V's own properties: V, or a function's or promise's own-property
 * object (made when CREATE; NULL when it has none, or on OOM when CREATE) */
static JsObject *own_map_object(JsContext *ctx, JsValue v, bool create) {
    if (js_is_object(v))
        return js_value_object(v);
    return js_cell_props(ctx, v, create);
}

/* Where V's own property KEY (a string) lives, with its attributes in *ATTRS and, for OWN_MAP and
 * OWN_STATIC, the object holding it in *MO. Allocates nothing. */
static OwnKind own_prop_find(JsContext *ctx, JsValue v, JsValue key, uint8_t *attrs, JsObject **mo) {
    *attrs = 0;
    *mo = NULL;
    JsString *ks = js_value_string(key);
    JsString *k = ks->interned ? ks : js_atoms_find(ctx->vm, ks->units, ks->length, ks->hash);
    uint32_t idx;
    if (js_is_string(v)) {
        if (key_to_index(key, &idx) && idx < js_value_string(v)->length) {
            *attrs = JS_ATTR_READONLY | JS_ATTR_FIXED;
            return OWN_STR_INDEX;
        }
        if (units_is_ascii_str(ks, "length")) {
            *attrs = JS_ATTR_READONLY | JS_ATTR_FIXED | JS_ATTR_HIDDEN;
            return OWN_STR_LENGTH;
        }
        return OWN_NONE;
    }
    JsObject *o = own_map_object(ctx, v, false);
    if (js_is_function(v)) {
        JsGcCell *c = js_value_cell(v);
        bool found = false;
        if (o && k)
            js_map_get(&o->props, k, &found);
        if (found) {
            *attrs = js_obj_attrs(o, js_map_get_attrs(&o->props, k));
            *mo = o;
            return OWN_MAP; /* a name or length Object.defineProperty gave it among them */
        }
        if ((is_name_key(key) || is_length_key(key)) && js_function_has_own_special(v, is_name_key(key))) {
            uint8_t a = JS_ATTR_HIDDEN | JS_ATTR_READONLY;
            *attrs = o ? js_obj_attrs(o, a) : a;
            return is_name_key(key) ? OWN_FN_NAME : OWN_FN_LENGTH;
        }
        if (has_own_prototype(c) && is_prototype_key(key)) {
            *attrs = JS_ATTR_HIDDEN | JS_ATTR_FIXED | (prototype_read_only(ctx, v) ? JS_ATTR_READONLY : 0);
            return OWN_FN_PROTO;
        }
        if (c->kind == JS_KIND_NATIVE && ((JsNative *)c)->statics && k) {
            JsObject *st = ((JsNative *)c)->statics;
            js_map_get(&st->props, k, &found);
            if (found) {
                uint8_t a = js_map_get_attrs(&st->props, k) | JS_ATTR_HIDDEN; /* as a builtin's */
                *attrs = o ? js_obj_attrs(o, a) : a;
                *mo = st;
                return OWN_STATIC;
            }
        }
        return OWN_NONE;
    }
    if (!o)
        return OWN_NONE; /* a number, boolean, or a promise with no own properties */
    if (o->obj_kind == JS_OBJ_ARRAY) {
        if (key_to_index(key, &idx) && idx < o->elem_count) {
            *attrs = js_obj_attrs(o, 0);
            return OWN_ELEMENT;
        }
        if (units_is_ascii_str(ks, "length")) {
            *attrs = JS_ATTR_HIDDEN | JS_ATTR_FIXED | ((o->obj_flags & JS_OBJ_FROZEN) ? JS_ATTR_READONLY : 0);
            return OWN_ARRAY_LENGTH;
        }
    }
#ifdef LAMASSU_HAS_REGEX
    if (o->obj_kind == JS_OBJ_REGEXP && units_is_ascii_str(ks, "lastIndex")) {
        *attrs = JS_ATTR_HIDDEN | JS_ATTR_FIXED | (js_regexp_last_index_readonly(o) ? JS_ATTR_READONLY : 0);
        return OWN_LAST_INDEX;
    }
#endif
    bool found = false;
    if (k)
        js_map_get(&o->props, k, &found);
    if (!found)
        return OWN_NONE;
    *attrs = js_obj_attrs(o, js_map_get_attrs(&o->props, k));
    *mo = o;
    return OWN_MAP;
}

/* The marker of the own property own_prop_find found in MO when it is an accessor, else
 * undefined. Allocates nothing. */
static JsValue own_accessor(JsContext *ctx, const JsObject *mo, JsValue key) {
    if (!mo)
        return js_undefined();
    JsString *ks = js_value_string(key);
    JsString *k = ks->interned ? ks : js_atoms_find(ctx->vm, ks->units, ks->length, ks->hash);
    bool found = false;
    JsValue v = k ? js_map_get(&mo->props, k, &found) : js_undefined();
    return js_is_accessor(v) ? v : js_undefined();
}

/* `key in base` for a function or a promise: a property of its own (a function's name, length
 * and prototype, a builtin's statics, what a script wrote or defined: one that holds undefined
 * is still one), else whatever its [[Prototype]] has. */
JS_NOINLINE static JsPropStatus cell_has_property(JsContext *ctx, JsValue base, JsValue key, bool *out) {
    JsString *k = to_prop_key(ctx, key);
    if (!k)
        return JS_PROP_OOM;
    JsValue kv = js_value_from_cell(&k->gc); /* an atom, held weakly: rooted for the walk */
    js_gc_protect(ctx->vm, &kv);
    JsPropStatus st = JS_PROP_OK;
    uint32_t depth = 0;
    /* each link asked for a property of its own, whatever it is (an object's are has_property's
     * too): a loop, since a chain is as long as a script makes it and the stack is not */
    for (JsValue h = base; is_object_type(h); h = js_get_proto(ctx, h)) {
        uint8_t attrs;
        JsObject *mo;
        if (own_prop_find(ctx, h, kv, &attrs, &mo) != OWN_NONE) {
            *out = true;
            break;
        }
        if (js_chain_hold(&depth)) {
            st = JS_PROP_OOM;
            break;
        }
    }
    js_gc_unprotect(ctx->vm, &kv);
    return st;
}

int js_own_property(JsContext *ctx, JsValue v, JsValue key, JsValue *value, uint8_t *attrs) {
    JsObject *mo;
    *value = js_undefined();
    OwnKind kind = own_prop_find(ctx, v, key, attrs, &mo);
    if (kind == OWN_NONE)
        return 0;
    JsValue acc = own_accessor(ctx, mo, key);
    if (js_is_accessor(acc)) { /* there is no value to read, and nothing writable about it */
        *value = acc;
        *attrs &= (uint8_t)~JS_ATTR_READONLY;
        return 2;
    }
    return js_get_own_property(ctx, v, key, value) ? 1 : -1; /* an uninitialized export throws */
}

/* base[key] = val where the write may be something other than a write of BASE's own property:
 * what [[Set]] (OrdinarySet) finds first, on BASE (any value but null and undefined) and then up
 * its chain. An accessor: its setter runs with BASE as the receiver, or the write is refused
 * when it has none, in V8's words. A read-only data property: refused (SET_READ_ONLY in
 * *ERRMSG). True then, with the outcome in *ST (JS_PROP_OOM: the error is pending). False when
 * the nearest is a writable data property or there is none: the write is an ordinary one. */
JS_NOINLINE static bool chain_write(JsContext *ctx, JsValue base, JsValue key, JsValue val,
                                    const char **errmsg, JsPropStatus *st) {
    JsString *ks = to_prop_key(ctx, key);
    if (!ks) {
        *st = JS_PROP_OOM;
        return true;
    }
    /* The interned key is held weakly, and nothing roots it here: the walk below allocates
     * nothing, and what ends it (the setter's call, the message) is done with the key first or
     * roots it. */
    JsValue kv = js_value_from_cell(&ks->gc);
    JsValue holder = base;
    if (JS_UNLIKELY(js_work_spent())) { /* chain_may_be_read_only stopped part way */
        *st = JS_PROP_OOM;
        return true;
    }
    for (uint32_t depth = 0; !is_nullish(holder);) {
        uint8_t attrs;
        JsObject *mo;
        if (own_prop_find(ctx, holder, kv, &attrs, &mo) != OWN_NONE) {
            JsValue acc = own_accessor(ctx, mo, kv);
            if (js_is_accessor(acc)) {
                unsigned setter = js_accessor_setter(acc);
                JsValue out;
                *st = JS_PROP_OOM;
                if (!setter)
                    js_set_error(ctx, js_error_fmt(ctx, "TypeError: Cannot set property %v of %v which has only a getter",
                                                   kv, holder));
                else if (js_accessor_call(ctx, setter, base, val, &out))
                    *st = JS_PROP_OK;
                else
                    js_set_error(ctx, out);
                return true;
            }
            if (!(attrs & JS_ATTR_READONLY))
                return false;
            *errmsg = SET_READ_ONLY;
            *st = JS_PROP_TYPE_ERROR;
            return true;
        }
        holder = js_get_proto(ctx, holder);
        if (js_chain_hold(&depth)) {
            *st = JS_PROP_OOM;
            return true;
        }
    }
    return false;
}

static bool same_value(JsValue x, JsValue y) {
    if (x.bits == y.bits)
        return true; /* and so two markers, which nothing else compares */
    if (js_is_number(x) && js_is_number(y)) {
        double dx = js_get_number(x), dy = js_get_number(y);
        return dx != dx ? dy != dy : (dx == dy && __builtin_signbit(dx) == __builtin_signbit(dy));
    }
    return js_strict_equals(x, y);
}

static bool define_fail(JsContext *ctx, const char *fmt, JsValue key) {
    js_set_error(ctx, js_error_fmt(ctx, fmt, key));
    return false;
}

static const char REDEFINE[] = "TypeError: Cannot redefine property: %v";
/* What lamassu cannot store: attributes on the properties that have no attribute byte */
static const char NO_ATTRS[] = "TypeError: Cannot redefine property: %v (an array element and an "
                               "array's length stay writable, and an element enumerable and "
                               "configurable, in lamassu)";
static const char NO_ELEMENT_ACCESSOR[] = "TypeError: Cannot redefine property: %v (an array element "
                                          "cannot be an accessor in lamassu)";

/* Writes VAL with ATTRS as KEY (interned) in O's map, marking O when the attributes need it */
static bool map_put(JsContext *ctx, JsObject *o, JsString *k, JsValue val, uint8_t attrs) {
    if (!js_map_set_safe(ctx->vm, &o->props, k, val)) /* a safe point: O is the caller's, rooted */
        return false;
    js_map_put_attrs(&o->props, k, attrs);
    if ((attrs & (JS_ATTR_READONLY | JS_ATTR_FIXED)) || js_is_accessor(val))
        o->obj_flags |= JS_OBJ_ATTRS; /* what a write to O, or through an inheritor, looks for */
    return true;
}

bool js_define_own_property(JsContext *ctx, JsValue v, JsValue key, const JsPropDesc *d) {
    uint8_t cur;
    JsObject *mo;
    OwnKind kind = own_prop_find(ctx, v, key, &cur, &mo);
    JsValue curval = js_undefined();
    /* an accessor, as a descriptor (ToPropertyDescriptor turned its get and set, which only a
     * builtin's accessor functions can be, into the marker: a half is 0 for undefined and where
     * the descriptor has no such field) and as what the property is now */
    bool acc = (d->has & (JS_DESC_GET | JS_DESC_SET)) != 0, cur_acc = false;
    uint32_t idx;
    if (acc && js_is_object(v) && js_value_object(v)->obj_kind == JS_OBJ_ARRAY && key_to_index(key, &idx))
        return define_fail(ctx, NO_ELEMENT_ACCESSOR, key);
    if (kind != OWN_NONE && kind != OWN_FN_PROTO) {
        int st = js_own_property(ctx, v, key, &curval, &cur);
        if (st < 0)
            return false;
        cur_acc = st == 2; /* CURVAL is then its marker */
    }
    if (kind == OWN_FN_PROTO && !function_prototype(ctx, js_value_cell(v), &curval))
        return false;
    js_gc_protect(ctx->vm, &curval);
    uint8_t na;
    JsValue nv;
    if (kind == OWN_NONE) {
        JsObject *o = own_map_object(ctx, v, false);
        if (o && (o->obj_flags & JS_OBJ_NO_ADD)) {
            js_gc_unprotect(ctx->vm, &curval);
            return define_fail(ctx, "TypeError: Cannot define property %v, object is not extensible", key);
        }
        na = ((d->has & JS_DESC_ENUMERABLE) && d->enumerable ? 0 : JS_ATTR_HIDDEN) |
             ((d->has & JS_DESC_WRITABLE) && d->writable ? 0 : JS_ATTR_READONLY) |
             ((d->has & JS_DESC_CONFIGURABLE) && d->configurable ? 0 : JS_ATTR_FIXED);
        if (acc)
            na &= ~JS_ATTR_READONLY; /* an accessor has no writable attribute */
        nv = (acc || (d->has & JS_DESC_VALUE)) ? d->value : js_undefined();
    } else {
        bool same = true;
        /* a data descriptor makes the accessor a data property, and the accessor's a data
         * property the accessor: only when it is configurable */
        bool to_data = cur_acc && !acc && (d->has & (JS_DESC_VALUE | JS_DESC_WRITABLE));
        /* the accessor it is to be: the descriptor's halves, and the current one's for the rest */
        JsValue merged = js_accessor(
            (d->has & JS_DESC_GET) ? js_accessor_getter(d->value) : cur_acc ? js_accessor_getter(curval) : 0,
            (d->has & JS_DESC_SET) ? js_accessor_setter(d->value) : cur_acc ? js_accessor_setter(curval) : 0);
        if (cur & JS_ATTR_FIXED) {
            bool bad = ((d->has & JS_DESC_CONFIGURABLE) && d->configurable) ||
                       ((d->has & JS_DESC_ENUMERABLE) && d->enumerable == ((cur & JS_ATTR_HIDDEN) != 0)) ||
                       to_data || (acc && (!cur_acc || merged.bits != curval.bits));
            if (!bad && !cur_acc && (cur & JS_ATTR_READONLY))
                bad = ((d->has & JS_DESC_WRITABLE) && d->writable) ||
                      ((d->has & JS_DESC_VALUE) && !same_value(d->value, curval));
            if (bad) {
                js_gc_unprotect(ctx->vm, &curval);
                return define_fail(ctx, REDEFINE, key);
            }
        }
        na = cur;
        if (d->has & JS_DESC_ENUMERABLE)
            na = d->enumerable ? (na & ~JS_ATTR_HIDDEN) : (na | JS_ATTR_HIDDEN);
        if (d->has & JS_DESC_WRITABLE)
            na = d->writable ? (na & ~JS_ATTR_READONLY) : (na | JS_ATTR_READONLY);
        if (d->has & JS_DESC_CONFIGURABLE)
            na = d->configurable ? (na & ~JS_ATTR_FIXED) : (na | JS_ATTR_FIXED);
        /* a data descriptor makes an accessor a data property (an error's stack, RegExp.input:
         * read-only unless the descriptor says writable), an accessor descriptor the reverse */
        nv = acc ? merged : (d->has & JS_DESC_VALUE) ? d->value : to_data ? js_undefined() : curval;
        if (to_data && !(d->has & JS_DESC_WRITABLE))
            na |= JS_ATTR_READONLY; /* a data property's default */
        if (acc)
            na &= ~JS_ATTR_READONLY;
        same = na == cur && same_value(nv, curval);
        if (same) { /* nothing changes: true wherever it lives, as V8 */
            js_gc_unprotect(ctx->vm, &curval);
            return true;
        }
        if (mo && (mo->obj_flags & JS_OBJ_NAMESPACE)) { /* a module's exports change only through it */
            js_gc_unprotect(ctx->vm, &curval);
            return define_fail(ctx, REDEFINE, key);
        }
    }
    js_gc_protect(ctx->vm, &nv);
    bool ok = true;
    JsString *k = NULL;
    if (kind == OWN_NONE && js_is_object(v) && js_value_object(v)->obj_kind == JS_OBJ_ARRAY &&
        key_to_index(key, &idx)) { /* a new element */
        ok = na ? define_fail(ctx, NO_ATTRS, key) : js_set_property(ctx, v, key, nv);
        kind = OWN_STR_INDEX; /* done: the switch below has nothing to do */
    }
    switch (kind) {
    case OWN_NONE: /* a new map property */
    case OWN_MAP:
    case OWN_FN_NAME:
    case OWN_FN_LENGTH:
    case OWN_STATIC: {
        /* a function's name or length moves among its own properties, where it shadows the one
         * it has by nature; a builtin's static likewise */
        JsObject *o = kind == OWN_MAP ? mo : own_map_object(ctx, v, true);
        k = to_prop_key_set(ctx, key);
        if (js_is_accessor(nv) && o == ctx->globals)
            na |= JS_ATTR_READONLY; /* so that SET_GLOBAL, which writes what is writable, asks */
        ok = o && k && map_put(ctx, o, k, nv, na & (JS_ATTR_HIDDEN | JS_ATTR_READONLY | JS_ATTR_FIXED));
        if (ok && kind == OWN_STATIC)
            drop_static(js_value_cell(v), k);
        break;
    }
    case OWN_ELEMENT:
        if (na != js_obj_attrs(js_value_object(v), 0)) {
            ok = define_fail(ctx, NO_ATTRS, key);
            break;
        }
        if (key_to_index(key, &idx))
            js_value_object(v)->elems[idx] = nv;
        break;
    case OWN_ARRAY_LENGTH:
        if (na != cur) {
            ok = define_fail(ctx, NO_ATTRS, key);
            break;
        }
        ok = js_set_property(ctx, v, key, nv);
        break;
    case OWN_LAST_INDEX: /* all that can change is its value, and writable to read-only */
#ifdef LAMASSU_HAS_REGEX
        js_regexp_define_last_index(js_value_object(v), nv, (na & JS_ATTR_READONLY) != 0);
#endif
        break;
    case OWN_FN_PROTO: {
        JsGcCell *c = js_value_cell(v);
        if (c->kind == JS_KIND_CLOSURE) {
            ((JsClosure *)c)->prototype = nv;
            ((JsClosure *)c)->proto_made = true;
            ((JsClosure *)c)->proto_readonly = (na & JS_ATTR_READONLY) != 0;
        } else {
            ((JsNative *)c)->prototype = nv;
            ((JsNative *)c)->proto_made = true;
            ((JsNative *)c)->proto_readonly = (na & JS_ATTR_READONLY) != 0;
        }
        break;
    }
    case OWN_STR_INDEX:  /* a new array element, written above */
    case OWN_STR_LENGTH: /* unreachable: a string is not an object */
        break;
    }
    js_gc_unprotect(ctx->vm, &nv);
    js_gc_unprotect(ctx->vm, &curval);
    return ok;
}

/* Whether V (an object, function or promise) is extensible */
bool js_is_extensible(JsContext *ctx, JsValue v) {
    JsObject *o = own_map_object(ctx, v, false);
    return !o || !(o->obj_flags & JS_OBJ_NO_ADD);
}

/* Object.preventExtensions(v): false on OOM */
bool js_prevent_extensions(JsContext *ctx, JsValue v) {
    JsObject *o = own_map_object(ctx, v, true);
    if (!o)
        return false;
    o->obj_flags |= JS_OBJ_NOEXT;
    return true;
}

/* `key in base` for natives (BASE an object, function or promise; KEY a string): false with an
 * error pending on failure */
bool js_has_property(JsContext *ctx, JsValue base, JsValue key, bool *out) {
    JsPropStatus st = has_property(ctx, base, key, out);
    if (st == JS_PROP_TYPE_ERROR)
        return fail_ascii(ctx, "TypeError: Cannot use 'in' operator to search for a key in a non-object");
    return st == JS_PROP_OK;
}

/* `delete base[key]` for natives (DeletePropertyOrThrow): false with the TypeError pending when
 * the property may not be deleted, or on OOM. A primitive other than undefined and null has
 * nothing to delete. BASE and KEY are rooted by the caller. */
bool js_delete_property(JsContext *ctx, JsValue base, JsValue key) {
    if (js_is_object(base))
        return delete_object_prop(ctx, js_value_object(base), base, key);
    if (js_has_cell_props(base)) {
        JsValue err;
        int st = delete_function_prop(ctx, base, key, &err);
        if (st == 1)
            js_set_error(ctx, err);
        return st == 0;
    }
    if (is_nullish(base))
        return fail_ascii(ctx, "TypeError: Cannot convert undefined or null to object");
    return true;
}

/* One step of a native's loop that the script sets the length of (an array method on an
 * array-like whose `length` is 2**53 - 1): charged to the budget as an instruction is, and
 * stopped by the interrupt flag as the dispatch loop is, with the same two errors and as sticky.
 * False with the error pending. Outside a fiber (the host calling a native) the turn's budget
 * pays. */
bool js_native_charge(JsContext *ctx) {
    return js_native_charge_n(ctx, 1);
}

uint64_t js_fuel_remaining(JsContext *ctx) {
    if (!ctx->fuel)
        return UINT64_MAX;
    return (ctx->fiber ? ctx->fiber->fuel : ctx->fuel_left) + ctx->fuel_rest;
}

_Thread_local JsContext *js_running_ctx;
_Thread_local uint64_t js_work_debt;

/* N units off what the turn has left: FUEL (the running fiber's slice, or outside a run the
 * turn's remainder) and ctx->fuel_rest behind it. A charge the slice cannot pay leaves it at 1
 * with the remainder in fuel_rest, and the loop's next instruction takes the next slice from
 * there. False, with nothing changed, when N is all there is or more: the budget is spent. */
static bool fuel_charge(JsContext *ctx, uint64_t *fuel, uint64_t n) {
    if (*fuel > n) {
        *fuel -= n;
        return true;
    }
    uint64_t total = *fuel + ctx->fuel_rest;
    if (total <= n)
        return false;
    ctx->fuel_rest = total - n - 1;
    *fuel = 1;
    return true;
}

/* The running fiber is unwinding with the budget's error already on its way: its fuel stands at
 * 1 and what the unwinding does is not refused. A fiber at 1 that is not unwinding has one unit
 * left (the call that entered the native took the one before), and work spends it. */
static bool budget_raised(const JsContext *ctx, const uint64_t *fuel) {
    return *fuel + ctx->fuel_rest <= 1 && (!ctx->fiber || ctx->fiber->failed);
}

/* The work counted so far, charged to the running fiber's fuel (lamassu_internal.h). A budget it
 * spends is left at 1, where the dispatch loop throws at its next instruction, and until then
 * (the rest of the native this work is in) the allocator refuses; nothing is thrown here, as the
 * work is done. Outside a run, or with no budget, it is dropped. */
void js_work_settle(void) {
    JsContext *ctx = js_running_ctx;
    uint64_t n = js_work_debt / JS_WORK_PER_FUEL;
    js_work_debt %= JS_WORK_PER_FUEL;
    if (!ctx || !ctx->fuel || !n)
        return;
    uint64_t *fuel = ctx->fiber ? &ctx->fiber->fuel : &ctx->fuel_left;
    if (fuel_charge(ctx, fuel, n))
        return;
    if (budget_raised(ctx, fuel))
        return;
    /* A native entered on the budget's last unit is spent here as any other is: it used to be
     * taken for the unwinding (the fuel reads 1 in both), so nothing was refused and the native
     * ran to its end, half a second of String.prototype.repeat on one unit of fuel. */
    *fuel = 1;
    ctx->fuel_rest = 0;
    ctx->work_spent = true;
}

/* Would BYTES more of work spend the budget? Then it is spent now, as js_work_settle spends it,
 * and the caller (the allocator, for a block of JS_WORK_SETTLE bytes or more) does not make the
 * block: a block is charged when it is made, and the one whose charge spent the budget used to
 * be made and filled first, 64M units of `s + s` on the last unit of fuel. Smaller blocks are
 * not asked about: the one that spends the budget is made, and is the last. */
bool js_work_refuse(uint64_t bytes) {
    JsContext *ctx = js_running_ctx;
    if (!ctx || !ctx->fuel)
        return false;
    uint64_t *fuel = ctx->fiber ? &ctx->fiber->fuel : &ctx->fuel_left;
    if (budget_raised(ctx, fuel))
        return false;
    if (*fuel + ctx->fuel_rest > (js_work_debt + bytes) / JS_WORK_PER_FUEL)
        return false;
    *fuel = 1;
    ctx->fuel_rest = 0;
    ctx->work_spent = true;
    return true;
}

/* N instructions' worth of a native's own work at once (a BigInt's digits, a normalization):
 * what the work costs in time, at what an instruction costs, so a budget bounds a native's
 * time as it bounds the script's. Natives charge as they go, a batch at a time, so the interrupt
 * flag stops them too. False with the error pending. */
bool js_native_charge_n(JsContext *ctx, uint64_t n) {
    if (ctx->vm->interrupt)
        return fail_ascii(ctx, JS_MSG_INTERRUPT);
    uint64_t *fuel = ctx->fiber ? &ctx->fiber->fuel : ctx->fuel ? &ctx->fuel_left : NULL;
    if (fuel && !fuel_charge(ctx, fuel, n)) { /* spent: 1 is where the dispatch loop leaves it too */
        *fuel = 1;
        ctx->fuel_rest = 0;
        return fail_ascii(ctx, JS_MSG_BUDGET);
    }
    return true;
}

/* GetTemplateObject's object from COOKED (an array of strings, undefined where an escape does not
 * cook) and RAW (an array of strings), both rooted by the caller: raw becomes COOKED's
 * non-enumerable, read-only, non-configurable `raw`, and both are frozen. False on OOM. */
bool js_template_object(JsContext *ctx, JsValue cooked, JsValue raw) {
    static const uint16_t kraw[] = {'r', 'a', 'w'};
    JsValue key = js_atom(ctx->vm, kraw, 3);
    if (!js_is_string(key))
        return false;
    JsPropDesc d = {JS_DESC_VALUE | JS_DESC_WRITABLE | JS_DESC_ENUMERABLE | JS_DESC_CONFIGURABLE,
                    false, false, false, raw};
    if (!js_define_own_property(ctx, cooked, key, &d))
        return false;
    js_value_object(raw)->obj_flags |= JS_OBJ_SEALED | JS_OBJ_FROZEN;
    js_value_object(cooked)->obj_flags |= JS_OBJ_SEALED | JS_OBJ_FROZEN;
    return true;
}
