/*
 * Out of memory is an Error, always.
 *
 * A request the heap limit or the host refuses is told to the script as `Error: out of memory`,
 * and an Error is itself a cell, a frame buffer and a property table: with nothing left there is
 * no room to make it. So each context keeps one made (js_error.c, "the error kept for a full
 * heap"): the one it gives when no other can be had, and makes again after a collection that
 * had room to spare (never one a refused request asked for).
 * While there is none and the script still holds the one given, the next refusal gives that same
 * one again, with its stack taken anew. When the script has dropped it, the collector makes it
 * the one kept again, as it was first made, whatever the script did to it.
 *
 * Here: the two slots through every turn they take (test_reserve), what a script that does not
 * catch is rejected with at one limit after another and for requests of every kind
 * (test_every_limit), what a script that does catch sees, time after time, held and dropped and
 * changed (test_caught, and under gc_stress), and the frames it comes with (test_frames).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lamassu.h"
#include "lamassu_compile.h"
#include "lamassu_internal.h"
#include "js_bytecode.h"
#include "js_error.h"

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

typedef struct {
    long net_bytes, live_allocs;
} CountAlloc;

static void *count_realloc(void *ud, void *ptr, size_t old_size, size_t new_size) {
    CountAlloc *ca = ud;
    if (new_size == 0) {
        if (ptr) {
            ca->net_bytes -= (long)old_size;
            ca->live_allocs--;
            free(ptr);
        }
        return NULL;
    }
    void *p = realloc(ptr, new_size);
    if (!p)
        return NULL;
    ca->net_bytes += (long)new_size - (long)old_size;
    if (!ptr)
        ca->live_allocs++;
    return p;
}

/* A VM and a context under LIMIT bytes (0: none), which leave nothing behind */
typedef struct {
    CountAlloc ca;
    JsVm *vm;
    JsContext *ctx;
} World;

static bool world_open(World *w, size_t limit, bool stress) {
    memset(w, 0, sizeof *w);
    JsVmConfig cfg = {0};
    cfg.realloc_fn = count_realloc;
    cfg.alloc_ud = &w->ca;
    cfg.heap_limit = limit;
    cfg.gc_stress = stress;
    w->vm = js_vm_new(&cfg);
    w->ctx = w->vm ? js_context_new(w->vm) : NULL;
    return w->ctx != NULL;
}

static void world_close(World *w, const char *what) {
    js_vm_free(w->vm);
    checks_run++;
    if (w->ca.net_bytes != 0 || w->ca.live_allocs != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL leak (net=%ld allocs=%ld): %s\n", w->ca.net_bytes, w->ca.live_allocs, what);
    }
}

/* What a context holds before any script, to set limits by */
static size_t context_floor(void) {
    World w;
    size_t floor = world_open(&w, 0, false) ? js_vm_held_bytes(w.vm) : 0;
    world_close(&w, "floor");
    return floor;
}

/* V as ASCII; false where there was no string to be had */
static bool text_of(JsContext *ctx, JsValue v, char *out, size_t cap) {
    JsValue s = js_to_string(ctx, v);
    out[0] = '\0';
    if (!js_is_string(s))
        return false;
    size_t n = 0, at = 0;
    const uint16_t *u = js_string_units(s, &n);
    for (size_t i = 0; i < n && at + 1 < cap; i++)
        out[at++] = u[i] < 128 ? (char)u[i] : '?';
    out[at] = '\0';
    return true;
}

/* Whether V's own `message` is the text, found without allocating: an error made on a full heap
 * holds, in the closures its frames name, what filled it, and there may be no room for more
 * while it is held */
static bool message_is_oom(JsContext *ctx, JsValue v) {
    JsValue key = js_value_from_cell(&ctx->oom_strs[JS_OOM_STR_MESSAGE]->gc);
    JsValue m = js_object_get(ctx->vm, v, key);
    size_t n = 0;
    const uint16_t *u = js_is_string(m) ? js_string_units(m, &n) : NULL;
    static const char want[] = "out of memory";
    if (!u || n != sizeof want - 1)
        return false;
    for (size_t i = 0; i < n; i++)
        if (u[i] != (uint16_t)want[i])
            return false;
    return true;
}

static bool text_is(JsContext *ctx, JsValue v, const char *want) {
    char buf[256];
    return text_of(ctx, v, buf, sizeof buf) && strcmp(buf, want) == 0;
}

enum { NO_MODULE, RAN, REJECTED, PENDING };

/* Runs SRC as a module with its jobs. What it was rejected with in *VALUE, which the caller has
 * protected. */
static int run(World *w, const char *src, JsValue *value) {
    JsVm *vm = w->vm;
    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof *u + 2);
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];
    const char *em = NULL;
    uint32_t ep = 0;
    JsValue fn = js_compile_module(w->ctx, u, len, &em, &ep);
    free(u);
    if (!js_is_function(fn))
        return NO_MODULE;
    js_gc_protect(vm, &fn);
    JsValue p = js_run_module(w->ctx, fn);
    js_gc_protect(vm, &p);
    js_run_jobs(w->ctx);
    int st = js_is_promise(p) ? js_promise_state(p) : 2;
    *value = js_is_promise(p) ? js_promise_result(p) : js_undefined();
    js_gc_unprotect(vm, &p);
    js_gc_unprotect(vm, &fn);
    return st == 1 ? RAN : st == 2 ? REJECTED : PENDING;
}

static JsErrorObject *error_of(JsValue v) {
    return (JsErrorObject *)js_value_object(v);
}

/* The error kept, as it is first made and as it must be again when a script is done with it */
static bool pristine(JsContext *ctx, JsObject *o) {
    JsErrorObject *e = (JsErrorObject *)o;
    return o->obj_kind == JS_OBJ_ERROR && o->props.count == 2 && !js_map_grown(&o->props) &&
           o->elem_count == 0 && js_is_object(o->proto) &&
           js_value_object(o->proto) == ctx->error_protos[JS_ERROR_PLAIN] &&
           e->frame_keep == 10 && e->frames != NULL && e->frame_count == 0 &&
           e->stack_state == JS_STACK_PENDING && !e->has_origin &&
           js_error_cause(ctx, js_value_from_cell(&o->gc)) == JS_CAUSE_OOM;
}

/* ---- the one kept and the one given ---- */

enum { MAX_HELD = 8192 };
static void *held[MAX_HELD];
static size_t held_size[MAX_HELD];

/* Takes every byte the limit leaves, in blocks of every size the pool has: after it no cell and
 * no buffer can be had, with or without a collection */
static size_t take_all(JsVm *vm) {
    size_t n = 0;
    for (size_t size = 4096; size >= 16; size = size > 256 ? 256 : size - 16)
        for (void *p; n < MAX_HELD && (p = js_realloc_raw(vm, NULL, 0, size)) != NULL; n++) {
            held[n] = p;
            held_size[n] = size;
        }
    return n;
}

static void give_back(JsVm *vm, size_t n) {
    for (size_t i = 0; i < n; i++)
        js_realloc_raw(vm, held[i], held_size[i], 0);
}

static void test_reserve(void) {
    size_t floor = context_floor();
    World w;
    CHECK(world_open(&w, floor + 200u * 1024, false));
    JsVm *vm = w.vm;
    JsContext *ctx = w.ctx;

    /* a context starts with one kept and none given */
    JsObject *first = ctx->oom_spare;
    CHECK(first && !ctx->oom_given && pristine(ctx, first));

    /* the one kept is given, and nothing is made in its place then: that is a moment the heap
     * has just refused a request */
    JsValue a = js_oom_error(ctx);
    js_gc_protect(vm, &a);
    CHECK(js_is_object(a) && js_value_object(a) == first && ctx->oom_given == first);
    CHECK(!ctx->oom_spare);
    CHECK(js_error_kept(a) && js_error_cause(ctx, a) == JS_CAUSE_OOM);
    CHECK(text_is(ctx, a, "Error: out of memory"));
    /* an error made in the ordinary way says the same and is not one of these */
    JsValue made = js_error_new_ascii(ctx, JS_ERROR_PLAIN, "out of memory");
    CHECK(js_is_object(made) && !js_error_kept(made));
    CHECK(js_error_cause(ctx, made) == JS_CAUSE_GUEST); /* a host's own error, as a script's is */
    made = js_undefined();

    /* held, and a collection that no refusal asked for: another is made to keep */
    js_gc_collect(vm);
    JsObject *second = ctx->oom_spare;
    CHECK(second && second != first && pristine(ctx, second));
    CHECK(ctx->oom_given == first);

    /* with no room at all: the one kept is given, and nothing takes its place */
    size_t n = take_all(vm);
    CHECK(n > 0 && n < MAX_HELD);
    JsValue b = js_oom_error(ctx);
    js_gc_protect(vm, &b);
    CHECK(js_is_object(b) && js_value_object(b) == second && ctx->oom_given == second);
    CHECK(!ctx->oom_spare);
    /* held, and still no room: the same one again, here and after a collection the refusal
     * asked for, which makes no spare out of the room it was for */
    CHECK(js_value_object(js_oom_error(ctx)) == second);
    CHECK(js_realloc_raw(vm, NULL, 0, 64) == NULL); /* a refusal: the next collection is for it */
    js_gc_collect(vm);
    CHECK(ctx->oom_given == second && !ctx->oom_spare);
    CHECK(js_value_object(js_oom_error(ctx)) == second);
    CHECK(js_error_cause(ctx, b) == JS_CAUSE_OOM);
    /* what a failed operation reports with nothing left is that one too */
    JsValue e = js_error_from_ascii(ctx, "TypeError: no room for this");
    CHECK(js_is_object(e) && js_value_object(e) == second);

    /* dropped, with no spare: the collector makes it the one kept, with nothing allocated */
    js_gc_unprotect(vm, &b);
    b = js_undefined();
    CHECK(js_realloc_raw(vm, NULL, 0, 64) == NULL);
    js_gc_collect(vm);
    CHECK(ctx->oom_spare == second && !ctx->oom_given && pristine(ctx, second));
    give_back(vm, n);

    /* changed in every way a script can change it, and dropped: as first made, and its grown
     * table the size it was made (after a collection with room for that) */
    b = js_oom_error(ctx);
    js_gc_protect(vm, &b);
    CHECK(js_value_object(b) == second && !ctx->oom_spare);
    JsObject *o = js_value_object(b);
    CHECK(js_object_set_ascii(ctx, o, "message", js_number(7)));
    CHECK(js_object_set_ascii(ctx, o, "extra", a));
    for (int i = 0; i < 40; i++) {
        char name[16];
        snprintf(name, sizeof name, "p%d", i);
        CHECK(js_object_set_ascii(ctx, o, name, js_number(i)));
    }
    CHECK(js_map_grown(&o->props));
    o->proto = js_undefined();
    o->obj_flags |= JS_OBJ_SEALED;
    error_of(b)->stack = a;
    error_of(b)->stack_state = JS_STACK_VALUE;
    js_gc_unprotect(vm, &b);
    b = js_undefined();
    vm->gc_wanted = false; /* no refusal waits on this collection */
    js_gc_collect(vm);
    CHECK(ctx->oom_spare == second && !ctx->oom_given && pristine(ctx, second));
    CHECK(text_is(ctx, js_value_from_cell(&second->gc), "Error: out of memory"));

    /* dropped while there is a spare: garbage like any other, and the spare stays */
    b = js_oom_error(ctx);
    js_gc_protect(vm, &b);
    js_gc_collect(vm); /* held: a new spare */
    JsObject *third = ctx->oom_spare;
    CHECK(third && third != second && pristine(ctx, third) && ctx->oom_given == second);
    js_gc_unprotect(vm, &b);
    b = js_undefined();
    js_gc_collect(vm);
    CHECK(ctx->oom_spare == third && !ctx->oom_given);

    /* a second context has its own, of its own realm */
    JsContext *other = js_context_new(vm);
    CHECK(other && other->oom_spare && other->oom_spare != ctx->oom_spare);
    JsValue c = other ? js_oom_error(other) : js_undefined();
    js_gc_protect(vm, &c);
    CHECK(js_is_object(c) && js_value_object(js_value_object(c)->proto) == other->error_protos[JS_ERROR_PLAIN]);
    CHECK(other->error_protos[JS_ERROR_PLAIN] != ctx->error_protos[JS_ERROR_PLAIN]);
    /* and what it gave outlives it as any object does */
    js_context_free(other);
    js_gc_collect(vm);
    CHECK(js_error_kept(c) && text_is(ctx, c, "Error: out of memory"));
    js_gc_unprotect(vm, &c);
    js_gc_unprotect(vm, &a);
    js_gc_collect(vm);
    world_close(&w, "reserve");
}

/* ---- what a script that does not catch is rejected with ---- */

/* Scripts that fill the heap and never stop: the request the limit refuses is a different one
 * in each (a cell, a string's units, a table, a buffer, a compiled pattern, a promise's job, a
 * frame buffer), and at each limit of the sweep */
static const char *const FILLS[] = {
    "const a = []; for (;;) a.push({ k: 'v' + a.length, xs: [1, 2, 3] });",
    "let s = 'x'; const a = []; for (;;) { s += 'y'; a.push(s); }",
    "const m = new Map(); for (let i = 0; ; i++) m.set('k' + i, [i]);",
    "const a = []; for (;;) { const r = RegExp('x' + a.length); r.test('x'); a.push(r); }",
    ("const a = []; function deep(d) { return d ? deep(d - 1) : new Error('e' + a.length); }"
     "for (;;) a.push(deep(a.length % 20));"),
    "const a = []; for (;;) a.push(() => a.length, Promise.resolve(a.length).then(v => [v]));",
    "const a = []; async function f(i) { for (;;) { await null; a.push([i++, 's' + i]); } } await f(0);",
    "const a = []; for (;;) a.push(JSON.parse('{\"a\":[1,2,{\"b\":\"' + a.length + '\"}]}'));",
    "const a = []; for (;;) a.push(new Set([a.length]), new WeakMap(), new Date(a.length), 10n ** BigInt(a.length % 60));",
    "const a = []; for (;;) a.push([...'abcdef'].map(c => c + a.length).join('-').split('-'));",
    "const a = []; for (;;) { const o = {}; for (let i = 0; i < 40; i++) o['p' + i + '_' + a.length] = i; a.push(o); }",
    "const a = []; for (;;) a.push('abc'.repeat(a.length % 300), a.length.toString(2), String(a.length / 7));",
    "const a = []; for (;;) a.push(Object.entries({ x: a.length, y: [2] }), Object.freeze({ a }), `t${a.length}`);",
    "const a = []; for (;;) a.push(new Array(a.length % 500).fill(0), a.slice(0, 20), a.concat([1]).length);",
    "const a = []; function deep(d) { if (d) return deep(d - 1); for (;;) a.push({ d: a.length }); } deep(40);",
};

static void test_every_limit(void) {
    size_t floor = context_floor();
    size_t rejected = 0, kept = 0, made = 0, wrong = 0;
    for (size_t f = 0; f < sizeof FILLS / sizeof *FILLS; f++) {
        for (size_t limit = floor + 3000; limit < floor + 300u * 1024; limit += 2477 + 37 * f) {
            World w;
            if (!world_open(&w, limit, false)) {
                world_close(&w, FILLS[f]);
                continue;
            }
            JsValue v = js_undefined();
            js_gc_protect(w.vm, &v);
            int how = run(&w, FILLS[f], &v);
            if (how == REJECTED) {
                rejected++;
                bool ok = js_is_object(v) && js_value_object(v)->obj_kind == JS_OBJ_ERROR &&
                          js_error_cause(w.ctx, v) == JS_CAUSE_OOM &&
                          js_is_object(js_value_object(v)->proto) &&
                          js_value_object(js_value_object(v)->proto) == w.ctx->error_protos[JS_ERROR_PLAIN];
                char buf[128] = "";
                if (ok) {
                    if (js_error_kept(v))
                        kept++;
                    else
                        made++;
                    ok = message_is_oom(w.ctx, v);
                }
                if (!ok) {
                    if (!buf[0])
                        text_of(w.ctx, v, buf, sizeof buf);
                    if (wrong++ < 20)
                        fprintf(stderr, "limit %zu: rejected with %s \"%s\": %s\n", limit,
                                js_is_object(v) ? "an object" : js_is_string(v) ? "a string" : "a value",
                                buf, FILLS[f]);
                }
            } else if (how != NO_MODULE) { /* a limit too small to compile it is no script's affair */
                if (wrong++ < 20)
                    fprintf(stderr, "limit %zu: %s: %s\n", limit, how == RAN ? "ran to its end" : "still pending",
                            FILLS[f]);
            }
            js_gc_unprotect(w.vm, &v);
            world_close(&w, FILLS[f]);
        }
    }
    CHECK(wrong == 0);
    CHECK(rejected > 1000);
    /* both ways of coming by the error are met: made where there was room, and the one kept */
    CHECK(made > 100);
    CHECK(kept > 10);
}

/* ---- what a script that catches sees ---- */

/* Throws a string of its own for anything that is not as it should be. `fill` takes what the
 * limit leaves and is refused; every refusal is the Error, whether the last one is still held
 * (h), was dropped, or was changed past recognition and dropped. */
static const char CAUGHT[] =
    "const isOom = e => typeof e === 'object' && e !== null &&"
    "  Object.getPrototypeOf(e) === Error.prototype && e.message === 'out of memory' &&"
    "  e.name === 'Error' && e.constructor === Error && Object.isExtensible(e) &&"
    "  e.extra === undefined && e.p7 === undefined;"
    "let keep = [], h = null, n = 0;"
    /* by index, not push: an error holds what its frames name until its stack is formatted, as
     * V8's does, and a push's frame names the array; held, that array would fill the heap still */
    "function fill() { for (;;) keep[keep.length] = { a: keep.length, s: 'k' + keep.length }; }"
    /* caught in a function of its own: the error lives where the script puts it, and not on in
     * the slot of a binding whose block has ended (which a register keeps until it is reused) */
    "function tryFill() { try { fill(); } catch (e) { return e; } throw 'a fill that came to an end'; }"
    "for (let i = 0; i < 60; i++) {"
    "  const e = tryFill();"
    "  if (!isOom(e)) throw 'not the error';"
    "  n++;"
    "  if (i % 3 === 0) h = e; else if (i % 3 === 1) h = null;"
    "}"
    "h = null; keep = null; keep = [];"
    "let e1 = tryFill();"
    "keep = null;"
    "if (!isOom(e1)) throw 'not the error, with room again';"
    "const names = Object.getOwnPropertyNames(e1).join();"
    "if (names !== 'stack,message') throw 'own names: ' + names;"
    "if (Object.keys(e1).length !== 0) throw 'enumerable';"
    "if (String(e1) !== 'Error: out of memory') throw 'as a string: ' + String(e1);"
    "const st = e1.stack;"
    "if (typeof st !== 'string' || st.indexOf('Error: out of memory\\n    at fill (') !== 0) throw 'stack: ' + st;"
    "e1.extra = 1; e1.message = 'changed'; e1.stack = 'mine'; e1[0] = 1; e1.name = 'Mine'; e1.cause = e1;"
    "for (let i = 0; i < 40; i++) e1['p' + i] = i;"
    "Object.setPrototypeOf(e1, null); Object.freeze(e1);"
    "e1 = null; keep = null; keep = []; n = 0;"
    "let last = null;"
    "for (let i = 0; i < 30; i++) {"
    "  last = tryFill();"
    "  if (!isOom(last)) throw 'changed, dropped, and given as it was left';"
    "  if (Object.isFrozen(last)) throw 'frozen';"
    "  n++;"
    "}"
    "keep = null;"
    /* with room again: a read by number makes the key's string (lamassu, not V8) */
    "if (last[0] !== undefined) throw 'an element kept';";

static void caught_at(size_t limit, bool stress, size_t *ran, size_t *wrong) {
    World w;
    if (!world_open(&w, limit, stress)) {
        world_close(&w, "caught");
        return;
    }
    JsValue v = js_undefined();
    js_gc_protect(w.vm, &v);
    int how = run(&w, CAUGHT, &v);
    if (how == RAN) {
        ++*ran;
        /* and the context is left with one to give the next script */
        js_gc_collect(w.vm);
        if (!w.ctx->oom_spare || !pristine(w.ctx, w.ctx->oom_spare)) {
            ++*wrong;
            fprintf(stderr, "limit %zu%s: nothing kept after the script\n", limit, stress ? " (gc_stress)" : "");
        }
    } else if (how != NO_MODULE) {
        char buf[200] = "";
        js_gc_collect(w.vm);
        text_of(w.ctx, v, buf, sizeof buf);
        if ((*wrong)++ < 20)
            fprintf(stderr, "limit %zu%s: %s\n", limit, stress ? " (gc_stress)" : "",
                    how == PENDING ? "still pending" : buf);
    }
    js_gc_unprotect(w.vm, &v);
    world_close(&w, "caught");
}

static void test_caught(void) {
    size_t floor = context_floor();
    size_t ran = 0, wrong = 0;
    for (size_t limit = floor + 40u * 1024; limit < floor + 400u * 1024; limit += 1777)
        caught_at(limit, false, &ran, &wrong);
    CHECK(wrong == 0);
    CHECK(ran > 150);

    /* with a collection at every safe point: what the collector does with the one given, each
     * time it is dropped, is under the sanitizer here (whose quarantine of freed blocks wants the
     * larger limits) */
    ran = wrong = 0;
    for (size_t limit = floor + 64u * 1024; limit < floor + 160u * 1024; limit += 15013)
        caught_at(limit, true, &ran, &wrong);
    CHECK(wrong == 0);
    CHECK(ran >= 5);
}

/* ---- the frames it comes with ---- */

/* The one kept has room for ten frames, which is Error.stackTraceLimit as it starts: a script
 * that has asked for more gets ten of them on this error, and all of them on one made with room.
 * A smaller limit is the limit for both. */
static void test_frames(void) {
    static const char *const deep50 =
        "Error.stackTraceLimit = 50; const a = [];"
        "function deep(d) { if (d) return deep(d - 1); for (;;) a.push({ d: a.length }); } deep(30);";
    static const char *const deep3 =
        "Error.stackTraceLimit = 3; const a = [];"
        "function deep(d) { if (d) return deep(d - 1); for (;;) a.push({ d: a.length }); } deep(30);";
    size_t floor = context_floor();
    size_t kept = 0, made = 0, wrong = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t limit = floor + 20u * 1024; limit < floor + 300u * 1024; limit += 1193) {
            World w;
            if (!world_open(&w, limit, false)) {
                world_close(&w, "frames");
                continue;
            }
            JsValue v = js_undefined();
            js_gc_protect(w.vm, &v);
            if (run(&w, pass ? deep3 : deep50, &v) == REJECTED && js_is_object(v) &&
                js_value_object(v)->obj_kind == JS_OBJ_ERROR) {
                JsErrorObject *e = error_of(v);
                bool is_kept = js_error_kept(v);
                if (is_kept)
                    kept++;
                else
                    made++;
                /* deep's 31 calls and the module under them, and Array.push's own frame on top
                 * when the refusal was the push's (as V8 shows it) */
                uint32_t want = pass ? 3 : is_kept ? 10 : 32;
                bool fits = e->frame_count == want || (!pass && !is_kept && e->frame_count == 33);
                if (e->stack_state != JS_STACK_FRAMES || !fits) {
                    if (wrong++ < 10)
                        fprintf(stderr, "limit %zu: %u frames in state %u, expected %u\n", limit,
                                (unsigned)e->frame_count, (unsigned)e->stack_state, (unsigned)want);
                }
            } else {
                wrong++;
            }
            js_gc_unprotect(w.vm, &v);
            world_close(&w, "frames");
        }
    }
    CHECK(wrong == 0);
    CHECK(kept > 5);
    CHECK(made > 100);
}


/* js_vm_set_heap_limit: a limit set after js_vm_new refuses growth past it, a native may lower it
 * mid-run, and 0 lifts it again */
static JsVm *limit_vm;
static size_t limit_to;
static bool lower_limit(JsContext *ctx, JsValue this_val, const JsValue *args, int argc, JsValue *result) {
    (void)ctx; (void)this_val; (void)args; (void)argc;
    js_vm_set_heap_limit(limit_vm, limit_to);
    *result = js_undefined();
    return true;
}

/* A host whose own memory comes out of the VM's share sets the limit after each of its calls: the
 * same one, or one a little lower. A collection since the call before moved the threshold from
 * where that call left it. */
static size_t share_step, share_calls, share_collections, share_threshold;
static bool set_share(JsContext *ctx, JsValue this_val, const JsValue *args, int argc, JsValue *result) {
    (void)ctx; (void)this_val; (void)args; (void)argc;
    if (share_calls++ && limit_vm->gc_threshold != share_threshold)
        share_collections++;
    limit_to -= share_step;
    js_vm_set_heap_limit(limit_vm, limit_to);
    share_threshold = limit_vm->gc_threshold;
    *result = js_undefined();
    return true;
}

static void test_set_limit(void) {
    World w;
    CHECK(world_open(&w, 0, false));
    JsValue v = js_undefined();
    js_gc_protect(w.vm, &v);
    static const char BIG[] = "const a = []; for (let i = 0; i < 20000; i++) a.push('x' + i); globalThis.keep = a;";
    CHECK(js_vm_heap_limit(w.vm) == 0);
    CHECK(run(&w, BIG, &v) == RAN);
    js_vm_set_heap_limit(w.vm, js_vm_held_bytes(w.vm) + 64 * 1024);
    CHECK(run(&w, "globalThis.more = []; for (let i = 0; i < 200000; i++) more.push('y' + i);", &v) == REJECTED);
    CHECK(message_is_oom(w.ctx, v));
    js_vm_set_heap_limit(w.vm, 0);
    CHECK(run(&w, "globalThis.more = []; for (let i = 0; i < 200000; i++) more.push('y' + i);", &v) == RAN);
    /* lowered from inside a run: the script's next growth is refused, and it can catch that */
    limit_vm = w.vm;
    limit_to = js_vm_held_bytes(w.vm) + 64 * 1024;
    JsValue fn = js_native_new(w.ctx, "lower", lower_limit, NULL);
    js_gc_protect(w.vm, &fn);
    static const uint16_t LOWER[] = { 'l', 'o', 'w', 'e', 'r' };
    CHECK(js_object_set(w.vm, js_context_globals(w.ctx), js_atom(w.vm, LOWER, 5), fn));
    CHECK(run(&w, "globalThis.more = null; lower(); let r = 'ran'; try { const b = []; for (let i = 0; i < 400000; i++) b.push('z' + i); } catch (e) { r = e.message; } if (r !== 'out of memory') throw new Error(r);", &v) == RAN);
    js_vm_set_heap_limit(w.vm, 0);
    js_gc_unprotect(w.vm, &fn);
    js_gc_unprotect(w.vm, &v);
    world_close(&w, "set_limit");
}

/* Setting the limit paces the collector by the room left, as the end of a collection does, and
 * not by the limit: with more than half the limit live, half the limit is a threshold already
 * passed, a collection at the next safe point, and the one after it paced above half the limit
 * again. A host that set its share after every call had the whole heap collected for each (a
 * build of 0.3 s took 19). */
static void test_set_limit_paces(void) {
    World w;
    CHECK(world_open(&w, 0, false));
    JsValue v = js_undefined();
    js_gc_protect(w.vm, &v);
    CHECK(run(&w, "const a = []; for (let i = 0; i < 100000; i++) a.push('x' + i); globalThis.keep = a;", &v) == RAN);
    js_gc_collect(w.vm);
    js_gc_collect(w.vm); /* twice: the chunks the first left empty go back at the second */
    size_t has = js_vm_held_bytes(w.vm), live = w.vm->bytes_live + w.vm->external_bytes;
    size_t limit = has + has / 8;
    CHECK(live > limit / 2); /* what this is about: most of the limit is live */
    /* no collection is due for it, and one is before the room is gone */
    js_vm_set_heap_limit(w.vm, limit);
    size_t paced = w.vm->gc_threshold;
    CHECK(paced > live);
    CHECK(paced <= live + (limit - (has - w.vm->pool_spare)) / 2);
    /* again with nothing used since: nothing changes; a higher limit does not put the cycle off */
    js_vm_set_heap_limit(w.vm, limit);
    CHECK(w.vm->gc_threshold == paced);
    js_vm_set_heap_limit(w.vm, limit * 2);
    CHECK(w.vm->gc_threshold == paced);
    /* less room brings it nearer, and no room makes it due: at once, and not twice */
    js_vm_set_heap_limit(w.vm, limit - has / 16);
    CHECK(w.vm->gc_threshold < paced && w.vm->gc_threshold > live);
    js_vm_set_heap_limit(w.vm, 1);
    CHECK(w.vm->gc_threshold == live);
    js_vm_set_heap_limit(w.vm, 1);
    CHECK(w.vm->gc_threshold == live);
    js_vm_set_heap_limit(w.vm, 0); /* lifted: the cycle stays where it was put */
    CHECK(w.vm->gc_threshold == live);
    js_gc_collect(w.vm);

    /* from inside a run, after every call: the same limit, then one that falls a little each time */
    JsValue fn = js_native_new(w.ctx, "share", set_share, NULL);
    js_gc_protect(w.vm, &fn);
    static const uint16_t SHARE[] = { 's', 'h', 'a', 'r', 'e' };
    CHECK(js_object_set(w.vm, js_context_globals(w.ctx), js_atom(w.vm, SHARE, 5), fn));
    limit_vm = w.vm;
    for (size_t step = 0; step <= 64; step += 64) {
        js_gc_collect(w.vm);
        js_gc_collect(w.vm);
        has = js_vm_held_bytes(w.vm);
        limit_to = has + has / 8;
        share_step = step;
        share_calls = share_collections = 0;
        CHECK(w.vm->bytes_live + w.vm->external_bytes > limit_to / 2);
        CHECK(run(&w, "let s = 0; for (let i = 0; i < 300; i++) { share(); s += [i, i].length; } if (s !== 600) throw new Error('s');", &v) == RAN);
        CHECK(share_calls == 300);
        if (share_collections > 1)
            fprintf(stderr, "  set_limit_paces: %zu collections in 300 calls (step %zu)\n", share_collections, step);
        CHECK(share_collections <= 1); /* was one for each */
        js_vm_set_heap_limit(w.vm, 0);
    }
    js_gc_unprotect(w.vm, &fn);
    js_gc_unprotect(w.vm, &v);
    world_close(&w, "set_limit_paces");
}

/* Reads make no key: a number key is looked up by its digits (it used to build the string, garbage
 * at once), and a key no object has is not put into the atom table. Measured from inside the run,
 * with collections out of the way, as the bytes the engine's data asks for. */
static JsVm *bytes_vm;
static bool native_bytes(JsContext *ctx, JsValue this_val, const JsValue *args, int argc, JsValue *result) {
    (void)ctx; (void)this_val; (void)args; (void)argc;
    *result = js_number((double)js_vm_allocated_bytes(bytes_vm));
    return true;
}

static double read_growth(const char *loop) {
    JsVmConfig cfg = {0};
    cfg.gc_threshold = (size_t)1 << 30; /* no collection during the loop */
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    bytes_vm = vm;
    static const uint16_t name[] = { 'b', 'y', 't', 'e', 's' };
    js_register_native(ctx, name, 5, native_bytes, NULL);
    char src[1024];
    snprintf(src, sizeof src,
             "const o = { 0: 'a', 1: 'b', 2: 'c', 3: 'd', x: 1 }; const f = function () {}; f[1] = 2;"
             "let s = 0; for (let i = 0; i < 1000; i++) { %s }" /* warm: the fiber and its frames */
             "const b0 = bytes(); for (let i = 0; i < 100000; i++) { %s } globalThis.grew = bytes() - b0;",
             loop, loop);
    World w = { .vm = vm, .ctx = ctx };
    JsValue v = js_undefined();
    js_gc_protect(vm, &v);
    double grew = -1;
    if (run(&w, src, &v) == RAN) {
        static const uint16_t g[] = { 'g', 'r', 'e', 'w' };
        JsValue gv = js_object_get(vm, js_context_globals(ctx), js_atom(vm, g, 4));
        grew = js_is_number(gv) ? js_get_number(gv) : -1;
    }
    js_gc_unprotect(vm, &v);
    js_vm_free(vm);
    return grew;
}

static void test_reads_make_no_key(void) {
    static const char *const loops[] = {
        "s += o[i & 3] === undefined ? 0 : 1;",       /* number keys it has */
        "s += o[i + 10] === undefined ? 0 : 1;",      /* number keys nothing has */
        "s += (i + 10) in o ? 1 : 0;",                /* the same through `in` */
        "s += o[1.5] === undefined ? 0 : 1;",         /* a fraction */
        "s += f[1] + (f[i + 10] === undefined ? 0 : 1);", /* a function's */
        "s += (5)[i] === undefined ? 0 : 1;",         /* a primitive's */
    };
    for (size_t i = 0; i < sizeof loops / sizeof loops[0]; i++) {
        double grew = read_growth(loops[i]);
        checks_run++;
        if (grew < 0 || grew > 64 * 1024) { /* the string per read was 3+ MB over 100000 reads */
            checks_failed++;
            fprintf(stderr, "FAIL reads allocate: %.0f bytes over 100000 reads of `%s`\n", grew, loops[i]);
        }
    }
}

/* The text of a message or a stack is put together in the VM's own memory: a block from the
 * embedder's allocator, counted against the heap limit (it was libc's, which a wasm host's limit
 * and a custom allocator never saw). Reading the stack of an error with a long message holds, at
 * its highest, the error's text, the block it is put together in and the string made of it: three
 * times the message, where the allocator used to see two. */
typedef struct {
    long now, peak;
} PeakAlloc;

static void *peak_realloc(void *ud, void *ptr, size_t old_size, size_t new_size) {
    PeakAlloc *pa = ud;
    if (new_size == 0) {
        if (ptr)
            pa->now -= (long)old_size;
        free(ptr);
        return NULL;
    }
    void *p = realloc(ptr, new_size);
    if (!p)
        return NULL;
    pa->now += (long)new_size - (long)old_size;
    if (pa->now > pa->peak)
        pa->peak = pa->now;
    return p;
}

static PeakAlloc *marked;
static long marked_at;
static bool native_mark(JsContext *ctx, JsValue this_val, const JsValue *args, int argc, JsValue *result) {
    (void)ctx; (void)this_val; (void)args; (void)argc;
    marked_at = marked->peak = marked->now;
    *result = js_undefined();
    return true;
}

static void test_text_is_counted(void) {
    enum { UNITS = 1 << 20 };
    PeakAlloc pa = {0, 0};
    JsVmConfig cfg = {0};
    cfg.realloc_fn = peak_realloc;
    cfg.alloc_ud = &pa;
    cfg.gc_threshold = (size_t)1 << 30; /* no collection in between */
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    marked = &pa;
    static const uint16_t name[] = { 'm', 'a', 'r', 'k' };
    js_register_native(ctx, name, 4, native_mark, NULL);
    World w = { .vm = vm, .ctx = ctx };
    JsValue v = js_undefined();
    js_gc_protect(vm, &v);
    CHECK(run(&w, "const e = new Error('x'.repeat(1 << 20)); mark(); globalThis.n = e.stack.length;", &v) == RAN);
    static const uint16_t nn[] = { 'n' };
    JsValue n = js_object_get(vm, js_context_globals(ctx), js_atom(vm, nn, 1));
    CHECK(js_is_number(n) && js_get_number(n) > UNITS);
    long rose = pa.peak - marked_at;
    checks_run++;
    if (rose < 3L * UNITS * 2) {
        checks_failed++;
        fprintf(stderr, "FAIL a stack's text is put together outside the allocator: it saw %ld bytes more, of %ld\n",
                rose, 3L * UNITS * 2);
    }
    js_gc_unprotect(vm, &v);
    js_vm_free(vm);
    CHECK(pa.now == 0); /* and every block of it given back at the size it was asked for */

    /* under a limit the text there is no room for is an out of memory, not memory beyond it */
    World lw;
    size_t floor = context_floor();
    CHECK(world_open(&lw, floor + 7 * (size_t)UNITS, false)); /* room for three of the message and not four */
    v = js_undefined();
    js_gc_protect(lw.vm, &v);
    CHECK(run(&lw, "const e = new Error('x'.repeat(1 << 20)); let r; try { r = e.stack.length; } catch (x) { r = String(x); } globalThis.r = r;", &v) == RAN);
    static const uint16_t rn[] = { 'r' };
    char text[512];
    CHECK(text_of(lw.ctx, js_object_get(lw.vm, js_context_globals(lw.ctx), js_atom(lw.vm, rn, 1)), text, sizeof text));
    CHECK(strcmp(text, "Error: out of memory") == 0);
    js_gc_unprotect(lw.vm, &v);
    world_close(&lw, "text under a limit");

    /* a message with what it names in it: js_error_fmt's blocks, balanced (world_close) */
    World fw;
    CHECK(world_open(&fw, 0, true));
    v = js_undefined();
    js_gc_protect(fw.vm, &v);
    CHECK(run(&fw, "let r = ''; for (let i = 0; i < 20; i++) { try { ({ a: 1 })['k'.repeat(i * 30)](); } catch (e) { r += e.message.length + ','; } }"
                   "try { null.x; } catch (e) { r += e.message; } globalThis.r = r;", &v) == RAN);
    CHECK(text_of(fw.ctx, js_object_get(fw.vm, js_context_globals(fw.ctx), js_atom(fw.vm, rn, 1)), text, sizeof text));
    CHECK(strstr(text, "Cannot read properties of null (reading 'x')") != NULL);
    js_gc_unprotect(fw.vm, &v);
    world_close(&fw, "formatted messages");
}

int main(void) {
    test_reserve();
    test_every_limit();
    test_caught();
    test_frames();
    test_set_limit();
    test_set_limit_paces();
    test_reads_make_no_key();
    test_text_is_counted();
    if (checks_failed) {
        fprintf(stderr, "%d of %d oom checks FAILED\n", checks_failed, checks_run);
        return 1;
    }
    printf("all %d oom checks passed\n", checks_run);
    return 0;
}
