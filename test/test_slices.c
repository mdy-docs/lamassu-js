/*
 * The dispatch loop is left and entered again every JsVm.slice instructions (advance_fiber in
 * js_interp.c), and the count that says when is the fuel's: a fiber's fuel is the current slice
 * of the budget, the rest waits in the context. None of that may show. A script must do the
 * same, stop at the same instruction of the same budget and leave the same remainder whatever
 * the slice, down to a slice of one instruction, where every instruction is a re-entry.
 *
 * Each script here runs with the loop never left (a slice no budget reaches: the reference),
 * and then with slices of 1, 2, 3, 7, 64, 1000 and the default, on several dozen budgets from 1
 * to more than the script needs, closest together around what it needs. What is compared: how
 * the module's promise ended and why, every value the script passed to mark() with the fuel
 * that was left at that call, and the fuel left when everything had run.
 *
 * Also here, as the same kind of claim (a script's cost is a property of the script): the cost
 * does not depend on what the thread did before the run.
 *
 * Includes the internal header (as test_pool.c does) to set the slice and to read the fuel.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lamassu.h"
#include "lamassu_compile.h"
#include "lamassu_internal.h"
#include "js_bytecode.h"

static int checks_run;
static int checks_failed;

#define NEVER UINT64_MAX /* a slice no budget is longer than: the loop is entered once */

typedef struct {
    int state;          /* of the module's promise: 1 fulfilled, 2 rejected */
    JsErrorCause cause; /* of what it was rejected with */
    uint64_t marks;     /* calls of mark() */
    uint64_t trail;     /* a hash of their arguments and of the fuel left at each */
    uint64_t left;      /* js_fuel_remaining when the run and its jobs were over */
    bool pending;       /* jobs left in the queue */
} Outcome;

static bool same(const Outcome *a, const Outcome *b) {
    return a->state == b->state && a->cause == b->cause && a->marks == b->marks &&
           a->trail == b->trail && a->left == b->left && a->pending == b->pending;
}

static Outcome *g_out;
static JsVm *g_vm;
static uint64_t g_interrupt_at; /* mark() number that sets the interrupt flag; 0 for none */

static void trail_add(Outcome *o, uint64_t v) {
    o->trail = (o->trail ^ v) * UINT64_C(0x100000001b3) + 0x9e3779b97f4a7c15u;
}

/* mark(x): the script's progress, and the fuel left as a native sees it */
static bool native_mark(JsContext *ctx, JsValue this_val, const JsValue *args, int argc,
                        JsValue *result) {
    (void)this_val;
    g_out->marks++;
    size_t n = 0;
    const uint16_t *u = argc > 0 ? js_string_units(args[0], &n) : NULL;
    if (u) { /* a string by what it says, not by where it is */
        for (size_t i = 0; i < n; i++)
            trail_add(g_out, u[i]);
    } else {
        trail_add(g_out, argc > 0 ? args[0].bits : 0);
    }
    trail_add(g_out, js_fuel_remaining(ctx));
    if (g_interrupt_at && g_out->marks == g_interrupt_at)
        js_vm_interrupt(g_vm);
    *result = js_undefined();
    return true;
}

static void *plain_realloc(void *ud, void *ptr, size_t old_size, size_t new_size) {
    (void)ud;
    (void)old_size;
    if (new_size == 0) {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, new_size);
}

/* SRC run as a module and its jobs, on BUDGET (0 for none), the loop left every SLICE */
static Outcome run(const char *src, uint64_t budget, uint64_t slice) {
    Outcome o = {0};
    JsVmConfig cfg = {.realloc_fn = plain_realloc};
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    vm->slice = slice;
    g_out = &o;
    g_vm = vm;
    static const uint16_t n_mark[] = {'m', 'a', 'r', 'k'};
    js_register_native(ctx, n_mark, 4, native_mark, NULL);
    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof *u);
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];
    const char *em = NULL;
    uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    free(u);
    if (!js_is_function(fn)) {
        fprintf(stderr, "FAIL: does not compile (%s): %s\n", em ? em : "?", src);
        checks_run++;
        checks_failed++;
        js_vm_free(vm);
        return o;
    }
    js_gc_protect(vm, &fn);
    js_context_set_fuel(ctx, budget); /* after the compile, which a budget would pay for too */
    JsValue p = js_run_module(ctx, fn);
    js_gc_protect(vm, &p);
    js_run_jobs(ctx);
    o.state = js_promise_state(p);
    if (o.state == 2)
        o.cause = js_error_cause(ctx, js_promise_result(p));
    o.left = js_fuel_remaining(ctx);
    o.pending = js_has_pending_jobs(ctx);
    checks_run++;
    if (ctx->fuel_rest != 0) { /* nothing of the turn is left behind in the context */
        checks_failed++;
        fprintf(stderr, "FAIL: fuel_rest %" PRIu64 " after the run (slice %" PRIu64 "): %s\n",
                ctx->fuel_rest, slice, src);
    }
    js_gc_unprotect(vm, &p);
    js_gc_unprotect(vm, &fn);
    js_vm_free(vm);
    return o;
}

static const uint64_t slices[] = {1, 2, 3, 7, 64, 1000, JS_SLICE};
#define N_SLICES (sizeof slices / sizeof slices[0])

static void compare(const char *name, uint64_t budget) {
    Outcome ref = run(name, budget, NEVER);
    for (size_t s = 0; s < N_SLICES; s++) {
        Outcome o = run(name, budget, slices[s]);
        checks_run++;
        if (!same(&ref, &o)) {
            checks_failed++;
            fprintf(stderr,
                    "FAIL: budget %" PRIu64 ", slice %" PRIu64 ": state %d cause %d marks %" PRIu64
                    " left %" PRIu64 "%s; unsliced: state %d cause %d marks %" PRIu64 " left %" PRIu64
                    "%s\n  %s\n",
                    budget, slices[s], o.state, (int)o.cause, o.marks, o.left,
                    o.trail == ref.trail ? "" : " (trail differs)", ref.state, (int)ref.cause,
                    ref.marks, ref.left, ref.pending ? " (jobs pending)" : "", name);
        }
    }
}

/* SRC on no budget and on budgets from 1 to past what it needs, at every slice */
static void sweep(const char *src) {
    const uint64_t big = UINT64_C(1) << 40;
    Outcome full = run(src, big, NEVER);
    uint64_t need = big - full.left; /* what the whole script costs */
    checks_run++;
    if (full.state != 1 || need < 50) {
        checks_failed++;
        fprintf(stderr, "FAIL: state %d, cost %" PRIu64 " on an ample budget: %s\n", full.state, need, src);
        return;
    }
    /* enough is enough, to the unit: the script ends on its cost plus one and not on its cost */
    Outcome exact = run(src, need + 1, NEVER), short1 = run(src, need, NEVER);
    checks_run++;
    if (exact.state != 1 || exact.left != 1 || (short1.state == 1 && !short1.pending && short1.marks == full.marks && short1.trail != 0 && short1.left > 1)) {
        checks_failed++;
        fprintf(stderr, "FAIL: cost %" PRIu64 " is not exact (state %d, left %" PRIu64 "): %s\n", need,
                exact.state, exact.left, src);
    }
    compare(src, 0);
    for (uint64_t b = 1; b <= 12; b++)
        compare(src, b);
    for (int i = 1; i < 24; i++) /* spread over the run, off any slice's multiple */
        compare(src, need * (uint64_t)i / 24 + (uint64_t)i % 5);
    for (uint64_t b = need > 6 ? need - 6 : 1; b <= need + 6; b++)
        compare(src, b);
    compare(src, need * 3);
    compare(src, big);
}

/* The interrupt flag, raised by the K-th mark(): the same stop at any slice */
static void interrupted(const char *src, uint64_t at, uint64_t budget) {
    g_interrupt_at = at;
    Outcome ref = run(src, budget, NEVER);
    checks_run++;
    /* Stopped there: no mark after it. In the module's own code that is the module's failure;
     * in a job after the module was over, the job's (the async function's promise, which nothing
     * here looks at). */
    if (ref.marks != at || (ref.state == 2 && ref.cause != JS_CAUSE_INTERRUPT)) {
        checks_failed++;
        fprintf(stderr, "FAIL: no interrupt at mark %" PRIu64 " (state %d cause %d marks %" PRIu64 "): %s\n",
                at, ref.state, (int)ref.cause, ref.marks, src);
    }
    for (size_t s = 0; s < N_SLICES; s++) {
        Outcome o = run(src, budget, slices[s]);
        checks_run++;
        if (!same(&ref, &o)) {
            checks_failed++;
            fprintf(stderr, "FAIL: interrupted at mark %" PRIu64 ", budget %" PRIu64 ", slice %" PRIu64
                            ": state %d cause %d marks %" PRIu64 " left %" PRIu64 ", unsliced %d %d %" PRIu64 " %" PRIu64 "\n",
                    at, budget, slices[s], o.state, (int)o.cause, o.marks, o.left, ref.state,
                    (int)ref.cause, ref.marks, ref.left);
        }
    }
    g_interrupt_at = 0;
}

/* ---- the cost is the script's own ----
 *
 * What natives do is counted in a per-thread total and charged to the running fiber every so
 * often (js_work). The total used to outlive the run: what the host allocated before a run, or
 * another context's script before its native called into this one, was charged to the next
 * fiber to run, up to several thousand units, so a script's cost depended on the thread's past. */

/* host allocations of N string units, in a VM of their own */
static void host_work(size_t n) {
    JsVmConfig cfg = {.realloc_fn = plain_realloc};
    JsVm *vm = js_vm_new(&cfg);
    uint16_t *u = calloc(n ? n : 1, sizeof *u);
    JsValue v = js_string_new(vm, u, n);
    (void)v;
    free(u);
    js_vm_free(vm);
}

static void cost_does_not_depend_on_the_past(void) {
    static const char *const src = "let s = '';\n"
                                   "for (let i = 0; i < 200; i++) s += 'abcdefgh'.repeat(i % 9);\n"
                                   "mark(s.length);\n"
                                   "mark(s.split('h').length);";
    const uint64_t big = UINT64_C(1) << 40;
    Outcome first = run(src, big, JS_SLICE);
    for (size_t n = 1; n < 70000; n = n * 3 + 1) {
        host_work(n);
        Outcome o = run(src, big, JS_SLICE);
        checks_run++;
        if (!same(&first, &o)) {
            checks_failed++;
            fprintf(stderr, "FAIL: after %zu units of the host's work the script cost %" PRIu64 ", not %" PRIu64 "\n",
                    n, big - o.left, big - first.left);
        }
    }
}

static JsContext *g_other; /* a second context of the VM */
static uint64_t g_other_cost;

/* other(f): F called in the other context, on a budget of its own */
static bool native_other(JsContext *ctx, JsValue this_val, const JsValue *args, int argc,
                         JsValue *result) {
    (void)ctx;
    (void)this_val;
    const uint64_t budget = UINT64_C(1) << 30;
    js_context_set_fuel(g_other, budget);
    JsValue r = js_undefined();
    if (argc < 1 || !js_call(g_other, args[0], js_undefined(), NULL, 0, &r))
        g_other_cost = 0;
    else
        g_other_cost = budget - js_fuel_remaining(g_other);
    *result = js_undefined();
    return true;
}

/* SRC in one context, whose native calls a function in another: {what the call cost the other
 * context, what the whole script cost this one} */
static void two_contexts(const char *src, uint64_t cost[2]) {
    JsVmConfig cfg = {.realloc_fn = plain_realloc};
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    g_other = js_context_new(vm);
    g_other_cost = 0;
    static const uint16_t n_other[] = {'o', 't', 'h', 'e', 'r'};
    js_register_native(ctx, n_other, 5, native_other, NULL);
    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof *u);
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];
    const char *em = NULL;
    uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    free(u);
    js_gc_protect(vm, &fn);
    const uint64_t budget = UINT64_C(1) << 30;
    js_context_set_fuel(ctx, budget);
    JsValue p = js_run_module(ctx, fn);
    js_gc_protect(vm, &p);
    js_run_jobs(ctx);
    cost[0] = js_promise_state(p) == 1 ? g_other_cost : 0;
    cost[1] = budget - js_fuel_remaining(ctx);
    js_gc_unprotect(vm, &p);
    js_gc_unprotect(vm, &fn);
    js_vm_free(vm);
}

static void cost_is_each_contexts_own(void) {
    /* the same call, after the caller has done none of the work natives count, and a lot */
    uint64_t base[2], lean[2], alone[2], busy[2];
    two_contexts("const f = () => 'xy'.repeat(100).length;", base);
    two_contexts("const f = () => 'xy'.repeat(100).length;\n"
                 "other(f);",
                 lean);
    two_contexts("const f = () => 'xy'.repeat(100).length;\n"
                 "let s = 'abcdefgh'.repeat(7000);",
                 alone);
    two_contexts("const f = () => 'xy'.repeat(100).length;\n"
                 "let s = 'abcdefgh'.repeat(7000);\n"
                 "other(f);",
                 busy);
    checks_run++;
    if (!lean[0] || lean[0] != busy[0]) {
        checks_failed++;
        fprintf(stderr, "FAIL: a call cost the other context %" PRIu64 " units, and %" PRIu64 " after its caller's work\n",
                lean[0], busy[0]);
    }
    /* And the caller pays for its own: the call adds the same to its cost wherever it is made
     * (to a unit: the count is in bytes' worth, eight to the unit, and is charged rounded down). */
    uint64_t call_lean = lean[1] - base[1], call_busy = busy[1] - alone[1];
    checks_run++;
    if (lean[1] <= base[1] || busy[1] <= alone[1] || call_lean + 1 < call_busy || call_busy + 1 < call_lean) {
        checks_failed++;
        fprintf(stderr, "FAIL: the call cost its caller %" PRIu64 " units, and %" PRIu64 " after the caller's work\n",
                call_lean, call_busy);
    }
    /* What it takes to enter the function is the callee's too: the fiber is set up after the
     * count has become the other context's, not before, on the caller's. The first call there
     * allocates the fiber, some hundreds of units, and the context keeps it: the second, of a
     * function of three instructions, costs the other context those and the entry, and the
     * caller only the instructions that call the native, both times. */
    uint64_t none[2], once[2], twice[2];
    two_contexts("const f = () => 0;", none);
    two_contexts("const f = () => 0;\nother(f);", once);
    two_contexts("const f = () => 0;\nother(f); other(f);", twice);
    const uint64_t enter = JS_WORK_ENTER / JS_WORK_PER_FUEL;
    checks_run++;
    if (once[0] < enter + 100 || twice[0] < enter + 1 || twice[0] > enter + 8 || once[1] <= none[1] ||
        once[1] - none[1] > 8 || twice[1] - once[1] != once[1] - none[1]) {
        checks_failed++;
        fprintf(stderr,
                "FAIL: an empty function cost the other context %" PRIu64 " units, then %" PRIu64
                ", and its caller %" PRIu64 ", then %" PRIu64 "\n",
                once[0], twice[0], once[1] - none[1], twice[1] - once[1]);
    }
}

int main(void) {
    cost_does_not_depend_on_the_past();
    cost_is_each_contexts_own();
    /* loops and calls: the loop's own count */
    sweep("function f(a, b) { return a + b; }\n"
          "let s = 0;\n"
          "for (let i = 0; i < 300; i++) { s = f(s, i); if (i % 50 === 0) mark(s); }\n"
          "mark(s);");
    /* natives that call back: a fiber under a fiber, each drawing on the same remainder */
    sweep("const a = [];\n"
          "for (let i = 0; i < 40; i++) a.push((i * 7919) % 41);\n"
          "const b = a.map(x => x * 2).filter(x => x % 3).sort((x, y) => { mark(x); return x - y; });\n"
          "mark(b.reduce((t, x) => t + [x, x].map(y => y + 1).length, 0));\n"
          "mark(b.join());");
    /* async functions: callees the loop takes on, fibers parked and resumed, jobs */
    sweep("let n = 0;\n"
          "async function leaf(i) { n += i; await null; n += 1; mark(n); return i; }\n"
          "async function mid(i) { const r = await leaf(i); for (let k = 0; k < 20; k++) n += k; return r + await leaf(i + 1); }\n"
          "function tick(i) { mark(i); if (i < 12) Promise.resolve(i + 1).then(tick); }\n"
          "tick(0);\n"
          "const all = Promise.all([mid(1), mid(2), mid(3)]).then(v => mark(v.join()));\n"
          "for (let i = 0; i < 30; i++) n += i;\n"
          "mark(n);\n"
          "await all;\n"
          "mark(n);");
    /* a native's own work, charged in the middle of a slice and across several: allocation,
     * hashing and copying (the work debt), a search, a sort's comparisons, a regexp's steps (as
     * many as the fuel left buys), BigInt arithmetic */
    sweep("let s = 'ab'.repeat(3000);\n"
          "mark(s.length);\n"
          "mark(s.indexOf('ba'.repeat(900) + 'x'));\n"
          "mark(s.split('b').length);\n"
          "mark(/(a+b)+c/.test(s.slice(0, 400)));\n"
          "mark(s.replace(/ab/g, 'c').length);\n"
          "const big = [];\n"
          "for (let i = 0; i < 400; i++) big.push((i * 7919) % 401);\n"
          "big.sort();\n"
          "mark(big[17]);\n"
          "let f = 1n;\n"
          "for (let i = 1n; i < 120n; i++) f *= i;\n"
          "mark(String(f).length);");
    /* the budget's error, caught: thrown again at once, at any slice */
    sweep("let n = 0;\n"
          "function spin(k) { for (let i = 0; i < k; i++) n++; }\n"
          "try { spin(200); mark(1); } catch (e) { mark(2); spin(1000); mark(3); } finally { mark(4); }\n"
          "try { [1, 2, 3].forEach(x => { try { spin(100 * x); } catch (e) { mark(5); } }); } catch (e) { mark(6); }\n"
          "mark(n);");

    static const char *const loops = "let n = 0;\n"
                                     "async function a() { for (let i = 0; i < 40; i++) { await null; mark(i); } }\n"
                                     "a();\n"
                                     "for (let i = 0; i < 20; i++) { [1, 2].forEach(x => { n += x; mark(n); }); }\n";
    for (uint64_t at = 1; at <= 60; at += 7) {
        interrupted(loops, at, 0);
        interrupted(loops, at, 100000);
    }

    if (checks_failed) {
        fprintf(stderr, "%d/%d slice checks FAILED\n", checks_failed, checks_run);
        return 1;
    }
    printf("all %d slice checks passed\n", checks_run);
    return 0;
}
