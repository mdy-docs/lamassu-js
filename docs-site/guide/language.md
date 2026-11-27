# Supported syntax

Every unit of source lamassu-js compiles is treated as an ES module and
executes under **strict-mode semantics** — there is no sloppy mode, no
mode switch, and no `"use strict"` directive to write (it's already on).

## Declarations

- `let` and `const` — yes.
- `var` — **no**. It's a reserved word that produces a targeted error
  (`'var' is not supported; use 'let' or 'const'`) rather than a generic
  parse failure, and it is never silently aliased to `let` (their hoisting
  and redeclaration semantics differ, and this engine treats a silent
  behavior difference from real JS as the worst possible failure mode; see
  [Explicit non-goals](#explicit-non-goals) for why it is left out).
- Block-scoped `function` declarations are hoisted within their block, same
  as real JS.
- Assigning to an undeclared variable is a compile-time `ReferenceError`,
  not an implicit global (a strict-mode rule the engine applies
  unconditionally).

## Control flow

`if`/`else`, `for`, `while`, `do...while`, `for...of`, `switch` — all
supported. `debugger;` is a statement that does nothing (there is no debugger to stop in). `for...in` is **not** (a targeted parse error points you at
`for...of`: `SyntaxError: for-in is not supported; use for-of`).

## Functions

- Regular functions, arrow functions, default parameters, rest parameters
  (`...args`, or a pattern: `...[first, second]`), spread in call arguments.
- Closures and upvalues work as expected; the interpreter never uses the C
  stack for JS calls, so recursion depth is bounded and checked, not a
  segfault risk: 2000 frames, past which a call throws `RangeError: Maximum
  call stack size exceeded` (V8 allows more; see
  [Deviations](/guide/deviations#functions)).
- `this` in a plain function is `undefined` (strict-mode semantics, not the
  global object).
- `arguments` is available in regular functions (arrow functions see the
  enclosing function's, as in standard JS). It is a **plain array** of the
  actual arguments, so `arguments.length`, `[...arguments]`,
  `for (const x of arguments)` and array methods all work directly. This is
  the one deliberate divergence: `Array.isArray(arguments)` is `true`. As in
  strict mode, it is not aliased to the parameters, and
  `arguments.callee`/`arguments.caller` do not exist.
- `new.target` is the function when it was called with `new`, else `undefined` (an arrow sees
  its enclosing function's); outside a function it is V8's `SyntaxError: new.target expression
  is not allowed here`.
- Duplicate parameter names are a `SyntaxError`, and so is a `let` or `const` of the body
  that takes a parameter's name. A name declared twice in one scope is a `SyntaxError` where
  the second is read, as in V8; a function declared at the top level of a function's body is a
  `var` there, so it may take a parameter's name or repeat another function's, the later one
  being what the name holds from the start. In a block or at a module's top level a function is
  lexical and may not be declared twice.

## Objects, arrays, and constructors

- Object and array literals, computed property names, shorthand properties,
  spread (`{...obj}`, `[...arr]`), destructuring (including defaults, nested patterns and a
  rest, `[a, ...more]` and `{ a, ...others }`) in both declarations and assignments.
- `new` works, with real prototype chains: `Ctor.prototype` is a genuine,
  script-visible object, an instance's `[[Prototype]]` is set to it at
  construction, and property lookup walks the chain — the same mechanism
  built-in instance methods (Array, Date, Map, Set, RegExp) use to reach
  their own prototype's methods.
- `Object.getPrototypeOf` / `Object.setPrototypeOf` are available, and `__proto__: v` in an
  object literal sets the new object's prototype, as in V8: `{ __proto__: base, n: 1 }` inherits
  from `base` and has one property. `v` is an object, a function or `null` (any other value is
  ignored), the key is a name or a string (`"__proto__": v`), and a literal may say it once
  (`SyntaxError: Duplicate __proto__ fields are not allowed in object literals`). A computed key
  (`["__proto__"]: v`), a shorthand and a method of that name are ordinary properties.
  `o.__proto__` reads the prototype and `o.__proto__ = p` sets it, through the accessor on
  `Object.prototype` ([Built-ins](/guide/builtins)).
- **Classes are not supported.** Use constructor functions and
  `Ctor.prototype` instead — see the example below. `super` goes with them: V8 also takes
  `super.x` in a method of an object literal, which here is
  `SyntaxError: 'super' is not supported`.

```js
function Point(x, y) {
  this.x = x;
  this.y = y;
}
Point.prototype.length = function () {
  return Math.sqrt(this.x * this.x + this.y * this.y);
};
const p = new Point(3, 4);
p.length(); // 5
```

## Numbers and names

Numeric literals take separators between digits (`1_000_000`, `0xFF_FF`, `1_0.5e1_0`), refused
where V8 refuses them (`1__0`, `1_`, `0_1`). A trailing `n` makes a BigInt (`10n`, `0xFFn`; not
`1.5n` or `1e3n`): see [Built-ins](/guide/builtins#bigint). Identifiers may be spelled with unicode escapes
(`\u0061`, `\u{1d4b6}`), as property names too (`o.\u0069f`); an escaped keyword where a name
is expected is V8's `SyntaxError: Keyword must not contain escaped characters`.

## Strings

Template literals, multi-line strings and tagged templates (`` tag`a${x}b` `` calls
`tag(strings, x)`: `strings` is frozen, the same object every time that site runs, with a frozen
`raw`; an escape that does not cook is `undefined` in it, as in V8) are supported. Strings are UTF-16 internally, matching JS
`.length`/indexing semantics exactly.

## Error handling

`try`/`catch`/`finally` and `throw` are fully supported, including
`finally` blocks that run on every exit path (return, break, continue,
rethrow).

`Error` and the standard subclasses `TypeError`, `RangeError`,
`ReferenceError`, and `SyntaxError` are real constructors, and every error
the engine itself raises is an instance of the matching one — so a single
`catch` handles script and engine errors the same way:

```js
try {
  null.x;
} catch (e) {
  e.name;     // "TypeError"
  e.message;  // "Cannot read properties of null (reading 'x')"
  String(e);  // "TypeError: Cannot read properties of null (reading 'x')"
}
throw new RangeError('out of bounds', { cause: previous });
```

The messages are worded as V8 words them, names and values included:
`o.f is not a function`, `o is not iterable`, `Cannot destructure property 'a'
of 'o' as it is undefined.`, `Cannot access 'K' before initialization`,
`Assignment to constant variable.` (thrown when the assignment runs, not when
the script compiles), and for a script that does not compile `Unexpected token
';'` or `Unexpected end of input`. A module that does not compile rejects with a
`SyntaxError` object. [Deviations](./deviations.md#errors) lists where they
still differ.

`instanceof` is V8's (without `Symbol.hasInstance`): `e instanceof TypeError`, `[] instanceof
Array`, an object made by `new F` or `Object.create(F.prototype)` is an instance of `F`; a bound
function stands for its target; a function is an instance of `Object`, a promise of `Promise` and
`Object`. The right side must be a function (`Right-hand side of 'instanceof' is not callable`).

## Async

`async`/`await`, including top-level await in a module. See
[Async & host calls](/guide/async) for how this connects to native/host
functions. An async function called from script runs in its caller's interpreter loop until
its first `await`, its return or its throw, so nested async calls count toward the same 2000
frames as synchronous ones (`async function f(n) { return n && f(n - 1) }` goes as deep as its
synchronous twin) and `RangeError: Maximum call stack size exceeded` rejects the call that does
not fit. One called by a native (an `Array.prototype.map` callback, a host call) still nests on
the C stack, within the 200 native re-entries.

## Modules

`import` / `export`, including named exports, `export default`,
`export * from`, `export { a as b } from`, and `export * as ns from`.
Cyclic and diamond import graphs are supported. An exported or imported name is
a word, any word (`export { a as if }`, `import { default as d } from 'm'`),
never a string: `export { a as "a b" }` is left out (see
[Explicit non-goals](#explicit-non-goals)).

The declaration rules are V8's. Every module's function declarations
(`export function`, `export default function` and the module's own) are
made, and the exported ones bound, before any module of the graph runs, so in
a cycle the module that runs first can already call a function another one
exports; an `export default function name() {}` also binds `name` in its
module. An exported `let`/`const` (and an `export
default` expression) is in the TDZ until its declaration runs: another module
of a cycle, or a hoisted function, that reads or writes it first gets
`ReferenceError: Cannot access 'x' before initialization`. A name in `export {
a, b as c }` must be declared in the module (else `SyntaxError: Export 'a' is
not defined in module`) and keeps that declaration's rules, so assigning a
listed `const` throws; one binding may be exported under several names; an
imported name exported again is a re-export. A namespace object (`import * as
ns`) is sealed and read-only, and lists its exports in name order. Every
re-export (`export { a as b } from`, `export * from`, `export * as ns from`,
an imported name exported again) is a live binding of the module that
declares it. Linking follows V8 also in the few places where V8 is not the
specification: see the [Deviations](/guide/deviations#modules) page.

Import attributes are V8's syntax (`import data from './d.json' with { type: 'json' }`, the same
on `export ... from` and in `import(spec, { with: { type: 'json' } })`; `assert` is gone, as in V8).
`type: 'json'` makes a JSON module, as V8 does: the loader is asked for the specifier as usual,
and the text it gives is parsed as `JSON.parse` would; the module's only export is `default`. A
JSON module and a JS module of the same specifier are two modules. Another `type`, or another
attribute on a static import, is a `TypeError` (Node's wording); `import()` drops attributes it
does not know, as V8 does. A named import a module does not provide is V8's `SyntaxError: The
requested module 'x' does not provide an export named 'y'`, before any module of the graph runs.

`import.meta` is one object per module with no prototype, as V8 makes it. V8 leaves its
properties to the host: here a module loaded through the module loader has `url`, its
specifier; a unit compiled on its own (no loader) has none.

## Regular expressions

Supported, ECMAScript-flavored, via a dedicated backtracking VM
([`baru-re`](https://github.com/mdy-docs/lamassu-js/tree/main/third_party/baru-re))
compiled into the engine. Catastrophic backtracking is bounded by an
engine-side step budget — a pathological pattern throws a catchable
`RangeError: regular expression step budget exhausted` instead of hanging.
The budget grows with the subject, so it also stops some matches V8 would
finish slowly: an unanchored `/[a-z]+\d/` over two thousand letters with no
digit is quadratic, and throws here.

A match's backtrack stack has V8's bound, 64 MB, and throws V8's
`RangeError: Maximum call stack size exceeded` past it. A greedy quantifier
over one character or one class (`[a-z]+`, `.*`, `\w{3,}`) needs one entry
however far it runs, so `/^[a-z]+$/` matches a subject of any length; a loop
over a group or a capture needs one a repetition and meets the bound some
hundreds of thousands of repetitions in, where V8 matches the ones whose body
has a fixed length (`/^(?:[a-z][a-z])+$/`) without a stack.

## Explicit non-goals

These are permanent scoping decisions, not a "not yet implemented" list:

- **`eval` and the `Function` constructor.** Both would let guest code
  synthesize and run new source at runtime, which is exactly what a sandbox
  for untrusted scripts needs to prevent.
- **Sloppy (non-strict) mode.** Every unit of source is a module; there is
  no script goal to make sloppy. One compilation goal means the parser and
  compiler implement strict semantics unconditionally, with no mode flag to
  thread through: no `with`, no `this` coerced to the global object (`this`
  in a plain function is `undefined`), assignment to an undeclared name is a
  `ReferenceError` rather than a new global, no `arguments.callee` or
  `caller`, no legacy octal literals, and duplicate parameter names are
  rejected.
- **`var`.** It is the only declaration whose scope isn't shaped like the
  block structure of the code: it hoists to function scope from any depth,
  which needs a whole-function declaration pass, the spec's separate
  variable and lexical environments, and the rules for how `var` and `let`
  interact (collision errors, silent redeclaration, a `for` head that closes
  over one binding instead of one per iteration). With only `let` and
  `const` there is one rule: a binding belongs to its enclosing block, and
  scope slots are allocated and released block by block. What `let` costs
  already (the temporal dead zone, a fresh binding per loop iteration) is
  paid either way, so leaving `var` out is pure subtraction; the only
  hoisting left is a block's function declarations, a small scan per block.
- **`for...in` and `with`.** (Labeled statements are supported: `break` and `continue` to a
  label, on loops, blocks and other statements.)
- **String literals as module export names** (`export { a as "a b" }`, `import { "a b" as a }
  from 'm'`, ES2022): a name a module exports is always an identifier name.
- **Advanced built-ins**: `Reflect`, `Proxy`, `Symbol`, generators, typed
  arrays, `Intl`.
- **The parts of the language above.** Everything the subset does have is
  meant to behave as V8 does, down to error messages and positions; where it
  doesn't, [Deviations from real JS](/guide/deviations) says so.
- **Native code generation.** Bytecode interpretation is the execution
  model; it's also the only practical option running inside WebAssembly (no
  runtime codegen in linear memory).
