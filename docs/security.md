# Running untrusted code

This is the threat model lamassu is built against, what the engine enforces on
its own, and — the part that actually decides whether an embedding is safe —
what the host still has to do.

Read the last section before shipping. Several of the guarantees below are
conditional on host configuration that is **not** the default.

## Threat model

Two distinct inputs can be hostile, and they are not equally well defended:

**Untrusted source.** The guest supplies JavaScript, the host compiles it with
`js_compile_module` and runs it. The guest controls the program but not the
bytecode: everything it runs came out of this compiler.

**Untrusted bytecode.** The guest (or a tampered cache, or a compromised build
step) supplies a `.jsbc` buffer directly to `js_bytecode_load` or a module
loader. This is the stronger attacker: it is not limited to programs the
compiler can emit, so every invariant the interpreter relies on has to be
*proven by the loader* rather than assumed from the compiler's output.

The frontend/runtime split exists to let a process opt out of the first case
entirely. A binary that links only `liblamassu_runtime.a` cannot turn text into
code, because the code that would do it is not in the binary — see
`include/lamassu_compile.h`. That is enforced by the link, and
`make check-runtime-only` proves it.

Out of scope: the host's own natives. Anything reachable through
`js_register_native` is as trustworthy as the host made it, and nothing here
constrains it.

## What the engine enforces

**Memory safety against hostile bytecode.** The loader verifies structure
before anything executes: opcode validity, operand ranges, constant *kinds*
(not just indices — a Number constant cannot be handed to an opcode expecting a
string or a function), instruction-boundary alignment of every jump target, and
a worklist fixpoint over all control-flow edges that proves the operand-stack
depth and the try-handler-stack depth at every reachable instruction.
`max_stack` is recomputed from that fixpoint; the value stored in the file is
never trusted.

Two runtime machines the bytecode can drive are checked rather than assumed:

- `TRY_POP` must have a matching `TRY_PUSH` on every path. Without that proof an
  unmatched pop underflows an unsigned counter, and the unwinder reads a
  handler record from far out of bounds and jumps to the address it finds
  there.
- `RET_SUB` pops its return address off the operand stack at runtime, so it is
  the one control transfer the verifier cannot follow statically. It is
  restricted to real `GOSUB` resume points, *at one of the operand depths the
  verifier proved for that offset* — landing anywhere else would run code the
  fixpoint never visited, and leave stale values below the new stack top that
  the collector has stopped tracing.

**Recursion bounds.** Parser nesting is capped (`JS_PARSE_MAX_DEPTH`), and so is
the compiler's own expression recursion (`JS_COMPILE_MAX_EXPR_DEPTH`) — the two
are separate because left-associative chains like `a+b+c+…` are parsed
iteratively but produce a deep left-leaning tree that the compiler walks
recursively. Call frames are capped at `JS_MAX_FRAMES` (2000); native re-entry
into the interpreter is capped separately at `JS_MAX_REENTRY` (200), since each
re-entry spawns a fresh fiber the per-fiber frame limit cannot see. Both are
always on and fixed at build time, and both throw a `RangeError` the guest can
catch. A module graph is not
walked on the C stack at all: linking and evaluation keep their path in the
heap, so a graph of any shape costs memory (which `heap_limit` bounds), never
stack. The walks along imports stop at `JS_MAX_MODULE_DEPTH` modules with a
`RangeError`, as V8's do when its stack runs out; a chain of re-exports is
followed at any length.

**Execution budget.** `js_context_set_fuel` charges one unit per dispatched
bytecode instruction. The budget is shared, not per-fiber and not per-job:
nested calls inherit the remainder, and so does every microtask the queue runs,
so re-queueing cannot mint a fresh budget. Exhaustion throws a `RangeError` that
re-arms itself, so a `try`/`catch` around the loop cannot swallow it and keep
running — each subsequent instruction throws again until the fiber unwinds.

**Heap bound.** `heap_limit` is enforced in `js_realloc_raw`, so it covers bulk
allocations (property maps, array element buffers, fiber stacks, the job queue)
and not merely GC cell headers — and it is a cap, not a target: the check runs
before the allocation, so the total never exceeds it. What it caps is the
memory held from the host's `JsReallocFn` (`js_vm_held_bytes`): blocks of up to
256 bytes come out of pages the engine takes from the host a few at a time, and
those pages count whole, their unused room included. The collector's mark stack
is charged too, sized from the cell count before marking begins rather than
grown in the middle of it, where a refusal could not have been reported.

A block that grows is refused at the limit without a collection wherever its
caller holds values the collector cannot see, which is most places. Collections
start at safe points: where cells are made (the rooting contract's, the ones
`gc_stress` exercises), and where a block is asked for with everything rooted
and says so (`js_realloc_safe` and the `_safe` variants of the array and table
calls, `js_gc.c`). At one of those a refusal is followed by a collection and a
second try, as it is for a cell. They are the places a script reaches as the
first request of an operation: a string builder's buffer, an array's elements,
an object's properties, a Map's, Set's or WeakMap's tables, the memory of a
regular expression match, the stack and frames of a call, a BigInt's digits,
an error's frames and text, a promise's reactions. So a script is told it is
out of memory when its heap is full of what it still holds, and not when it is
full of what it has dropped: one that catches the error and lets go finds the
room at its next line (`test_safe_points.c`).

What it is told is always an `Error`, `Error: out of memory` with
`JS_CAUSE_OOM`, though the moment it must be made is the one moment nothing can
be. Each context keeps one made ahead (`js_error.c`, "the error kept for a full
heap") and hands it out where an error cannot be built, which allocates
nothing. When nothing holds it any more the collector makes it the one kept
again where it stands, as first made, whatever the script did to it; while a
script holds it, a new one is made after a collection with room to spare. Its
limits (`test_oom.c`):

- With the heap still full and the script still holding the last one, the next
  failure throws that same object again, its stack taken anew.
- It has room for ten frames, `Error.stackTraceLimit`'s default: a script that
  asked for more gets ten on this error.
- An error holds what its frames name until its stack is read, as V8's does: a
  receiver (the array a refused `push` was to) and the closures on the stack.
  A script that holds the error holds those, and with them what filled its
  heap.

Under a limit the collector also paces itself by the room left: the next
collection comes when half of what was free after the last one has been used,
however little that is, and a refusal anywhere asks for a collection at the
next safe point whatever the pacing says. Two things remain:

- A request deeper in an operation that is not a safe point (a sort writing
  its result back, the properties `JSON.parse` sets, the values `Promise.all`
  gathers, a module's link pass) can be refused while garbage is uncollected,
  when what the operation asked for before it happened to fit. The script sees
  `Error: out of memory`, and finds the room there if it tries again.
- Room freed in small blocks reaches a larger block only up to a chunk's
  size. Blocks of up to 256 bytes come from 2 KB pages, taken from the host in
  chunks of 4 to 32, and a chunk goes back only when every page in it is
  empty. Pages are taken from chunks already in use before empty ones, so
  that empty chunks stay empty and go back; and a block of a few pages (up to
  64 KB) is served from empty pages next to each other in a chunk the
  survivors still pin, when it fits them well or when the host's memory would
  be refused. What is left: a heap that was filled with small objects and has
  dropped most of them, with survivors in every chunk, can refuse a request
  larger than a chunk (a string or an array's elements over 64 KB) with most
  of the limit unused. Collecting again does not help: nothing moves.

The cost of the pacing is that a script working in the last of its heap
collects every few allocations. That is its own to pay: each collection
charges what it marked to the running budget (see *Bound wall-clock*). A host
that sets a heap limit and no fuel has no such stop, and such a script runs
slowly where it used to be refused early.
Individual operations have their own ceilings:
`JS_MAX_STRING_UNITS` for anything that builds a string (enforced in
`js_string_cell_new` and `js_concat_cells`, so no string cell can exceed it, and
in each builder's buffer, so none allocates past it before failing),
`JS_MAX_ARRAY_LENGTH` for the longest array (2**27 elements, V8's for an array
without holes: arrays have no holes here, so every slot up to the length is
made, charged to the heap limit and the budget).

**Regex.** The matcher is a backtracking engine, so it is protected by an
explicit step budget proportional to subject length rather than by construction.
Catastrophic patterns like `/(a+)+$/` raise a catchable `RangeError` instead of
hanging. Bounded quantifiers compile to counter loops, so `/a{1000000}/` is a
few instructions, and pattern nesting depth and program size are capped. A
compiled pattern, and what it keeps between matches, is the VM's memory, so the
patterns a script holds are bounded by `heap_limit` as its objects are, and by
nothing else. The backtrack stack is that memory too, and has a bound of its
own, 64 MB, which is V8's for its stack: a match that needs more throws
`RangeError: Maximum call stack size exceeded`, as V8's does. A greedy
quantifier over one literal or one class (`[a-z]+`, `.*`, `\w{3,}`) saves one
entry however far it runs, so it goes as far as the subject does; a loop over a
group, a capture or a longer body saves an entry a repetition and meets the
bound some hundreds of thousands of repetitions in, sooner than V8 where V8
needs no stack for a body of fixed length (`/^(?:[a-z][a-z])+$/`).

## What the host must do

**Set both limits.** `fuel` and `heap_limit` both default to unlimited. An
embedding that leaves them at the default has no bound on anything. `heap_limit`
in particular is what stops a single deeply recursive call from demanding a
fiber stack of `JS_MAX_FRAMES × n_locals` slots.

The bundled embeddings expose them, and also default to off, so pointing one at
someone else's code means passing them:

| embedding | how |
| --- | --- |
| CLI (`build/lamassu`, and the wasip2 build) | `--fuel N`, `--heap-limit N` (`K`/`M`/`G` suffixes accepted) |
| npm package (`@mdy-docs/lamassu-js`) | `createLamassu({ fuel, heapLimit })`, or `setLimits()` later |
| C API | `js_context_set_fuel`, `JsVmConfig.heap_limit` (and `js_vm_set_heap_limit` to change it later) |

**Re-arm the fuel budget per turn.** `js_context_set_fuel` arms one turn — a
top-level run plus the microtask drain it feeds. A server that sets it once at
startup gives the whole process one budget, not one per request.

**Bound wall-clock.** Fuel counts instructions, and what a builtin does inside one is
counted with it, at about the time it takes (an instruction is about 2.5 ns): the work
debt in `lamassu_internal.h` (`js_work`, settled into the running fiber's fuel) takes every
allocation, a new string's hashing, the loops that compare, scan or move without
allocating, each native entered (`JS_WORK_NATIVE`: the call's record and the reading of its
arguments, about 10 ns that the instruction calling it does not pay), each function of the script's that a native or the host calls (`JS_WORK_ENTER`,
22 units: the fiber set up and the loop entered for it, so a callback run per element costs
what it takes), a key hashed for a `WeakMap` or `WeakSet`, a number read from text or
written as it exactly, where the work is the size of the number and not the length of anything
(`JS_WORK_DECIMAL` and `JS_WORK_LIMB` for each word of the decimal each pass of its scaling
goes over, `JS_WORK_PRINTF` for the C library's digits, `JS_WORK_SHORTEST` for the search
among them: `1e308` is five units of text and 13 µs to read, and a double that size some five
such readings to print), each slot a hash table's lookup or
insertion passes beyond its key's own (`JS_WORK_PROBE`: next to nothing for keys that spread, the
whole of the walk for keys chosen to share a hash), and each collection, which charges
when it is done what it found live (`JS_WORK_MARK` a cell, `JS_WORK_TRACE` one with parts,
`JS_WORK_SLOT` a slot it went along); `js_native_charge_n` charges, a batch at a time with the interrupt read between,
the work a single call cannot bound by its data: string search (Two-Way, linear in the haystack, a 64M-unit one is still many steps),
`sort`'s comparisons, regexp steps (the step budget is no more than the fuel left buys, and
the engine polls the interrupt), BigInt multiplication, division, `**`, parsing and printing,
and `normalize`. A literal's BigInt parse falls on the budget armed when the source compiles,
and stopping it is a compile error (`SyntaxError: execution budget exhausted`). A budget
spent in the middle of a native (`JsContext.work_spent`, set by `js_work_settle`) makes the
allocator refuse the run's guest allocations, as `heap_limit` does, so a native that allocates
as it goes stops at its next allocation, and a block the budget left cannot pay for is refused
before it is made. The loops that do not allocate count a piece at a time (4096 steps:
`js_work_step`) and stop when a piece spends the budget: a scan, a comparison, a number read
from a string, a walk up a prototype chain. What would leave a value half changed is counted
before it is done and not done when the budget cannot pay (`js_work_ahead`): an array's
elements moved by `shift`, `splice`, `reverse` or `copyWithin`, a Map's deleted entries
squeezed out, its iterators moved by `clear`. The fiber's throw (`on_error`, and the error
return after it) turns whatever the native reported into the budget's error, and the refusal
ends there, at the end of the run, or when the budget is re-armed. What a call can still do
past the budget is one piece, some tens of microseconds, and a collection that falls due:
a collection is not interrupted, so what it marks is charged after it, and a budget it spends
refuses the allocation that follows. An allocation pays for the allocator and the sweep
(`JS_WORK_ALLOC`), no longer for a share of the marking, which a heap held near its limit did
again and again for a twentieth of its time. So the fuel a script is charged depends on when
its collections fall and what is live then: on `heap_limit`, the first threshold, the memory
host objects report and the collections the host asks for, as well as on the script; and, by
the slots its lookups pass, on where its keys and the names it uses stand in the tables, which
`rng_seed` moves for strings. It is the same from run to run of one script in a VM set up the
same way.
`test/test_work.c` holds every builtin to both halves of this: its fuel grows with its time
at ten times the size, and a budget too small for the call stops it; and the conversions
between numbers and text to a third, that a unit of their fuel buys no more than four times
what a unit of a loop's instructions does. Arm a timer and call `js_vm_interrupt`, which
is safe from another thread or a signal handler and stops the run at the next
dispatch. Keep an outer kill as well if the deadline is hard rather than
best-effort: the interrupt is read between instructions, so a builtin already
running finishes its current step first. Under wasm that outer bound is the
runtime's epoch interruption (see the LIMITS note in `src/reactor.c`).

**Use a fresh context per tenant.** `Array.prototype`, `Object.prototype` and
the other object-kind prototypes are real, script-reachable, mutable objects, as
they are in any JS engine, so a context reused across mutually distrusting
guests carries one guest's prototype mutations into the next. Create a context
per untrusted execution; for the wasm reactor, prefer a fresh instance
(`src/reactor.c` explains why that is cheap enough to be the default).

`Object.freeze` is now enforced, so hardening the prototypes of a context you
do intend to reuse is a real defence rather than a no-op that reads like one.
Prefer a fresh context anyway: freezing covers the prototypes you remember to
freeze, while a new context covers everything.

**Prefer precompiled bytecode for fleet processes.** Link the runtime alone and
"this process cannot compile attacker-supplied source" stops being a policy
someone has to remember and becomes a property of the binary.

## Known gaps

None of the gaps this document originally listed remain open inside the engine.
The obligations in the previous section are still obligations — they are host
configuration, not engine defects — and two limits remain approximate by
construction rather than by omission:

- **Interrupt latency is bounded by the dispatch loop, not by wall-clock.** A
  builtin already running finishes its current step before the stop is seen.
  Every such step is individually bounded, so this is a latency question, not
  an unbounded one, but a hard deadline still wants an outer kill.
- **`heap_limit` bounds what the engine holds from its allocator, not process
  RSS.** The count is of the bytes asked of the `JsReallocFn`, so that
  allocator's own metadata and rounding are invisible to it, and a growing
  `realloc` of a large block may briefly hold the old block and the new one at
  once. A host that needs a true RSS ceiling should enforce it in the
  `JsReallocFn` it supplies, which is the only place with the real numbers.
  A host whose natives hold large buffers of their own (geometry, images) can
  give them and the VM one budget: count its own bytes and lower the VM's share
  with `js_vm_set_heap_limit` as they grow.

Closed recently, listed because embeddings written against the old behaviour may
still be compensating for them:

- Regex memory is allocated through the VM, so it is counted in
  `js_vm_allocated_bytes` and capped by `heap_limit`. It used to come from libc
  directly and was invisible to both.
- `js_vm_interrupt` gives a host an asynchronous stop; there was previously no
  way to halt a running script from outside the engine.
- `js_gc_protect` can no longer fail, so the ~141 call sites that never checked
  its result are correct by construction rather than by luck.
- Out-of-memory always carries a reason, and a settled promise always notifies
  its reactions. Both used to degrade silently under memory pressure — the first
  to a bare `undefined` rejection, the second to an `await` that stayed pending
  forever.
- `Object.freeze` and `Object.seal` are enforced, on every path that can write:
  property assignment, array indexed writes, `length`, `delete`, the in-place
  array mutators that bypass the property path, and the host's `js_object_set`.
- Nothing pushes the accounted total past `heap_limit` any more, including the
  collector's own mark stack. That stack is now sized before marking rather than
  grown during it, so the one allocation the limit could not cover is gone; it
  used to overshoot by up to 20% of the cap on a heap of small cells.
- A buffer allocated at the heap limit no longer runs a collection. It used to,
  which made every growing block a safe point that existed only at the limit,
  where `gc_stress` never looked: `new Array(n).fill(0)` in a heap filled to
  its cap freed the array while its elements were being allocated, and a string
  being interned went the same way when the atom table grew. A guest could pick
  the moment by filling the heap. Collections now start only where cells are
  made; a block refused at the limit asks for one there (`JsVm.gc_wanted`).
- A block refused at the heap limit is tried again after a collection wherever
  everything is rooted. With the change above the limit refused a builtin's
  first buffer while garbage stood, so a script that caught an out-of-memory
  error and dropped everything got a second one from its next line: 100 of the
  187 operations of `test_safe_points.c` did, after a heap full of strings.
  Unlike the collection every growing block used to run, these safe points are
  named (`js_realloc_safe`, the `_safe` array and table calls), each one was
  audited for what its callers hold, and `gc_stress` collects at every one of
  them, where it never looked before.
- A job's queue node goes back to the heap when the job has run. It was kept
  until the queue drained, which a module awaiting in a loop never lets it: 110
  bytes an await, so `for (;;) await null` ran out of memory under any limit.
- The collector's marking is charged to the budget by the collection that does
  it. It used to be averaged into every allocation's charge, which was right
  for a heap that grows and wrong by twenty times for one held at seven
  eighths of its limit, where the collector goes over the same live cells for
  every thirty-second of the limit allocated: a script could keep its heap
  there and buy collector time for almost nothing.
- A weak map's values are found in one pass of the trace. The collector used
  to go over every weak entry again each time a pass found a new key live, so
  a chain of n entries each holding the next one's key cost n passes: 40,000
  links were 20 seconds in one collection, uncharged and uninterruptible, and
  are 80 ms.
- A Map's or Set's hash of a number or an object is mixed before it picks a
  slot (its halves folded and one multiply, the slot taken from the product's
  top bits), so keys that fell into one chain as they came (multiples of the
  table size, objects allocated in a row, and where the same product's low end
  was taken the integers themselves at some table sizes) no longer do: n keys
  of any of those kinds stand under one slot from home on average, and three at
  the worst size found (20,000 integers), where they stood 36.
- Reading and printing a number is charged for the arithmetic it does. A
  number is read exactly (musl's decimal scan) wherever its digits or its
  exponent are more than one rounding can carry, and printed as the shortest
  digits that read back, found by reading candidates; both scale a
  multi-word decimal a pass for every few bits of the exponent, so the cost is
  in the number's size, and none of it was counted. `String(1e308)` was 70 µs
  on the fuel of a call, `parseFloat("1e308")` 13, `String(0.1 + i)` 0.7: on
  thirty million units, 78 ms of instructions, a loop of the first ran 44
  seconds. Each is counted where it is done (`js_k_decimal`, `sci_digits`,
  `js_number_exact`), so every caller pays: literals, `Number`, `parseFloat`,
  `JSON.parse`, `String`, `join`, `JSON.stringify`, a number used as a property
  name, `toFixed`, `toPrecision`, `toExponential`. The same loops stop in 60 to
  120 ms, and an ordinary fraction costs some 290 units to print where it cost
  40 (`test_work`'s `rates`).
- The slots a hash table's probe passes are charged (`js_work_probes`), in a
  Map or Set, an object's properties and the table of interned strings. Keys
  *chosen* to share a hash still do: the number mix runs backwards as easily
  as forwards, and a string's hash is FNV-1a over its units, the same in every
  VM unless the host sets `rng_seed`. Each such key is found behind every one
  before it, n of them in n squared over two slots that nothing paid for:
  40,000 numbers put in a Map and looked up were 2.6 seconds where 40,000
  ordinary ones are 12 ms, on the same fuel. They take as long now, and pay
  for it, so the budget stops them (`test_work`'s `squares`).
- `heap_limit` caps the bytes held from the allocator (`js_vm_held_bytes`), not
  the bytes requested (`js_vm_allocated_bytes`): small blocks are pooled, and
  the pool's pages count whole. A VM and its first context hold about 217 KB
  for the 149 KB they request (64-bit), so a limit set close to that floor
  needs raising.
- An async function resumed after an `await` runs on what the turn's budget has
  left. It used to resume with the fuel it had when it parked, and to hand that
  back to the turn when it stopped again, so whatever other jobs had spent in
  between was forgotten: beside a function that awaits in a loop, a job that
  re-queued itself ran without end under any budget. And a function parked in
  one turn was stopped in the next by the first turn's remainder, or ran
  unbounded under a budget set after it parked.
- A run is charged for its own work and no other. The count of what natives do
  (`js_work`) is kept per thread and settled into the running fiber's fuel
  every 64 KB of it; what was counted outside a run was meant to be dropped,
  and was only when it reached 64 KB by itself. So whatever the host had
  allocated since (compiling the script, building its own objects, the previous
  run's last bytes) was charged to the next script to run, up to 8,191 units,
  and a script's cost under a budget depended on what the thread had done
  before it. Another context's count went the same way when its native called
  into this one. The count now starts at nothing when a run starts, and a
  context that calls into another gets its own back afterwards.

## Testing

`make test` runs the suite under ASan and UBSan. Two parts of it exist
specifically for this threat model:

- `test_bytecode.c` sweeps every single-byte substitution (every offset, all 256
  values) through the loader and, for anything the loader accepts, through the
  interpreter. The invariant is not that mutants are rejected — most are
  harmless — but that whatever is accepted cannot crash. Three separate
  memory-safety bugs were reachable by a one-byte edit, which is why the sweep
  is exhaustive rather than sampled.
- `test_exec.c` exercises known use-after-free shapes under `gc_stress`, which
  collects at every safe point and so turns a missing root into a deterministic
  failure instead of a rare one.
- `test_pool.c` runs scripts that fill the heap at several hundred different
  limits, so that the limit falls on each kind of request in turn (a cell, a
  buffer, a page for small blocks, the cut of an error's frames): the host never
  hands out more than the limit, nothing is left behind, and under ASan nothing
  is used after the collector freed it.
- `test_safe_points.c` fills a heap to its limit, drops what filled it, and
  runs one operation, for each of 187 operations and two ways of filling
  (objects, and strings of every small size, so that the operation's first
  request for a buffer is the one refused): none may answer "out of memory".
  The same operations then run under `gc_stress`, which collects at each of the
  safe points that make the answer possible.

When adding an opcode, add its row to the verifier's op-info table *and* check
whether it touches runtime state the verifier models. Operand-stack depth and
try-depth are modelled; anything else new is not, and the interpreter must not
be left trusting it.
