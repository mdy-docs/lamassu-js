/* RegExp integration tests (third_party/baru-re binding layer) — driven
 * through compile+run, checking ToString of the completion value. Shares the
 * harness shape with test_builtins.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lamassu.h"
#include "lamassu_compile.h"

static int checks_run;
static int checks_failed;
static size_t run_heap_limit; /* the heap limit of the next runs; 0 = none */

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

/* Runs src, returns malloc'd ASCII of ToString(result); ok=false on error
 * (compile or runtime; the error text is returned either way). */
static char *run(const char *src, bool stress, bool *ok) {
    CountAlloc ca = {0, 0};
    JsVmConfig cfg = {.realloc_fn = count_realloc,
                      .alloc_ud = &ca,
                      .gc_stress = stress,
                      .heap_limit = run_heap_limit};
    JsVm *vm = js_vm_new(&cfg);
    JsContext *ctx = js_context_new(vm);
    size_t len = strlen(src);
    uint16_t *u = malloc(len * sizeof(uint16_t));
    for (size_t i = 0; i < len; i++)
        u[i] = (uint16_t)(unsigned char)src[i];
    const char *em;
    uint32_t ep;
    JsValue fn = js_compile_module(ctx, u, len, &em, &ep);
    char *out;
    if (!js_is_function(fn)) {
        out = strdup(em ? em : "compile error");
        *ok = false;
    } else {
        js_gc_protect(vm, &fn);
        JsValue p = js_run_module(ctx, fn);
        int st = js_promise_state(p);
        *ok = st == 0 || st == 1;
        JsValue res = js_promise_result(p);
        js_gc_protect(vm, &res);
        JsValue s = js_to_string(ctx, res);
        size_t sl;
        const uint16_t *su = js_string_units(s, &sl);
        out = malloc(sl + 1);
        for (size_t i = 0; i < sl; i++)
            out[i] = su && su[i] < 128 ? (char)su[i] : '?';
        out[sl] = 0;
    }
    free(u);
    js_vm_free(vm);
    checks_run++;
    if (ca.net_bytes != 0 || ca.live_allocs != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL leak: %s (net=%ld allocs=%ld)\n", src, ca.net_bytes,
                ca.live_allocs);
    }
    return out;
}

static void eq_mode(const char *src, const char *expected, bool stress) {
    bool ok;
    char *out = run(src, stress, &ok);
    checks_run++;
    if (!ok || strcmp(out, expected) != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL%s %s\n  expected: %s\n  actual:   %s%s\n",
                stress ? " (stress)" : "", src, expected, out, ok ? "" : " (error)");
    }
    free(out);
}

/* gc_stress collects at every allocation and a pattern makes a dozen of them
 * to compile and as many again for its first match, so blanket stress is
 * slow; eq() runs normal, GC-sensitive cases get eq_s() (normal + stress). */
static void eq(const char *src, const char *expected) {
    eq_mode(src, expected, false);
}
static void eq_s(const char *src, const char *expected) {
    eq_mode(src, expected, false);
    eq_mode(src, expected, true);
}

/* expects an error (compile or thrown) whose text starts with `prefix` */
static void err(const char *src, const char *prefix) {
    bool ok;
    char *out = run(src, false, &ok);
    checks_run++;
    if (ok || strncmp(out, prefix, strlen(prefix)) != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL %s\n  expected error: %s...\n  actual:   %s%s\n", src,
                prefix, out, ok ? " (no error)" : "");
    }
    free(out);
}

/* expects SRC to stop for want of memory. What is thrown then is an Error, or the VM's one string
 * for it where there is no room for the Error either (lamassu.h, JsErrorCause): which of the two
 * is where the limit fell, to within a chunk of small blocks, and that is the pointer's size and
 * the C library's malloc as much as the script. (The check that uses this stood on the Error, and
 * met the string on wasm32 under wasi.) */
static void err_oom(const char *src) {
    bool ok;
    char *out = run(src, false, &ok);
    checks_run++;
    if (ok || (strcmp(out, "Error: out of memory") != 0 && strcmp(out, "out of memory") != 0)) {
        checks_failed++;
        fprintf(stderr, "FAIL %s\n  expected: out of memory (the Error or the string)\n"
                        "  actual:   %s%s\n", src, out, ok ? " (no error)" : "");
    }
    free(out);
}

static void test_literal_and_props(void) {
    eq("/ab+c/.source;", "ab+c");
    eq("/ab/gi.flags;", "gi");
    eq("/ab/ig.flags;", "gi"); /* normalized order */
    eq("/ab/dgimsuy.flags;", "dgimsuy");
    eq("/a/g.global;", "true");
    eq("/a/.global;", "false");
    eq("/a/i.ignoreCase;", "true");
    eq("/a/m.multiline;", "true");
    eq("/a/s.dotAll;", "true");
    eq("/a/y.sticky;", "true");
    eq("/a/u.unicode;", "true");
    eq("/a/v.unicodeSets;", "true");
    eq("/a/d.hasIndices;", "true");
    eq("/a/g.lastIndex;", "0");
    eq("/ab/gi.toString();", "/ab/gi");
    eq("'' + /ab/g;", "/ab/g");
    eq("typeof /a/;", "object");
    eq("typeof /a/.exec;", "function");
    eq("Object.keys(/a/g).length;", "0"); /* built-ins are not own props */
    eq("const r = /a/; r.custom = 7; r.custom;", "7"); /* expandos allowed */
    eq("const r = /a/g; r.lastIndex = 3; r.lastIndex;", "3");
    err("'use strict'; /a/.source = 'x';", "TypeError: Cannot set property source of [object Object] which has only a getter");
    err("const r = /(/;", "Invalid regular expression: /(/: Unterminated group"); /* bad pattern: early error */
    err("const r = /a/gg;", "Invalid regular expression flags");
    err("const r = /a/uv;", "Invalid regular expression flags");
}

static void test_constructor(void) {
    eq("RegExp('ab+c').source;", "ab+c");
    eq("RegExp('a', 'gi').flags;", "gi");
    eq("RegExp().source;", "(?:)");
    eq("RegExp().test('');", "true");
    eq("RegExp('').toString();", "/(?:)/");
    eq("RegExp(/ab/gi).flags;", "gi");       /* clone keeps flags */
    eq("RegExp(/ab/gi, 'm').flags;", "m");   /* explicit flags win */
    eq("RegExp(/ab/g).source;", "ab");
    eq("RegExp(123).source;", "123");        /* ToString coercion */
    err("RegExp('(');", "SyntaxError: Invalid regular expression: /(/: Unterminated group");
    err("RegExp('a', 'q');", "SyntaxError: Invalid flags supplied to RegExp constructor 'q'");
    err("RegExp('a', 'gg');", "SyntaxError: Invalid flags supplied to RegExp constructor 'gg'");
    /* `new RegExp(...)`: natives are factories, so `new` behaves like a call */
    eq("new RegExp('ab+c').source;", "ab+c");
    eq("new RegExp('a', 'gi').flags;", "gi");
    eq("new RegExp('x').test('yxz');", "true");
}

static void test_exec_and_test(void) {
    eq("/b/.exec('abc').index;", "1");
    eq("/b/.exec('abc')[0];", "b");
    eq("/b/.exec('abc').input;", "abc");
    eq("/x/.exec('abc');", "null");
    eq("/(a)(c)?/.exec('ab').length;", "3");
    eq("'' + /(a)(c)?/.exec('ab');", "a,a,"); /* unmatched group -> undefined */
    eq("/(\\d+)-(\\d+)/.exec('a 12-34')[2];", "34");
    eq_s("/(?<y>\\d{4})-(?<m>\\d{2})/.exec('2026-07').groups.y;", "2026");
    eq("/(?<y>\\d4)/.exec('x');", "null");
    eq("/(\\d)/.exec('x7').groups;", "undefined");     /* no named groups */
    eq("/ab+c/.test('xabbc');", "true");
    eq("/ab+c/.test('xac');", "false");
    eq("/^a/.test('ba');", "false");
    err("const e = /a/.exec; e('x');", "TypeError: Method RegExp.prototype.exec called on incompatible receiver undefined");
}

static void test_last_index(void) {
    eq("const r = /a/g; r.exec('aab'); r.lastIndex;", "1");
    eq("const r = /a/g; r.exec('aab'); r.exec('aab').index;", "1");
    eq("const r = /a/g; r.exec('ab'); r.exec('ab'); r.lastIndex;", "0");
    eq("const r = /a/g; r.lastIndex = 99; r.exec('aaa');", "null");
    eq("const r = /a/; r.exec('aa'); r.lastIndex;", "0"); /* non-global: untouched */
    eq("const r = /a/y; r.test('ba');", "false");          /* sticky anchors */
    eq("const r = /a/y; r.lastIndex = 1; r.test('ba');", "true");
    eq("const r = /a/y; r.lastIndex = 1; r.test('ba'); r.lastIndex;", "2");
    eq("const r = /a/g; r.test('xay'); r.lastIndex;", "2"); /* test tracks too */
}

static void test_match(void) {
    eq("'a@b c@d'.match(/\\w@\\w/g).length;", "2");
    eq("'a@b c@d'.match(/\\w@\\w/g)[1];", "c@d");
    eq("'abc'.match(/x/g);", "null");
    eq("'abc'.match(/x/);", "null");
    eq("'abc'.match(/(b)/).index;", "1");
    eq("'abc'.match(/(b)/)[1];", "b");
    eq("'abc'.match('b')[0];", "b");   /* string arg -> pattern */
    eq("'a.c'.match('a.c').index;", "0"); /* and it is a regex, not literal */
    eq("'abc'.match()[0];", "");       /* undefined -> empty pattern */
    eq("'aaa'.match(/a*?/g).length;", "4"); /* empty matches advance */
    eq_s("'x1y22'.match(/\\d+/g).join('|');", "1|22");
}

static void test_match_all(void) {
    eq("[...'a1b2'.matchAll(/\\d/g)].length;", "2");
    eq("[...'a1b2'.matchAll(/\\d/g)][1].index;", "3");
    eq("[...'a1b2'.matchAll(/(\\d)/g)][0][1];", "1");
    eq_s("[...'x@y z@w'.matchAll(/(?<l>\\w)@/g)][1].groups.l;", "z");
    eq("[...'abc'.matchAll(/x/g)].length;", "0");
    eq("[...'a1'.matchAll('\\\\d')].length;", "1"); /* string arg gets /g */
    /* an iterator, one search per step */
    eq("const it = 'a1b2'.matchAll(/\\d/g); [Array.isArray(it), it.next().value[0], [...it].length].join();",
       "false,1,1");
    err("'a1'.matchAll(/\\d/);", "TypeError: String.prototype.matchAll called with a non-global RegExp argument");
}

static void test_search(void) {
    eq("'cost: $42'.search(/\\d+/);", "7");
    eq("'abc'.search(/x/);", "-1");
    eq("'abc'.search('b');", "1");
    eq("'abc'.search();", "0");
}

static void test_replace(void) {
    eq("'2026-07-18'.replace(/(\\d+)-(\\d+)-(\\d+)/, '$3/$2/$1');", "18/07/2026");
    eq("'a-b-c'.replace(/-/g, '+');", "a+b+c");
    eq("'a-b-c'.replace(/-/, '+');", "a+b-c"); /* non-global: first only */
    eq("'abcd'.replace(/bc/, '<$&>');", "a<bc>d");
    eq("'abcd'.replace(/bc/, '($`|$\\')');", "a(a|d)d");
    eq("'ab'.replace(/b/, '$$');", "a$");
    eq("'ab'.replace(/b/, '$9');", "a$9");     /* out-of-range: literal */
    eq_s("'john@x'.replace(/(?<u>\\w+)@/, '[$<u>]');", "[john]x");
    eq("'ab'.replace(/(a)|(z)/, '[$2]');", "[]b"); /* unmatched group -> empty */
    eq("'abc'.replace(/x*/g, '-');", "-a-b-c-");   /* empty match handling */
    eq_s("'a1'.replace(/(\\d)/, (m, p1, i, s) => m + p1 + i + s);", "a111a1");
    eq_s("'The Quick'.replace(/\\w+/g, w => w.toUpperCase());", "THE QUICK");
    eq_s("'x@y'.replace(/(?<h>\\w)$/, (m, p1, i, s, g) => g.h);", "x@y");
    eq("'aXbXc'.replaceAll(/X/g, '-');", "a-b-c");
    err("'a'.replaceAll(/a/, 'b');", "TypeError: String.prototype.replaceAll called with a non-global RegExp argument");
    err("'ab'.replace(/b/g, () => { throw 'boom'; });", "boom"); /* propagates */
}

static void test_split(void) {
    eq("'a1b22c'.split(/\\d+/).join('|');", "a|b|c");
    eq("'a1b'.split(/(\\d)/).join('|');", "a|1|b"); /* captures included */
    eq("'ab'.split(/b/).length;", "2");
    eq("'ab'.split(/b/)[1];", "");
    eq("'abc'.split(/x/)[0];", "abc");
    eq("''.split(/x/).length;", "1");
    eq("''.split(/(?:)/).length;", "0"); /* empty subject, matching pattern */
    eq("'abc'.split(/(?:)/).join('|');", "a|b|c");
    eq_s("'1a2b3'.split(/[ab]/).join(',');", "1,2,3");
}

static void test_flags_semantics(void) {
    eq("/AB/i.test('ab');", "true");
    eq("/^b/m.test('a\\nb');", "true");
    eq("/^b/.test('a\\nb');", "false");
    eq("/a.b/s.test('a\\nb');", "true");
    eq("/a.b/.test('a\\nb');", "false");
    eq("'\\uD83D\\uDE00'.match(/./gu).length;", "1"); /* code-point steps */
    eq("'\\uD83D\\uDE00'.match(/./g).length;", "2");  /* unit steps without u */
    eq("/\\p{L}/u.test('a');", "true");
    eq("/\\p{L}/u.test('1');", "false");
    eq("/(?<=\\$)\\d+/.exec('$42')[0];", "42"); /* lookbehind */
    eq("/(\\w+) \\1/.test('hi hi');", "true");  /* backreference */
    eq("/(a)/d.exec('xa').indices[1].join(',');", "1,2");
    eq("/(a)/d.exec('xa').indices[0].join(',');", "1,2");
    eq_s("/(?<g>a)/d.exec('xa').indices.groups.g.join(',');", "1,2");
    eq("/(a)|(b)/d.exec('b').indices[1];", "undefined");
    /* under /u a backreference is code points: a lone lead surrogate is not repeated by the
     * first half of a pair (baru-re 0.8.0; the engine compared units) */
    eq("/(.)\\1/u.exec('\\uD83D\\uD83D\\uDE00') + '|' + /(.)\\1/u.exec('\\uD83D\\uD83Dx').index + '|' +"
       "/(.)\\1/.exec('\\uD83D\\uD83D\\uDE00').index + '|' + /(?<=\\1(.))x/u.exec('\\uD83D\\uDE00\\uDE00x');",
       "null|0|0|null");
    /* a lookahead may be quantified without /u (Annex B, which V8 has), and a repetition that
     * matched nothing is dropped with its captures; the engine refused the pattern */
    eq("/(?=a)*b/.exec('ab').index + '|' + /(?=(a))*a/.exec('ab')[1] + '|' + /x(?=(a))+/.exec('xab')[1] + '|' +"
       "/(?!a){2}/.exec('ab').index;",
       "1|undefined|a|1");
    eq("let r = ''; for (const [s, f] of [['(?=a)+', 'u'], ['(?<=a)+', ''], ['(?<!a)*', 'u']])"
       " { try { new RegExp(s, f); r += 'ok '; } catch (e) { r += e.name + ' '; } } r;",
       "SyntaxError SyntaxError SyntaxError ");
}

static void test_step_budget(void) {
    /* Catastrophic backtracking must surface as a catchable RangeError, not
     * a hang: /(a+)+$/ over a few hundred a's + b previously hung the VM
     * (verified before the engine's step budget existed — the fail cache
     * does not defuse this shape). Each of these completes in milliseconds
     * or the suite itself hangs. */
    err("/(a+)+$/.test('a'.repeat(200) + 'b');",
        "RangeError: regular expression step budget exhausted");
    err("('a'.repeat(200) + 'b').match(/(a+)+$/);",
        "RangeError: regular expression step budget exhausted");
    err("('a'.repeat(200) + 'b').search(/(a+)+$/);",
        "RangeError: regular expression step budget exhausted");
    err("('a'.repeat(200) + 'b').replace(/(a+)+$/, 'x');",
        "RangeError: regular expression step budget exhausted");
    err("('a'.repeat(200) + 'b').split(/(a+)+$/);",
        "RangeError: regular expression step budget exhausted");
    /* the error is catchable and the VM stays usable afterwards */
    eq("let msg = ''; try { /(a+)+$/.test('a'.repeat(200) + 'b'); }"
       "catch (e) { msg = e.name; } msg + '|' + /a/.test('a');",
       "RangeError|true");
    /* legitimate work stays comfortably inside the budget */
    eq("/(a+)+$/.test('a'.repeat(200));", "true"); /* same pattern, matching input */
    eq("('ab'.repeat(2000)).match(/ab/g).length;", "2000");
    eq("('x'.repeat(5000) + 'needle').search(/needle/);", "5000");
}

/*
 * A regexp keeps the engine's match-time scratch between calls (JsRegExp.vctx)
 * rather than building one per match. Reuse must be invisible: no state may
 * leak from one match into the next, and a match that exhausts its budget —
 * which also covers a match-time OOM, after which baru-re says the context
 * must never re-enter the VM — must leave the regexp usable.
 */
static void test_context_reuse(void) {
    /* the same regexp, matched repeatedly, keeps answering independently */
    eq("const re = /^[0-9]+$/;"
       "re.test('12345') + '|' + re.test('abc') + '|' + re.test('7');",
       "true|false|true");
    /* captures do not bleed between calls */
    eq("const re = /(\\w)(\\d)?/;"
       "const a = re.exec('x1'); const b = re.exec('y');"
       "a[1] + (a[2] === undefined ? '-' : a[2]) + '|' +"
       "b[1] + (b[2] === undefined ? '-' : b[2]);",
       "x1|y-");
    /* a global regexp's lastIndex walk is unaffected by reuse */
    eq("const re = /a/g; let n = 0; const s = 'aaaa';"
       "while (re.exec(s)) n++; n;",
       "4");
    /* alternating subjects and lengths through one regexp */
    eq("const re = /b+/;"
       "re.test('b') + '|' + re.test('c'.repeat(500)) + '|' + re.test('c'.repeat(500) + 'b');",
       "true|false|true");
    /* budget exhaustion drops the context; the SAME regexp still works after */
    eq("const re = /(a+)+$/; let msg = '';"
       "try { re.test('a'.repeat(200) + 'b'); } catch (e) { msg = e.name; }"
       "msg + '|' + re.test('aaa');",
       "RangeError|true");
    /* and it can be exhausted again afterwards, not just once */
    eq("const re = /(a+)+$/; let n = 0;"
       "for (let i = 0; i < 3; i++) { try { re.test('a'.repeat(200) + 'b'); } catch (e) { n++; } }"
       "n + '|' + re.test('aaa');",
       "3|true");
}

static void test_lifecycle(void) {
    /* transient patterns are collected */
    eq("for (let i = 0; i < 100; i++) RegExp('x' + i); 'ok';", "ok");
    /* Distinct literals, evaluated once each and dropped: every evaluation is
     * a fresh object, garbage by the time the next one is built. */
    eq("let n = 0;"
       "for (let i = 0; i < 200; i++) {"
       "  if (/a/.test('a')) n++; if (/b/.test('b')) n++; if (/c/.test('c')) n++;"
       "}"
       "n;",
       "600");
    /* As many may be kept as the heap has room for, as in V8: there is no count of live patterns
     * (there was, of 4096). What bounds them is the heap limit, each one's compiled program and
     * what it keeps from its matches being the VM's memory. */
    eq("const a = []; for (let i = 0; i < 20000; i++) a.push(RegExp('x' + i));"
       "let n = 0; for (let i = 0; i < 20000; i += 997) if (a[i].test('ax' + i)) n++;"
       "a.length + '|' + n;", "20000|21");
    run_heap_limit = 8u << 20;
    err_oom("const a = []; for (;;) { const r = RegExp('x' + a.length); r.test('x'); a.push(r); }");
    eq("const a = []; let n = 0;"
       "try { for (;;) { const r = RegExp('(?<k>[a-f]+)' + a.length); r.test('abc' + a.length); a.push(r); } }"
       "catch (e) { n = a.length; a.length = 0; }"
       "n > 1000 && n < 100000 && /b+/.exec('abbc')[0] === 'bb';", "true");
    /* and a pattern whose own buffers the heap, full of what was just dropped, has no room for: the
     * heap is collected for them as it is for a cell */
    eq("const a = []; let n = 0;"
       "try { for (;;) a.push(new Array(1000).fill(a.length)); } catch (e) { n = a.length; a.length = 0; }"
       "const p = []; for (let i = 0; i < 60; i++) p.push('(?<g' + i + '>[a-f' + i + ']+;)');"
       "n > 100 && new RegExp(p.join('|')).exec('zzfade7;').groups.g7;", "fade7;");
    /* and one the heap has no room for with the garbage gone is refused as anything else is: the
     * engine has words of its own for it ("InternalError: out of memory compiling pattern"),
     * which a script saw where the limit fell inside a compile */
    eq("const p = []; for (let i = 0; i < 60; i++) p.push('(?<g' + i + '>[a-f' + i + ']+;)');"
       "const src = p.join('|'), a = []; let m = 0;"
       "try { for (;;) a.push(new Array(1000).fill(a.length)); } catch (e) {}"
       "try { new RegExp(src); } catch (e) { m = e.message === 'out of memory' ? 1 : e.message.length; }"
       "a.length = 0; m;", "1");
    run_heap_limit = 0;
    /* a literal creates a fresh object per evaluation */
    eq("let last = null, diff = false;"
       "for (let i = 0; i < 3; i++) { const r = /a/; diff = diff || r === last; last = r; }"
       "diff;", "false");
    eq_s("const r = /(\\w)/; r.exec('hi')[1];", "h");
}

/*
 * Two groups may share a name when no match can take both (they sit in
 * different alternatives). The name then reads the group that took part,
 * wherever it is read: groups, indices.groups, a replacer's last argument,
 * $<name> in a replacement and \k<name> in the pattern. Each name is one
 * property, in the order the names first appear.
 */
static void test_duplicate_names(void) {
#define DUP "const re = /(?<n>a)|(?<m>x)|(?<n>b)/;"
#define SHOW "g.n + '|' + g.m + '|' + Object.keys(g).join();"
    eq_s(DUP "const g = re.exec('a').groups;" SHOW, "a|undefined|n,m");
    eq_s(DUP "const g = re.exec('b').groups;" SHOW, "b|undefined|n,m");
    eq(DUP "const g = re.exec('x').groups;" SHOW, "undefined|x|n,m");
    eq(DUP "re.exec('q');", "null");
    eq_s("const g = /(?<n>a)|(?<m>x)|(?<n>b)/d.exec('zb').indices.groups;"
         "g.n.join() + '|' + g.m + '|' + Object.keys(g).join();",
         "1,2|undefined|n,m");
    eq("const g = /(?<n>a)|(?<m>x)|(?<n>b)/d.exec('zx').indices.groups;"
       "g.n + '|' + g.m.join() + '|' + Object.keys(g).join();",
       "undefined|1,2|n,m");
    eq_s("'a-b-x'.replace(/(?<n>a)|(?<m>x)|(?<n>b)/g, '[$<n>|$<m>]');", "[a|]-[b|]-[|x]");
    eq("'a-b-x'.replaceAll(/(?<n>a)|(?<m>x)|(?<n>b)/g, '[$<n>|$<m>|$<zz>]');",
       "[a||]-[b||]-[|x|]");
    eq_s("'a-b-x'.replace(/(?<n>a)|(?<m>x)|(?<n>b)/g,"
         "  (...a) => { const g = a[a.length - 1]; return '<' + g.n + ',' + g.m + '>'; });",
         "<a,undefined>-<b,undefined>-<undefined,x>");
    eq("[...'ab'.matchAll(/(?<n>a)|(?<n>b)/g)].map((m) => m.groups.n).join();", "a,b");
    eq("'a,b'.split(/(?<n>,)|(?<n>;)/).join('|');", "a|,||b");
    /* the same two names in both orders: a date written either way */
#define DATE "/(?<y>\\d{4})-(?<m>\\d\\d)|(?<m>\\d\\d)\\/(?<y>\\d{4})/"
    eq("const g = '2026-11'.match(" DATE ").groups; g.y + '.' + g.m + '|' + Object.keys(g).join();",
       "2026.11|y,m");
    eq("const g = '11/2026'.match(" DATE ").groups; g.y + '.' + g.m + '|' + Object.keys(g).join();",
       "2026.11|y,m");
    eq_s("'11/2026'.replace(" DATE ", '$<y>.$<m>');", "2026.11");
    eq("/(?:(?<n>a)|(?<n>b))\\k<n>/.exec('abb')[0];", "bb");
    eq("/(?:(?<n>a)|(?<n>b))+\\k<n>/.exec('abb')[0];", "abb");
    /* a name used twice where one match could take both is still refused */
    err("new RegExp('(?<n>a)(?<n>b)');",
        "SyntaxError: Invalid regular expression: /(?<n>a)(?<n>b)/: Duplicate capture group name");
    err("new RegExp('(?<n>a)|(?:(?<n>b)(?<n>c))');",
        "SyntaxError: Invalid regular expression: /(?<n>a)|(?:(?<n>b)(?<n>c))/: Duplicate capture "
        "group name");
    err("new RegExp('(?<n>a)\\\\k<q>');",
        "SyntaxError: Invalid regular expression: /(?<n>a)\\k<q>/: Invalid named capture referenced");
#undef DUP
#undef SHOW
#undef DATE
}

/*
 * A compiled pattern and its match state are as large as the pattern needs:
 * the name table exists only when a group is named and grows with them, so do
 * the class table, the lookaround depth, the backtrack stack and the table of
 * failed paths. Each of these starts small, so these cases cross every growth.
 */
static void test_sized_by_need(void) {
#define MANY                                                                      \
    "const p = []; for (let i = 0; i < 40; i++) p.push('(?<g' + i + '>x' + i + ';)');" \
    "const re = new RegExp(p.join('|') + '|(?<last>q)\\\\k<last>');"
    eq_s(MANY "const m = re.exec('--x25;');"
              "m.index + '|' + m.groups.g25 + '|' + m.groups.g24 + '|' + Object.keys(m.groups).length;",
         "2|x25;|undefined|41");
    eq(MANY "const m = re.exec('aqqa'); m.index + '|' + m[0] + '|' + m.groups.last + '|' + m.groups.g39;",
       "1|qq|q|undefined");
    eq(MANY "'x39;x0;'.replace(re, '$<g39>!');", "x39;!x0;");
    eq(MANY "'x39;x0;'.replace(new RegExp(re.source, 'g'),"
            "  (...a) => Object.keys(a[a.length - 1]).length);",
       "4141");
    /* a name on the tenth group, after nine without */
    eq_s("const q = []; for (let i = 0; i < 9; i++) q.push('(u' + i + ')'); q.push('(?<ten>t)');"
         "const m = new RegExp(q.join('|')).exec('zt');"
         "m.index + '|' + m.groups.ten + '|' + m.length + '|' + Object.keys(m.groups).join();",
         "1|t|11|ten");
    /* no names: no groups object, and nothing to read a name from */
    eq("const m = /(a)(b)?/.exec('a'); m.groups + '|' + 'a'.replace(/(a)/, '[$<n>]');",
       "undefined|[$<n>]");
    /* thirty classes */
#define CLASSES                                                                   \
    "const c = []; for (let i = 0; i < 30; i++)"                                  \
    "  c.push('[' + String.fromCharCode(97 + i % 26) + '0-9]');"                  \
    "const re = new RegExp(c.join(''));"
    eq_s(CLASSES "re.test('abcdefghijklmnopqrstuvwxyzabcd') + '|' +"
                 "re.test('abcdefghijklmnopqrstuvwxyzabce') + '|' +"
                 "re.exec('__1b3d5f7h9j1l3n5p7r9t1v3x5z7b9d')[0].length;",
         "true|false|30");
    /* lookarounds inside lookarounds, five and twelve deep */
    eq("/(?=a(?=b(?=c(?!d(?=e)))))abc/.test('abcdf') + '|' +"
       "/(?=a(?=b(?=c(?!d(?=e)))))abc/.test('abcde') + '|' +"
       "/(?<=a(?<=(?<!c)a))b/.exec('caab').index;",
       "true|false|3");
    eq_s("let s = ''; for (let d = 0; d < 12; d++) s = '(?=' + s + 'a)';"
         "new RegExp(s + 'a+').exec('baaa')[0];",
         "aaa");
    /* thousands of saved choices, and thousands of paths that fail */
    eq("/^(?:a|ab|b)*c$/.test('ab'.repeat(3000) + 'c') + '|' +"
       "/^(a|b)*?c/.exec('ab'.repeat(2000) + 'c')[0].length;",
       "true|4001");
    eq("/^(?:a|aa)+$/.test('a'.repeat(40) + 'b') + '|' + /(?:x{0,3}a){2,}c/.test('a'.repeat(60));",
       "false|false");
    /* Two thousand patterns, each matched once and all kept: a few kilobytes
     * each. When a pattern was a fixed 21 KB and its first match took 370 KB
     * more, this needed over half a gigabyte. */
    run_heap_limit = 32u << 20;
    eq("const a = [];"
       "for (let i = 0; i < 2000; i++) {"
       "  const r = new RegExp('(?<k>[a-f]+)' + i + '$');"
       "  if (!r.test('zzabc' + i)) throw new Error('no match');"
       "  a.push(r);"
       "}"
       "a.length;",
       "2000");
    run_heap_limit = 0;
#undef MANY
#undef CLASSES
}

/* A greedy loop saves a choice for every time round, so a long run of matching text needs a deep
 * backtrack stack. The engine bounded it at 2^19 entries and gave up as "no match":
 * /^[a-z]+$/.test(s) was false for 600,000 letters. The stack is bounded in bytes now (64 MB, as
 * V8's is), a match that needs more throws what V8 throws, and one that fits is right. And a
 * quantifier over one literal or one class is no loop: the engine takes the run in one
 * instruction with one saved choice for all of it (baru-re 0.8.0), so that [a-z]+ and .* go as
 * far as the subject does, as they do in V8, and the bound is for loops over groups. */
static void test_deep_matches(void) {
    eq("const s = 'abcdefgh'.repeat(75000);"
       "/^[a-z]+$/.test(s) + '|' + /^.*$/.test(s) + '|' + /[a-z]+/.exec(s)[0].length + '|' +"
       "s.replace(/(\\w)+/, '$1') + '|' + /^(?:ab|cd|ef|gh)+$/.test(s) + '|' + /^(\\w)+?$/.test(s);",
       "true|true|600000|h|true|true");
    /* past the bound: the error, catchable, and the pattern and the context are fit for use after */
    err("/^(?:(a)|(b)|(c)|(d)|(e)|(f)|(g)|(h))*$/.test('abcdefgh'.repeat(60000));",
        "RangeError: Maximum call stack size exceeded");
    eq("const re = /^(?:(a)|(b)|(c)|(d)|(e)|(f)|(g)|(h))*$/, s = 'abcdefgh'.repeat(60000);"
       "let m = ''; try { re.test(s); } catch (e) { m = e.name + ': ' + e.message; }"
       "let n = ''; try { s.replace(re, ''); } catch (e) { n = e.name; }"
       "m + '|' + n + '|' + re.test('abc') + '|' + re.test(s.slice(0, 8000)) + '|' + re.exec('hgx');",
       "RangeError: Maximum call stack size exceeded|RangeError|true|true|null");
    /* not a search's every start position in turn, which was the step budget's error instead
     * (the subject is long enough for the bound where an entry is some 70 bytes and where, a
     * pointer being 4, it is smaller) */
    err("/(?:[a-z][a-z])+\\d/.exec('abcdefgh'.repeat(600000));", "RangeError: Maximum call stack size exceeded");
    /* a heap limit below the stack's bound refuses first, and that is out of memory */
    run_heap_limit = 24u << 20;
    err("/^(?:[a-z][a-z])+$/.test('abcdefgh'.repeat(150000));", "Error: out of memory");
    /* the stack a deep match grew goes when the match is done: forty kept patterns, each matched
     * once against a subject that takes some 9 MB of stack, in a heap that holds two of them */
    eq("const a = [], s = 'abcdefgh'.repeat(25000); let n = 0;"
       "for (let i = 0; i < 40; i++) { const r = new RegExp('^(?:[a-z][a-z])+$|' + i); if (r.test(s)) n++; a.push(r); }"
       "n + '|' + a.length;",
       "40|40");
    /* a run needs none of it: 2.4 million units in that heap, whether they match, are all given
     * back or are crossed backward in a lookbehind, where the loop was out of memory at 600,000 */
    eq("const s = 'abcdefgh'.repeat(300000);"
       "/^[a-z]+$/.test(s) + '|' + /^.*$/.test(s) + '|' + /^[a-z]+\\d/.exec(s) + '|' + /^\\w{3,}!/.test(s) + '|' +"
       "/[^!]*/.exec(s)[0].length + '|' + /^[a-h]+(?<=^.*)$/.test(s) + '|' + /^(?:[a-z])+$/.test(s);",
       "true|true|null|false|2400000|true|true");
    run_heap_limit = 0;
    /* what bounds a run is the step budget, as it bounds any match: a search that crosses the
     * same letters from every start position is quadratic, in V8 too, which finishes it */
    err("/[a-z]+\\d/.exec('abcdefgh'.repeat(4000));", "RangeError: regular expression step budget exhausted");
    eq("/[a-z]+\\d/.exec('abcdefgh'.repeat(100));", "null");
}

int main(void) {
    test_literal_and_props();
    test_constructor();
    test_exec_and_test();
    test_last_index();
    test_match();
    test_match_all();
    test_search();
    test_replace();
    test_split();
    test_flags_semantics();
    test_step_budget();
    test_context_reuse();
    test_lifecycle();
    test_duplicate_names();
    test_sized_by_need();
    test_deep_matches();
    if (checks_failed) {
        fprintf(stderr, "%d/%d regex checks FAILED\n", checks_failed, checks_run);
        return 1;
    }
    printf("all %d regex checks passed\n", checks_run);
    return 0;
}
