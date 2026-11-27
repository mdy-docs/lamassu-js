/*
 * What a builtin does in one call is paid for in fuel, and stops when the fuel does.
 *
 * Fuel is one unit an instruction, and one instruction can enter a native that walks a 64M-unit
 * string or moves a million elements: that work is charged as what its time would buy in
 * instructions (lamassu_internal.h, "work"). Two things are claimed of every builtin whose work
 * grows with its input, and checked here for each of them at a size N and at ten times N:
 *
 *   - the charge grows with the work: ten times the input costs at least five times the fuel,
 *     wherever it takes three times the time. A native that scans its input for nothing fails
 *     this at once (its cost is the call's few instructions at any size), which is how
 *     parseFloat of a million digits, startsWith, trim and Map.prototype.delete were found;
 *
 *   - a budget smaller than the call's cost stops the call, in time in proportion to the
 *     budget: entered on its last unit, a call returns at once and not when its work is done.
 *     Each call is made on budgets of 1 to 12 units (one of which is the native entered on the
 *     last one) and on a quarter, a half and three quarters of its cost. This one is a matter
 *     of time, so it is measured against the same call's own time on an ample budget and with
 *     room: what fails it is a call that runs to its end, not one that is a little late.
 *
 * WORK_TABLE=1 in the environment prints every case's numbers (fuel at both sizes, time for a
 * unit of fuel, the longest a spent budget ran on), which is also the calibration's record:
 * a unit should buy about what an instruction costs, a few nanoseconds.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lamassu.h"
#include "lamassu_compile.h"
#include "lamassu_internal.h"
#include "js_bytecode.h"

static int checks_run;
static int checks_failed;
static bool table;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static JsValue g_kept; /* the function a case's script handed to keep() */

static bool native_keep(JsContext *ctx, JsValue this_val, const JsValue *args, int argc,
                        JsValue *result) {
    (void)ctx;
    (void)this_val;
    g_kept = argc > 0 ? args[0] : js_undefined();
    *result = js_undefined();
    return true;
}

typedef struct {
    const char *setup; /* statements, $N for the size */
    const char *op;    /* the body of the function that is called, $N for the size */
    uint32_t n;        /* the smaller size; the larger is ten times it */
} Case;

/* DST = SRC with every $N replaced by N */
static void subst(char *dst, size_t cap, const char *src, uint32_t n) {
    size_t o = 0;
    for (size_t i = 0; src[i] && o + 16 < cap; i++) {
        if (src[i] == '$' && src[i + 1] == 'N') {
            o += (size_t)snprintf(dst + o, cap - o, "%" PRIu32, n);
            i++;
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

typedef struct {
    bool ok;        /* the case ran */
    uint64_t cost;  /* fuel of one call on an ample budget */
    uint64_t time;  /* its time, ns: the shortest of three */
    uint64_t over;  /* the longest a call on a budget below its cost ran past its share, ns */
    uint64_t over_k; /* the budget of that call */
    bool not_budget; /* a call below its cost ended otherwise than with the budget's error */
} Measure;

#define AMPLE (UINT64_C(1) << 50)

/* The share of the call's time a budget of K buys, with room: four times its proportion, an
 * eighth of the call and a millisecond. */
static uint64_t allowed(const Measure *m, uint64_t k) {
    double share = m->cost ? (double)k / (double)m->cost : 1.0;
    return (uint64_t)((double)m->time * (4.0 * share + 0.125)) + 1000000u;
}

static Measure measure(const Case *c, uint32_t n, bool spend) {
    Measure m = {0};
    char setup[1024], op[512], src[2048];
    subst(setup, sizeof setup, c->setup, n);
    subst(op, sizeof op, c->op, n);
    snprintf(src, sizeof src, "%s\nkeep(() => { %s });", setup, op);
    JsVm *vm = js_vm_new(NULL);
    JsContext *ctx = js_context_new(vm);
    static const uint16_t n_keep[] = {'k', 'e', 'e', 'p'};
    js_register_native(ctx, n_keep, 4, native_keep, NULL);
    g_kept = js_undefined();
    js_gc_protect(vm, &g_kept);
    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof *u);
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];
    const char *em = NULL;
    uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    free(u);
    JsValue p = js_undefined();
    js_gc_protect(vm, &fn);
    js_gc_protect(vm, &p);
    if (js_is_function(fn)) {
        p = js_run_module(ctx, fn);
        js_run_jobs(ctx);
    }
    if (!js_is_function(fn) || js_promise_state(p) != 1 || !js_is_function(g_kept)) {
        fprintf(stderr, "FAIL: the case does not set up (%s): %s\n", em ? em : "run", src);
        goto done;
    }
    m.time = UINT64_MAX;
    for (int i = 0; i < 3; i++) {
        JsValue r;
        js_context_set_fuel(ctx, AMPLE);
        uint64_t t0 = now_ns();
        bool ok = js_call(ctx, g_kept, js_undefined(), NULL, 0, &r);
        uint64_t dt = now_ns() - t0;
        js_run_jobs(ctx);
        if (!ok) {
            fprintf(stderr, "FAIL: the call throws on an ample budget: %s\n", src);
            goto done;
        }
        m.cost = AMPLE - js_fuel_remaining(ctx); /* the last: the fiber pool and the caches warm */
        if (dt < m.time)
            m.time = dt;
    }
    m.ok = true;
    if (spend) {
        uint64_t ks[16];
        int nk = 0;
        for (uint64_t k = 1; k <= 12; k++)
            ks[nk++] = k;
        ks[nk++] = m.cost / 4;
        ks[nk++] = m.cost / 2;
        ks[nk++] = m.cost - m.cost / 4;
        for (int i = 0; i < nk; i++) {
            uint64_t k = ks[i];
            if (k == 0 || k >= m.cost)
                continue;
            uint64_t best = UINT64_MAX;
            for (int rep = 0; rep < 3; rep++) { /* the shortest of up to three: the machine has other work */
                JsValue r;
                /* The garbage of the calls before is collected first: a collection that falls
                 * due inside this call is their work, paid for by their allocations, and over a
                 * heap of millions of elements it was all of the 5 ms such a call ran past a
                 * budget of one unit. What is timed is what the call itself does. */
                js_gc_collect(vm);
                js_context_set_fuel(ctx, k);
                uint64_t t0 = now_ns();
                bool ok = js_call(ctx, g_kept, js_undefined(), NULL, 0, &r);
                uint64_t dt = now_ns() - t0;
                /* The budget's error, or a return on the last unit: a call whose shortfall is less
                 * than the work not yet settled comes back, with nothing left to go on with. */
                if (ok ? js_fuel_remaining(ctx) > 1 : js_error_cause(ctx, r) != JS_CAUSE_BUDGET)
                    m.not_budget = true;
                js_run_jobs(ctx);
                if (dt < best)
                    best = dt;
                if (best <= allowed(&m, k))
                    break;
            }
            uint64_t share = allowed(&m, k) - 1000000u - m.time / 8;
            uint64_t past = best > share ? best - share : 0;
            if (past > m.over) {
                m.over = past;
                m.over_k = k;
            }
        }
        js_context_set_fuel(ctx, 0);
    }
done:
    js_gc_unprotect(vm, &p);
    js_gc_unprotect(vm, &fn);
    js_gc_unprotect(vm, &g_kept);
    js_vm_free(vm);
    return m;
}

static void check(const Case *c) {
    Measure a = measure(c, c->n, false);
    Measure b = measure(c, c->n * 10, true);
    checks_run += 3;
    if (!a.ok || !b.ok) {
        checks_failed += 3;
        return;
    }
    /* A case whose time does not grow has nothing to charge for: what it does is not in
     * proportion to its input after all (a string's hash is kept, a frozen object knows it). */
    bool grows = b.cost >= a.cost * 5 || b.time < 20000u || b.time < a.time * 3;
    bool stops = b.over <= b.time / 8 + 1000000u;
    if (!grows)
        checks_failed++;
    if (!stops)
        checks_failed++;
    if (b.not_budget)
        checks_failed++;
    if (table || !grows || !stops || b.not_budget)
        fprintf(stderr, "%s%s%s %-58s %9" PRIu64 " %10" PRIu64 " x%-5.1f %9.1f us %7.2f ns/unit  over %8.1f us at %" PRIu64 "\n",
                grows ? "    " : "FLAT", stops ? "    " : " RAN", b.not_budget ? " ERR" : "    ", c->op,
                a.cost, b.cost, a.cost ? (double)b.cost / (double)a.cost : 0.0, (double)b.time / 1e3,
                b.cost ? (double)b.time / (double)b.cost : 0.0, (double)b.over / 1e3, b.over_k);
}

#define STR "const s = 'x'.repeat($N), s2 = 'x'.repeat($N), y = s + 'y';"
#define SPACES "const sp = ' '.repeat($N), spx = sp + 'x' + sp;"
#define DIGITS "const d = '1'.repeat($N), dd = '0.' + d, hx = '0x' + d;"
#define NUMS "const a = []; for (let k = 0; k < $N; k++) a.push(k);"
#define STRS "const a = 'x'.repeat($N).split('');"
#define OBJ "const o = {}; for (let k = 0; k < $N; k++) o['k' + k] = k; const t = Object.assign({}, o);"
#define MAP "const m = new Map(); for (let k = 0; k < $N; k++) m.set('k' + k, k); let i = 0;"
#define SET "const st = new Set(), s2 = new Set(), s3 = new Set(); for (let k = 0; k < $N; k++) { st.add(k); s2.add(k + 1); s3.add(-1 - k); } let i = 0;"

static const Case cases[] = {
    /* strings: made, copied, joined */
    {"", "'x'.repeat($N);", 400000},
    {"", "'abc'.repeat($N);", 200000},
    {"", "'x'.padStart($N);", 400000},
    {"", "'x'.padEnd($N, 'ab');", 400000},
    {STR, "s + 'y';", 400000},
    {STR, "s.concat(s2);", 400000},
    {STR, "`${s}-${s2}`;", 400000},
    {STR, "s.slice(1);", 400000},
    {STR, "s.substring(1);", 400000},
    {STR, "s.substr(1);", 400000},
    {STR, "s.toUpperCase();", 100000},
    {STR, "s.toLowerCase();", 400000},
    {STR, "s.big();", 400000},
    {STR, "s.normalize('NFD');", 400000},
    {STR, "s.toWellFormed();", 400000},
    {STR, "new Error(s).message;", 400000},
    {STR, "String(new Error(s));", 400000},
    /* strings: scanned */
    {STR, "s.isWellFormed();", 400000},
    {STR, "s.indexOf('y');", 2000000},
    {STR, "s.lastIndexOf('y');", 2000000},
    {STR, "s.includes('xy');", 2000000},
    {STR, "s.startsWith(s2);", 2000000},
    {STR, "s.endsWith(s2);", 2000000},
    {STR, "s === s2;", 2000000},
    {STR, "s < s2;", 2000000},
    {STR, "y.indexOf(s2 + 'y');", 400000},
    {STR, "const o = {}; o[s];", 400000},
    {SPACES, "sp.trim();", 1000000},
    {SPACES, "sp.trimStart();", 1000000},
    {SPACES, "sp.trimEnd();", 1000000},
    {SPACES, "spx.trim();", 1000000},
    {STR, "s.split('');", 40000},
    {STR, "s.split('y');", 400000},
    {STR, "s.replace('y', 'z');", 400000},
    {STR, "s.replaceAll('x', 'y');", 100000},
    {STR, "s.replaceAll('x', '');", 300000}, /* nothing is copied for a match */
    {STR, "s.replaceAll('y', 'z');", 400000},
    {STR, "[...s];", 40000},
    {STR, "Array.from(s);", 40000},
    {STR, "RegExp.escape(s);", 100000},
    /* strings: through a regular expression */
    {STR, "/y/.test(s);", 100000},
    {STR, "/x+$/.test(s);", 10000},
    {STR, "s.search(/y/);", 100000},
    {STR, "s.replace(/x/g, 'y');", 40000},
    {STR, "s.match(/x/g);", 40000},
    {STR, "s.split(/y/);", 100000},
    /* regular expressions: made, and matched for the first time */
    {"", "for (let k = 0; k < $N; k++) new RegExp('a+b');", 2000},
    {"", "for (let k = 0; k < $N; k++) /a+b/.test('xaab');", 2000},
    {"", "for (let k = 0; k < $N; k++) /[a-z]+@[a-z]+\\.com/.test('to bob@example.com now');", 2000},
    {"", "for (let k = 0; k < $N; k++) /(?<y>\\d{4})-(?<m>\\d\\d)/.exec('on 2026-11');", 2000},
    {"", "for (let k = 0; k < $N; k++) /^(?:(?=a)a|b)*$/.test('abab');", 2000},
    /* one pattern kept and matched again: the match alone, with no result, with one, and
     * with choices that fail */
    {"const re = /a+b/;", "for (let k = 0; k < $N; k++) re.test('xaab');", 20000},
    {"const re = /(?<y>\\d{4})-(?<m>\\d\\d)/;",
     "for (let k = 0; k < $N; k++) re.exec('on 2026-11');", 20000},
    {"const re = /^[a-z]+$/, t = 'abcdefgh'.repeat($N);", "re.test(t);", 10000},
    {"const re = /^(?:abcdefgh)+$/, t = 'abcdefgh'.repeat($N);", "re.test(t);", 20000},
    {"const re = /^(?:a|ab|b)*c$/, t = 'ab'.repeat($N) + 'c';", "re.test(t);", 20000},
    {"const re = /^(a|b)*?c/, t = 'ab'.repeat($N) + 'c';", "re.test(t);", 20000},
    {"const re = /\\d{4}-\\d\\d/, t = 'ab 12 '.repeat($N) + '2026-11';", "re.test(t);", 20000},
    /* strings: to and from other text */
    {STR, "encodeURIComponent(s);", 400000},
    {STR, "encodeURI(s);", 400000},
    {STR, "decodeURIComponent(s);", 400000},
    {STR, "decodeURI(s);", 400000},
    {STR, "escape(s);", 400000},
    {STR, "unescape(s);", 400000},
    {STR, "JSON.stringify(s);", 400000},
    {STR "const j = JSON.stringify(s);", "JSON.parse(j);", 400000},
    /* strings: to numbers */
    {DIGITS, "Number(d);", 100000},
    {DIGITS, "+d;", 100000},
    {DIGITS, "d * 1;", 100000},
    {DIGITS, "d == 1;", 100000},
    {DIGITS, "d < 5;", 100000},
    {DIGITS, "Number(dd);", 100000},
    {DIGITS, "Number(hx);", 100000},
    {DIGITS, "parseFloat(d);", 100000},
    {DIGITS, "parseFloat(dd);", 100000},
    {DIGITS, "parseInt(d);", 100000},
    {DIGITS, "parseInt(d, 16);", 100000},
    {DIGITS, "Number.parseFloat(d);", 100000},
    {DIGITS, "Math.max(d);", 100000},
    {DIGITS, "isNaN(d);", 100000},
    {DIGITS, "new Date(d);", 100000},
    {DIGITS, "Date.parse(d);", 100000},
    {DIGITS, "BigInt(d);", 3000},
    {DIGITS, "JSON.parse(d);", 100000},
    {DIGITS, "JSON.parse(dd);", 100000},
    {SPACES "const js = sp + '1' + sp;", "JSON.parse(js);", 1000000},
    {SPACES, "Number(sp);", 1000000},
    {SPACES, "parseInt(spx);", 1000000},
    {SPACES, "parseFloat(spx);", 1000000},
    /* arrays: scanned and moved */
    {NUMS, "a.indexOf(-1);", 300000},
    {NUMS, "a.lastIndexOf(-1);", 300000},
    {NUMS, "a.includes(-1);", 300000},
    {NUMS, "a.slice();", 300000},
    {NUMS, "a.concat(a);", 300000},
    {NUMS, "[...a];", 300000},
    {NUMS, "Array.from(a);", 300000},
    {NUMS, "Array.of(...a);", 300000},
    {NUMS, "a.toReversed();", 300000},
    {NUMS, "a.toSorted((x, y) => x - y);", 20000},
    {NUMS, "a.toSpliced(0, 1);", 300000},
    {NUMS, "a.with(0, 1);", 300000},
    {NUMS, "a.reverse();", 300000},
    {NUMS, "a.fill(1);", 300000},
    {NUMS, "a.copyWithin(1, 0);", 300000},
    {NUMS, "a.shift(); a.push(1);", 300000},
    {NUMS, "a.unshift(1); a.pop();", 300000},
    {NUMS, "a.splice(1, 1, 7);", 300000},
    {NUMS, "a.splice(1, 1); a.push(1);", 300000},
    {NUMS, "a.flat();", 300000},
    {NUMS, "a.sort((x, y) => x - y);", 20000},
    {NUMS, "a.sort();", 10000},
    {NUMS, "a.join('');", 100000},
    {NUMS, "a.join();", 100000},
    {NUMS, "String(a);", 100000},
    {STRS, "a.join('');", 100000},
    {"const a = []; for (let k = 0; k < $N; k++) a.push(undefined);", "a.join('');", 1000000}, /* nor for these */
    {STRS, "a.join(', ');", 100000},
    {STRS, "a.sort();", 20000},
    {NUMS, "Math.max(...a);", 300000},
    {NUMS, "Math.min(...a);", 300000},
    {NUMS, "Math.hypot(...a);", 300000},
    {NUMS, "String.fromCharCode(...a);", 300000},
    {NUMS, "String.fromCodePoint(...a);", 100000},
    {NUMS "const f = (...r) => r.length;", "f(...a);", 300000},
    {NUMS "const f = (...r) => r.length;", "f.apply(null, a);", 300000},
    {NUMS "const f = (x) => x;", "f.call(null, ...a);", 300000},
    {NUMS "const f = (x) => x;", "f.bind(null, ...a);", 300000},
    {NUMS, "const [x, ...rest] = a;", 300000},
    {NUMS, "new Set(a);", 30000},
    {NUMS, "a.values().toArray();", 100000},
    {NUMS, "a.values().drop($N - 1).toArray();", 100000},
    {NUMS, "Iterator.from(a).take($N).toArray();", 100000},
    {NUMS, "Promise.all(a);", 30000},
    {NUMS, "JSON.stringify(a);", 100000},
    {NUMS "const j = JSON.stringify(a);", "JSON.parse(j);", 30000},
    /* arrays: a callback an element */
    {NUMS, "a.forEach((x) => x);", 30000},
    {NUMS, "a.map((x) => x);", 30000},
    {NUMS, "a.filter((x) => true);", 30000},
    {NUMS, "a.find((x) => false);", 30000},
    {NUMS, "a.findLastIndex((x) => false);", 30000},
    {NUMS, "a.every((x) => true);", 30000},
    {NUMS, "a.reduce((p, x) => p + x, 0);", 30000},
    {NUMS, "a.flatMap((x) => x);", 30000},
    {NUMS, "Array.from(a, (x) => x);", 30000},
    {NUMS, "Object.groupBy(a, (x) => x & 7);", 30000},
    {NUMS, "Map.groupBy(a, (x) => x & 7);", 30000},
    {NUMS, "a.values().map((x) => x).toArray();", 30000},
    {NUMS, "a.values().reduce((p, x) => p + x, 0);", 30000},
    /* objects */
    {OBJ, "Object.keys(o);", 20000},
    {OBJ, "Object.values(o);", 20000},
    {OBJ, "Object.entries(o);", 20000},
    {OBJ, "Object.getOwnPropertyNames(o);", 20000},
    {OBJ, "Object.getOwnPropertyDescriptors(o);", 20000},
    {OBJ, "Object.assign({}, o);", 20000},
    {OBJ, "Object.assign(t, o);", 20000},
    {OBJ, "({ ...o });", 20000},
    {OBJ, "const { k0, ...rest } = o;", 20000},
    {OBJ, "Object.isFrozen(o);", 20000},
    {OBJ, "Object.isSealed(o);", 20000},
    {OBJ "const fz = Object.freeze(Object.assign({}, o));", "Object.isFrozen(fz);", 20000},
    {OBJ, "Object.freeze(Object.assign({}, o));", 20000},
    {OBJ, "JSON.stringify(o);", 20000},
    {OBJ "const j = JSON.stringify(o);", "JSON.parse(j);", 20000},
    {OBJ "const e = Object.entries(o);", "Object.fromEntries(e);", 20000},
    {OBJ "const e = Object.entries(o);", "new Map(e);", 20000},
    {OBJ "const ds = Object.getOwnPropertyDescriptors(o);", "Object.defineProperties({}, ds);", 20000},
    {OBJ "const ds = Object.getOwnPropertyDescriptors(o);", "Object.create(null, ds);", 20000},
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p);", "for (let k = 0; k < 100; k++) p.missing;", 1000},
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p);", "for (let k = 0; k < 100; k++) 'missing' in p;", 1000},
    {"let p = {}; const q = p; for (let k = 0; k < $N; k++) p = Object.create(p);", "for (let k = 0; k < 100; k++) q.isPrototypeOf(p);", 1000},
    /* a prototype set: the walk of the new chain for a cycle */
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p); const pp = Object.getPrototypeOf(p), o = {};",
     "for (let k = 0; k < 100; k++) Object.setPrototypeOf(o, k & 1 ? p : pp);", 1000},
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p); const pp = Object.getPrototypeOf(p), o = {};",
     "for (let k = 0; k < 100; k++) o.__proto__ = k & 1 ? p : pp;", 1000},
    /* every walk of a chain: a write (whether a setter or a read-only property is up there), the
     * operators, the builtins that ask what a value inherits from */
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p); const o = Object.create(p); o.x = 0;", "for (let k = 0; k < 100; k++) o.x = k;", 1000},
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p); const o = Object.create(p);", "for (let k = 0; k < 100; k++) { delete o.x; o.x = k; }", 1000},
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p); function F() {}", "for (let k = 0; k < 100; k++) p instanceof F;", 1000},
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p);", "for (let k = 0; k < 100; k++) Object.prototype.toString.call(p);", 1000},
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p);", "for (let k = 0; k < 100; k++) Array.from(p);", 1000},
    {"let p = {}; for (let k = 0; k < $N; k++) p = Object.create(p);", "for (let k = 0; k < 100; k++) Error.prototype.toString.call(p);", 1000},
    {"let p = new Error('m'); for (let k = 0; k < $N; k++) p = Object.create(p);", "for (let k = 0; k < 100; k++) p.stack;", 1000},
    {"const leaf = function () {}; let cur = leaf; for (let k = 0; k < $N; k++) { const g = function () {}; Object.setPrototypeOf(cur, g); cur = g; }", "for (let k = 0; k < 100; k++) leaf.missing;", 1000},
    {"const leaf = function () {}; let cur = leaf; for (let k = 0; k < $N; k++) { const g = function () {}; Object.setPrototypeOf(cur, g); cur = g; }", "for (let k = 0; k < 100; k++) 'missing' in leaf;", 1000},
    {"const leaf = function () {}; let cur = leaf; for (let k = 0; k < $N; k++) { const g = function () {}; Object.setPrototypeOf(cur, g); cur = g; }", "for (let k = 0; k < 100; k++) { delete leaf.z; leaf.z = k; }", 1000},
    {"const leaf = function () {}; let cur = leaf; for (let k = 0; k < $N; k++) { const g = function () {}; Object.setPrototypeOf(cur, g); cur = g; }", "for (let k = 0; k < 100; k++) leaf instanceof Object;", 1000},
    {"const leaf = function () {}; let cur = leaf; for (let k = 0; k < $N; k++) { const g = function () {}; Object.setPrototypeOf(cur, g); cur = g; } const a = [1]; a.constructor = leaf;", "for (let k = 0; k < 100; k++) a.slice();", 1000},
    {"const o = { k: 1 };", "for (let k = 0; k < $N; k++) { delete o.k; o.k = 1; }", 3000},
    /* maps and sets */
    {MAP, "new Map(m);", 20000},
    {MAP, "[...m];", 20000},
    {MAP, "[...m.keys()];", 20000},
    {MAP, "m.forEach((v) => v);", 20000},
    {MAP, "const c = new Map(m); for (const k of m.keys()) c.delete(k);", 20000},
    {MAP, "m.clear();", 100000},
    {"const big = new Map([[1, 1]]), its = [], c = new Map(); for (let k = 0; k < $N; k++) its.push(big.keys());",
     "c.clear(); for (let k = 0; k < 16; k++) c.set(k, k); for (let k = 0; k < 16; k++) c.delete(k); its.length;", 100000},
    /* and over the collection itself, whose compaction and clear move each of them */
    {"const c = new Map(), its = []; for (let k = 0; k < $N; k++) its.push(c.keys());",
     "c.clear(); for (let k = 0; k < 16; k++) c.set(k, k); for (let k = 0; k < 16; k++) c.delete(k); its.length;", 100000},
    {"const c = new Set(), its = []; for (let k = 0; k < $N; k++) its.push(c.values());",
     "c.clear(); for (let k = 0; k < 16; k++) c.add(k); for (let k = 0; k < 16; k++) c.delete(k); its.length;", 100000},
    {"const c = new Map(), its = []; for (let k = 0; k < $N; k++) its.push(c.keys());",
     "c.set(1, 1); c.clear(); its.length;", 100000},
    {"const c = new Set(), its = []; for (let k = 0; k < $N; k++) its.push(c.values());",
     "c.add(1); c.clear(); its.length;", 100000},
    {"const big = new Map([[1, 1]]), its = [], c = new Map(); for (let k = 0; k < $N; k++) its.push(big.keys());",
     "c.set(1, 1); c.clear(); its.length;", 100000},
    {MAP, "const c = new Map(m); c.clear();", 20000},
    {SET, "new Set(st);", 20000},
    {SET, "[...st];", 20000},
    {SET, "const c = new Set(st); for (const k of st) c.delete(k);", 20000},
    {SET, "st.clear();", 100000},
    {SET, "const c = new Set(st); for (const k of c) if (k & 1) c.delete(k);", 20000},
    {SET, "st.union(s2);", 20000},
    {SET, "st.intersection(s2);", 20000},
    {SET, "st.difference(s2);", 20000},
    {SET, "st.symmetricDifference(s2);", 20000},
    {SET, "st.isSubsetOf(st);", 20000},
    {SET, "st.isSupersetOf(st);", 20000},
    {SET, "st.isDisjointFrom(new Set([-1]));", 20000},
    {SET, "st.isDisjointFrom(s3);", 20000},
    /* weak tables */
    {"const w = new WeakMap(), ks = []; for (let k = 0; k < $N; k++) { const o = {}; ks.push(o); w.set(o, k); }",
     "for (let k = 0; k < 64; k++) { w.delete(ks[k]); w.set(ks[k], k); }", 20000},
    {"const f = new FinalizationRegistry(() => {}), ks = [], tok = {}; for (let k = 0; k < $N; k++) { const o = {}; ks.push(o); f.register(o, k, o); }",
     "f.unregister(tok); ks.length;", 20000},
    /* registrations whose targets die as they are made, all under one token: unregistering takes
     * the dead ones out in one pass */
    {"const f = new FinalizationRegistry(() => {}), tok = {};",
     "for (let k = 0; k < $N; k++) f.register({}, k, tok); f.unregister(tok);", 20000},
    /* Values made in a loop, which is where JS_WORK_ALLOC is read off: the first row is the loop
     * with nothing made, and the rest are it and an allocation or two each time round. */
    {"let v;", "for (let k = 0; k < $N; k++) v = k;", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = {};", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = { a: k, b: k, c: k };", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = [];", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = [k, k, k];", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = () => k;", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = 'a' + k;", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = new Map();", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = [k].map((x) => x);", 100000},
    {"let v; const a = [];", "a.length = 0; for (let k = 0; k < $N; k++) a.push({ x: k });", 100000},
    {"let v; const a = [];", "a.length = 0; for (let k = 0; k < $N; k++) a.push(k);", 100000},
    {"let v; const a = [];", "a.length = 0; for (let k = 0; k < $N; k++) a[k] = v;", 100000},
    {"let v; const a = [];", "a.length = 0; for (let k = 0; k < $N; k++) a[k] = { x: k };", 100000},
    {"let v; const a = [];", "a.length = 0; for (let k = 0; k < $N; k++) a[k] = [k, k, k];", 100000},
    {"let v; const a = [];", "a.length = 0; for (let k = 0; k < $N; k++) a[k] = 'a' + k;", 100000},
    {"let v = null;", "v = null; for (let k = 0; k < $N; k++) v = { next: v };", 100000},
};

int main(void) {
    table = getenv("WORK_TABLE") != NULL;
    const char *only = getenv("WORK_ONLY"); /* a substring of the cases to run */
    if (table)
        fprintf(stderr, "%-70s %9s %10s %6s %12s %15s\n", "", "fuel at N", "at 10 N", "", "time at 10 N", "");
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (!only || strstr(cases[i].op, only) || strstr(cases[i].setup, only))
            check(&cases[i]);
    if (checks_failed) {
        fprintf(stderr, "%d of %d work checks FAILED\n", checks_failed, checks_run);
        return 1;
    }
    printf("all %d work checks passed\n", checks_run);
    return 0;
}
