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
 * A third is claimed of the conversions between numbers and their text, whose work is in the
 * number's size and not in any length (five units of "1e308" are 13 µs of exact arithmetic, and
 * the shortest digits of a double that large five such readings): a unit of their fuel buys no
 * more time than a few of a loop's instructions.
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
        /* A collection is charged to the call it falls in, for what it marks, so what a call
         * costs depends on the heap it starts from: each starts from one just collected, the
         * calls below too, and the collections a call is charged are the ones its own
         * allocations bring. */
        js_gc_collect(vm);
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
                js_gc_collect(vm); /* as the calls that were measured */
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

/* SQUARE: the case's work is the square of its size, and so must its fuel be */
static void check(const Case *c, bool square) {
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
    /* Fuel that grew with the size where the work grew with its square passes that (ten times
     * the size is ten times the instructions): these are held to the square, whatever the time */
    if (square)
        grows = b.cost >= a.cost * 50;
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
/* Keys chosen to share a hash, which a script can do: the hashes are fixed functions of the
 * keys. Numbers whose bits js_bits_hash (js_valindex.h) takes to one value, by running it
 * backwards (the multiplier has an inverse, the fold of the halves is its own, and the bits are
 * a double's); and
 * strings with one FNV-1a hash under the seed a VM has unless its host gives one, twelve pairs
 * of two units that leave the hash they start from the same, a string for each choice among
 * them. Every one lands on the same slot of any table and is found behind all those before it. */
#define SAME_NUMS "const ks = []; { const M = (1n << 64n) - 1n;" \
    " for (let j = 1n; ks.length < $N; j++) {" \
    " const x = (0x12345678n << 32n | j) * 0xf1de83e19937733dn & M, b = x ^ x >> 32n," \
    " e = Number(b >> 52n & 0x7ffn); if (e > 0 && e < 2047) ks.push((b >> 63n ? -1 : 1) *" \
    " (Number(b & 0xfffffffffffffn) / 4503599627370496 + 1) * 2 ** (e - 1023)); } }"
#define SAME_STRS "const ks = []; { const P = 16777619, prs = []; let h = 2166136261 | 0;" \
    " while (prs.length < 12) { const seen = new Map(); for (let a = 0x4e00;; a++) {" \
    " const x = Math.imul(h ^ a, P), b = seen.get(x >>> 16); if (b !== undefined) { const y = Math.imul(h ^ b, P);" \
    " prs.push([String.fromCharCode(a, 0x61), String.fromCharCode(b, 0x61 ^ (x ^ y) & 0xffff)]);" \
    " h = Math.imul(x ^ 0x61, P); break; } seen.set(x >>> 16, a); } }" \
    " for (let i = 0; i < $N; i++) { let s = ''; for (let k = 0; k < 12; k++) s += prs[k][i >> k & 1]; ks.push(s); } }"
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
    /* no holes: a length or an index past the end fills every slot up to it, into room the array
     * already has as well (cut back to nothing, it keeps its block) */
    {"let z;", "z = new Array($N);", 300000},
    {NUMS, "a.length = 0; a.length = $N;", 300000},
    {NUMS, "a.length = 0; a[$N - 1] = 0;", 300000},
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
    /* keys that hash by their bits: objects (addresses a cell apart), integers a power of two
     * apart, BigInts that differ only above their low digit. Unmixed, these fell into a few
     * runs of the table and a lookup walked them. */
    {"let v; const m = new Map(), ks = []; for (let k = 0; k < $N; k++) { const o = {}; ks.push(o); m.set(o, k); }",
     "for (let k = 0; k < $N; k++) v = m.get(ks[k]);", 20000},
    {"let v; const m = new Map(), ks = []; for (let k = 0; k < $N; k++) { const o = {}; ks.push(o); m.set(o, k); }",
     "for (let k = 0; k < $N; k++) { m.delete(ks[k]); m.set(ks[k], k); }", 20000},
    {"let v; const m = new Map(); for (let k = 0; k < $N; k++) m.set(k * 65536, k);",
     "for (let k = 0; k < $N; k++) v = m.get(k * 65536);", 20000},
    {"let v; const st = new Set(), ks = []; for (let k = 0; k < $N; k++) { const b = BigInt(k) << 64n; ks.push(b); st.add(b); }",
     "for (let k = 0; k < $N; k++) v = st.has(ks[k]);", 20000},
    /* weak tables */
    {"const w = new WeakMap(), ks = []; for (let k = 0; k < $N; k++) { const o = {}; ks.push(o); w.set(o, k); }",
     /* the same 64 keys, round after round: what is timed is the table's work and not the
      * first touch of 64 cold slots, which in the larger table was most of 40 us and by itself
      * three times the smaller one's on a busy machine */
     "for (let r = 0; r < 100; r++) for (let k = 0; k < 64; k++) { w.delete(ks[k]); w.set(ks[k], k); }", 20000},
    {"let v; const w = new WeakMap(), ks = []; for (let k = 0; k < $N; k++) { const o = {}; ks.push(o); w.set(o, k); }",
     "for (let k = 0; k < $N; k++) v = w.get(ks[k]);", 20000},
    {"let v; const w = new WeakMap(), ks = []; for (let k = 0; k < $N; k++) { const o = {}; ks.push(o); w.set(o, k); }",
     "for (let k = 0; k < $N; k++) { w.delete(ks[k]); w.set(ks[k], k); }", 20000},
    {"let v; const w = new WeakSet(), ks = []; for (let k = 0; k < $N; k++) { const o = {}; ks.push(o); w.add(o); }",
     "for (let k = 0; k < $N; k++) { w.delete(ks[k]); w.add(ks[k]); }", 20000},
    /* A chain through a weak map, each key held only by the entry before it and the entries in
     * the order that settles one link for each pass over them: the collections that fall in the
     * loop take time in proportion to the chain (a pass a link made one collection of 40,000
     * links four seconds, which no budget stops). */
    {"let v; const w = new WeakMap(), ks = [{}]; for (let k = 1; k < $N; k++) ks.push({});"
     " for (let k = $N - 2; k >= 0; k--) w.set(ks[k], ks[k + 1]); const head = ks[0]; ks.length = 0;",
     "for (let k = 0; k < $N; k++) v = { k };", 4000},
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
    /* Natives called in a loop, which is where JS_WORK_NATIVE is read off: the row to set them
     * against is the loop with nothing made, above. What a native does beyond being entered is
     * its own to charge; these do next to nothing. */
    {"let v;", "for (let k = 0; k < $N; k++) v = Math.abs(k);", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = Math.max(k, 1);", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = Number.isInteger(k);", 100000},
    {"let v; const s = 'abc';", "for (let k = 0; k < $N; k++) v = s.charCodeAt(1);", 100000},
    {"let v; const a = [1, 2, 3];", "for (let k = 0; k < $N; k++) v = Array.isArray(a);", 100000},
    {"let v; const o = { x: 1 };", "for (let k = 0; k < $N; k++) v = o.hasOwnProperty('x');", 100000},
    {"let v; const m = new Map([[1, 1]]);", "for (let k = 0; k < $N; k++) v = m.get(1);", 100000},
    {"let v; const m = new Map([[1, 1]]);", "for (let k = 0; k < $N; k++) v = m.has(k);", 100000},
    {"let v; const m = new Set([1]);", "for (let k = 0; k < $N; k++) v = m.has(1);", 100000},
    {"let v; const w = new WeakMap(), o = {}; w.set(o, 1);", "for (let k = 0; k < $N; k++) v = w.get(o);", 100000},
    {"let v; const a = [1];", "for (let k = 0; k < $N; k++) { a.push(k); v = a.pop(); }", 100000},
    {"let v; const f = Math.abs;", "for (let k = 0; k < $N; k++) v = f(k);", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = new Date(k);", 100000},
    {"let v;", "for (let k = 0; k < $N; k++) v = Object.is(k, v);", 100000},
};

/* ---- collections are charged to the budget they fall in ----
 *
 * A heap held near its limit is collected again and again, each time over the same live cells:
 * the allocation that brings a collection there costs many times what it does in an empty heap,
 * and is charged so (JS_WORK_MARK). The same loop is run in a heap with nothing else in it and
 * in one filled to seven eighths of its limit. */

#define LIMIT_SRC \
    "const held = []; let v;" \
    "keep((n) => { if (n) { for (let k = 0; k < n; k++) held.push({ x: k }); return held.length; }" \
    " for (let k = 0; k < 200000; k++) v = { k }; return 0; });"

typedef struct {
    bool ok;
    uint64_t fuel, ns;   /* the loop on an ample budget */
    bool stopped;        /* on the budget SHORT, it ended with the budget's error */
    uint64_t short_ns;
} Limited;

static Limited limited(size_t limit, bool fill, uint64_t short_budget) {
    Limited m = {0};
    JsVmConfig cfg = {.heap_limit = limit};
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    static const uint16_t n_keep[] = {'k', 'e', 'e', 'p'};
    js_register_native(ctx, n_keep, 4, native_keep, NULL);
    g_kept = js_undefined();
    js_gc_protect(vm, &g_kept);
    size_t len = strlen(LIMIT_SRC);
    uint16_t *u = malloc(len * sizeof *u);
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)LIMIT_SRC[i];
    const char *em = NULL;
    uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    free(u);
    JsValue p = js_undefined(), r, arg;
    js_gc_protect(vm, &fn);
    js_gc_protect(vm, &p);
    if (js_is_function(fn)) {
        p = js_run_module(ctx, fn);
        js_run_jobs(ctx);
    }
    if (!js_is_function(g_kept))
        goto done;
    arg = js_number(1000);
    while (fill && js_vm_held_bytes(vm) < limit - limit / 8)
        if (!js_call(ctx, g_kept, js_undefined(), &arg, 1, &r))
            goto done;
    arg = js_number(0);
    m.ns = UINT64_MAX;
    for (int i = 0; i < 3; i++) {
        js_gc_collect(vm);
        js_context_set_fuel(ctx, AMPLE);
        uint64_t t0 = now_ns();
        bool ok = js_call(ctx, g_kept, js_undefined(), &arg, 1, &r);
        uint64_t dt = now_ns() - t0;
        if (!ok)
            goto done;
        m.fuel = AMPLE - js_fuel_remaining(ctx);
        if (dt < m.ns)
            m.ns = dt;
    }
    if (short_budget) {
        js_gc_collect(vm);
        js_context_set_fuel(ctx, short_budget);
        uint64_t t0 = now_ns();
        bool ok = js_call(ctx, g_kept, js_undefined(), &arg, 1, &r);
        m.short_ns = now_ns() - t0;
        m.stopped = !ok && js_error_cause(ctx, r) == JS_CAUSE_BUDGET;
        js_context_set_fuel(ctx, 0);
    }
    m.ok = true;
done:
    js_gc_unprotect(vm, &p);
    js_gc_unprotect(vm, &fn);
    js_gc_unprotect(vm, &g_kept);
    js_vm_free(vm);
    return m;
}

static const Case squares[] = {
    /* Keys chosen to share a hash: each is found behind every one before it, so n of them are
     * n squared over two slots passed, which is charged a slot at a time (JS_WORK_PROBE). Nothing
     * was: 40,000 such numbers took a Map 2.6 s on the fuel of 14 ms, and 6,667 such strings an
     * object 170 ms on that of 1. A Map's or Set's index, an object's properties and the table
     * of interned strings behind them. */
    {SAME_NUMS, "const m = new Map(); for (let k = 0; k < $N; k++) m.set(ks[k], k);", 300},
    {SAME_NUMS " let v; const m = new Map(); for (let k = 0; k < $N; k++) m.set(ks[k], k);",
     "for (let k = 0; k < $N; k++) v = m.has(ks[k]);", 300},
    {SAME_NUMS, "const st = new Set(ks); for (let k = 0; k < $N; k++) st.delete(ks[k]);", 300},
    {SAME_STRS, "const m = new Map(); for (let k = 0; k < $N; k++) m.set(ks[k], k);", 300},
    {SAME_STRS, "const o = {}; for (let k = 0; k < $N; k++) o[ks[k]] = k;", 300},
    {SAME_STRS " let v; const o = {}; for (let k = 0; k < $N; k++) o[ks[k]] = k;",
     "for (let k = 0; k < $N; k++) v = o[ks[k]];", 300},
    {SAME_STRS, "const o = Object.fromEntries(ks.map((k) => [k, 1])); Object.keys(o);", 300},
};

/* Numbers at the ends of a double's range and in the middle of it, and their text. What these
 * cost is the exponent's: the exact decimal is scaled a pass over its words for every 29 bits
 * (fdlibm/floatscan.c), the C library's digits likewise, and the shortest digits that read back
 * are found by reading candidates (js_number.c). None of it was counted: thirty million units
 * of fuel, 78 ms of instructions, were 44 s of String(1e308), 25 s of parseFloat("1e308") and
 * 0.7 s of String(0.1 + i). */
#define BIGS "const a = []; for (let k = 0; k < $N; k++) a.push(1e308 - k * 1e292);"
#define SMALLS "const a = []; for (let k = 0; k < $N; k++) a.push(1.2345e-300 * (k + 1));"
#define LEAST "const a = []; for (let k = 0; k < $N; k++) a.push(5e-324 * (k + 1));"
#define FRACS "const a = []; for (let k = 0; k < $N; k++) a.push(0.1 + k);"
#define SEVENTHS "const a = []; for (let k = 0; k < $N; k++) a.push((k + 1) / 7);"
#define TEXTS(t) "const s = '" t "', j = '[' + (s + ',').repeat($N - 1) + s + ']';"
static const Case rates[] = {
    {BIGS, "String(a);", 300},
    {BIGS, "a.join('');", 300},
    {BIGS, "JSON.stringify(a);", 300},
    {BIGS, "const o = {}; for (let k = 0; k < $N; k++) o[a[k]] = k;", 300},
    {BIGS, "for (let k = 0; k < $N; k++) `${a[k]}`;", 300},
    {BIGS, "for (let k = 0; k < $N; k++) a[k].toPrecision(100);", 300},
    {BIGS, "for (let k = 0; k < $N; k++) a[k].toExponential(100);", 300},
    {BIGS, "for (let k = 0; k < $N; k++) a[k].toString(2);", 300},
    {BIGS, "for (let k = 0; k < $N; k++) (a[k] / 1e288).toFixed(100);", 300},
    {SMALLS, "String(a);", 300},
    {SMALLS, "JSON.stringify(a);", 300},
    {LEAST, "String(a);", 300},
    {LEAST, "for (let k = 0; k < $N; k++) a[k].toFixed(100);", 300},
    {LEAST, "for (let k = 0; k < $N; k++) a[k].toPrecision(100);", 300},
    {LEAST, "for (let k = 0; k < $N; k++) a[k].toString(2);", 300},
    {FRACS, "String(a);", 3000},
    {FRACS, "for (let k = 0; k < $N; k++) a[k].toFixed(2);", 3000},
    {SEVENTHS, "String(a);", 3000},
    {SEVENTHS, "JSON.stringify(a);", 3000},
    {SEVENTHS, "for (let k = 0; k < $N; k++) a[k].toExponential(5);", 3000},
    {TEXTS("1e308"), "JSON.parse(j);", 300},
    {TEXTS("1e308"), "for (let k = 0; k < $N; k++) parseFloat(s);", 300},
    {TEXTS("1e308"), "for (let k = 0; k < $N; k++) Number(s);", 300},
    {TEXTS("1e308"), "for (let k = 0; k < $N; k++) +s;", 300},
    {TEXTS("5e-324"), "JSON.parse(j);", 300},
    {TEXTS("1.5e100"), "JSON.parse(j);", 3000},
    {TEXTS("1.5e-100"), "for (let k = 0; k < $N; k++) parseFloat(s);", 3000},
    {TEXTS("0.12345678901234567"), "JSON.parse(j);", 3000},
    {TEXTS("1.2345678901234567e30"), "for (let k = 0; k < $N; k++) Number(s);", 3000},
    {"const s = '1' + '0'.repeat(300);", "for (let k = 0; k < $N; k++) Number(s);", 300},
    {"const s = '0.' + '0'.repeat(300) + '1';", "for (let k = 0; k < $N; k++) parseFloat(s);", 300},
};
/* What a unit buys in a loop of instructions, and the most it may buy in a conversion: four
 * times that, where the uncounted ones bought nine times it (0.1 + i) to five hundred. */
static const Case rate_loop = {"", "let x = 0; for (let k = 0; k < $N; k++) x += k;", 100000};
#define RATE_ROOM 4.0

static void check_rates(const char *only) {
    Measure loop = measure(&rate_loop, rate_loop.n * 10, false);
    if (!loop.ok || !loop.cost) {
        checks_run++;
        checks_failed++;
        return;
    }
    double unit = (double)loop.time / (double)loop.cost;
    if (table)
        fprintf(stderr, "a unit of a loop's instructions: %.2f ns\n", unit);
    for (size_t i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        const Case *c = &rates[i];
        if (only && !strstr(c->op, only) && !strstr(c->setup, only))
            continue;
        check(c, false);
        Measure m = measure(c, c->n * 10, false);
        checks_run++;
        /* a tenth of a millisecond is what the clock and the call's own setting up may be */
        bool paid = m.ok && (double)m.time <= (double)m.cost * unit * RATE_ROOM + 100000.0;
        checks_failed += !paid;
        if (!paid)
            fprintf(stderr, "CHEAP        %-58s a unit buys %.2f ns, %.1f times a loop's\n", c->op,
                    m.cost ? (double)m.time / (double)m.cost : 0.0, m.cost ? (double)m.time / (double)m.cost / unit : 0.0);
    }
}

static void check_collections(void) {
    const size_t limit = (size_t)16 << 20;
    Limited empty = limited(limit, false, 0);
    Limited full = limited(limit, true, empty.fuel);
    Limited again = limited(limit, true, 0);
    checks_run += 5;
    if (!empty.ok || !full.ok || !again.ok) {
        checks_failed += 5;
        fprintf(stderr, "FAIL: the heap limit case does not run\n");
        return;
    }
    double r_empty = (double)empty.ns / (double)empty.fuel, r_full = (double)full.ns / (double)full.fuel;
    /* the loop costs more where its collections have a heap to mark */
    bool charged = full.fuel >= empty.fuel + empty.fuel / 2;
    /* and what it is charged there buys no more time than elsewhere, with room: the flat charge
     * an allocation had bought four to ten times as much */
    bool rate = r_full <= 2.5 * r_empty;
    /* the budget that pays for the loop in the empty heap stops it in the full one, in its share
     * of the time (and a collection it was in the middle of) */
    bool stops = full.stopped;
    bool in_time = full.short_ns <= (uint64_t)((double)full.ns * (2.0 * (double)empty.fuel / (double)full.fuel + 0.125)) + 5000000u;
    /* and the charge is the same in a VM set up the same way */
    bool same = again.fuel == full.fuel;
    checks_failed += !charged + !rate + !stops + !in_time + !same;
    if (table || !charged || !rate || !stops || !in_time || !same)
        fprintf(stderr, "%s a loop of 200,000 objects under a 16 MB limit: %" PRIu64 " units, %.2f ns/unit in an empty heap;"
                " %" PRIu64 " units, %.2f ns/unit in one seven eighths full (again %" PRIu64 "); on the empty heap's budget it %s after %.1f ms of %.1f\n",
                charged && rate && stops && in_time && same ? "    " : "FAIL", empty.fuel, r_empty, full.fuel, r_full, again.fuel,
                full.stopped ? "stopped" : "did not stop", (double)full.short_ns / 1e6, (double)full.ns / 1e6);
}

int main(void) {
    table = getenv("WORK_TABLE") != NULL;
    const char *only = getenv("WORK_ONLY"); /* a substring of the cases to run */
    if (table)
        fprintf(stderr, "%-70s %9s %10s %6s %12s %15s\n", "", "fuel at N", "at 10 N", "", "time at 10 N", "");
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (!only || strstr(cases[i].op, only) || strstr(cases[i].setup, only))
            check(&cases[i], false);
    for (size_t i = 0; i < sizeof squares / sizeof squares[0]; i++)
        if (!only || strstr(squares[i].op, only) || strstr(squares[i].setup, only))
            check(&squares[i], true);
    check_rates(only);
    if (!only || strstr("heap limit", only))
        check_collections();
    if (checks_failed) {
        fprintf(stderr, "%d of %d work checks FAILED\n", checks_failed, checks_run);
        return 1;
    }
    printf("all %d work checks passed\n", checks_run);
    return 0;
}
