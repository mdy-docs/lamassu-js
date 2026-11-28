/*
 * What a script may count on under a heap limit: an allocation the limit refuses is tried again
 * after a collection, wherever a collection may run. "Out of memory" is for a heap that is full of
 * what the script still holds, never for one full of what it has dropped.
 *
 * A request for bytes (a string's units, an array's elements, a table, a buffer) is refused by
 * the limit without a collection (js_vm.c, realloc_impl), because most of the places that ask
 * hold values the collector cannot see. The ones a script can reach as the first request of an
 * operation are safe points instead (js_gc_make_room, js_realloc_safe and the _safe variants of
 * the array and table calls), and this is the test of them. Each operation of the table runs
 * three times:
 *
 *  - "cells": the heap is filled with objects until nothing more fits, the objects are dropped,
 *    and the operation runs. The script has caught "out of memory" on the way, which leaves the
 *    collector's pace at the limit: nothing but the refused request will start a collection;
 *  - "bytes": the same with strings of every small size, so that small cells still fit in the
 *    pages held while no page more can be had: the operation's cells come without a collection
 *    and its first request for bytes is the one refused;
 *  - under gc_stress with no limit, where every safe point collects: what a safe point has to
 *    keep alive across a collection is found by the sanitizer build the day it is not kept
 *    (test_operations_under_stress).
 *
 * With no safe point at an operation's first request the first two fail with "out of memory"
 * (100 of the operations did in "bytes" and 18 in "cells" before there were any); a safe point
 * that does not root what it holds fails the third.
 *
 * Then the loops that hold nothing: an await per turn (a job's node was kept until the queue
 * drained, 110 bytes an await) and promises made and settled by the hundred. All three ran out
 * of memory.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lamassu.h"
#include "lamassu_compile.h"

static int checks_run, checks_failed;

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

/* Runs SRC as a module with its jobs, under LIMIT bytes (0: none) and gc_stress if STRESS. The
 * module's value as ASCII in OUT, or what it threw; true if it completed. Nothing may be left
 * allocated. */
static bool run(const char *src, size_t limit, bool stress, char *out, size_t out_cap) {
    CountAlloc ca = {0, 0};
    JsVmConfig cfg = {0};
    cfg.realloc_fn = count_realloc;
    cfg.alloc_ud = &ca;
    cfg.heap_limit = limit;
    cfg.gc_stress = stress;
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    bool ok = false;
    snprintf(out, out_cap, "no context");
    if (vm && ctx) {
        size_t len = strlen(src);
        uint16_t *u = malloc(len * sizeof *u);
        for (size_t i = 0; i < len; i++)
            u[i] = (uint16_t)(unsigned char)src[i];
        const char *em = NULL;
        uint32_t ep = 0;
        JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
        free(u);
        if (!js_is_function(fn)) {
            snprintf(out, out_cap, "does not compile: %s", em ? em : "?");
        } else {
            js_gc_protect(vm, &fn);
            JsValue p = js_run_module(ctx, fn);
            js_gc_protect(vm, &p);
            js_run_jobs(ctx);
            int st = js_promise_state(p);
            JsValue result = js_promise_result(p);
            js_gc_protect(vm, &result);
            JsValue str = js_to_string(ctx, result);
            size_t slen = 0;
            const uint16_t *su = js_is_string(str) ? js_string_units(str, &slen) : NULL;
            size_t at = 0;
            if (st == 0)
                at = (size_t)snprintf(out, out_cap, "still pending");
            for (size_t i = 0; i < slen && at + 1 < out_cap; i++)
                out[at++] = su[i] < 128 ? (char)su[i] : '?';
            if (at < out_cap)
                out[at] = '\0';
            ok = st == 1;
            js_gc_unprotect(vm, &result);
            js_gc_unprotect(vm, &p);
            js_gc_unprotect(vm, &fn);
        }
    }
    js_vm_free(vm);
    checks_run++;
    if (ca.net_bytes != 0 || ca.live_allocs != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL leak (net=%ld allocs=%ld) in: %s\n", ca.net_bytes, ca.live_allocs, src);
    }
    return ok;
}

static void expect(const char *what, const char *name, const char *src, size_t limit, bool stress,
                   const char *want) {
    char out[256];
    bool ok = run(src, limit, stress, out, sizeof out);
    checks_run++;
    if (!ok || strcmp(out, want) != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL %s %s: %s%s (expected %s)\n", what, name, ok ? "" : "threw ", out, want);
    }
}

/* ---- one operation after the heap was full ---- */

/* What runs before the heap is filled (what the operation works on, made while there is room)
 * and the operation, which throws if its answer is wrong. */
typedef struct {
    const char *name, *pre, *op;
} Op;

static const Op ops[] = {
    {"repeat", "", "const s = 'x'.repeat(1000); if (s.length !== 1000) throw 1;"},
    {"join", "const pre = [1, 2, 3, 4];", "const s = pre.join('-'); if (s !== '1-2-3-4') throw 1;"},
    {"concat_str", "const s1 = 'abc'.repeat(50);", "const s = s1 + s1; if (s.length !== 300) throw 1;"},
    {"template", "const n = 12345;", "const s = `v${n}abc`; if (s !== 'v12345abc') throw 1;"},
    {"num_str", "const n = 12345.678;", "const s = n.toString(); if (s !== '12345.678') throw 1;"},
    {"upper", "const s1 = 'abc'.repeat(50);", "const s = s1.toUpperCase(); if (s.length !== 150) throw 1;"},
    {"pad", "const s1 = 'abc';", "const s = s1.padStart(100); if (s.length !== 100) throw 1;"},
    {"replace_all", "const s1 = 'abcabc';", "const s = s1.replaceAll('a', 'xy'); if (s !== 'xybcxybc') throw 1;"},
    {"from_char", "", "const s = String.fromCharCode(65, 66, 67); if (s !== 'ABC') throw 1;"},
    {"new_key", "const o = {};", "o.newkey123 = 1; if (o.newkey123 !== 1) throw 1;"},
    {"new_key_idx", "const o = {}; let kn = 5;", "o['k' + kn] = 1; if (o.k5 !== 1) throw 1;"},
    {"obj_literal", "", "const o = {a: 1, b: 2, c: [1, 2]}; if (o.c[1] !== 2) throw 1;"},
    {"arr_literal", "", "const o = [1, 2, 3, 4, 5, 6, 7, 8, 9]; if (o[8] !== 9) throw 1;"},
    {"map_set", "const m = new Map();", "m.set(1, 2); if (m.get(1) !== 2) throw 1;"},
    {"set_add", "const m = new Set();", "m.add(1); if (!m.has(1)) throw 1;"},
    {"weakmap_set", "const wm = new WeakMap(); const key = {};", "wm.set(key, 1); if (wm.get(key) !== 1) throw 1;"},
    {"weakset_add", "const ws = new WeakSet(); const key = {};", "ws.add(key); if (!ws.has(key)) throw 1;"},
    {"weakref_deref", "const key = {}; const wr = new WeakRef(key);", "if (wr.deref() !== key) throw 1;"},
    {"finreg", "const fr = new FinalizationRegistry(() => {}); const key = {};", "fr.register(key, 1);"},
    {"re_exec", "const re = /a(b)/; const s1 = 'zzab';", "const m = re.exec(s1); if (m[1] !== 'b') throw 1;"},
    {"re_test", "const re = /a(b)+c/; const s1 = 'zzabbbbc';", "if (!re.test(s1)) throw 1;"},
    {"re_replace", "const re = /b/g; const s1 = 'abcabc';", "const s = s1.replace(re, '--'); if (s !== 'a--ca--c') throw 1;"},
    {"re_split", "const re = /,/; const s1 = 'a,b,c';", "const p = s1.split(re); if (p.length !== 3) throw 1;"},
    {"re_match", "const re = /b/g; const s1 = 'abcabc';", "const p = s1.match(re); if (p.length !== 2) throw 1;"},
    {"re_string", "const re = /b/g;", "const s = String(re); if (s !== '/b/g') throw 1;"},
    {"re_new", "", "const re = new RegExp('a+b'); if (!re.test('aab')) throw 1;"},
    {"re_escape", "const s1 = 'a.b';", "const s = RegExp.escape(s1); if (s.length < 4) throw 1;"},
    {"str_split", "const s1 = 'a,b,c';", "const p = s1.split(','); if (p.length !== 3) throw 1;"},
    {"big_pow", "const b = 10n;", "const p = b ** 100n; if (p % 10n !== 0n) throw 1;"},
    {"big_str", "const b = 10n ** 60n;", "const s = b.toString(); if (s.length !== 61) throw 1;"},
    {"big_parse", "const s1 = '123456789012345678901234567890';", "const b = BigInt(s1); if (b % 10n !== 0n) throw 1;"},
    {"big_div", "const b = 10n ** 60n, c = 10n ** 25n + 7n;", "const q = b / c; if (q <= 0n) throw 1;"},
    {"big_inc", "let b = 2n ** 64n - 1n;", "b++; if (b !== 2n ** 64n) throw 1;"},
    {"normalize", "const s1 = 'e\\u0301'.repeat(40);", "const s = s1.normalize('NFC'); if (s.length !== 40) throw 1;"},
    {"apply", "const f = (a, b, c) => a + b + c; const args = [1, 2, 3];", "if (f.apply(null, args) !== 6) throw 1;"},
    {"bound_call", "const f = (a, b, c) => a + b + c; const g = f.bind(null, 1, 2);", "if (g(3) !== 6) throw 1;"},
    {"bound_new", "function F(a, b) { this.s = a + b; } const G = F.bind(null, 1);", "if (new G(2).s !== 3) throw 1;"},
    {"bind", "const f = (a, b, c) => a + b + c;", "const g = f.bind(null, 1, 2); if (g(3) !== 6) throw 1;"},
    {"spread_call", "const f = (a, b, c) => a + b + c; const args = [1, 2, 3];", "if (f(...args) !== 6) throw 1;"},
    {"hypot", "", "if (!(Math.hypot(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) > 19)) throw 1;"},
    {"keys", "const o = {a: 1, b: 2, c: 3};", "if (Object.keys(o).length !== 3) throw 1;"},
    {"entries", "const o = {a: 1, b: 2, c: 3};", "if (Object.entries(o).length !== 3) throw 1;"},
    {"assign", "const o = {a: 1, b: 2, c: 3};", "const c = Object.assign({}, o); if (c.c !== 3) throw 1;"},
    {"obj_spread", "const o = {a: 1, b: 2, c: 3};", "const c = {...o}; if (c.c !== 3) throw 1;"},
    {"from_entries", "const en = [['a', 1], ['b', 2]];", "const c = Object.fromEntries(en); if (c.b !== 2) throw 1;"},
    {"define_prop", "const o = {};", "Object.defineProperty(o, 'zz9', {value: 4}); if (o.zz9 !== 4) throw 1;"},
    {"json_parse", "const s1 = '[1,2,{\"a\":[3]}]';", "const v = JSON.parse(s1); if (v[2].a[0] !== 3) throw 1;"},
    {"json_str", "const o = {a: 1, b: [1, 2, {c: 3}]};", "const s = JSON.stringify(o); if (s.length !== 25) throw 1;"},
    {"err_string", "const er = new Error('boom');", "const s = String(er); if (s !== 'Error: boom') throw 1;"},
    {"err_stack", "const er = new Error('boom');", "const s = er.stack; if (typeof s !== 'string') throw 1;"},
    {"err_new", "", "const er = new Error('boom'); if (er.message !== 'boom') throw 1;"},
    {"err_throw", "", "let got = 0; try { throw new TypeError('t'); } catch (e) { got = 1; } if (!got) throw 1;"},
    {"err_runtime", "const z = null;", "let got = 0; try { z.x; } catch (e) { got = e instanceof TypeError; } if (!got) throw 1;"},
    {"push_full", "const pre = []; for (let i = 0; i < 64; i++) pre.push(i);",
     "for (let i = 0; i < 200; i++) pre.push(i); if (pre.length !== 264) throw 1;"},
    {"index_full", "const pre = []; for (let i = 0; i < 64; i++) pre.push(i);",
     "for (let i = 0; i < 200; i++) pre[pre.length] = i; if (pre.length !== 264) throw 1;"},
    {"spread_arr", "const pre = [1, 2, 3, 4, 5, 6, 7, 8, 9];", "const c = [...pre]; if (c.length !== 9) throw 1;"},
    {"sort", "const pre = [5, 3, 9, 1, 4, 8, 2, 7, 6];", "pre.sort((x, y) => x - y); if (pre[0] !== 1) throw 1;"},
    {"flat", "const pre = [[1, 2], [3, [4, 5]], 6];", "const c = pre.flat(2); if (c.length !== 6) throw 1;"},
    {"flat_map", "const pre = [1, 2, 3];", "const c = pre.flatMap((x) => [x, x]); if (c.length !== 6) throw 1;"},
    {"splice", "const pre = [1, 2, 3];", "pre.splice(1, 0, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9); if (pre.length !== 20) throw 1;"},
    {"map", "const pre = [1, 2, 3];", "const c = pre.map((x) => x * 2); if (c[2] !== 6) throw 1;"},
    {"filter", "const pre = [1, 2, 3];", "const c = pre.filter((x) => x > 1); if (c.length !== 2) throw 1;"},
    {"slice", "const pre = [1, 2, 3];", "const c = pre.slice(1); if (c.length !== 2) throw 1;"},
    {"concat", "const pre = [1, 2, 3];", "const c = pre.concat(pre); if (c.length !== 6) throw 1;"},
    {"unshift", "const pre = [1, 2, 3];", "for (let i = 0; i < 40; i++) pre.unshift(i); if (pre.length !== 43) throw 1;"},
    {"fill", "", "const c = new Array(100).fill(7); if (c[99] !== 7) throw 1;"},
    {"array_from", "const pre = [1, 2, 3];", "const c = Array.from(pre); if (c.length !== 3) throw 1;"},
    {"array_from_like", "", "const c = Array.from({length: 5}); if (c.length !== 5) throw 1;"},
    {"arr_tostring", "const pre = [1, 2, 3];", "const s = pre.toString(); if (s !== '1,2,3') throw 1;"},
    {"set_from", "const pre = [1, 2, 3];", "const c = new Set(pre); if (c.size !== 3) throw 1;"},
    {"map_from", "const pre = [[1, 2], [3, 4]];", "const c = new Map(pre); if (c.size !== 2) throw 1;"},
    {"group_by", "const pre = [1, 2, 3, 4];", "const c = Object.groupBy(pre, (x) => (x % 2 ? 'o' : 'e')); if (c.o.length !== 2) throw 1;"},
    {"map_group_by", "const pre = [1, 2, 3, 4];", "const c = Map.groupBy(pre, (x) => x % 2); if (c.get(1).length !== 2) throw 1;"},
    {"iter_to_array", "const pre = [1, 2, 3, 4];", "const c = pre.values().map((x) => x + 1).toArray(); if (c[3] !== 5) throw 1;"},
    {"str_spread", "const s1 = 'abcdef';", "const c = [...s1]; if (c.length !== 6) throw 1;"},
    {"match_all", "const re = /b/g; const s1 = 'abcabc';", "const c = [...s1.matchAll(re)]; if (c.length !== 2) throw 1;"},
    {"destructure", "const pre = [1, 2, 3, 4];", "const [x, ...rest] = pre; if (rest.length !== 3) throw 1;"},
    {"rest_args", "const f = (...xs) => xs.length;", "if (f(1, 2, 3) !== 3) throw 1;"},
    {"closure", "", "const f = () => 1; if (f() !== 1) throw 1;"},
    {"then", "const p = Promise.resolve(4); let seen = 0;", "p.then((v) => { seen = v; });"},
    {"await", "const p = Promise.resolve(4);", "const v = await p; if (v !== 4) throw 1;"},
    {"await_plain", "", "const v = await 4; if (v !== 4) throw 1;"},
    {"async_fn", "const af = async (x) => x + 1;", "const v = await af(4); if (v !== 5) throw 1;"},
    {"promise_all", "const p = Promise.resolve(4);", "const v = await Promise.all([p, p]); if (v[1] !== 4) throw 1;"},
    {"promise_new", "", "const v = await new Promise((res) => res(4)); if (v !== 4) throw 1;"},
    {"recurse", "const rec = (n) => (n ? 1 + rec(n - 1) : 0);", "if (rec(1500) !== 1500) throw 1;"},
    {"try_deep", "const rec = (n) => { try { return n ? 1 + rec(n - 1) : 0; } finally { } };", "if (rec(300) !== 300) throw 1;"},
    {"fn_tostring", "const f = (a, b) => a + b;", "const s = f.toString(); if (s.length < 5) throw 1;"},
    {"obj_tostring", "const o = {};", "const s = String(o); if (s !== '[object Object]') throw 1;"},
    {"date_iso", "const d = new Date(0);", "const s = d.toISOString(); if (s.length !== 24) throw 1;"},
    {"encode_uri", "const s1 = 'a b c';", "const s = encodeURIComponent(s1); if (s !== 'a%20b%20c') throw 1;"},
    {"to_fixed", "const n = 3.14159;", "const s = n.toFixed(2); if (s !== '3.14') throw 1;"},
    {"class_like", "function P(x) { this.x = x; } P.prototype.get = function () { return this.x; };",
     "const o = new P(3); if (o.get() !== 3) throw 1;"},
    {"string_at", "const s1 = 'abcdef';", "const s = s1.slice(1, 4); if (s !== 'bcd') throw 1;"},
    {"num_radix", "const n = 255;", "const s = n.toString(16); if (s !== 'ff') throw 1;"},
    {"json_str_arr", "const o = [1, [2, [3, [4]]]];", "const s = JSON.stringify(o); if (s !== '[1,[2,[3,[4]]]]') throw 1;"},
    {"json_str_obj", "const o = {a: {b: {c: {d: 1}}}};", "const s = JSON.stringify(o); if (s.length !== 25) throw 1;"},
    {"json_str_indent", "const o = {a: [1, 2]};", "const s = JSON.stringify(o, null, 2); if (s.length < 10) throw 1;"},
    {"json_str_replacer", "const o = {a: 1, b: 2};", "const s = JSON.stringify(o, ['a']); if (s !== '{\"a\":1}') throw 1;"},
    {"json_str_fn", "const o = {a: 1, b: 2};", "const s = JSON.stringify(o, (k, v) => v); if (s.length !== 13) throw 1;"},
    {"json_str_prim", "const s1 = 'abc';", "const s = JSON.stringify(s1); if (s.length !== 5) throw 1;"},
    {"json_parse_obj", "const s1 = '{\"a\":{\"b\":[1,2]},\"c\":3}';", "const v = JSON.parse(s1); if (v.a.b[1] !== 2) throw 1;"},
    {"json_parse_reviver", "const s1 = '{\"a\":[1,2],\"c\":3}';", "const v = JSON.parse(s1, (k, x) => x); if (v.c !== 3) throw 1;"},
    {"re_groups", "const re = /(a)(b)(c)(d)/; const s1 = 'abcd';", "const m = re.exec(s1); if (m[4] !== 'd') throw 1;"},
    {"re_named", "const re = /(?<x>a)(?<y>b)/; const s1 = 'ab';", "const m = re.exec(s1); if (m.groups.y !== 'b') throw 1;"},
    {"re_replace_fn", "const re = /b/g; const s1 = 'abcabc';", "const s = s1.replace(re, (m) => m + m); if (s !== 'abbcabbc') throw 1;"},
    {"re_replace_ref", "const re = /(b)/g; const s1 = 'abcabc';", "const s = s1.replace(re, '[$1]'); if (s !== 'a[b]ca[b]c') throw 1;"},
    {"re_split_cap", "const re = /(,)/; const s1 = 'a,b,c';", "const p = s1.split(re); if (p.length !== 5) throw 1;"},
    {"re_sticky", "const re = /b/y; const s1 = 'bbb';", "if (!re.test(s1)) throw 1;"},
    {"re_search", "const re = /c/; const s1 = 'abc';", "if (s1.search(re) !== 2) throw 1;"},
    {"re_flags", "const re = /c/gi;", "if (re.flags !== 'gi') throw 1;"},
    {"promise_settled", "const p = Promise.resolve(4);", "const v = await Promise.allSettled([p, p]); if (v[1].value !== 4) throw 1;"},
    {"promise_race", "const p = Promise.resolve(4);", "const v = await Promise.race([p, p]); if (v !== 4) throw 1;"},
    {"promise_any", "const p = Promise.resolve(4);", "const v = await Promise.any([p, p]); if (v !== 4) throw 1;"},
    {"promise_resolvers", "", "const c = Promise.withResolvers(); c.resolve(1); if (await c.promise !== 1) throw 1;"},
    {"promise_reject", "", "let got = 0; try { await Promise.reject(new Error('x')); } catch (e) { got = 1; } if (!got) throw 1;"},
    {"promise_finally", "const p = Promise.resolve(4);", "const v = await p.finally(() => 0); if (v !== 4) throw 1;"},
    {"from_async", "const pre = [1, 2, 3];", "const c = await Array.fromAsync(pre); if (c.length !== 3) throw 1;"},
    {"sort_default", "const pre = ['d', 'b', 'a', 'c'];", "pre.sort(); if (pre[0] !== 'a') throw 1;"},
    {"sort_nums", "const pre = []; for (let i = 0; i < 500; i++) pre.push((i * 7919) % 500);",
     "pre.sort((x, y) => x - y); if (pre[499] !== 499) throw 1;"},
    {"to_sorted", "const pre = [3, 1, 2];", "const c = pre.toSorted(); if (c[0] !== 1) throw 1;"},
    {"to_reversed", "const pre = [3, 1, 2];", "const c = pre.toReversed(); if (c[0] !== 2) throw 1;"},
    {"with", "const pre = [3, 1, 2];", "const c = pre.with(0, 9); if (c[0] !== 9) throw 1;"},
    {"sort_like", "const o = {length: 3, 0: 3, 1: 1, 2: 2};", "Array.prototype.sort.call(o); if (o[0] !== 1) throw 1;"},
    {"fn_static", "const f = () => 1;", "f.extra = 5; if (f.extra !== 5) throw 1;"},
    {"own_names", "const o = {a: 1, b: 2, c: 3};", "if (Object.getOwnPropertyNames(o).length !== 3) throw 1;"},
    {"values", "const o = {a: 1, b: 2, c: 3};", "if (Object.values(o).length !== 3) throw 1;"},
    {"descriptors", "const o = {a: 1, b: 2, c: 3};", "const d = Object.getOwnPropertyDescriptors(o); if (d.c.value !== 3) throw 1;"},
    {"descriptor", "const o = {a: 1};", "const d = Object.getOwnPropertyDescriptor(o, 'a'); if (d.value !== 1) throw 1;"},
    {"has_own", "const o = {a: 1}; const kk = ['q', 'r'];", "if (Object.hasOwn(o, kk[0] + kk[1])) throw 1;"},
    {"in_op", "const o = {a: 1}; const kk = ['q', 'r'];", "if ((kk[0] + kk[1]) in o) throw 1;"},
    {"read_dyn", "const o = {a: 1}; const kk = ['q', 'r'];", "if (o[kk[0] + kk[1]] !== undefined) throw 1;"},
    {"delete", "const o = {a: 1, b: 2};", "delete o.a; if ('a' in o) throw 1;"},
    {"freeze", "const o = {a: 1, b: 2};", "Object.freeze(o); if (!Object.isFrozen(o)) throw 1;"},
    {"create", "const o = {a: 1};", "const c = Object.create(o, {z: {value: 2}}); if (c.z !== 2) throw 1;"},
    {"set_proto", "const o = {a: 1}; const c = {};", "Object.setPrototypeOf(c, o); if (c.a !== 1) throw 1;"},
    {"map_iter", "const m = new Map([[1, 2], [3, 4]]);", "let t = 0; for (const [k, v] of m) t += k + v; if (t !== 10) throw 1;"},
    {"set_ops", "const s2 = new Set([1, 2, 3]); const s3 = new Set([2, 3, 4]);", "const u = s2.union(s3); if (u.size !== 4) throw 1;"},
    {"map_get_insert", "const m = new Map();", "m.getOrInsert(1, 2); if (m.get(1) !== 2) throw 1;"},
    {"entries_iter", "const pre = [1, 2, 3];", "let t = 0; for (const [i, v] of pre.entries()) t += i + v; if (t !== 9) throw 1;"},
    {"gen_iter_obj", "const pre = [1, 2, 3];", "const it = pre.values(); const st = it.next(); if (st.value !== 1 || st.done) throw 1;"},
    {"iter_helpers", "const pre = [1, 2, 3, 4];", "const c = pre.values().filter((x) => x % 2).take(1).toArray(); if (c[0] !== 1) throw 1;"},
    {"iter_from", "const pre = [1, 2, 3, 4];", "const c = Iterator.from(pre).drop(2).toArray(); if (c[0] !== 3) throw 1;"},
    {"str_iter_next", "const s1 = 'ab';", "let t = ''; for (const ch of s1) t += ch; if (t !== 'ab') throw 1;"},
    {"date_now", "", "const d = new Date(2020, 1, 2); if (d.getFullYear() !== 2020) throw 1;"},
    {"date_string", "const d = new Date(0);", "const s = d.toString(); if (s.length < 10) throw 1;"},
    {"num_format", "const n = 1234.5;", "const s = n.toExponential(2); if (s !== '1.23e+3') throw 1;"},
    {"num_precision", "const n = 1234.5;", "const s = n.toPrecision(3); if (s !== '1.23e+3') throw 1;"},
    {"parse_float", "const s1 = '3.25';", "if (parseFloat(s1) !== 3.25) throw 1;"},
    {"str_methods", "const s1 = ' abc ';", "const s = s1.trim().at(0) + s1.substring(1, 2); if (s !== 'aa') throw 1;"},
    {"str_locale_free", "const s1 = 'abc';", "if (s1.indexOf('c') !== 2 || !s1.includes('b') || !s1.startsWith('a')) throw 1;"},
    {"code_points", "const s1 = 'abc';", "const s = String.fromCodePoint(0x1F600, 97); if (s.length !== 3) throw 1;"},
    {"str_raw", "", "const s = String.raw`a${1}b`; if (s !== 'a1b') throw 1;"},
    {"tagged", "const tag = (st, ...v) => st.length + v.length;", "if (tag`a${1}b${2}c` !== 5) throw 1;"},
    {"weakmap_insert", "const wm = new WeakMap(); const key = {};", "wm.getOrInsert(key, 1); if (wm.get(key) !== 1) throw 1;"},
    {"err_cause", "", "const er = new Error('a', {cause: 1}); if (er.cause !== 1) throw 1;"},
    {"err_agg", "", "const er = new AggregateError([1, 2], 'm'); if (er.errors.length !== 2) throw 1;"},
    {"err_thrown_stack", "const z = null;", "let s = ''; try { z.x; } catch (e) { s = e.stack; } if (typeof s !== 'string' || !s.length) throw 1;"},
    {"err_message", "const z = null;", "let s = ''; try { z.x; } catch (e) { s = e.message; } if (!s.includes('null')) throw 1;"},
    {"err_ref", "", "let s = ''; try { nope; } catch (e) { s = e.message; } if (s !== 'nope is not defined') throw 1;"},
    {"err_notfn", "const o = {};", "let s = ''; try { o.f(); } catch (e) { s = e.message; } if (s !== 'o.f is not a function') throw 1;"},
    {"err_tdz", "", "let s = ''; try { zz; let zz = 1; } catch (e) { s = e.message; } if (!s.includes('zz')) throw 1;"},
    {"err_range", "", "let s = ''; try { 'x'.repeat(-1); } catch (e) { s = e.name; } if (s !== 'RangeError') throw 1;"},
    {"err_capture", "const o = {};", "Error.captureStackTrace(o); if (typeof o.stack !== 'string') throw 1;"},
    {"throw_obj", "", "let s = 0; try { throw {a: 1}; } catch (e) { s = e.a; } if (s !== 1) throw 1;"},
    {"dyn_import", "", "let got = 0; try { await import('./nope-missing.js'); } catch (e) { got = 1; } if (!got) throw 1;"},
    {"label_loop", "",
     "let t = 0; outer: for (let i = 0; i < 3; i++) { for (let k = 0; k < 3; k++) { if (k) continue outer; t++; } } if (t !== 3) throw 1;"},
    {"closure_many", "", "const fs = []; for (let i = 0; i < 50; i++) fs.push(() => i); if (fs[49]() !== 49) throw 1;"},
    {"default_args", "const f = (a, b = [1, 2], {c} = {c: 3}) => a + b.length + c;", "if (f(1) !== 6) throw 1;"},
    {"opt_chain", "const o = {a: {b: () => 2}};", "if (o?.a?.b?.() !== 2 || o.x?.y !== undefined) throw 1;"},
    {"math", "", "if (Math.max(1, 2, 3) !== 3 || Math.round(2.5) !== 3) throw 1;"},
    {"big_mul", "const b = 10n ** 30n;", "const p = b * b; if (p !== 10n ** 60n) throw 1;"},
    {"big_shift", "const b = 1n;", "const p = b << 200n; if (p !== 2n ** 200n) throw 1;"},
    {"big_as", "const b = 2n ** 70n + 5n;", "if (BigInt.asUintN(64, b) !== 5n) throw 1;"},
    {"big_number", "const b = 2n ** 70n;", "if (Number(b) !== 2 ** 70) throw 1;"},
    {"big_from_num", "const n = 2 ** 70;", "if (BigInt(n) !== 2n ** 70n) throw 1;"},
    {"nothing", "", ""},
    {"large_big_pow", "", "const x = 3n ** 4000n; if (x % 3n !== 0n) throw 1;"},
    {"large_normalize", "const s1 = 'e\\u0301'.repeat(3000);", "if (s1.normalize('NFC').length !== 3000) throw 1;"},
    {"large_sort", "const q = []; for (let i = 0; i < 3000; i++) q.push((i * 7919) % 1000);", "q.sort((x, y) => x - y); if (q[0] !== 0) throw 1;"},
    {"large_keys", "const o = {}; for (let i = 0; i < 1500; i++) o['k' + i] = i;", "if (Object.keys(o).length !== 1500) throw 1;"},
    {"large_weak", "const wm = new WeakMap();",
     "const ks = []; for (let i = 0; i < 400; i++) { const k = {}; ks.push(k); wm.set(k, i); } if (wm.get(ks[399]) !== 399) throw 1;"},
    {"large_repeat", "", "const s = 'ab'.repeat(40000); if (s.length !== 80000) throw 1;"},
    {"large_push", "", "const q = []; for (let i = 0; i < 30000; i++) q.push(i); if (q.length !== 30000) throw 1;"},
    {"large_map", "", "const m = new Map(); for (let i = 0; i < 3000; i++) m.set(i, 'v' + i); if (m.size !== 3000) throw 1;"},
    {"large_await", "", "let t = 0; for (let i = 0; i < 500; i++) { await null; t++; } if (t !== 500) throw 1;"},
    {"large_then", "",
     "const ps = []; for (let i = 0; i < 300; i++) ps.push(Promise.resolve(i).then((v) => v + 1)); const r = await Promise.all(ps); if (r[299] !== 300) throw 1;"},
};

/* Room for the slots, the ballast and a fill worth the name, in the sanitizer build too, where
 * the last megabyte of freed small blocks is out of use until the limit refuses a request. */
#define LIMIT (3u * 1024 * 1024)

/* SLOTS is made first, so that filling it asks for nothing but what goes in it. A heap that
 * takes all of it was not full: the answer says so ("slack"), and is wrong where a value is
 * eight bytes and a pointer too, which is where the sizes were chosen.
 *
 * What is dropped is A, small blocks, and BALLAST, two large ones. The large ones are what
 * makes the room certain: a small block's page goes back to the host only with the whole
 * chunk of pages it is in, and what stays of SLOTS may be anywhere among them. */
#define SLOTS \
    "const slots = []; for (let i = 0; i < 20000; i++) slots.push(null); const a = [];" \
    "let ballast = ['x'.repeat(250000), 'y'.repeat(250000)];"
#define FULL "a.length = 0; ballast = null; %s j === 20000 ? 'slack' : 'ok';"

static const char *const fill_cells =
    SLOTS " %s"
    "try { for (;;) a.push({k: a.length}); } catch (e) {}"
    "let j = 0;"
    "try { for (; j < slots.length; j++) slots[j] = {}; } catch (e) {}"
    FULL;

static const char *const fill_bytes =
    SLOTS " const sizes = [32, 16, 8, 4, 2, 1]; %s"
    "try { for (;;) a.push('abcdefgh'.repeat(8) + a.length); } catch (e) {}"
    "let j = 0;"
    "for (let q = 0; q < sizes.length; q++) {"
    "  try { for (; j < slots.length; j++) slots[j] = 'x'.repeat(sizes[q]) + j; } catch (e) {}"
    "}"
    FULL;

static void test_operations(void) {
    char src[4096];
    const char *full = sizeof(void *) == 8 ? "ok" : NULL;
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        const Op *o = &ops[i];
        const char *const fills[2] = {fill_cells, fill_bytes};
        for (int f = 0; f < 2; f++) {
            char out[256];
            snprintf(src, sizeof src, fills[f], o->pre, o->op);
            bool ok = run(src, LIMIT, false, out, sizeof out);
            checks_run++;
            if (!ok || (strcmp(out, "ok") != 0 && (full || strcmp(out, "slack") != 0))) {
                checks_failed++;
                fprintf(stderr, "FAIL after a heap full of %s, %s: %s%s\n", f ? "bytes" : "cells",
                        o->name, ok ? "" : "threw ", out);
            }
        }
    }
}

/* Every safe point collects under gc_stress, so the operations run a few to a module (making a
 * context is what takes the time there), each in a block of its own. The ones named large_ are
 * for the heap that is full: the same safe points with more to do. */
static void test_operations_under_stress(void) {
    enum { BATCH = 16 };
    static char src[BATCH * 1024];
    size_t n = sizeof ops / sizeof ops[0];
    for (size_t first = 0; first < n; first += BATCH) {
        size_t at = (size_t)snprintf(src, sizeof src, "let at = ''; try {");
        for (size_t i = first; i < n && i < first + BATCH; i++) {
            if (strncmp(ops[i].name, "large_", 6) == 0)
                continue;
            at += (size_t)snprintf(src + at, sizeof src - at, " at = '%s'; { %s %s }", ops[i].name,
                                   ops[i].pre, ops[i].op);
        }
        snprintf(src + at, sizeof src - at, " } catch (e) { throw at + ' threw ' + e; } 'ok';");
        expect("under gc_stress", ops[first].name, src, 0, true, "ok");
    }
}

/* ---- loops that hold nothing ---- */

static void test_loops(void) {
    /* a job's node went back to the heap only when the queue drained, which a module awaiting
     * in a loop never lets it: 110 bytes an await, 22 MB here */
    expect("loop", "await",
           "let t = 0; for (let i = 0; i < 200000; i++) { await null; t++; } t;", LIMIT, false,
           "200000");
    expect("loop", "await in a function",
           "let t = 0; async function f() { for (let i = 0; i < 200000; i++) { await i; t++; } }"
           "await f(); t;", LIMIT, false, "200000");
    expect("loop", "promises",
           "let t = 0; for (let i = 0; i < 60; i++) { const ps = [];"
           "  for (let j = 0; j < 300 + i % 700; j++) ps.push(Promise.resolve(j).then((v) => v + 1));"
           "  await Promise.all(ps); t += ps.length; } t;", LIMIT, false, "19770");
}

int main(void) {
    test_operations();
    test_operations_under_stress();
    test_loops();
    if (checks_failed) {
        fprintf(stderr, "%d/%d safe-point checks failed\n", checks_failed, checks_run);
        return 1;
    }
    printf("all %d safe-point checks passed\n", checks_run);
    return 0;
}
