#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lamassu.h"
#include "lamassu_compile.h"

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
    long net_bytes;
    long live_allocs;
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

typedef enum { RUN_OK, RUN_COMPILE_ERR, RUN_RUNTIME_ERR, RUN_HARNESS_ERR } RunStatus;

typedef struct {
    JsVmConfig cfg;      /* zeroed = defaults */
    uint64_t fuel;       /* 0 = unlimited */
    double set_global;   /* if set_global_name, predefine this global */
    const char *set_global_name;
} RunOpts;

/* Runs src; returns ToString of the result/error as malloc'd ASCII. */
static RunStatus run_src_opts(const char *src, const RunOpts *opts, char **out) {
    CountAlloc ca = {0, 0};
    JsVmConfig cfg = opts ? opts->cfg : (JsVmConfig){0};
    cfg.realloc_fn = count_realloc;
    cfg.alloc_ud = &ca;
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    if (!vm || !ctx) {
        /* Set *out and release the VM even here: a heap_limit low enough to
         * starve context creation used to leave the caller reading an
         * uninitialized pointer. */
        *out = strdup("harness: could not create vm/context");
        js_vm_free(vm);
        return RUN_HARNESS_ERR;
    }
    if (opts && opts->fuel)
        js_context_set_fuel(ctx, opts->fuel);
    if (opts && opts->set_global_name) {
        JsValue g = js_context_globals(ctx);
        JsValue k = js_atom(vm, (const uint16_t[]){0}, 0);
        (void)k;
        size_t nlen = strlen(opts->set_global_name);
        uint16_t name[64];
        for (size_t i = 0; i < nlen; i++)
            name[i] = (uint16_t)(unsigned char)opts->set_global_name[i];
        JsValue key = js_atom(vm, name, nlen);
        js_gc_protect(vm, &key);
        js_object_set(vm, g, key, js_number(opts->set_global));
        js_gc_unprotect(vm, &key);
    }

    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof(uint16_t));
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];

    RunStatus status;
    const char *err_msg;
    uint32_t err_pos;
    JsValue fn = js_compile_module(ctx, u, len, &err_msg, &err_pos);
    if (!js_is_function(fn)) {
        *out = strdup(err_msg ? err_msg : "compile error");
        status = RUN_COMPILE_ERR;
    } else {
        js_gc_protect(vm, &fn);
        JsValue p = js_run_module(ctx, fn);
        int st = js_promise_state(p);
        bool ok = st == 0 || st == 1;
        JsValue result = js_promise_result(p);
        js_gc_protect(vm, &result);
        JsValue str = js_to_string(ctx, result);
        size_t slen;
        const uint16_t *sunits = js_string_units(str, &slen);
        char *buf = malloc(slen + 1);
        for (size_t i = 0; i < slen; i++)
            buf[i] = sunits[i] < 128 ? (char)sunits[i] : '?';
        buf[slen] = '\0';
        *out = buf;
        status = ok ? RUN_OK : RUN_RUNTIME_ERR;
        js_gc_unprotect(vm, &result);
        js_gc_unprotect(vm, &fn);
    }
    free(u);
    js_vm_free(vm);
    checks_run++;
    if (ca.net_bytes != 0 || ca.live_allocs != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL leak in: %s (net=%ld allocs=%ld)\n", src,
                ca.net_bytes, ca.live_allocs);
    }
    return status;
}

static void expect_result(const char *src, const char *expected) {
    char *out;
    RunStatus st = run_src_opts(src, NULL, &out);
    checks_run++;
    if (st != RUN_OK) {
        checks_failed++;
        fprintf(stderr, "FAIL expected success\n  source: %s\n  got(%d): %s\n",
                src, (int)st, out);
    } else {
        checks_run++;
        if (strcmp(out, expected) != 0) {
            checks_failed++;
            fprintf(stderr, "FAIL wrong result\n  source:   %s\n  expected: %s\n  actual:   %s\n",
                    src, expected, out);
        }
    }
    free(out);
}

static void expect_error(const char *src, RunStatus want, const char *substr) {
    char *out;
    RunStatus st = run_src_opts(src, NULL, &out);
    checks_run++;
    if (st != want) {
        checks_failed++;
        fprintf(stderr, "FAIL expected status %d got %d\n  source: %s\n  out: %s\n",
                (int)want, (int)st, src, out);
    } else {
        checks_run++;
        if (!strstr(out, substr)) {
            checks_failed++;
            fprintf(stderr, "FAIL wrong error\n  source: %s\n  wanted: %s\n  got:    %s\n",
                    src, substr, out);
        }
    }
    free(out);
}

static void test_arithmetic(void) {
    expect_result("1 + 2 * 3;", "7");
    expect_result("(1 + 2) * 3;", "9");
    expect_result("7 % 3;", "1");
    expect_result("2 ** 10;", "1024");
    expect_result("10 / 4;", "2.5");
    expect_result("1 / 0;", "Infinity");
    expect_result("-1 / 0;", "-Infinity");
    expect_result("0 / 0;", "NaN");
    expect_result("0.1 + 0.2;", "0.30000000000000004");
    expect_result("1 / 3;", "0.3333333333333333");
    expect_result("1e21;", "1e+21");
    expect_result("0.000001;", "0.000001");
    expect_result("1e-7;", "1e-7");
    expect_result("-0;", "0");
    expect_result("1e308 * 10;", "Infinity");
}

static void test_strings(void) {
    expect_result("'a' + 1;", "a1");
    expect_result("1 + '2';", "12");
    expect_result("'x' + null + undefined + true;", "xnullundefinedtrue");
    expect_result("let x = 5; `v=${x + 1}!`;", "v=6!");
    expect_result("`${'a'}${'b'}`;", "ab");
    expect_result("'abc'.length;", "3");
    expect_result("'abc'[1];", "b");
    expect_result("'b' < 'c';", "true");
    expect_result("'abc' < 'abd';", "true");
    expect_result("' 42 ' * 1;", "42");
    expect_result("'0x10' * 1;", "16");
    expect_result("'' * 1;", "0");
    expect_result("'4a' * 1;", "NaN");
    expect_result("-'5';", "-5");
}

static void test_coercions_equality(void) {
    expect_result("'1' == 1;", "true");
    expect_result("'1' === 1;", "false");
    expect_result("null == undefined;", "true");
    expect_result("null === undefined;", "false");
    expect_result("NaN === NaN;", "false");
    expect_result("'a' === 'a';", "true");
    expect_result("0 === -0;", "true");
    expect_result("true == 1;", "true");
    expect_result("[] == '';", "true");
    expect_result("+[];", "0");
    expect_result("+true;", "1");
    expect_result("~0;", "-1");
    expect_result("!0;", "true");
    expect_result("typeof undefined;", "undefined");
    expect_result("typeof 1;", "number");
    expect_result("typeof 'a';", "string");
    expect_result("typeof {};", "object");
    expect_result("typeof null;", "object");
    expect_result("typeof not_declared_anywhere;", "undefined");
    expect_result("void 42;", "undefined");
}

static void test_bitwise(void) {
    expect_result("(5 & 3) + (5 | 3) + (5 ^ 3);", "14");
    expect_result("1 << 3;", "8");
    expect_result("-16 >> 2;", "-4");
    expect_result("-16 >>> 28;", "15");
    expect_result("2 ** 0.5 > 1.414 && 2 ** 0.5 < 1.415;", "true");
}

static void test_scoping(void) {
    expect_result("let a = 1; { let a = 2; } a;", "1");
    expect_result("let a = 1; { let b = a + 1; a = b; } a;", "2");
    expect_result("const c = 41; c + 1;", "42");
    expect_error("{ x; let x = 1; }", RUN_RUNTIME_ERR, "before initialization");
    /* a TypeError when the assignment runs, as in V8; code that never runs it is fine */
    expect_error("const c = 1; c = 2;", RUN_RUNTIME_ERR, "TypeError: Assignment to constant variable.");
    expect_result("const c = 1; if (false) c = 2; c;", "1");
    expect_error("const c = 1; c += 2;", RUN_RUNTIME_ERR, "Assignment to constant variable.");
    expect_error("const c = 1; c++;", RUN_RUNTIME_ERR, "Assignment to constant variable.");
    expect_error("const c = 1; const f = () => { c = 3; }; f();", RUN_RUNTIME_ERR, "Assignment to constant variable.");
    expect_error("let d = 1; let d = 2;", RUN_COMPILE_ERR, "already been declared");
    expect_error("x_undeclared = 1;", RUN_RUNTIME_ERR, "is not defined");
    expect_error("missing_global + 1;", RUN_RUNTIME_ERR, "missing_global is not defined");
    /* checked writes (a closure made before the declaration, a switch body) still write once
     * the binding is initialized, and code that never runs early is unaffected */
    expect_result("function g() { n = n + 5; } let n = 1; g(); g(); n;", "11");
    expect_result("let r = 0; function inc() { r++; } for (let i = 0; i < 4; i++) inc(); r;", "4");
    expect_result("let out; switch (0) { case 0: let a = 1; a = a + 2; out = a; } out;", "3");
    expect_result("let out; switch (1) { case 0: break; case 1: let b = 7; out = (() => { b = b * 2; return b; })(); } out;", "14");
    expect_result("if (false) { y = 1; } let y = 2; y;", "2");
    expect_result("let k = 0; for (const v of [1, 2, 3]) { const f = () => { k += v; }; f(); } k;", "6");
}

static void test_control_flow(void) {
    expect_result("let s = 0; let i = 0; while (i < 5) { s += i; i++; } s;", "10");
    expect_result("let s = 0; for (let i = 0; i < 10; i++) s += i; s;", "45");
    expect_result("let n = 0; do { n++; } while (n < 3) n;", "3");
    expect_result("let n = 0; for (let i = 0; i < 10; i++) {"
                  " if (i % 2) continue; if (i > 6) break; n += i; } n;", "12");
    expect_result("let x = 5; let r = ''; if (x > 3) r = 'big'; else r = 'small'; r;",
                  "big");
    expect_result("outer: { let done = false; for (let i = 0; i < 3; i++) {"
                  " for (let j = 0; j < 3; j++) { if (j == 1) continue; } } } 'ok';",
                  "ok");
    /* every label of a chain names the same loop */
    expect_result("let s = ''; a: b: c: for (let i = 0; i < 3; i++) { if (i === 1) continue b; s += i; } s;", "02");
    expect_result("let s = ''; a: b: for (let i = 0; i < 3; i++) { for (let j = 0; j < 3; j++) {"
                  " if (j === 1) continue a; if (i === 2) break b; s += i + '' + j + ' '; } } s;", "00 10 ");
    expect_result("let s = ''; a: b: do { s += 'x'; continue a; } while (s.length < 3); s;", "xxx");
    expect_result("let s = ''; a: b: for (const v of [1, 2, 3]) { if (v === 2) continue a; s += v; } s;", "13");
    expect_result("let s = ''; a: b: { s += 1; break a; } s += 2; s;", "12");
    expect_result("let s = ''; a: if (true) b: for (let i = 0; i < 3; i++) { if (i) break a; s += i; } s;", "0");
    expect_result("let s = ''; a: try { break a; } finally { s += 'f'; } s;", "f");
    expect_result("let r = 0; outer: for (let i = 0; i < 5; i++) {"
                  " for (let j = 0; j < 5; j++) { if (i * j > 3) break outer; r++; } } r;",
                  "9");
    expect_result("let t = ''; switch (2) { case 1: t += 'a'; case 2: t += 'b';"
                  " case 3: t += 'c'; break; default: t += 'd'; } t;", "bc");
    expect_result("let t = ''; switch ('1') { case 1: t = 'num'; break;"
                  " default: t = 'none'; } t;", "none");
    expect_result("let s = 0; for (const v of [1, 2, 3]) s += v; s;", "6");
    expect_result("let r = ''; for (const c of 'ab') r += c + '.'; r;", "a.b.");
    expect_result("let s = ''; for (const [k, v] of [['a', 1], ['b', 2]])"
                  " s += k + v; s;", "a1b2");
}

static void test_objects_arrays(void) {
    expect_result("let o = {a: 1, ['b' + 1]: 2}; o.a + o.b1;", "3");
    expect_result("let o = {x: {y: 1}}; o.x.y += 2; o.x.y;", "3");
    expect_result("let a = [1, 2, 3]; a[1] = 5; a[0] + a[1] + a.length;", "9");
    expect_result("let a = []; a[3] = 1; a.length;", "4");
    expect_result("let a = [1, ...[2, 3], 4]; a.length + '' + a[2];", "43");
    expect_result("let o = {...{a: 1, b: 2}, c: 3}; o.a + o.b + o.c;", "6");
    expect_result("let o = {a: 1}; delete o.a; typeof o.a;", "undefined");
    expect_result("let o = {a: 1}; 'a' in o;", "true");
    expect_result("let o = {a: 1}; 'b' in o;", "false");
    expect_result("0 in [7];", "true");
    expect_result("[1, 2] + '';", "1,2");
    expect_result("[[1, 2], 3] + '';", "1,2,3");
    expect_result("let a = [1]; a.length = 0; a.length;", "0");
    /* out-of-[0, UINT32_MAX] lengths must be rejected before the double ->
     * uint32_t cast, not fed to it (that cast is UB out of range) */
    expect_error("let a = [1]; a.length = -1;", RUN_RUNTIME_ERR, "RangeError");
    expect_error("let a = [1]; a.length = 1e20;", RUN_RUNTIME_ERR, "RangeError");
    expect_error("let a = [1]; a.length = 1.5;", RUN_RUNTIME_ERR, "RangeError");
    /* same UB class in computed property access (value_to_index) — a huge
     * or negative numeric key just isn't a valid index, not a crash */
    expect_result("let a = [1, 2, 3]; a[1e20];", "undefined");
    expect_result("let a = [1, 2, 3]; a[-1];", "undefined");
    expect_result("let a = []; a[1e20] = 'x'; a.length;", "0");
    expect_result("let o = {}; o[1] = 'x'; o['1'];", "x");
    expect_result("let n = {a: {b: {c: 42}}}; n['a']['b'].c;", "42");
    expect_result("let shorthand = 7; let o = {shorthand}; o.shorthand;", "7");
}

/* A property map of up to eight entries has no hash index (js_map.c): its keys are compared in
 * turn, and its enumeration order is sorted in place. The answers are V8's. */
static void test_small_maps(void) {
    expect_result("let o = {b: 1, 2: 1, a: 1, 1: 1}; Object.keys(o).join();",
                  "1,2,b,a");
    expect_result("let o = {a: 1, b: 2, c: 3, d: 4}; delete o.b; delete o.c; o.e = 5; o.b = 6; Object.keys(o).join() + '|' + o.b + o.e + o.c;",
                  "a,d,e,b|65undefined");
    expect_result("let o = {}; for (let i = 0; i < 100; i++) { o['k' + i] = i; if (i >= 2) delete o['k' + (i - 2)]; } Object.keys(o).join() + '|' + o.k99;",
                  "k98,k99|99");
    expect_result("let o = {b: 1}; Object.defineProperty(o, 'h', {value: 2, enumerable: false}); o[3] = 'x'; o[1] = 'y'; [Object.keys(o).join(), o.h, JSON.stringify(o)].join('|');",
                  "1,3,b|2|{\"1\":\"y\",\"3\":\"x\",\"b\":1}");
    expect_result("let o = {z: 0, 7: 1, y: 2, 3: 3}; Object.freeze(o); let r = Object.keys(o).join(); try { o.z = 9; } catch (e) { r += '|threw'; } r + '|' + o.z + o[7] + o.y + o[3];",
                  "3,7,z,y|threw|0123");
    expect_result("let o = {a: 1, 9: 2, b: 3, 4: 4}; delete o[9]; o[2] = 5; delete o.a; o.a = 6; Object.entries(o).join(';');",
                  "2,5;4,4;b,3;a,6");
    expect_result("let bad = [];\n"
                  "for (let n = 0; n <= 20; n++) {\n"
                  "  let o = {}, names = [], idx = [];\n"
                  "  for (let i = 0; i < n; i++) {\n"
                  "    if (i % 3 === 1) { let k = 100 - i; o[k] = i; idx.push(k); }\n"
                  "    else { o['k' + i] = i; names.push('k' + i); }\n"
                  "  }\n"
                  "  idx.sort((a, b) => a - b);\n"
                  "  let want = idx.map(String).concat(names).join();\n"
                  "  if (Object.keys(o).join() !== want) bad.push('order ' + n);\n"
                  "  for (let i = 0; i < n; i++) if (o[i % 3 === 1 ? 100 - i : 'k' + i] !== i) bad.push('value ' + n + ' ' + i);\n"
                  "  if (o.missing !== undefined || 'k999' in o) bad.push('miss ' + n);\n"
                  "  let keep = [];\n"
                  "  for (let i = 0; i < n; i++) {\n"
                  "    let k = i % 3 === 1 ? String(100 - i) : 'k' + i;\n"
                  "    if (i % 2) delete o[k]; else keep.push(k);\n"
                  "  }\n"
                  "  let ki = keep.filter(k => k[0] !== 'k').sort((a, b) => a - b), kn = keep.filter(k => k[0] === 'k');\n"
                  "  if (Object.keys(o).join() !== ki.concat(kn).join()) bad.push('after delete ' + n);\n"
                  "  o.late = 1; o[5] = 2;\n"
                  "  let ki2 = ki.concat(['5']).sort((a, b) => a - b);\n"
                  "  if (Object.keys(o).join() !== ki2.concat(kn, ['late']).join()) bad.push('after add ' + n);\n"
                  "  if (o.late !== 1 || o[5] !== 2) bad.push('late ' + n);\n"
                  "}\n"
                  "bad.length ? bad.join(';') : 'ok';",
                  "ok");
}

static void test_destructuring(void) {
    expect_result("let [a, , b = 10] = [1, 2]; a + b;", "11");
    expect_result("let {p, q: {r} = {r: 5}} = {p: 2}; p + r;", "7");
    expect_result("let a, b; [a, b] = [1, 2]; a + b;", "3");
    expect_result("let o = {}; [o.x, o.y] = [3, 4]; o.x * o.y;", "12");
    expect_result("let {m = 1, n = 2} = {m: 10}; m + n;", "12");
    expect_result("let [[x], [y]] = [[1], [2]]; x + y;", "3");
}

static void test_logical_optional(void) {
    expect_result("null ?? 'd';", "d");
    expect_result("0 ?? 'd';", "0");
    expect_result("0 || 'x';", "x");
    expect_result("'' && 'y';", "");
    expect_result("let o = null; typeof o?.a;", "undefined");
    expect_result("let o = null; o?.a.b.c;", "undefined");
    expect_result("let o = {a: {b: 2}}; o?.a?.b;", "2");
    expect_result("let v = null; v ?\?= 5; v;", "5");
    expect_result("let v = 1; v ?\?= 5; v;", "1");
    expect_result("let v = 1; v &&= 7; v;", "7");
    expect_result("let v = 0; v ||= 9; v;", "9");
    expect_result("let o = {n: null}; o.n ?\?= 3; o.n;", "3");
    expect_result("let o = {n: 5}; o['n'] &&= 6; o.n;", "6");
    expect_result("true ? 'y' : 'n';", "y");
    expect_result("let x = (1, 2, 3); x;", "3");
}

static void test_update_ops(void) {
    expect_result("let i = 5; i++ + i;", "11");
    expect_result("let i = 5; ++i + i;", "12");
    expect_result("let i = 5; i--; i;", "4");
    expect_result("let o = {n: 5}; o.n++ + o.n;", "11");
    expect_result("let o = {n: 5}; ++o.n + o.n;", "12");
    expect_result("let a = [5]; a[0]++ + a[0];", "11");
    expect_result("let s = '5'; s++; s;", "6");
}

static void test_errors(void) {
    expect_error("null.x;", RUN_RUNTIME_ERR, "TypeError");
    expect_error("undefined.foo;", RUN_RUNTIME_ERR, "reading 'foo'");
    expect_error("let o; o.a.b;", RUN_RUNTIME_ERR, "TypeError");
    expect_error("throw 'boom';", RUN_RUNTIME_ERR, "boom");
    expect_error("let x = 1; x.y = 2;", RUN_RUNTIME_ERR, "TypeError: Cannot create property 'y' on number '1'");
    expect_error("1 in 2;", RUN_RUNTIME_ERR, "TypeError: Cannot use 'in' operator to search for '1' in 2");
    expect_error("for (const x of 42) {}", RUN_RUNTIME_ERR, "not iterable");
    /* regex landed (phase 10): a literal now evaluates to an object */
    expect_result("let r = /a+/; r.source;", "a+");
    expect_error("import 'm';", RUN_COMPILE_ERR, "module loader");
    /* a hoisted export is reported the same way, not as an internal error */
    expect_error("export function f() {} f();", RUN_COMPILE_ERR, "module loader");
    expect_error("export default function () {}", RUN_COMPILE_ERR, "module loader");
    expect_error("let x = await y;", RUN_RUNTIME_ERR, "y is not defined");
}

static void test_functions(void) {
    expect_result("function add(a, b) { return a + b; } add(2, 3);", "5");
    expect_result("const sq = x => x * x; sq(6);", "36");
    expect_result("let f = function(n) { return n + 1; }; f(9);", "10");
    expect_result("(x => x + 1)(41);", "42");
    expect_result("function f() { return; } typeof f();", "undefined");
    expect_result("function f() {} typeof f;", "function");
    /* default and rest params */
    expect_result("function g(a, b = 10) { return a + b; } g(5);", "15");
    expect_result("function g(a, b = 10) { return a + b; } g(5, 6);", "11");
    expect_result("function sum(...xs) { let s = 0; for (const x of xs) s += x; return s; }"
                  " sum(1, 2, 3, 4);", "10");
    expect_result("function h(a, ...rest) { return a + '/' + rest.length; } h(1, 2, 3);",
                  "1/2");
    /* `arguments`: a plain array of the actual args (subset choice) */
    expect_result("function f(a) { return arguments.length; } f(1, 2, 3);", "3");
    expect_result("function f() { return arguments.length; } f();", "0");
    expect_result("function f(a) { return [...arguments].join(','); } f(1, 2, 3);", "1,2,3");
    expect_result("function f(a, b) { let s = 0; for (const x of arguments) s += x; return s; }"
                  " f(1, 2, 3, 4);", "10");
    expect_result("function f(a) { return Array.isArray(arguments); } f(1);", "true");
    expect_result("function f(a) { a = 9; return arguments[0]; } f(1);", "1"); /* unmapped */
    expect_result("function f(a, b = arguments.length) { return b; } f(1);", "1");
    expect_result("function f(a, ...r) { return arguments.length + '/' + r.length; } f(1, 2, 3);",
                  "3/2");
    expect_result("function f(a) { return (() => arguments.length)(); } f(1, 2);", "2");
    expect_result("function f(a) { return (() => (() => arguments[1])())(); } f(1, 'x');", "x");
    expect_result("function o() { function i() { return arguments.length; } return i(1); }"
                  " o(1, 2, 3);", "1");
    expect_result("function o() { const g = function() { return arguments.length; };"
                  " return g(); } o(1, 2, 3);", "0");
    expect_result("function f() { const a = arguments; return () => a.length; } f(1, 2, 3)();",
                  "3");
    expect_result("function C() { this.n = arguments.length; } new C(1, 2).n;", "2");
    expect_result("async function f(a) { return arguments.length; } await f(1, 2, 3);", "3");
    /* Function.prototype.arguments is V8's accessor, which throws for a strict function */
    expect_error("function f() {} typeof f.arguments;", RUN_RUNTIME_ERR,
                 "'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions");
    expect_error("arguments;", RUN_RUNTIME_ERR, "arguments is not defined");
    expect_error("(() => arguments.length)();", RUN_RUNTIME_ERR, "arguments is not defined");
    expect_error("function f(arguments) {}", RUN_COMPILE_ERR, "Unexpected eval or arguments in strict mode");
    expect_error("function f() { arguments = 1; }", RUN_COMPILE_ERR, "Unexpected eval or arguments in strict mode");
    /* destructuring params */
    expect_result("function p({x, y}) { return x + y; } p({x: 3, y: 4});", "7");
    expect_result("function q([a, b]) { return a * b; } q([5, 6]);", "30");
    /* recursion */
    expect_result("function fact(n) { return n <= 1 ? 1 : n * fact(n - 1); } fact(5);", "120");
    expect_result("function fib(n) { return n < 2 ? n : fib(n-1) + fib(n-2); } fib(10);", "55");
    /* hoisting: callable before its declaration */
    expect_result("let r = early(); function early() { return 7; } r;", "7");
    /* methods */
    expect_result("let o = {n: 3, get() { return this.n; }}; o.get();", "3");
    expect_result("let o = {v: 10, inc() { this.v++; return this.v; }}; o.inc(); o.inc();",
                  "12");
    /* spread call */
    expect_result("function add3(a, b, c) { return a + b + c; } add3(...[1, 2, 3]);", "6");
}

static void test_new(void) {
    /* basic construction: fresh object, `this` bound, fields visible */
    expect_result("function P(x, y) { this.x = x; this.y = y; }"
                  " let p = new P(3, 4); p.x + '/' + p.y;", "3/4");
    /* no-parens form */
    expect_result("function E() { this.tag = 'e'; } new E().tag;", "e");
    /* each instance gets its own object */
    expect_result("function P(x) { this.x = x; } let a = new P(1), b = new P(2);"
                  " a === b;", "false");
    expect_result("function P(x) { this.x = x; } let a = new P(1), b = new P(2);"
                  " a.x + '/' + b.x;", "1/2");
    /* fn.prototype: auto-created, shared, writable, backs inherited lookups */
    expect_result("function F() {} typeof F.prototype;", "object");
    expect_result("function F() {} F.prototype === F.prototype;", "true");
    expect_result("function F() {} F.prototype.constructor === F;", "true");
    expect_result("function C() { this.n = 0; }"
                  " C.prototype.inc = function() { this.n++; return this; };"
                  " new C().inc().inc().inc().n;", "3");
    expect_result("function C() {} C.prototype.greet = function() { return 'hi'; };"
                  " let a = new C(), b = new C(); a.greet() + b.greet();", "hihi");
    /* own property shadows an inherited one */
    expect_result("function C() {} C.prototype.v = 1;"
                  " let a = new C(); a.v = 2; a.v + '/' + new C().v;", "2/1");
    /* prototype-chain inheritance across constructors */
    expect_result("function Animal(n) { this.name = n; }"
                  " Animal.prototype.speak = function() { return this.name + ' speaks'; };"
                  " function Dog(n) { this.name = n; } Dog.prototype = new Animal('proto');"
                  " new Dog('Rex').speak();", "Rex speaks");
    /* constructor return-value override: object wins, primitive is discarded */
    expect_result("function W() { this.a = 1; return {b: 2}; }"
                  " let w = new W(); (w.a === undefined) + '/' + w.b;", "true/2");
    expect_result("function P() { this.a = 42; return 99; }"
                  " let r = new P(); r.a + '/' + (typeof r);", "42/object");
    /* member-expression callees and chaining */
    expect_result("let ns = {}; ns.P = function(x) { this.x = x; };"
                  " new ns.P(7).x;", "7");
    expect_result("function C() { this.n = 1; } new C().n + 1;", "2");
    /* spread constructor args */
    expect_result("function P(a, b, c) { this.s = a + b + c; }"
                  " new P(...[1, 2, 3]).s;", "6");
    /* not constructible */
    expect_error("let f = x => x; new f();", RUN_RUNTIME_ERR, "not a constructor");
    expect_error("async function f() {} new f();", RUN_RUNTIME_ERR, "not a constructor");
    expect_error("new (5)();", RUN_RUNTIME_ERR, "not a constructor");
    expect_error("new NoSuchThing();", RUN_RUNTIME_ERR, "is not defined");
    /* `prototype` takes any value, as in V8; `new` then uses Object.prototype */
    expect_result("function F() {} F.prototype = 5; typeof F.prototype;", "number");
}

/* Array/RegExp/Date/Map/Set instance methods are reached purely through a
 * real, script-visible X.prototype and a genuine [[Prototype]] chain (the
 * same mechanism `new Foo()` uses) — no hidden per-kind method table. */
static void test_real_prototypes(void) {
    expect_result("typeof Array.prototype;", "object");
    expect_result("Object.getPrototypeOf([]) === Array.prototype;", "true");
    expect_result("[].constructor === Array;", "true");
    expect_result("Array.prototype.push === [].push;", "true");
    /* arrays built deep inside other builtins get the real prototype too */
    expect_result("Object.getPrototypeOf([1,2].map(x => x)) === Array.prototype;", "true");
    expect_result("Object.getPrototypeOf(JSON.parse('[1]')) === Array.prototype;", "true");
    /* monkey-patching the real prototype reaches existing instances */
    expect_result("Array.prototype.double = function() { return this.map(x => x * 2); };"
                  " [1,2,3].double().join(',');", "2,4,6");
    expect_result("let a = [1]; Array.prototype.tag = 'x'; a.tag;", "x");
    /* Map/Set: same deal */
    expect_result("Object.getPrototypeOf(new Map()) === Map.prototype;", "true");
    expect_result("new Map().constructor === Map;", "true");
    expect_result("Map.prototype.get === new Map().get;", "true");
    expect_result("Object.getPrototypeOf(new Set()) === Set.prototype;", "true");
    expect_result("new Set().constructor === Set;", "true");
    /* Object.setPrototypeOf rewires lookup for plain objects too */
    expect_result("function Base() {} Base.prototype.hi = function() { return 'hi'; };"
                  " let o = {}; Object.setPrototypeOf(o, Base.prototype); o.hi();", "hi");
    expect_result("function Base() {} let o = {};"
                  " Object.setPrototypeOf(o, Base.prototype);"
                  " Object.getPrototypeOf(o) === Base.prototype;", "true");
    /* getPrototypeOf on values with no [[Prototype]] slot: what V8 gives, not a crash */
    expect_result("Object.getPrototypeOf(5) === Number.prototype;", "true");
    expect_result("Object.getPrototypeOf('s') === String.prototype;", "true");
    expect_result("Object.getPrototypeOf(true) === Boolean.prototype;", "true");
    /* the primitives' prototypes stand for 0, "" and false, as V8's wrapper objects do */
    expect_result("String(Boolean.prototype) + String(Number.prototype) + '|' + String(String.prototype) + '|';", "false0||");
    expect_result("Object.getPrototypeOf(function(){}) === Object.getPrototypeOf(Math.max);", "true");
    expect_result("Object.getPrototypeOf(Object.getPrototypeOf(function(){})) === Object.prototype;", "true");
    /* user-defined `new` prototype chains are unaffected by any of this */
    expect_result("function Animal(n) { this.name = n; }"
                  " Animal.prototype.speak = function() { return this.name + ' speaks'; };"
                  " new Animal('Rex').speak();", "Rex speaks");
    expect_error("Object.getPrototypeOf(null);", RUN_RUNTIME_ERR, "TypeError");
    expect_error("Object.setPrototypeOf({}, 5);", RUN_RUNTIME_ERR, "TypeError");
}

/*
 * A prototype chain is as long as a script makes it, and every walk of one goes to its end: there
 * was a bound of 1000 links (10000 in places) past which an inherited property was not found, `in`
 * said no, `o.__proto__ = x` made an own property of that name, and an error deep in a chain did
 * not convert to a string. A chain through functions or promises was followed by a call a link,
 * and one of 120,000 ran off the C stack. Expected values from Node.
 */
static void test_long_prototype_chains(void) {
#define DEEP_OBJ(first, n) "let top = " first ", p = top; for (let i = 0; i < " #n "; i++) p = Object.create(p); "
    expect_result(DEEP_OBJ("{ marker: 7 }", 5000)
                  "[p.marker, 'marker' in p, typeof p.toString, p.missing, 'missing' in p, p instanceof Object,"
                  " top.isPrototypeOf(p)].join();",
                  "7,true,function,,false,true,true");
    /* the __proto__ setter is Object.prototype's, at the far end */
    expect_result(DEEP_OBJ("{}", 5000) "const x = { tag: 'x' }; p.__proto__ = x;"
                  " [Object.getPrototypeOf(p) === x, Object.keys(p).length, Object.getOwnPropertyNames(p).length,"
                  " p.tag].join();",
                  "true,0,0,x");
    /* a read-only property at the far end refuses the write */
    expect_result("const t = {}; Object.defineProperty(t, 'ro', { value: 1, writable: false });"
                  DEEP_OBJ("t", 5000)
                  "let threw = false; try { p.ro = 2; } catch (e) { threw = e instanceof TypeError; }"
                  " p.w = 3; [threw, p.ro, Object.keys(p).join('')].join();",
                  "true,1,w");
    expect_result(DEEP_OBJ("new Map()", 5000) "Object.prototype.toString.call(p);", "[object Map]");
    expect_result(DEEP_OBJ("[1, 2, 3]", 20000) "Array.from(p).join();", "1,2,3");
    expect_result(DEEP_OBJ("/b/", 20000)
                  "let threw = false; try { 'abc'.includes(p); } catch (e) { threw = e instanceof TypeError; } threw;",
                  "true");
    expect_result(DEEP_OBJ("{ name: 'N', message: 'm' }", 20000) "Error.prototype.toString.call(p);", "N: m");
    expect_result(DEEP_OBJ("new RangeError('deep')", 20000)
                  "[p instanceof RangeError, p.message, String(p), typeof p.stack].join();",
                  "true,deep,RangeError: deep,string");
#undef DEEP_OBJ
    /* through functions, promises and a mix: each new link goes on top, where the check for a
     * cycle has nothing to walk */
#define DEEP_UP(leaf, link) "const leaf = " leaf "; let cur = leaf; for (let i = 0; i < 100000; i++)" \
                            " { const g = " link "; Object.setPrototypeOf(cur, g); cur = g; } "
    expect_result(DEEP_UP("function () {}", "function () {}") "cur.marker = 1; leaf.zzz = 2;"
                  " [leaf.marker, 'marker' in leaf, leaf.missing, 'missing' in leaf, leaf instanceof Object,"
                  " typeof leaf.call, leaf.zzz].join();",
                  "1,true,,false,true,function,2");
    expect_result(DEEP_UP("Promise.resolve(1)", "Promise.resolve(0)") "cur.marker = 1; leaf.zzz = 2;"
                  " [leaf.marker, 'marker' in leaf, leaf.missing, 'missing' in leaf, typeof leaf.then,"
                  " leaf instanceof Promise, leaf.zzz].join();",
                  "1,true,,false,function,true,2");
    expect_result(DEEP_UP("{}", "i & 1 ? function () {} : {}") "cur.marker = 1; leaf.zzz = 2;"
                  " [leaf.marker, 'marker' in leaf, leaf.missing, 'missing' in leaf, typeof leaf.call,"
                  " typeof leaf.toString, leaf.zzz].join();",
                  "1,true,,false,function,function,2");
    /* a deleted name and length are the prototype's, link after link */
    expect_result("const f0 = function () {}; delete f0.name; delete f0.length;"
                  DEEP_UP("f0", "function (a, b) {}; delete g.name; delete g.length")
                  "[leaf.name === '', leaf.length, 'name' in leaf].join();",
                  "true,0,true");
    /* an array's constructor that is no builtin, asked for its species */
    expect_result(DEEP_UP("function () {}", "function () {}")
                  "const a = [1, 2]; a.constructor = leaf; Array.isArray(a.map((x) => x));", "true");
#undef DEEP_UP
}

/* The fused instructions (SET_LOCAL_POP, INC_LOCAL, DEC_LOCAL) behave as the ones they replace:
 * ++ and -- convert as an expression's do, and a store is not fused with a POP a jump lands on
 * (a conditional's, a logical's, an optional chain's or a switch's join). Expected values from Node. */
static void test_fused_ops(void) {
    /* a join's POP left out would leave a value under the call's arguments */
    expect_result("function j2(a, b) { return a + '/' + b; } function sj(c) { let x = 0, y = 0; const r = j2('a', (c ? x = 1 : x = 2, c && (y = 3), c || (y = 4), x = c ?? (x = 5), 'b')); return [r, x, y].join(); } [sj(true), sj(false), sj(null)].join(' ');",
                  "a/b,true,3 a/b,false,4 a/b,5,4");
    expect_result("function j3(a, b) { return a + '/' + b; } function so(o) { let x = 0; return j3('a', (x = o?.p, 'b')) + x; } [so(null), so({ p: 1 })].join(' ');",
                  "a/bundefined a/b1");
    expect_result("function j4(a, b) { return a + '/' + b; } function ss(v) { let x = 0; return j4('a', (() => { switch (v) { case 1: x = 1; case 2: x = 2; } return 'b'; })()) + x; } [ss(1), ss(3)].join(' ');",
                  "a/b2 a/b0");
    expect_result("let calls = 0; function f() { let s = '5'; s++; let t = '5'; t--; let u; u++; let n = null; n++; let b = 1n; b++; let c = 3n; c--; let o = { valueOf() { calls++; return 7; } }; o++; let d = { toString() { return '2'; } }; d--; let x = 1.5; --x; return [s, typeof s, t, u, n, b, typeof b, c, o, calls, d, x].join(); } f();",
                  "6,number,4,NaN,1,2,bigint,2,8,1,1,0.5");
    expect_result("let r = []; for (let i = 3; i > 0; i--) r.push(i); r.join();",
                  "3,2,1");
    expect_result("function g(c) { let x = 0; c ? x = 1 : x = 2; return x; } [g(true), g(false)].join();",
                  "1,2");
    expect_result("function h(c) { let x = 0, y = 0; c && (x = 5); c || (y = 6); return x + ':' + y; } [h(true), h(false)].join();",
                  "5:0,0:6");
    expect_result("function k(c) { let x = 0; x = c ?? (x = 9); return x; } [k(1), k(null)].join();",
                  "1,9");
    expect_result("function m(a) { let x; if (a) x = 1; else x = 2; let y = 3; return x + y; } [m(1), m(0)].join();",
                  "4,5");
    expect_result("function w(a, b) { let x = 0; a ? (b ? x = 1 : x = 2) : x = 3; return x; } [w(1, 1), w(1, 0), w(0, 0)].join();",
                  "1,2,3");
    expect_result("function sw(v) { let x = 0; switch (v) { case 1: x = 1; case 2: x += 2; break; default: x = 9; } return x; } [sw(1), sw(2), sw(3)].join();",
                  "3,2,9");
    expect_result("function tf() { let x = 0; try { x = 1; } finally { x = x + 1; } return x; } tf();",
                  "2");
    expect_result("function oc(o) { let x = 0; x = o?.p; return x; } [oc(null), oc({ p: 4 })].join();",
                  ",4");
    expect_result("function lb() { let n = 0; outer: for (let i = 0; i < 3; i++) { for (let j = 0; j < 3; j++) { if (j === 1) continue outer; n = n + 10; } } return n; } lb();",
                  "30");
    expect_result("function ci() { let i = 0; const g = () => i; i++; i++; ++i; i--; return g(); } ci();",
                  "2");
    expect_result("function td() { let r; { r = () => z; } let z = 1; z++; return r(); } td();",
                  "2");
    expect_result("function cs() { const c = 1; try { c++; } catch (e) { return e.message; } } cs();",
                  "Assignment to constant variable.");
    expect_result("let a = 1; a++;",
                  "1");
    expect_result("let a2 = 1; a2++; a2;",
                  "2");
    expect_result("function sq() { let i = 0, j = 10; for (; i < 3; i++, j--) {} return i + ':' + j; } sq();",
                  "3:7");
    expect_result("function dw() { let i = 0; do i++; while (i < 5); return i; } dw();",
                  "5");
    expect_result("function bi() { let b = 2n ** 64n; b++; return String(b); } bi();",
                  "18446744073709551617");
    expect_result("function tz() { let u = { valueOf() { throw new RangeError('no'); } }; let n = 0; try { u++; } catch (e) { n = e.name; } return [n, typeof u].join(); } tz();",
                  "RangeError,object");
}

static void test_closures(void) {
    expect_result("function counter() { let n = 0; return () => ++n; }"
                  " let c = counter(); c(); c(); c();", "3");
    expect_result("function make(x) { return () => x; } let f = make(42); f();", "42");
    expect_result("function adder(a) { return b => a + b; } adder(10)(5);", "15");
    /* independent closure instances */
    expect_result("function mk() { let n = 0; return () => ++n; }"
                  " let a = mk(), b = mk(); a(); a(); b(); a() + '/' + b();", "3/2");
    /* per-iteration loop bindings */
    expect_result("let fns = []; for (let i = 0; i < 3; i++) fns[i] = () => i;"
                  " fns[0]() + '' + fns[1]() + fns[2]();", "012");
    expect_result("let fns = []; for (const v of [10, 20, 30]) fns[fns.length] = () => v;"
                  " fns[0]() + '/' + fns[2]();", "10/30");
    /* a for loop closes its per-iteration binding only when a closure takes it: in the body,
     * the head, a nested block or a nested function, or the update clause (compiled after the
     * close, so asked by what it contains) */
    expect_result("let fs = []; for (let i = 0; i < 3; i++, fs.push(() => i)) {}"
                  " fs.map(f => f()).join();", "1,2,3");
    expect_result("let fs = []; for (let i = 0; fs.push(() => i), i < 2; i++) {}"
                  " fs.map(f => f()).join();", "0,1,2");
    expect_result("let fs = []; for (let i = 0; i < 3; i++) { { let j = i; fs.push(() => j * 10 + i); } }"
                  " fs.map(f => f()).join();", "0,11,22");
    expect_result("let fs = []; for (let i = 0; i < 3; i++) { const g = () => () => i; fs.push(g()); }"
                  " fs.map(f => f()).join();", "0,1,2");
    expect_result("let fs = []; for (let i = 0; i < 4; i++) { if (i % 2) continue; fs.push(() => i); }"
                  " fs.map(f => f()).join();", "0,2");
    expect_result("let s = 0; for (let i = 0; i < 5; i++) s += i; s;", "10");
    /* open upvalues of several frames and blocks, captured out of slot order and closed by a
     * block exit, a return and a loop iteration while others stay open below them */
    expect_result("let a = 1; const fa = () => a; let r = [];"
                  " { let b = 2; let c = 3; const fc = () => c; const fb = () => b; b = 20; c = 30; r.push(fb() + fc()); }"
                  " function f(n) { let x = n; const gx = () => x; x++; return gx; }"
                  " const g1 = f(1), g2 = f(5); a = 7; r.push(fa(), g1(), g2()); r.join();", "50,7,2,6");
    expect_result("function deep(n, acc) { let v = n; acc.push(() => v); if (n) deep(n - 1, acc); v = -n; return acc; }"
                  " deep(3, []).map(f => f()).join();", "-3,-2,-1,0");
    /* shared upvalue between two closures */
    expect_result("function pair() { let n = 0; return [() => ++n, () => n]; }"
                  " let [inc, get] = pair(); inc(); inc(); get();", "2");
    /* nested closures capturing multiple levels */
    expect_result("function a(x) { return function b(y) { return function c(z)"
                  " { return x + y + z; }; }; } a(1)(2)(3);", "6");
    /* arrow captures lexical this */
    expect_result("let o = {v: 5, f() { let g = () => this.v; return g(); }}; o.f();", "5");
}

/* A jump out of blocks (break, continue, a throw to a handler in the same function, a break or a
 * return through a finally) closes what closures took from them before their slots are used
 * again, and every way out of a block lets go of what its bindings held */
static void test_dead_slots(void) {
    expect_result("let f; for (;;) { let x = 1; f = () => x; break; } { let y = 2; } f();", "1");
    expect_result("let g; try { let z = 3; g = () => z; throw 0; } catch (e) {} { let w = 4; } g();", "3");
    expect_result("let h; lab: { let q = 5; h = () => q; break lab; } { let r = 6; } h();", "5");
    expect_result("const fs = []; for (let i = 0; i < 3; i++) { { let x = i * 10; fs.push(() => x);"
                  " if (i < 2) continue; } } fs.map(f => f()).join();", "0,10,20");
    expect_result("const gs = []; let j = 0; while (j < 3) { j++; { let y = j; gs.push(() => y); continue; } }"
                  " gs.map(f => f()).join();", "1,2,3");
    expect_result("let h; for (;;) { try { let z = 1; h = () => z; break; } finally { let w = 2; w; } } h();", "1");
    expect_result("function r() { let k; try { let a = 3; k = () => a; return k; } finally { let b = 4; b; } }"
                  " r()();", "3");
    expect_result("let m; outer: for (let i = 0; i < 2; i++) { for (const q of [5, 6]) { let v = q + i;"
                  " m = () => v; break outer; } } { let n1 = 0, n2 = 0, n3 = 0; n1 + n2 + n3; } m();", "5");
    expect_result("let c; try { try { let e1 = 7; c = () => e1; throw 1; } catch (e) { let p = 8; throw 2; } }"
                  " catch (e) { let s = 9; s; } c();", "7");
    expect_result("let c; switch (1) { case 1: { let sv = 11; c = () => sv; break; } } { let a1 = 12; a1; } c();",
                  "11");
    expect_result("const ks = []; for (const o of [1, 2, 3]) { const t = o; ks.push(() => t + o);"
                  " if (o === 2) continue; } ks.map(f => f()).join();", "2,4,6");

    /* what a dead binding held is freed: N is 60% of what the heap holds, so a second MAKE
     * succeeds only if the first was let go of */
    static const char prelude[] =
        "function cap() { const a = []; try { for (;;) a.push([a.length]); } catch (e) { return a.length; } }"
        " const n = cap() * 0.6;"
        " function make() { const a = []; while (a.length < n) a.push([a.length]); return a; } let kept; ";
    static const char *const exits[] = {
        "{ const big = make(); }",
        "try { throw make(); } catch (e) {}",
        "try { { const big = make(); throw 0; } } catch {}",
        "for (;;) { { const big = make(); break; } }",
        "for (let k = 0; k < 1; k++) { const big = make(); }",
        "for (let k = 0; k < 1; k++) { { const big = make(); continue; } }",
        "for (;;) { try { const big = make(); break; } finally { const k2 = make(); } }",
        "function f() { try { const big = make(); return 1; } finally { const k2 = make(); } } f();",
        "out: { const big = make(); break out; }",
        "switch (1) { case 1: { const big = make(); break; } }",
        "for (const x of [1]) { const big = make(); }",
        "while (!kept) { const big = make(); kept = 1; }",
    };
    for (size_t i = 0; i < sizeof exits / sizeof *exits; i++) {
        char src[1024];
        snprintf(src, sizeof src, "%s%s kept = make(); 'freed';", prelude, exits[i]);
        RunOpts opts = {0};
        opts.cfg.heap_limit = 2u * 1024 * 1024;
        char *out;
        RunStatus st = run_src_opts(src, &opts, &out);
        checks_run++;
        if (st != RUN_OK || strcmp(out, "freed") != 0) {
            checks_failed++;
            fprintf(stderr, "FAIL dead binding kept\n  exit: %s\n  got(%d): %s\n", exits[i], (int)st, out);
        }
        free(out);
    }
}

static void test_exceptions(void) {
    expect_result("let r; try { throw 'x'; } catch (e) { r = 'caught ' + e; } r;", "caught x");
    expect_result("let r = 0; try { r = 1; } catch { r = 2; } r;", "1");
    expect_result("let log = ''; try { log += 'a'; throw 1; } catch { log += 'b'; }"
                  " finally { log += 'c'; } log;", "abc");
    expect_result("let log = ''; try { log += 'a'; } finally { log += 'b'; } log;", "ab");
    /* finally runs on return */
    expect_result("function f() { try { return 'r'; } finally { } } f();", "r");
    expect_result("let log = ''; function f() { try { return 1; } finally { log += 'f'; } }"
                  " f(); log;", "f");
    /* exception propagates across a call */
    expect_result("function boom() { throw 'deep'; } let r;"
                  " try { boom(); } catch (e) { r = e; } r;", "deep");
    /* runtime TypeError is catchable, and is a real TypeError object */
    expect_result("let r; try { null.x; } catch (e) { r = typeof e === 'object' && e.name === 'TypeError'"
                  " && e.message === \"Cannot read properties of null (reading 'x')\"; } r;",
                  "true");
    /* finally runs even when catch rethrows */
    expect_result("let log = ''; try { try { throw 1; } catch { log += 'c'; throw 2; }"
                  " finally { log += 'f'; } } catch (e) { log += 'o' + e; } log;", "cfo2");
    /* nested try, inner catches */
    expect_result("let r = ''; try { try { throw 'a'; } catch { r += '1'; } r += '2'; }"
                  " catch { r += 'X'; } r;", "12");
    /* break through finally */
    expect_result("let log = ''; for (let i = 0; i < 3; i++) {"
                  " try { if (i === 1) break; log += i; } finally { log += 'f'; } } log;",
                  "0ff");
    /* throw an object */
    expect_result("let r; try { throw {code: 42}; } catch (e) { r = e.code; } r;", "42");
    /* Error-like propagation with message */
    expect_error("throw 'top-level';", RUN_RUNTIME_ERR, "top-level");
}

static void test_fuel(void) {
    RunOpts opts = {0};
    opts.fuel = 10000;
    char *out;
    RunStatus st = run_src_opts("while (true) {}", &opts, &out);
    CHECK(st == RUN_RUNTIME_ERR);
    CHECK(strstr(out, "budget") != NULL);
    free(out);

    /* enough fuel: completes */
    opts.fuel = 1000000;
    st = run_src_opts("let s = 0; for (let i = 0; i < 100; i++) s += i; s;", &opts, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "4950") == 0);
    free(out);

    /* a native's loop is charged a step at a time, as the script's own would be: an array method
     * over an object whose length is 2**53 - 1 is not one instruction, and no catch outlasts it */
    static const char *const loops[] = {
        "A.indexOf.call(big, 1)",        "A.lastIndexOf.call(big, 1)", "A.includes.call(big, 1)",
        "A.fill.call(big, 0)",           "A.reverse.call(big)",        "A.forEach.call(big, () => 0)",
        "A.find.call(big, () => false)", "A.reduce.call(big, (a) => a, 0)", "A.join.call(big, '')",
        "A.copyWithin.call(big, 1, 0)",  "A.unshift.call({ length: 2 ** 52 }, 1)",
        "A.shift.call(big)",             "A.splice.call(big, 0, 1)",   "A.sort.call(big)",
    };
    /* and so is a native's own work where it grows faster than its input: a BigInt's digits
     * (quadratic in its length: minutes for this one), a normalization (the ordering of a run of
     * marks is quadratic) */
    static const char *const works[] = {
        "((1n << 3000000n) - 1n).toString()",
        "('a' + '\\u0301'.repeat(200000) + '\\u0323'.repeat(200000)).normalize('NFD')",
        "String((1n << 3000000n) - 1n)",
        "`${(1n << 3000000n) - 1n}`",
        /* BigInt arithmetic: a multiplication, a division, a power, a parse (BigInt(), ==, <) */
        "((1n << 3000000n) - 1n) * ((1n << 3000000n) - 3n)",
        "(1n << 6000000n) / ((1n << 3000000n) - 1n)",
        "(1n << 6000000n) % ((1n << 3000000n) - 1n)",
        "((1n << 1000n) - 1n) ** 3000n",
        "BigInt('9'.repeat(3000000))",
        "1n == '9'.repeat(3000000)",
        "1n < '9'.repeat(3000000)",
    };
    opts.fuel = 200000;
    for (size_t i = 0; i < sizeof loops / sizeof loops[0]; i++) {
        char src[256];
        snprintf(src, sizeof src,
                 "const A = Array.prototype, big = { length: 2 ** 53 - 1 };"
                 "try { %s; } catch (e) {} 'never';", loops[i]);
        st = run_src_opts(src, &opts, &out);
        CHECK(st == RUN_RUNTIME_ERR);
        CHECK(strstr(out, "budget") != NULL);
        free(out);
    }
    opts.fuel = 2000000;
    for (size_t i = 0; i < sizeof works / sizeof works[0]; i++) {
        char src[256];
        snprintf(src, sizeof src, "try { %s; } catch (e) {} 'never';", works[i]);
        st = run_src_opts(src, &opts, &out);
        CHECK(st == RUN_RUNTIME_ERR);
        CHECK(strstr(out, "budget") != NULL);
        free(out);
    }
    /* and the work of builtins that is bounded within a call but not across calls: a copy, a
     * comparison, a search, a scan, an allocation, a match. Each case runs its expression K times
     * (K:expr): few enough that the loop's own instructions fit the budget many times over (the
     * control case shows it), so only the work's charge can spend it. Uncharged, these took from
     * seconds to minutes under the same budget. */
    static const char *const per_call[] = {
        "1000:t = s + 'y'", "1000:t = s.slice(1)", "1000:t = s.toUpperCase()",
        "1000:t = s === s2", "1000:t = s < s2", "1000:t = h.indexOf(n)", "1000:t = h.includes(n)",
        "1000:t = h.lastIndexOf(n2)", "1000:t = h.split(n)", "1000:t = h.replace(n, '')",
        "4000:t = a.indexOf('y')", "4000:t = a.includes('y')", "10000:a.reverse()",
        "20000:t = a.slice()", "20000:t = [...a]", "10000:t = a.join('')", "10000:a.fill('x')",
        "10000:a.shift(); a.push('x')", "10000:a.unshift('x'); a.pop()", "1000:t = a.sort()",
        "10000:t = JSON.stringify(a)", "1000:t = JSON.parse(j)", "20000:t = Object.keys(o)",
        "10000:t = { ...o }", "1000:t = /b/.test(h)", "1000:t = h.replace(/a/g, 'c')",
        "1000:try { /(a+)+$/.test(bt); } catch (e) {}", "1000:t = x.split('')",
    };
    static const char *const setup =
        "const s = 'x'.repeat(1 << 20), s2 = 'x'.repeat(1 << 20), h = 'a'.repeat(1 << 16),"
        " n = 'a'.repeat(256) + 'b', n2 = 'b' + 'a'.repeat(256), x = 'x'.repeat(1 << 10),"
        " a = x.split('').concat(x.split('')), j = JSON.stringify(a), bt = 'a'.repeat(20) + 'X';"
        " const o = {}; for (let k = 0; k < 2000; k++) o['k' + k] = k; let t;";
    opts.fuel = 5000000; /* the setup's strings take 3.1M of it, and the cheapest case needs 8M */
    char src[1024];
    snprintf(src, sizeof src, "%s for (let i = 0; i < 20000; i++) { t = i; } 'done';", setup);
    st = run_src_opts(src, &opts, &out); /* the control: setup and the longest loop, unpaid work aside */
    CHECK(st == RUN_OK);
    free(out);
    for (size_t i = 0; i < sizeof per_call / sizeof per_call[0]; i++) {
        const char *colon = strchr(per_call[i], ':');
        snprintf(src, sizeof src, "%s for (let i = 0; i < %.*s; i++) { %s; } 'done';", setup,
                 (int)(colon - per_call[i]), per_call[i], colon + 1);
        st = run_src_opts(src, &opts, &out);
        CHECK(st == RUN_RUNTIME_ERR && strstr(out, "budget") != NULL);
        if (st != RUN_RUNTIME_ERR || !strstr(out, "budget"))
            fprintf(stderr, "  per-call work not charged: %s -> %s\n", per_call[i], out);
        free(out);
    }
    /* the same work within its budget completes: the charge is what the time costs, not a cap */
    opts.fuel = 50000000;
    st = run_src_opts("((1n << 20000n) - 1n).toString().length + ('a' + '\\u0301'.repeat(2000) + '\\u0323'.repeat(2000)).normalize('NFD').length;",
                      &opts, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "10022") == 0);
    free(out);
    st = run_src_opts("const a = (1n << 64000n) - 1n; String([(a * a) / a === a, (a * a) % a, ((1n << 100n) - 1n) ** 300n === ((1n << 100n) - 1n) ** 299n * ((1n << 100n) - 1n), BigInt('9'.repeat(20000)) + 1n === 10n ** 20000n, 1n == '1', 2n > '1'])",
                      &opts, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "true,0,true,true,true,true") == 0);
    free(out);
}

/* A native's work that spends the budget in the middle of the native stops it there: the
 * allocator refuses the run's allocations until the fiber throws the budget's error. Without
 * that, one call (a split into 4M strings, a JSON.parse of 2M elements) ran to the end, about
 * 200 MB and most of a second past the budget; the peak heap shows where it stopped. */
typedef struct {
    size_t live, peak;
} PeakAlloc;

static void *peak_realloc(void *ud, void *ptr, size_t old_size, size_t new_size) {
    PeakAlloc *pa = ud;
    if (new_size == 0) {
        if (ptr) {
            pa->live -= old_size;
            free(ptr);
        }
        return NULL;
    }
    void *p = realloc(ptr, new_size);
    if (!p)
        return NULL;
    pa->live = pa->live - old_size + new_size;
    if (pa->live > pa->peak)
        pa->peak = pa->live;
    return p;
}

static void test_spent_in_native(void) {
    /* each with a budget its setup (the input string) fits in, so that the one big call is
     * what spends it */
    static const char *const srcs[] = {
        "const a = 'x'.repeat(1 << 22).split(''); 'never';",
        "const a = JSON.parse('[' + '1,'.repeat(1 << 21) + '1]'); 'never';",
        "try { const a = Array.from('x'.repeat(1 << 22)); } catch (e) {} 'never';",
        "const a = ('ab '.repeat(1 << 21)).split(' '); 'never';",
    };
    static const uint64_t budgets[] = {5000000, 12000000, 5000000, 5000000};
    for (size_t i = 0; i < sizeof srcs / sizeof srcs[0]; i++) {
        PeakAlloc pa = {0, 0};
        JsVmConfig cfg = {0};
        cfg.realloc_fn = peak_realloc;
        cfg.alloc_ud = &pa;
        JsVm *vm = js_vm_new(&cfg);
        JsContext *ctx = js_context_new(vm);
        js_context_set_fuel(ctx, budgets[i]);
        size_t len = strlen(srcs[i]);
        uint16_t *u = malloc(len * sizeof *u);
        for (size_t k = 0; k < len; k++)
            u[k] = (uint16_t)(unsigned char)srcs[i][k];
        const char *em;
        uint32_t ep;
        JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
        free(u);
        CHECK(js_is_function(fn));
        js_gc_protect(vm, &fn);
        JsValue p = js_run_module(ctx, fn);
        js_gc_protect(vm, &p);
        js_run_jobs(ctx);
        CHECK(js_promise_state(p) == 2); /* rejected */
        JsValue r = js_promise_result(p);
        js_gc_protect(vm, &r);
        JsValue str = js_to_string(ctx, r);
        size_t sl = 0;
        const uint16_t *su = js_string_units(str, &sl);
        char msg[128] = {0};
        for (size_t k = 0; k < sl && k < sizeof msg - 1; k++)
            msg[k] = su[k] < 128 ? (char)su[k] : '?';
        CHECK(strstr(msg, "budget") != NULL); /* the budget's error, not the refusal's out of memory */
        CHECK(pa.peak < 64u * 1024 * 1024);
        if (!strstr(msg, "budget") || pa.peak >= 64u * 1024 * 1024)
            fprintf(stderr, "  spent in a native: %s -> %s, peak %zu MB\n", srcs[i], msg, pa.peak >> 20);
        /* and the context is usable again once re-armed: the refusal ended with the run */
        js_gc_unprotect(vm, &r);
        js_gc_unprotect(vm, &p);
        js_gc_unprotect(vm, &fn);
        js_context_set_fuel(ctx, 2000000);
        const char *again = "[1, 2, 3].join('-');";
        uint16_t u2[32];
        size_t l2 = strlen(again);
        for (size_t k = 0; k < l2; k++)
            u2[k] = (uint16_t)again[k];
        JsValue fn2 = js_compile_module(ctx, u2, l2, &em, &ep);
        CHECK(js_is_function(fn2));
        js_gc_protect(vm, &fn2);
        JsValue p2 = js_run_module(ctx, fn2);
        js_run_jobs(ctx);
        CHECK(js_promise_state(p2) == 1);
        js_gc_unprotect(vm, &fn2);
        js_vm_free(vm);
    }
}

static void test_heap_limit(void) {
    RunOpts opts = {0};
    opts.cfg.heap_limit = 512 * 1024;
    char *out;
    RunStatus st = run_src_opts(
        "let s = 'x'; while (true) { s = s + s; }", &opts, &out);
    CHECK(st == RUN_RUNTIME_ERR);
    /* the heap runs out long before the 2^26-unit string limit: that is what a failed `+` says */
    CHECK(strstr(out, "memory") != NULL);
    free(out);
}

/* A source longer than the longest string does not compile: its text becomes a string. It is
 * refused before a unit of it is read (calloc's pages stay untouched). */
static void test_source_length(void) {
    JsVm *vm = js_vm_new(NULL);
    JsContext *ctx = js_context_new(vm);
    size_t len = ((size_t)64 << 20) + 1; /* JS_MAX_STRING_UNITS + 1 */
    uint16_t *u = calloc(len, sizeof *u);
    CHECK(u != NULL);
    const char *em = NULL;
    uint32_t ep = 1;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    CHECK(!js_is_function(fn));
    CHECK(em && strcmp(em, "Invalid string length") == 0);
    CHECK(ep == 0);
    free(u);
    js_vm_free(vm);
}

static void test_gc_stress_run(void) {
    RunOpts opts = {0};
    opts.cfg.gc_stress = true;
    char *out;
    RunStatus st = run_src_opts(
        "let parts = []; for (let i = 0; i < 50; i++) { parts[i] = 'v' + i; }"
        "let all = ''; for (const p of parts) all += p + ';';"
        "all.length;", &opts, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "190") == 0); /* 10*2 + 40*3 chars + 50 semicolons */
    free(out);
}

static void test_host_globals(void) {
    RunOpts opts = {0};
    opts.set_global_name = "answer";
    opts.set_global = 42;
    char *out;
    RunStatus st = run_src_opts("answer / 2;", &opts, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "21") == 0);
    free(out);

    st = run_src_opts("answer = answer + 1; answer;", &opts, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "43") == 0);
    free(out);
}

static void test_completion_value(void) {
    expect_result("1; 2; 3;", "3");
    expect_result("let x = 9;", "undefined"); /* declarations don't update it */
    expect_result("42; let y = 1;", "42");
    expect_result("if (true) { 'taken'; }", "taken");
}

/*
 * Concatenation continues the left operand's FNV fold instead of rehashing the
 * whole result (js_units_hash_from). That is only sound if a built string
 * hashes identically to the same text written as a literal — otherwise it
 * would fail to intern, and property lookup, Map and Set would all quietly
 * miss. These check the hash through its consumers rather than directly.
 */
static void test_concat_hash_interning(void) {
    expect_result("('ab' + 'c') === 'abc'", "true");
    expect_result("('a' + 'b' + 'c') === ('ab' + 'c')", "true");
    expect_result("('' + 'z') === 'z'", "true");
    expect_result("('z' + '') === 'z'", "true");
    /* property keys */
    expect_result("const o = { abc: 42 }; o['ab' + 'c']", "42");
    expect_result("const o = {}; o['x' + 'y'] = 7; o.xy", "7");
    /* Map and Set hash strings the same way */
    expect_result("const m = new Map(); m.set('hello', 1); m.get('hel' + 'lo')", "1");
    expect_result("const s = new Set(['one']); s.has('o' + 'ne')", "true");
    /* a long string built by repeated append, against the same text built
     * in different-sized pieces */
    expect_result("let a = ''; for (let i = 0; i < 500; i++) a += 'ab';"
                  "let b = ''; for (let i = 0; i < 250; i++) b += 'abab';"
                  "a === b",
                  "true");
    expect_result("let a = ''; for (let i = 0; i < 500; i++) a += 'ab';"
                  "let b = ''; for (let i = 0; i < 250; i++) b += 'abab';"
                  "const o = {}; o[a] = 'yes'; o[b]",
                  "yes");
    /* non-ASCII code units fold the same */
    expect_result("const o = {}; o['\u00e9' + '\u00fc'] = 1; o['\u00e9\u00fc']", "1");
}

/* Builds prefix + n copies of unit + suffix into a malloc'd string. */
static char *repeat_src(const char *prefix, const char *unit, int n, const char *suffix) {
    size_t pl = strlen(prefix), ul = strlen(unit), sl = strlen(suffix);
    char *b = malloc(pl + (size_t)n * ul + sl + 1);
    memcpy(b, prefix, pl);
    char *p = b + pl;
    for (int i = 0; i < n; i++) {
        memcpy(p, unit, ul);
        p += ul;
    }
    memcpy(p, suffix, sl);
    p[sl] = '\0';
    return b;
}

/*
 * Regressions for the findings of a runtime audit (its plan, docs/runtime-audit-plan.md, was
 * removed in f92d3ac). Under the _asan build these also
 * assert no ASan use-after-free / UBSan report fired along the way.
 */
static void test_audit_regressions(void) {
    char *out, *src;
    RunStatus st;

    /* WS-C: deep '**' / nested 'new' hit the parser depth guard cleanly
     * (previously overflowed the C stack). */
    src = repeat_src("1", "**1", 400, ";");
    st = run_src_opts(src, NULL, &out);
    CHECK(st == RUN_COMPILE_ERR);
    CHECK(strstr(out, "nesting too deep") != NULL);
    free(out);
    free(src);
    src = repeat_src("", "new ", 400, "F();");
    st = run_src_opts(src, NULL, &out);
    CHECK(st == RUN_COMPILE_ERR);
    free(out);
    free(src);
    /* right-associative ** still evaluates correctly */
    st = run_src_opts("2 ** 3 ** 2;", NULL, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "512") == 0);
    free(out);

    /* WS-C: JSON.parse nesting is depth-capped and catchable, not a crash. */
    src = repeat_src("try { JSON.parse('", "[", 400, "'); 'ok'; } catch (e) { 'caught'; }");
    st = run_src_opts(src, NULL, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "caught") == 0);
    free(out);
    free(src);

    /* WS-C: native-mediated recursion throws RangeError instead of SIGSEGV. */
    st = run_src_opts("function f() { [1].forEach(f); } f();", NULL, &out);
    CHECK(st == RUN_RUNTIME_ERR);
    CHECK(strstr(out, "call stack") != NULL);
    free(out);

    /* P0: toFixed no longer overflows its digit buffer at the max precision. */
    st = run_src_opts("(0).toFixed(100).length;", NULL, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "102") == 0); /* "0." + 100 zeros */
    free(out);

    /* P0: sibling-scope scratch slot no longer aliases a live local. */
    st = run_src_opts("let o = {p:0};"
                      "{ let a = 99; o.p++; }"
                      "{ let b = 1; let c = 42; o.p++; c; }",
                      NULL, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "42") == 0);
    free(out);

    /* WS-A: numeric-cast corpus — no UB (UBSan build asserts), correct values. */
    st = run_src_opts("parseInt('100', Infinity);", NULL, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "100") == 0);
    free(out);
    st = run_src_opts("parseInt('10', -1);", NULL, &out); /* ToInt32 -> radix -1 -> NaN */
    CHECK(strcmp(out, "NaN") == 0);
    free(out);
    st = run_src_opts("JSON.stringify(5, null, Infinity) === '5' ? 'ok' : 'no';", NULL, &out);
    CHECK(strcmp(out, "ok") == 0);
    free(out);
    st = run_src_opts("let a = [1,2,3]; delete a[1e30]; delete a[-1]; a.length;", NULL, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "3") == 0);
    free(out);

    /* P2 spec fixes. */
    st = run_src_opts("Math.round(0.49999999999999994);", NULL, &out);
    CHECK(strcmp(out, "0") == 0);
    free(out);
    st = run_src_opts("1 / Math.round(-0.4);", NULL, &out); /* -0 -> -Infinity */
    CHECK(strcmp(out, "-Infinity") == 0);
    free(out);
    st = run_src_opts("parseFloat('5e');", NULL, &out);
    CHECK(strcmp(out, "5") == 0);
    free(out);
    expect_error("JSON.parse('01');", RUN_RUNTIME_ERR, "JSON");
    expect_error("JSON.parse('1.');", RUN_RUNTIME_ERR, "JSON");
    expect_error("JSON.parse('1e');", RUN_RUNTIME_ERR, "JSON");
    /* for-of continue: a closure captured before `continue` keeps its own
     * per-iteration binding. */
    st = run_src_opts("let fns = [];"
                      "for (const x of [1,2,3]) { fns.push(() => x); if (x < 3) continue; }"
                      "fns.map(f => f()).join(',');",
                      NULL, &out);
    CHECK(strcmp(out, "1,2,3") == 0);
    free(out);

    /* Map/Set value-keyed hash index: correctness incl. -0/NaN/object keys. */
    st = run_src_opts("let m = new Map(); for (let i = 0; i < 500; i++) m.set(i, i*2);"
                      "m.delete(100); m.get(200) + ',' + m.has(100) + ',' + m.size;",
                      NULL, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "400,false,499") == 0);
    free(out);
    st = run_src_opts("let m = new Map(); m.set(-0, 'z'); m.set(NaN, 'n');"
                      "m.get(0) + m.get(NaN) + ',' + m.has(-0);",
                      NULL, &out);
    CHECK(strcmp(out, "zn,true") == 0);
    free(out);
    st = run_src_opts("let s = new Set(); for (let i = 0; i < 200; i++) s.add(i % 10); s.size;",
                      NULL, &out);
    CHECK(strcmp(out, "10") == 0);
    free(out);

    /* WS-B: UAF sites, exercised under gc_stress (ASan build is the assertion). */
    RunOpts gs = {0};
    gs.cfg.gc_stress = true;
    st = run_src_opts("let o = {...'abcdef'}; Object.keys(o).length;", &gs, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "6") == 0);
    free(out);
    st = run_src_opts("Object.entries([10, 20, 30]).map(e => e[0] + ':' + e[1]).join(',');", &gs, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "0:10,1:20,2:30") == 0);
    free(out);
    st = run_src_opts("let a = [5,4,3,2,1];"
                      "a.sort((x, y) => { if (a.length > 2) a.length = 2; return x - y; });"
                      "'survived';",
                      &gs, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "survived") == 0);
    free(out);
    /* Default (comparator-less) sort compares elements by their string form.
     * Converting the second operand allocates, which is a GC safe point, so
     * the first operand's freshly-made string has to be rooted across it —
     * it was not, and the comparison then read a collected cell. Numbers make
     * every comparison allocate two strings, which is what exposes it. */
    st = run_src_opts("let a = [];"
                      "for (let i = 0; i < 40; i++) a.push(40 - i);"
                      "a.sort(); a[0] + ',' + a[39];",
                      &gs, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "1,9") == 0);
    free(out);

    /* ToPrimitive runs guest code inside conversions: every valueOf/toString here allocates and
     * drops garbage, and some shrink the array being worked on, so each value a conversion site
     * holds across another conversion must be rooted (the receiver's string while an argument
     * converts, a separator while elements convert, a pair's value while its key converts). */
    st = run_src_opts(
                      "const junk = () => { let a = []; for (let i = 0; i < 20; i++) a.push({ s: 'x' + i }); return a.length; };\n"
                      "const S = (v) => ({ toString() { junk(); return v + ''; } });\n"
                      "const N = (v) => ({ valueOf() { junk(); return v; } });\n"
                      "const r = [];\n"
                      "r.push(String.prototype.indexOf.call(S('hello'), S('l'), N(1)));\n"
                      "r.push(String.prototype.slice.call(S('abcdef'), N(1), N(3)));\n"
                      "r.push('ab'.padEnd(N(5), S('xy')));\n"
                      "r.push(S('a') + S('b'), N(2) * N(3), N(1) < N(2), S('k') == 'k');\n"
                      "r.push(`${S('t')}${N(4)}`);\n"
                      "const arr = [S('p'), S('q'), 3];\n"
                      "arr.push({ toString() { arr.length = 1; junk(); return 'z'; } }, S('gone'));\n"
                      "r.push(arr.join(S('-')));\n"
                      "const sl = [1, 2, 3, 4];\n"
                      "r.push(sl.slice(N(1), { valueOf() { sl.length = 0; junk(); return 4; } }).join());\n"
                      "const fl = [1, 2, 3];\n"
                      "r.push(fl.fill(0, { valueOf() { fl.length = 1; junk(); return 0; } }, N(3)).join());\n"
                      "const o = {}; o[S('key')] = S('val'); r.push(Object.keys(o).join(), String(o.key));\n"
                      "r.push(new Date(N(7)).getTime(), new Date(N(2020), N(1)).getMonth());\n"
                      "r.push('abc'.hasOwnProperty(S('2')));\n"
                      "const pair = [null, { v: 'kept' }];\n"
                      "pair[0] = { toString() { pair.length = 0; junk(); return 'k'; } };\n"
                      "r.push(Object.fromEntries([pair]).k.v);\n"
                      "r.push(String(new Error(S('msg'))), RegExp.prototype.toString.call({ source: S('src'), flags: S('g') }));\n"
                      "const re = /a/g; re.lastIndex = N(1); r.push(+re.lastIndex);\n"
                      "r.push(Math.hypot(N(3), N(4)), String.fromCharCode(N(72), N(105)), Math.max(N(1), N(9)));\n"
                      "r.push([S('b'), S('c'), S('a')].sort().join(''));\n"
                      "const cyc = [S('c')]; cyc.push(cyc); r.push(String(cyc));\n"
                      "r.push([1, [2, [3, [S('d')]]]].toString());\n"
                      "r.push(String(true), (12).toString(N(16)));\n"
                      "r.join('|');\n",
                      &gs, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "2|bc|abxyx|ab|6|true|true|t[object Object]|p-q-3-z-|,,|0,0,0|key|val|7|1|true|kept|Error: msg|/src/g|1|5|Hi|9|abc|c,|1,2,3,d|true|c") == 0);
    free(out);

    /* JSON calls guest code mid-walk (toJSON, the replacer, the reviver): each allocates and
     * drops garbage and some change what is still to be walked, so every value held across a
     * call (the value, its key, the key list, the snapshot, the wrapper) must be rooted. */
    st = run_src_opts(
                      "const junk = () => { let a = []; for (let i = 0; i < 20; i++) a.push({ s: 'x' + i }); return a.length; };\n"
                      "const r = [];\n"
                      "const o = { a: { toJSON(k) { junk(); return { made: [k, 'v' + junk()] }; } }, b: [1, { toJSON() { junk(); return 'B'; } }], c: 3, d: 4 };\n"
                      "r.push(JSON.stringify(o, function (k, v) { junk(); if (k === 'c') { delete this.d; this.e = { f: 'new' }; } return typeof v === 'number' ? v + 1 : v; }));\n"
                      "const arr = [1, 2, 3, 4];\n"
                      "r.push(JSON.stringify(arr, function (k, v) { junk(); if (k === '1') arr.length = 2; return v; }));\n"
                      "r.push(JSON.stringify({ q: 1, w: 2 }, ['w', 'q', 'w']));\n"
                      "r.push(JSON.stringify({ r: JSON.rawJSON('1e9' + junk()), p: Object.assign(Promise.resolve(), { z: 1 }) }));\n"
                      "const cyc = { a: { b: {} } }; cyc.a.b.c = cyc;\n"
                      "try { JSON.stringify(cyc, (k, v) => { junk(); return v; }); } catch (e) { r.push(e.message.split('\\n').length); }\n"
                      "r.push(JSON.stringify(JSON.parse('{\"a\":[1,{\"b\":\"s\"}],\"c\":{\"d\":2.50},\"e\":1}', function (k, v, c) { junk(); if (k === 'a') { this.e = 'chg'; this.g = { h: 1 }; } return typeof v === 'number' ? c.source : v; })));\n"
                      "r.push(JSON.stringify(JSON.parse('[1,2,3]', function (k, v) { junk(); if (k === '0') { this.length = 1; this.push({ n: junk() }); } return v; })));\n"
                      "r.join('|');\n"
                      , &gs, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "{\"a\":{\"made\":[\"a\",\"v20\"]},\"b\":[2,\"B\"],\"c\":4}|[1,2,null,null]|{\"w\":2,\"q\":1}|{\"r\":1e920,\"p\":{\"z\":1}}|5|{\"a\":[\"1\",{\"b\":\"s\"}],\"c\":{\"d\":\"2.50\"},\"e\":\"chg\",\"g\":{\"h\":1}}|[1,{\"n\":20}]") == 0);
    free(out);

    /* A fiber is reachable from nothing between its allocation and the moment
     * the caller installs it as ctx->fiber, yet setting it up allocates: the
     * rest-parameter array is built while the fiber's own stack is half filled
     * in. Async calls spawn a fiber on that path, so this collected the fiber
     * mid-setup and read it back. */
    st = run_src_opts("async function f(...args) { return args.length; } f(1,2,3); 'ok';",
                      &gs, &out);
    CHECK(st == RUN_OK);
    CHECK(strcmp(out, "ok") == 0);
    free(out);

    /* WS-E: heap_limit now bounds bulk (non-cell) growth, not just cell
     * headers — a large array build is stopped instead of overrunning. */
    RunOpts hl = {0};
    hl.cfg.heap_limit = 512 * 1024;
    st = run_src_opts("let a = []; for (let i = 0; i < 1000000; i++) a[i] = i; a.length;", &hl, &out);
    CHECK(st == RUN_RUNTIME_ERR);
    CHECK(strstr(out, "memory") != NULL);
    free(out);
}

/* Regressions for the P2/P3 spec-lite, hardening, and latent-overflow items. */
static void test_audit_p2_p3(void) {
    /* ** requires a parenthesized unary left operand. */
    expect_error("-2 ** 2;", RUN_COMPILE_ERR, "Unary operator used immediately before exponentiation expression");
    expect_error("typeof x ** 2;", RUN_COMPILE_ERR, "Unary operator used immediately before exponentiation expression");
    expect_result("(-2) ** 2;", "4");
    expect_result("2 ** -2;", "0.25");
    expect_result("2 ** 3 ** 2;", "512"); /* right-assoc */

    /* Math.hypot: Inf/NaN priority and overflow-safe scaling. */
    expect_result("Math.hypot(3, 4);", "5");
    expect_result("Math.hypot(Infinity, NaN);", "Infinity");
    expect_result("Math.hypot(NaN, 2);", "NaN");
    expect_result("Math.hypot();", "0");
    expect_result("Math.hypot(1e200, 1e200) < Infinity;", "true"); /* no overflow */

    /* Number.prototype.toString(radix) no longer truncates large integers. */
    expect_result("(2 ** 100).toString(2).length;", "101");
    expect_result("(255).toString(16);", "ff");

    /* JSON.stringify throws on a cycle; skips undefined/function values. */
    expect_error("let a = {}; a.self = a; JSON.stringify(a);", RUN_RUNTIME_ERR, "circular");
    expect_error("let a = []; a.push(a); JSON.stringify(a);", RUN_RUNTIME_ERR, "circular");
    expect_result("JSON.stringify({b: 1, c: function(){}, d: undefined}) === '{\"b\":1}' ? 'ok' : 'no';",
                  "ok");

    /* `in` sees synthesized props. */
    expect_result("'size' in new Map();", "true");
    expect_result("'size' in new Set();", "true");
    expect_result("'source' in /x/;", "true");
    expect_result("'nope' in new Map();", "false");

    /* Date ISO parse range-validates each field. */
    expect_result("isNaN(new Date('2024-01-15T25:00:00Z').getTime());", "true");
    expect_result("isNaN(new Date('2024-01-15T24:00:00Z').getTime());", "false"); /* end-of-day */
    expect_result("isNaN(new Date('2024-13-01').getTime());", "true");
    expect_result("isNaN(new Date('2024-01-15T10:30:00+05:30').getTime());", "false");

    /* Spread call/new still works after the argc-overflow guard (a 16M-element
     * array to trip the cap is impractical here; verify the common path). */
    expect_result("function sum(...xs){ let s=0; for (const x of xs) s+=x; return s; }"
                  "let a=[]; for (let i=0;i<1000;i++) a[i]=i; sum(...a);",
                  "499500");
}

/* A native the guest can call to interrupt itself — stands in for the timer
 * thread or signal handler a host would really use. */
static bool native_stop_now(JsContext *ctx, JsValue this_val, const JsValue *args,
                            int argc, JsValue *result) {
    (void)this_val; (void)args; (void)argc;
    js_vm_interrupt(js_context_vm(ctx));
    *result = js_undefined();
    return true;
}

/* Runs `src` with a `stopNow()` native available. Returns the promise state and
 * writes the stringified result. */
static int run_with_stop(const char *src, char **out, bool clear_after) {
    JsVm *vm = js_vm_new(NULL);
    JsContext *ctx = js_context_new(vm);
    static const uint16_t name[] = {'s','t','o','p','N','o','w'};
    js_register_native(ctx, name, 7, native_stop_now, NULL);
    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof(uint16_t));
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];
    const char *em; uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    free(u);
    if (!js_is_function(fn)) { *out = strdup(em ? em : "compile error"); js_vm_free(vm); return -1; }
    js_gc_protect(vm, &fn);
    JsValue p = js_run_module(ctx, fn);
    js_gc_protect(vm, &p);
    js_run_jobs(ctx);
    int st = js_promise_state(p);
    if (clear_after)
        js_vm_clear_interrupt(vm);
    JsValue r = js_promise_result(p);
    js_gc_protect(vm, &r);
    JsValue s = js_to_string(ctx, r);
    size_t sl = 0;
    const uint16_t *su = js_string_units(s, &sl);
    char *buf = malloc(sl + 1);
    for (size_t i = 0; i < sl; i++) buf[i] = su[i] < 128 ? (char)su[i] : '?';
    buf[sl] = '\0';
    *out = buf;
    js_vm_free(vm);
    return st;
}

/*
 * A host maps the engine's three stops to different outcomes (503 for fuel,
 * 504 for a deadline, discard-the-VM for memory), so it must be able to tell
 * them apart without parsing message text. js_error_cause is that answer; a
 * guest-built error that merely says the same words is still JS_CAUSE_GUEST.
 */
static JsErrorCause cause_of(const char *src, uint64_t fuel, size_t heap_limit, bool stop,
                             char **text) {
    JsVmConfig cfg = {.heap_limit = heap_limit};
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    static const uint16_t name[] = {'s','t','o','p','N','o','w'};
    js_register_native(ctx, name, 7, native_stop_now, NULL);
    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof(uint16_t));
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];
    const char *em; uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    free(u);
    js_gc_protect(vm, &fn);
    js_context_set_fuel(ctx, fuel);
    JsValue p = js_run_module(ctx, fn);
    js_gc_protect(vm, &p);
    js_run_jobs(ctx);
    if (stop)
        js_vm_clear_interrupt(vm);
    JsValue r = js_promise_result(p);
    js_gc_protect(vm, &r);
    JsErrorCause cause = js_promise_state(p) == 2 ? js_error_cause(ctx, r) : JS_CAUSE_GUEST;
    JsValue s = js_to_string(ctx, r);
    size_t sl = 0;
    const uint16_t *su = js_string_units(s, &sl);
    char *buf = malloc(sl + 1);
    for (size_t i = 0; i < sl; i++) buf[i] = su[i] < 128 ? (char)su[i] : '?';
    buf[sl] = '\0';
    *text = buf;
    js_vm_free(vm);
    return cause;
}

static void test_error_cause(void) {
    char *t;
    CHECK(cause_of("for (;;) {}", 500, 0, false, &t) == JS_CAUSE_BUDGET);
    CHECK(strcmp(t, "RangeError: execution budget exhausted") == 0);
    free(t);
    /* the guest's catch does not launder it */
    CHECK(cause_of("try { for (;;) {} } catch (e) { 'caught'; }", 500, 0, false, &t) == JS_CAUSE_BUDGET);
    free(t);
    CHECK(cause_of("stopNow(); while (true) {} 'never';", 0, 0, true, &t) == JS_CAUSE_INTERRUPT);
    CHECK(strcmp(t, "Error: execution interrupted") == 0);
    free(t);
    CHECK(cause_of("const a = []; for (;;) a.push({ k: 'v' + a.length, xs: [1, 2, 3] });",
                   0, 256 * 1024, false, &t) == JS_CAUSE_OOM);
    CHECK(strcmp(t, "Error: out of memory") == 0); /* an Error, never a bare string */
    free(t);
    /* guest-raised, even with the same words */
    CHECK(cause_of("throw new RangeError('execution budget exhausted');", 0, 0, false, &t) == JS_CAUSE_GUEST);
    free(t);
    CHECK(cause_of("throw new Error('execution interrupted');", 0, 0, false, &t) == JS_CAUSE_GUEST);
    free(t);
    CHECK(cause_of("throw 'out of memory';", 0, 0, false, &t) == JS_CAUSE_GUEST);
    free(t);
    CHECK(cause_of("throw new Error('mine');", 0, 0, false, &t) == JS_CAUSE_GUEST);
    free(t);
    /* an ordinary engine error is a guest-visible mistake, not a stop */
    CHECK(cause_of("null.x;", 0, 0, false, &t) == JS_CAUSE_GUEST);
    free(t);
    /* a fulfilled run has no cause to speak of */
    CHECK(cause_of("1 + 1;", 0, 0, false, &t) == JS_CAUSE_GUEST);
    free(t);
    /* a host-built string with the same text is not the engine's prebuilt
     * OOM value: strings are classified by identity, never by text */
    JsVm *vm = js_vm_new(NULL);
    JsContext *ctx = js_context_new(vm);
    static const uint16_t oom[] = {'o','u','t',' ','o','f',' ','m','e','m','o','r','y'};
    JsValue s = js_string_new(vm, oom, 13);
    js_gc_protect(vm, &s);
    CHECK(js_error_cause(ctx, s) == JS_CAUSE_GUEST);
    CHECK(js_error_cause(ctx, js_number(1)) == JS_CAUSE_GUEST);
    CHECK(js_error_cause(ctx, js_undefined()) == JS_CAUSE_GUEST);
    js_vm_free(vm);
}

/*
 * js_vm_interrupt is the only bound on wall-clock: fuel counts instructions,
 * and a host cannot always map an acceptable running time onto a count. The
 * stop must also be unswallowable, or a guest defeats it with try/catch the
 * way it would defeat any ordinary throw.
 */
static void test_interrupt(void) {
    char *out;
    /* a bare infinite loop stops */
    int st = run_with_stop("stopNow(); while (true) {} 'never';", &out, false);
    CHECK(st == 2);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);

    /* ...and stays stopped through a catch, because the flag does not clear */
    st = run_with_stop("stopNow(); while (true) { try { 1; } catch (e) {} } 'never';",
                       &out, false);
    CHECK(st == 2);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);

    /* nor is a native's loop out of its reach: an array method over a length no array has */
    st = run_with_stop("const big = { length: 2 ** 53 - 1, 0: { valueOf() { stopNow(); return 0; } } };"
                       "try { Array.prototype.indexOf.call(big, 1, big[0]); } catch (e) {} 'never';",
                       &out, false);
    CHECK(st == 2);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);

    /* a native's own long work polls the flag as it goes: the interrupt comes from inside it (the
     * radix's and the form's conversion), so nothing but the native can notice it */
    st = run_with_stop("((1n << 3000000n) - 1n).toString({ valueOf() { stopNow(); return 10; } }); 'never';",
                       &out, false);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);
    st = run_with_stop("('a' + '\\u0301'.repeat(200000) + '\\u0323'.repeat(200000)).normalize({ toString() { stopNow(); return 'NFD'; } }); 'never';",
                       &out, false);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);
    st = run_with_stop("const a = (1n << 3000000n) - 1n; a * { valueOf() { stopNow(); return a; } }; 'never';",
                       &out, false);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);
    st = run_with_stop("(1n << 6000000n) / { valueOf() { stopNow(); return (1n << 3000000n) - 1n; } }; 'never';",
                       &out, false);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);
    st = run_with_stop("BigInt({ toString() { stopNow(); return '9'.repeat(3000000); } }); 'never';",
                       &out, false);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);
    /* a catastrophic match and a worst-case search poll it too */
    st = run_with_stop("/(a+)+$/.test({ toString() { stopNow(); return 'a'.repeat(40) + 'X'; } }); 'never';",
                       &out, false);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);
    st = run_with_stop("'a'.repeat(1 << 22).indexOf({ toString() { stopNow(); return 'a'.repeat(1 << 12) + 'b'; } }); 'never';",
                       &out, false);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);
    /* a finally block cannot outrun it either */
    st = run_with_stop("stopNow(); try { while (true) {} } finally { while (true) {} } 'never';",
                       &out, false);
    CHECK(st == 2);
    free(out);

    /* The drain stops too. The flag is set from INSIDE a job here, which is the
     * case that matters: a chain re-queueing itself would otherwise spin in
     * js_run_jobs forever, allocating a fiber per turn, with the module long
     * since finished and the host still blocked inside the call. */
    st = run_with_stop("let n = 0;"
                       "function f() { n++; if (n === 3) stopNow();"
                       "               Promise.resolve().then(f); }"
                       "Promise.resolve().then(f); 'queued';",
                       &out, false);
    CHECK(st == 1);
    CHECK(strcmp(out, "queued") == 0);
    free(out);

    /* a large sort is the longest a guest can stay inside one native, so it
     * polls the flag rather than making an interrupt wait for it */
    st = run_with_stop("let a = []; for (let i = 0; i < 4000; i++) a.push(4000 - i);"
                       "a.sort(function (x, y) { stopNow(); return x - y; }); 'never';",
                       &out, false);
    CHECK(st == 2);
    CHECK(strstr(out, "interrupted") != NULL);
    free(out);

    /* uninterrupted code is unaffected */
    st = run_with_stop("let n = 0; for (let i = 0; i < 1000; i++) n += i; n;", &out, false);
    CHECK(st == 1);
    CHECK(strcmp(out, "499500") == 0);
    free(out);
}

/* A stopped run leaves its queue behind (js_run_jobs stops dequeuing once interrupted); a host that
 * uses the VM again drops it with js_discard_jobs, and none of it runs in the next run. */
static void test_discard_jobs(void) {
    JsVm *vm = js_vm_new(NULL);
    JsContext *ctx = js_context_new(vm);
    static const uint16_t name[] = {'s','t','o','p','N','o','w'};
    js_register_native(ctx, name, 7, native_stop_now, NULL);
    static const char src[] = "globalThis.n = 0;"
                              "Promise.resolve().then(() => { n = 1; stopNow(); });"
                              "Promise.resolve().then(() => { n = 2; });"
                              "Promise.reject(new Error('left')).catch(() => { n = 3; });";
    uint16_t u[sizeof src];
    for (size_t i = 0; i < sizeof src - 1; i++) u[i] = (uint16_t)(unsigned char)src[i];
    const char *em; uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, sizeof src - 1, &em, &ep);
    CHECK(js_is_function(fn));
    js_gc_protect(vm, &fn);
    JsValue p = js_run_module(ctx, fn);
    js_gc_protect(vm, &p);
    js_run_jobs(ctx);
    CHECK(js_vm_interrupted(vm));
    CHECK(js_has_pending_jobs(ctx));
    CHECK(js_discard_jobs(ctx) > 0);
    CHECK(!js_has_pending_jobs(ctx));
    js_vm_clear_interrupt(vm);
    js_run_jobs(ctx);
    static const uint16_t nn[] = {'n'};
    JsValue n = js_object_get(vm, js_context_globals(ctx), js_atom(vm, nn, 1));
    CHECK(js_is_number(n) && js_get_number(n) == 1); /* the first job stopped the run; the others never ran */
    CHECK(js_discard_jobs(ctx) == 0);
    js_gc_unprotect(vm, &p);
    js_gc_unprotect(vm, &fn);
    js_vm_free(vm);
}

/* js_discard_jobs from inside a drain does nothing: the jobs running are not on the queue, and the
 * queue is the one the drain is walking. A native a job calls gets 0 and every job still runs. */
static size_t discarded_inside = 99;
static bool native_discard_now(JsContext *ctx, JsValue this_val, const JsValue *args,
                               int argc, JsValue *result) {
    (void)this_val; (void)args; (void)argc;
    discarded_inside = js_discard_jobs(ctx);
    *result = js_undefined();
    return true;
}

static void test_discard_jobs_inside_a_drain(void) {
    JsVm *vm = js_vm_new(NULL);
    JsContext *ctx = js_context_new(vm);
    static const uint16_t name[] = {'d','i','s','c','a','r','d','N','o','w'};
    js_register_native(ctx, name, 10, native_discard_now, NULL);
    static const char src[] = "globalThis.n = 0;"
                              "Promise.resolve().then(() => { n += 1; discardNow(); }).then(() => { n += 100; });"
                              "Promise.resolve().then(() => { n += 10; });";
    uint16_t u[sizeof src];
    for (size_t i = 0; i < sizeof src - 1; i++) u[i] = (uint16_t)(unsigned char)src[i];
    const char *em; uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, sizeof src - 1, &em, &ep);
    CHECK(js_is_function(fn));
    js_gc_protect(vm, &fn);
    JsValue p = js_run_module(ctx, fn);
    js_gc_protect(vm, &p);
    js_run_jobs(ctx);
    CHECK(discarded_inside == 0);
    static const uint16_t nn[] = {'n'};
    JsValue n = js_object_get(vm, js_context_globals(ctx), js_atom(vm, nn, 1));
    CHECK(js_is_number(n) && js_get_number(n) == 111); /* the job queued beside it and the one it queued */
    CHECK(!js_has_pending_jobs(ctx));
    CHECK(js_discard_jobs(ctx) == 0);
    js_gc_unprotect(vm, &p);
    js_gc_unprotect(vm, &fn);
    js_vm_free(vm);
}

/* JsVmConfig.rng_seed seeds the string hash too (hash_seed, left 0 without one), and a number key
 * is found by hashing its digits (js_lookup_key): under any seed a number, its string and a key
 * nothing has must find what they find without one, and Math.random follows the seed. */
static void test_seeded_hash(void) {
    static const char keys[] =
        "const o = {}; for (let i = 0; i < 300; i++) o[i * 7] = i;"
        "let s = 0; for (let i = 0; i < 2100; i++) { if (i in o) s += o[i]; if (o[String(i)] !== o[i]) s = NaN; }"
        "delete o[7]; Object.defineProperty(o, 14, { value: 1, writable: false });"
        "let r; try { o[14] = 2; r = 'written'; } catch (e) { r = 'refused'; }"
        "const f = () => 1; f[21] = 3; const m = new Map([[28, 4]]);"
        "[s, 7 in o, o[7], o[14], r, Object.keys(o).length, Object.keys(o)[3], (5)[3], [1, 2, 3][1], 'abc'[2],"
        " f[21], f[22], m.get(28), 1.5 in o, o[1e21], JSON.stringify({ 2: 1, 1: 2, b: 3, a: 4 })].join();";
    static const char want[] = "44850,false,,1,refused,299,28,,2,c,3,,4,false,,{\"1\":2,\"2\":1,\"b\":3,\"a\":4}";
    static const uint64_t seeds[] = {0, 1, 2, 0x9E3779B97F4A7C15u, 0xFFFFFFFFFFFFFFFFu, 123456789};
    char *first[sizeof seeds / sizeof seeds[0]];
    for (size_t i = 0; i < sizeof seeds / sizeof seeds[0]; i++) {
        RunOpts opts = {0};
        opts.cfg.rng_seed = seeds[i];
        char *out;
        RunStatus st = run_src_opts(keys, &opts, &out);
        CHECK(st == RUN_OK);
        checks_run++;
        if (strcmp(out, want) != 0) {
            checks_failed++;
            fprintf(stderr, "FAIL seed %d of test_seeded_hash\n  expected: %s\n  actual:   %s\n", (int)i, want, out);
        }
        free(out);
        opts.cfg.gc_stress = true; /* the atom table grows and is swept under the seed too */
        st = run_src_opts(keys, &opts, &out);
        CHECK(st == RUN_OK && strcmp(out, want) == 0);
        free(out);
        opts.cfg.gc_stress = false;
        st = run_src_opts("[Math.random(), Math.random(), Math.random()].join();", &opts, &first[i]);
        CHECK(st == RUN_OK);
        char *again;
        st = run_src_opts("[Math.random(), Math.random(), Math.random()].join();", &opts, &again);
        CHECK(st == RUN_OK && strcmp(again, first[i]) == 0); /* a seed's sequence is its own */
        free(again);
        for (size_t j = 1; j < i; j++)
            CHECK(strcmp(first[i], first[j]) != 0); /* and no other seed's (0 is the default's) */
    }
    for (size_t i = 0; i < sizeof seeds / sizeof seeds[0]; i++)
        free(first[i]);
}

/*
 * The one error the engine must never fail to describe is the one saying
 * allocation failed — building its message allocates too. Under a tight heap
 * limit the rejection must still carry a reason; it used to come back as bare
 * `undefined`, which told a host something broke but not what.
 */
static void test_oom_is_reported(void) {
    /* Above the floor a context needs to exist at all — below that the harness
     * cannot even build a VM, which tests nothing. */
    static const size_t limits[] = {320 * 1024, 512 * 1024, 1024 * 1024, 4096 * 1024};
    for (size_t i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        RunOpts o = {0};
        o.cfg.heap_limit = limits[i];
        char *out = NULL;
        RunStatus st = run_src_opts(
            "let a = []; for (let i = 0; i < 200000; i++) a.push({ k: 'v' + i }); a.length;",
            &o, &out);
        if (st == RUN_HARNESS_ERR) /* limit too small to construct a context */
            continue;
        checks_run++;
        if (st != RUN_RUNTIME_ERR) { /* limit generous enough to finish */
            free(out);
            continue;
        }
        checks_run++;
        if (!out || strcmp(out, "undefined") == 0) {
            checks_failed++;
            fprintf(stderr, "FAIL: OOM at heap_limit=%zu rejected with no reason\n",
                    limits[i]);
        }
        free(out);
    }
}

/*
 * A collection keeps its keys and its values in two blocks (a FinalizationRegistry in three), and
 * growing it asks for one after the other. With the limit refusing the second, the first has
 * already grown, and each block has to remember its own size: with one size for both, a block of
 * 512 bytes was later handed back as one of 256, which the allocator reads as a block of its pool.
 * Many small collections under a limit that moves a few bytes at a time put the refusal on every
 * block in turn; the allocator's own count of what came back does the checking.
 */
static void test_refused_second_block(void) {
    static const char *const srcs[] = {
        "const ms = []; try { for (;;) { const m = new Map(); ms.push(m);"
        " for (let i = 0; i < 33; i++) m.set(i, i); } } catch (e) {} ms.length = 0; 1;",
        "const ms = []; const ks = []; for (let i = 0; i < 33; i++) ks.push({});"
        " try { for (;;) { const m = new WeakMap(); ms.push(m);"
        " for (let i = 0; i < 33; i++) m.set(ks[i], i); } } catch (e) {} ms.length = 0; 1;",
        "const ms = []; const ks = []; for (let i = 0; i < 33; i++) ks.push({});"
        " try { for (;;) { const f = new FinalizationRegistry(() => {}); ms.push(f);"
        " for (let i = 0; i < 33; i++) f.register(ks[i], i, ks[i]); } } catch (e) {} ms.length = 0; 1;",
    };
    for (size_t s = 0; s < sizeof srcs / sizeof srcs[0]; s++)
        for (size_t limit = 400 * 1024; limit < 404 * 1024; limit += 32) {
            RunOpts o = {0};
            o.cfg.heap_limit = limit;
            char *out = NULL;
            run_src_opts(srcs[s], &o, &out); /* counts a check, and fails it on a miscount */
            free(out);
        }
}

/*
 * The regex engine used to call libc directly, so none of its memory -- the
 * compiled program, the parser's AST, class buffers, the per-match context --
 * was counted in bytes_live or refused by heap_limit. A guest could hold regex
 * memory entirely outside its configured budget. It now allocates through the
 * VM, so the cap applies to it like anything else.
 */
static void test_regex_memory_is_capped(void) {
    RunOpts o = {0};
    o.cfg.heap_limit = 700 * 1024;
    char *out = NULL;
    RunStatus st = run_src_opts(
        "let rs = [];"
        "for (let i = 0; i < 64; i++) rs.push(new RegExp('(a|b|c){1,200}'.repeat(20)));"
        "rs.length;",
        &o, &out);
    CHECK(st == RUN_RUNTIME_ERR);
    CHECK(out && strstr(out, "memory") != NULL);
    free(out);

    /* The cap must not break ordinary patterns, and the ReDoS step budget --
     * the other thing standing between a guest and an unbounded match -- has
     * to survive being routed through a different allocator. */
    o.cfg.heap_limit = 4 * 1024 * 1024;
    st = run_src_opts("let caught = 0;"
                      "try { /(a+)+$/.test('a'.repeat(200) + 'X'); } catch (e) { caught = 1; }"
                      "caught + ':' + 'xabbc'.replace(/ab+c/g, function (m) { return m.length; });",
                      &o, &out);
    CHECK(st == RUN_OK);
    CHECK(out && strcmp(out, "1:x4") == 0);
    free(out);
}

/*
 * heap_limit is a cap on what the VM may hold, so nothing should ever push the
 * accounted total past it -- not even transiently, and not even the collector's
 * own bookkeeping. The mark stack used to: it grew during marking, at the one
 * moment the limit could not be enforced, so a guest holding many small cells
 * pushed the total over by the size of the stack needed to trace them (12.5% of
 * the cap when measured, 20% worst case). It is now sized before marking, from
 * the cell count, where a refusal is an ordinary out-of-memory.
 *
 * This allocator watches every call rather than sampling at the end, because
 * the overshoot was transient -- a peak during a collection, gone by the time
 * anything on the outside could look.
 */
typedef struct {
    size_t live;
    size_t limit;
    size_t worst;   /* highest live seen */
} CapWatch;

static void *cap_watch_realloc(void *ud, void *ptr, size_t old_size, size_t new_size) {
    CapWatch *w = ud;
    if (new_size == 0) {
        if (ptr) { w->live -= old_size; free(ptr); }
        return NULL;
    }
    void *p = realloc(ptr, new_size);
    if (!p)
        return NULL;
    w->live = w->live - old_size + new_size;
    if (w->live > w->worst)
        w->worst = w->live;
    return p;
}

static void expect_within_heap_limit(const char *label, const char *src, size_t limit) {
    CapWatch w = {0, limit, 0};
    JsVmConfig cfg = {0};
    cfg.realloc_fn = cap_watch_realloc;
    cfg.alloc_ud = &w;
    cfg.heap_limit = limit;
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    if (!vm || !ctx) { js_vm_free(vm); return; }
    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof(uint16_t));
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];
    const char *em; uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    free(u);
    if (js_is_function(fn)) {
        js_gc_protect(vm, &fn);
        JsValue p = js_run_module(ctx, fn);
        js_gc_protect(vm, &p);
        js_run_jobs(ctx);
    }
    js_vm_free(vm);
    checks_run++;
    if (w.worst > limit) {
        checks_failed++;
        fprintf(stderr, "FAIL heap_limit exceeded (%s): peak %zu > limit %zu (+%zu)\n",
                label, w.worst, limit, w.worst - limit);
    }
}

static void test_heap_limit_is_a_hard_cap(void) {
    const size_t L = 2u * 1024 * 1024;
    /* Cell-heavy workloads are the ones that grow the mark stack. */
    expect_within_heap_limit("many objects",
        "let a = []; for (let i = 0; i < 1000000; i++) a.push({ v: i }); a.length;", L);
    expect_within_heap_limit("closures",
        "let f = []; for (let i = 0; i < 300000; i++) f.push(function () { return i; }); f.length;", L);
    expect_within_heap_limit("property churn",
        "let o = {}; for (let i = 0; i < 500000; i++) o['k' + i] = i; 1;", L);
    expect_within_heap_limit("array growth",
        "let a = []; for (let i = 0; i < 1000000; i++) a.push(i); a.length;", L);
    expect_within_heap_limit("string growth",
        "let s = 'x'; for (let i = 0; i < 40; i++) { s = s + s; } s.length;", L);
    /* A tight limit exercises the same paths with the collector under pressure. */
    expect_within_heap_limit("many objects (tight)",
        "let a = []; for (let i = 0; i < 1000000; i++) a.push({ v: i }); a.length;",
        512u * 1024);
}

/* A function's name, as V8 gives it: its own, the one inferred from where an anonymous one is
 * defined, a builtin's, a bound one's; read-only; and a named function expression sees itself. */
static void test_function_names(void) {
    expect_result("function decl() {} const arrow = () => 1; let fx = function () {};"
                  "const named = function inner() {}; let later; later = () => 2;"
                  "let lor = null; lor ?\?= function () {};"
                  "[decl.name, arrow.name, fx.name, named.name, later.name, lor.name].join();",
                  "decl,arrow,fx,inner,later,lor");
    expect_result("const k = 'dyn'; const o = { prop: () => 1, m() {}, async am() {},"
                  "  'str key': function () {}, 7: () => 0, 1.5: () => 0, [k]: () => 0,"
                  "  keep: function own() {} };"
                  "[o.prop.name, o.m.name, o.am.name, o['str key'].name, o[7].name, o[1.5].name,"
                  " o.dyn.name, o.keep.name].join();",
                  "prop,m,am,str key,7,1.5,dyn,own");
    expect_result("const fs = []; for (const key of ['p', 'q']) fs.push({ [key]: () => 0 }[key]);"
                  "fs.map(f => f.name).join();", "p,q");
    expect_result("const { dflt = () => 0, x: renamed = function () {} } = {};"
                  "const [adflt = () => 0] = [];"
                  "function params(p = () => 0) { return p.name; }"
                  "let a, b; a = b = () => 0;"
                  "[dflt.name, renamed.name, adflt.name, params(), a.name, b.name].join();",
                  "dflt,renamed,adflt,p,b,b");
    /* not a naming position: an IIFE, a comma, a member, a conditional */
    expect_result("const seq = (0, function () {}); const m = {}; m.f = () => 0;"
                  "const c = true ? () => 0 : null; const paren = (function () {});"
                  "JSON.stringify([(() => 0).name, seq.name, m.f.name, c.name, paren.name]);",
                  "[\"\",\"\",\"\",\"\",\"paren\"]");
    expect_result("function decl() {} function nm() {}"
                  "[decl.bind(null).name, (() => 0).bind(null).name, nm.bind(null).bind(null).name,"
                  " Math.max.name, JSON.stringify.name, [].map.name, String.name].join();",
                  "bound decl,bound ,bound bound nm,max,stringify,map,String");
    expect_result("function decl() {} ['name' in decl, Object.keys(decl).length,"
                  " decl.hasOwnProperty('name'), Object.hasOwn(decl, 'name')].join();",
                  "true,0,true,true");
    expect_error("function decl() {} decl.name = 'x';", RUN_RUNTIME_ERR,
                 "TypeError: Cannot assign to read only property 'name' of function 'function decl() {}'");
    expect_error("const f = () => 0; Object.assign(f, { name: 'z' });", RUN_RUNTIME_ERR,
                 "TypeError: Cannot assign to read only property 'name' of function '() => 0'");
    expect_result("const f = () => 0; delete f.name; JSON.stringify(f.name);", "\"\"");
    expect_error("const f = () => 0; Object.freeze(f); delete f.name;", RUN_RUNTIME_ERR,
                 "TypeError: Cannot delete property 'name' of () => 0");
    /* a named function expression's own name: the function, constant, shadowed by a parameter
     * or a declaration in its body */
    expect_result("const f = function inner(n) { return n ? inner(n - 1) + 1 : 0; };"
                  "[f(3), typeof inner, (function g(g) { return g; })(5),"
                  " (function h() { const h = 2; return h; })(),"
                  " (function c() { return () => c; })()().name,"
                  " (function d(x = d) { return x === d; })()].join();",
                  "3,undefined,5,2,c,true");
    expect_error("(function k() { k = 1; })();", RUN_RUNTIME_ERR,
                 "TypeError: Assignment to constant variable.");
}

/* A function's length, as V8 gives it: the parameters before the first default or rest, a
 * builtin's, a bound one's less the arguments bound; read-only. */
static void test_function_lengths(void) {
    expect_result("function three(a, b, c) {}"
                  "[three.length, (() => 0).length, ((a, b) => 0).length, ((a, b = 1, c) => 0).length,"
                  " ((...r) => 0).length, ((a, ...r) => 0).length, (({ x }, [y]) => 0).length,"
                  " (async (a) => 0).length, ({ m(a, b) {} }).m.length].join();",
                  "3,0,2,1,0,1,2,1,2");
    expect_result("function three(a, b, c) {}"
                  "[three.bind(null).length, three.bind(null, 1).length, three.bind(null, 1, 2, 3, 4).length,"
                  " Math.max.bind(null, 1).length, three.bind(null, 1).bind(null, 2).length].join();",
                  "3,2,0,1,1");
    expect_result("[Math.max.length, JSON.stringify.length, [].slice.length, ''.replace.length,"
                  " Date.UTC.length, Promise.resolve().then.length, Map.length, parseInt.length,"
                  " (0).toFixed.length].join();",
                  "2,3,2,2,7,2,0,2,1");
    expect_result("let l; new Promise((res, rej) => { l = [res.length, rej.length]; }); l.join();", "1,1");
    expect_result("function f(a) {} ['length' in f, Object.keys(f).length, f.hasOwnProperty('length'),"
                  " Object.hasOwn(f, 'length')].join();", "true,0,true,true");
    expect_error("function f(a) {} f.length = 3;", RUN_RUNTIME_ERR,
                 "TypeError: Cannot assign to read only property 'length' of function 'function f(a) {}'");
    expect_error("const f = (a) => 0; Object.assign(f, { length: 4 });", RUN_RUNTIME_ERR,
                 "TypeError: Cannot assign to read only property 'length' of function '(a) => 0'");
    expect_result("const f = (a, b) => 0; const s = [].slice; delete f.length; delete s.length;"
                  "[f.length, s.length].join();", "0,0");
    /* a deleted name or length is gone from the function's own keys; defined again it is listed
     * where it was defined, while one redefined in place keeps its place; integer keys lead */
    expect_result("const N = (f) => Object.getOwnPropertyNames(f).join(); const out = [];"
                  "{ function f(a) {} delete f.name;"
                  "  out.push([f.hasOwnProperty('name'), 'name' in f, N(f)].join(':'));"
                  "  Object.defineProperty(f, 'name', { value: 'g' }); out.push(N(f) + ':' + f.name); }"
                  "{ function f(a) {} delete f.length; out.push([Object.hasOwn(f, 'length'), N(f)].join(':'));"
                  "  Object.defineProperty(f, 'length', { value: 5 }); out.push(N(f) + ':' + f.length); }"
                  "out.join('|');",
                  "false:true:length,prototype|length,prototype,name:g"
                  "|false:name,prototype|name,prototype,length:5");
    expect_result("const N = (f) => Object.getOwnPropertyNames(f).join(); const out = [];"
                  "{ function f() {} f.k = 1; f[3] = 1; f[0] = 1; out.push(N(f)); }"
                  "{ const f = () => 0; f.q = 1; delete f.name; f[2] = 0;"
                  "  Object.defineProperty(f, 'name', { value: 'z' }); out.push(N(f)); }"
                  "{ function f() {} f.k = 1; Object.defineProperty(f, 'name', { value: 'z' }); out.push(N(f)); }"
                  "{ const m = Math.max; delete m.name; delete m.length; out.push('[' + N(m) + ']');"
                  "  Object.defineProperty(m, 'length', { value: 2, configurable: true });"
                  "  Object.defineProperty(m, 'name', { value: 'max', configurable: true }); out.push(N(m)); }"
                  "out.join('|');",
                  "0,3,length,name,prototype,k|2,length,q,name|length,name,prototype,k|[]|length,name");
}

/* Function.prototype.toString, as V8 gives it: the function's own source text, exactly as
 * written; `function NAME() { [native code] }` for a builtin; `function () { [native code] }` for
 * a bound function or a promise's resolvers. */
static void test_function_source(void) {
    expect_result("function  decl ( a , b ) { return a } // after\n String(decl);",
                  "function  decl ( a , b ) { return a }");
    expect_result("[String(function (x) {}), String(function nm(x) {}), String((a) => a + 1),"
                  " String(a => a), String(((a, b) => { return b; }))].join('|');",
                  "function (x) {}|function nm(x) {}|(a) => a + 1|a => a|(a, b) => { return b; }");
    expect_result("[String(async function af() {}), String(async (x) => x), String(async x => x)].join('|');",
                  "async function af() {}|async (x) => x|async x => x");
    expect_result("const o = { m(a) { return 1 }, async am() {}, ['c' + 'k']() {}, 'str'() {}, 7() {},"
                  " f: function () {}, ar: () => 0 };"
                  "[o.m, o.am, o.ck, o.str, o[7], o.f, o.ar].join('|');",
                  "m(a) { return 1 }|async am() {}|['c' + 'k']() {}|'str'() {}|7() {}|function () {}|() => 0");
    expect_result("[Math.max, [].map, Map, parseInt].join('|');",
                  "function max() { [native code] }|function map() { [native code] }|"
                  "function Map() { [native code] }|function parseInt() { [native code] }");
    expect_result("function f(a) {} [String(f.bind(null)), String((() => 0).bind(null, 1))].join('|');",
                  "function () { [native code] }|function () { [native code] }");
    expect_result("let s; new Promise((res) => { s = String(res); }); s;", "function () { [native code] }");
    expect_result("function f() {} [f.toString(), f.toString.call(Math.min), f.toString.length].join('|');",
                  "function f() {}|function min() { [native code] }|0");
    expect_error("(() => 0).toString.call({});", RUN_RUNTIME_ERR,
                 "TypeError: Function.prototype.toString requires that 'this' be a Function");
    /* where a function becomes a string: templates, concatenation, join, a property key */
    expect_result("const o = {}; o[(a) => a] = 1; [`${x => x}`, '' + (y => y), Object.keys(o)[0]].join('|');",
                  "x => x|y => y|(a) => a");
    /* nested functions, defaults, line breaks kept as they are */
    expect_result("const outer = function () { return (q) => q * 2; }; String(outer());", "(q) => q * 2");
    expect_result("String(function (a = () => 1, { b } = {}) {});", "function (a = () => 1, { b } = {}) {}");
    expect_result("JSON.stringify(String(function (a)\r\n{\n  return a\n}));",
                  "\"function (a)\\r\\n{\\n  return a\\n}\"");
    /* deleting the name changes `name`, not the text */
    expect_result("const f = function () {}; const mx = Math.max; delete f.name; delete mx.name;"
                  "[String(f), String(mx), JSON.stringify(mx.name)].join('|');",
                  "function () {}|function max() { [native code] }|\"\"");
    /* a message that shows a function shows its text */
    expect_error("(x => x) in 1;", RUN_RUNTIME_ERR,
                 "TypeError: Cannot use 'in' operator to search for 'x => x' in 1");
}

/* e.stack as V8 gives it (each expectation is Node's output for the same source, as an unnamed
 * script): frames taken when the error is made, the text built when `stack` is first read; a
 * method's type and alias, `new`, builtins as `at Array.map (<anonymous>)`, V8's positions,
 * inferred names, Error.stackTraceLimit and Error.captureStackTrace; `stack` own and not
 * enumerable, assignable and deletable. */
static void test_error_stack(void) {
    expect_result("function f() { return new Error('m'); } const g = () => f(); let $ = g().stack; $;",
                  "Error: m\n    at f (<anonymous>:1:23)\n    at g (<anonymous>:1:57)\n    at <anonymous>:1:70");
    expect_result("const o = { m() { return new TypeError('t'); } }; let $ = o.m().stack; $;",
                  "TypeError: t\n    at Object.m (<anonymous>:1:26)\n    at <anonymous>:1:61");
    expect_result("function C() { this.e = new Error(); } let $ = new C().e.stack; $;",
                  "Error\n    at new C (<anonymous>:1:25)\n    at <anonymous>:1:48");
    expect_result("const r = [1].map(() => new Error('cb')); let $ = r[0].stack; $;",
                  "Error: cb\n    at <anonymous>:1:25\n    at Array.map (<anonymous>)\n    at <anonymous>:1:15");
    expect_result("const r = [1].map(function cb() { return new Error(); }); let $ = r[0].stack; $;",
                  "Error\n    at cb (<anonymous>:1:42)\n    at Array.map (<anonymous>)\n    at <anonymous>:1:15");
    expect_result("function f() { return new Error(); } let $ = f.call({}).stack; $;",
                  "Error\n    at Object.f (<anonymous>:1:23)\n    at <anonymous>:1:48");
    expect_result("let s; try { const o = null; o.x; } catch (e) { s = e.stack; } let $ = s; $;",
                  "TypeError: Cannot read properties of null (reading 'x')\n    at <anonymous>:1:32");
    expect_result("let s; try { [].reduce((a) => a); } catch (e) { s = e.stack; } let $ = s; $;",
                  "TypeError: Reduce of empty array with no initial value\n    at Array.reduce (<anonymous>)\n    at <anonymous>:1:17");
    expect_result("let s; try { new Map([1]); } catch (e) { s = e.stack; } let $ = s; $;",
                  "TypeError: Iterator value 1 is not an entry object\n    at new Map (<anonymous>)\n    at <anonymous>:1:14");
    expect_result("let s; try { JSON.parse('{'); } catch (e) { s = e.stack; } let $ = s; $;",
                  "SyntaxError: Expected property name or '}' in JSON at position 1 (line 1 column 2)\n    at JSON.parse (<anonymous>)\n    at <anonymous>:1:19");
    expect_result("const x = {}; x.y = function () { return new Error(); }; let $ = x.y().stack; $;",
                  "Error\n    at x.y (<anonymous>:1:42)\n    at <anonymous>:1:68");
    expect_result("function F() {} F.prototype.m = function () { return new Error(); }; let $ = new F().m().stack; $;",
                  "Error\n    at F.m (<anonymous>:1:54)\n    at <anonymous>:1:86");
    expect_result("const z = { a: function foo() { return new Error(); } }; let $ = z.a().stack; $;",
                  "Error\n    at Object.foo [as a] (<anonymous>:1:40)\n    at <anonymous>:1:68");
    expect_result("function K() {} K.make = () => new Error(); let $ = K.make().stack; $;",
                  "Error\n    at K.make (<anonymous>:1:32)\n    at <anonymous>:1:55");
    expect_result("const e = new Error('before'); e.message = 'after'; e.name = 'Custom'; let $ = e.stack; $;",
                  "Custom: after\n    at <anonymous>:1:11");
    expect_result("const d = (n) => n ? d(n - 1) : new Error('deep'); let $ = d(20).stack.split('\\n').length; $;",
                  "11");
    expect_result("Error.stackTraceLimit = 2; const d = (n) => n ? d(n - 1) : new Error(); let $ = d(5).stack.split('\\n').length; $;",
                  "3");
    expect_result("Error.stackTraceLimit = 'x'; const e = new Error(); let $ = [typeof e.stack, 'stack' in e].join(); $;",
                  "undefined,true");
    expect_result("function outer() { return inner(); } function inner() { const o = {}; Error.captureStackTrace(o, inner); return o.stack; } let $ = outer(); $;",
                  "Error\n    at outer (<anonymous>:1:27)\n    at <anonymous>:1:132");
    expect_result("function mk(m) { const e = new Error(m); Error.captureStackTrace(e, mk); return e; } function caller() { return mk('q'); } let $ = caller().stack; $;",
                  "Error: q\n    at caller (<anonymous>:1:113)\n    at <anonymous>:1:132");
    expect_result("const e = new Error('x'); let $ = [Object.keys(e).includes('stack'), e.hasOwnProperty('stack'), 'stack' in e].join(); $;",
                  "false,true,true");
    expect_result("const e = new Error('x'); e.stack = 'mine'; const a = e.stack; delete e.stack; let $ = [a, e.stack, 'stack' in e].join(); $;",
                  "mine,,false");
    expect_result("const e = new Error(); Object.freeze(e); e.stack = 'ok'; let $ = e.stack; $;",
                  "ok");
    expect_result("let s; try { Error.captureStackTrace(1); } catch (e) { s = e.message; } let $ = s; $;",
                  "invalid_argument");
    expect_result("let s; try { (function () { null.f(); })(); } catch (e) { s = e.stack; } let $ = s; $;",
                  "TypeError: Cannot read properties of null (reading 'f')\n    at <anonymous>:1:34\n    at <anonymous>:1:41");
    expect_result("let s; try { const f = () => 0; f()(); } catch (e) { s = e.stack; } let $ = s; $;",
                  "TypeError: f(...) is not a function\n    at <anonymous>:1:36");
}

/* What the parser reads first as an expression and then as a pattern (the cover grammar), and
 * the places `in` is and is not the operator in a `for` head: the values, where
 * test_early_errors.c has the errors. Each result is node's. */
static void test_cover_grammar(void) {
    /* a rest parameter may be a pattern */
    expect_result("function f(...[a = 5, b = a + 1]) { return a + ',' + b; } f() + ' ' + f(1) + ' ' + f(1, 9);",
                  "5,6 1,2 1,9");
    expect_result("const g = (...{length}) => length; g(1, 2, 3);", "3");
    expect_result("function f(a, ...[b]) {} f.length;", "1");
    expect_result("function f(...[a]) { return () => a; } f(7)();", "7");
    expect_result("function f(...{0: a, length: n}) { return a + ':' + n; } f('x', 'y');", "x:2");
    /* an object literal with a cover initializer, claimed by the pattern around it */
    expect_result("let a, d; [{a = 1}, {d = 2}] = [{}, {}]; a + d;", "3");
    expect_result("let a; ({a = 1} = {}); a;", "1");
    expect_result("let a, s = ''; for ({a = 1} of [{}, {a: 4}]) s += a; s;", "14");
    expect_result("let a, b; ({a = 1, ...b} = {c: 3}); a + JSON.stringify(b);", "1{\"c\":3}");
    expect_result("const h = ({a = 1}, x = {b: 2}) => a + x.b; h({});", "3");
    expect_result("let a, b; [a = {b = 2} = {}] = []; b + JSON.stringify(a);", "2{}");
    expect_result("const f = async ({a = 1}, [b] = [2]) => a + b; await f({});", "3");
    expect_result("let o = {}; for (o.x of [1, 2]) ; o.x;", "2");
    /* a function inside a literal that may yet be a pattern has statements of its own */
    expect_result("let x = [{}, function () { let a; { let a = 1; } return 3; }]; x[1]();", "3");
    /* `in` in a `for` head: the operator again inside brackets of any kind, a function, a
     * conditional's middle */
    expect_result("let r; for (let x = ('a' in {a: 1}); !r; ) r = x; r;", "true");
    expect_result("let r; for (let x = ['a' in {a: 1}]; !r; ) r = x; r[0];", "true");
    expect_result("let r; for (let f = () => { return 'a' in {a: 1}; }; !r; ) r = f; r();", "true");
    expect_result("let r; for (let x = {k: 'a' in {a: 1}}; !r; ) r = x; r.k;", "true");
    expect_result("let r; for (let x = String('a' in {a: 1}); !r; ) r = x; r;", "true");
    expect_result("let r; for (let x = `${'a' in {a: 1}}`; !r; ) r = x; r;", "true");
    expect_result("let r; for (let x = true ? 'a' in {a: 1} : 0; !r; ) r = x; r;", "true");
    expect_result("let r; for (let x = function (y = 'a' in {a: 1}) { return y; }; !r; ) r = x; r();", "true");
    expect_result("let r = []; for (let x of [1, 2].map(v => v in [0, 0])) r.push(x); r.join();", "true,false");
    /* names that are keywords only in places */
    expect_result("let async = 5; let fn = async => async * 2; async + fn(4);", "13");
    expect_result("let of = [1, 2], s = 0; for (let x of of) s += x; s;", "3");
    expect_result("let k = 0; try { throw 1; } catch (e) { { let e = 2; k = e; } } k;", "2");
}

/* At the top of a function's body (an arrow's, a method's) a function declaration is a var, as
 * V8 has it: a second of the same name is the same binding, and the later one is what it holds
 * from the start; one may take a parameter's name. In a block, a switch or the module it is
 * lexical, and the parser refuses the second (test_early_errors). */
static void test_function_vars(void) {
    expect_result("function f() { function x() { return 1; } function x() { return 2; } return x(); } f();", "2");
    expect_result("function f() { let r = x(); function x() { return 1; } function x() { return 2; } return r; } f();", "2");
    expect_result("function g(x) { function x() { return 'fn'; } return typeof x; } g(5);", "function");
    expect_result("const h = () => { function q() { return 'a'; } function q() { return 'b'; } return q(); }; h();", "b");
    expect_result("const o = { m() { function z() { return 3; } function z() { return 4; } return z(); } }; o.m();", "4");
    expect_result("function f() { function x() { return 1; } { function x() { return 5; } } return x(); } f();", "1");
    expect_error("function x() {} function x() {}", RUN_COMPILE_ERR, "Identifier 'x' has already been declared");
    expect_error("{ function x() {} function x() {} }", RUN_COMPILE_ERR, "Identifier 'x' has already been declared");
}

int main(void) {
    test_heap_limit_is_a_hard_cap();
    test_regex_memory_is_capped();
    test_interrupt();
    test_discard_jobs();
    test_discard_jobs_inside_a_drain();
    test_seeded_hash();
    test_error_cause();
    test_oom_is_reported();
    test_refused_second_block();
    test_arithmetic();
    test_cover_grammar();
    test_strings();
    test_coercions_equality();
    test_bitwise();
    test_scoping();
    test_function_vars();
    test_control_flow();
    test_objects_arrays();
    test_small_maps();
    test_destructuring();
    test_logical_optional();
    test_update_ops();
    test_errors();
    test_functions();
    test_function_names();
    test_function_lengths();
    test_function_source();
    test_error_stack();
    test_new();
    test_real_prototypes();
    test_long_prototype_chains();
    test_closures();
    test_dead_slots();
    test_fused_ops();
    test_exceptions();
    test_fuel();
    test_heap_limit();
    test_spent_in_native();
    test_source_length();
    test_gc_stress_run();
    test_host_globals();
    test_completion_value();
    test_concat_hash_interning();
    test_audit_regressions();
    test_audit_p2_p3();

    if (checks_failed) {
        fprintf(stderr, "%d/%d exec checks FAILED\n", checks_failed, checks_run);
        return 1;
    }
    printf("all %d exec checks passed\n", checks_run);
    return 0;
}
