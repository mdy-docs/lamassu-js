/*
 * Bytecode: stack machine, u8 opcodes, little-endian u16/u32 immediates,
 * absolute u32 jump targets. Compiled functions and fibers are GC cells
 * (layouts in lamassu_internal.h) so everything the interpreter touches is
 * always reachable — the fiber's stack roots all intermediate values, which
 * is what makes GC at any allocation site safe.
 */
#ifndef JS_BYTECODE_H
#define JS_BYTECODE_H

#include "lamassu_internal.h"

typedef enum JsOp {
    JS_OP_NOP = 0,
    JS_OP_CONST,           /* u16 const idx        -> push */
    JS_OP_UNDEFINED, JS_OP_NULL, JS_OP_TRUE, JS_OP_FALSE,
    JS_OP_POP,
    JS_OP_DUP,             /* a -> a a */
    JS_OP_DUP2,            /* a b -> a b a b */
    JS_OP_SWAP,            /* a b -> b a */
    JS_OP_ROT3,            /* a b c -> b c a */
    JS_OP_GET_LOCAL,       /* u16; TDZ-checked */
    JS_OP_SET_LOCAL,       /* u16; peeks (value stays) */
    JS_OP_TDZ,             /* u16; slot <- TDZ sentinel */
    JS_OP_GET_GLOBAL,      /* u16 const idx (atom); ReferenceError if absent */
    JS_OP_GET_GLOBAL_SOFT, /* u16; undefined if absent (typeof) */
    JS_OP_SET_GLOBAL,      /* u16; peeks; ReferenceError if undeclared */
    /* REPL persistent lexical scope (falls back to globals for builtins) */
    JS_OP_GET_LEXICAL,     /* u16; scope then global; ReferenceError if neither */
    JS_OP_GET_LEXICAL_SOFT,/* u16; undefined if neither (typeof) */
    JS_OP_SET_LEXICAL,     /* u16; peeks; const-checked; ReferenceError if neither */
    JS_OP_DEFINE_LEXICAL,  /* u16 name, u8 is_const; peeks; declares in scope */
    JS_OP_ADD, JS_OP_SUB, JS_OP_MUL, JS_OP_DIV, JS_OP_MOD, JS_OP_POW,
    JS_OP_NEG, JS_OP_POS, JS_OP_NOT, JS_OP_BITNOT,
    JS_OP_BITAND, JS_OP_BITOR, JS_OP_BITXOR,
    JS_OP_SHL, JS_OP_SHR, JS_OP_USHR,
    JS_OP_EQ, JS_OP_NEQ, JS_OP_STRICT_EQ, JS_OP_STRICT_NEQ,
    JS_OP_LT, JS_OP_GT, JS_OP_LE, JS_OP_GE, JS_OP_IN,
    JS_OP_TYPEOF, JS_OP_TO_STRING,
    JS_OP_JUMP,            /* u32 */
    JS_OP_JUMP_IF_FALSE,   /* u32; pops */
    JS_OP_JUMP_IF_TRUE,    /* u32; pops */
    JS_OP_JF_PEEK,         /* u32; jump if falsy, keep (&&) */
    JS_OP_JT_PEEK,         /* u32; jump if truthy, keep (||) */
    JS_OP_JNN_PEEK,        /* u32; jump if not nullish, keep (??) */
    JS_OP_OPT_CHAIN,       /* u32; if nullish: pop, push undefined, jump */
    JS_OP_CASE,            /* u32; pop t; if t === peek: pop, jump */
    JS_OP_NEW_OBJECT,
    JS_OP_NEW_ARRAY,       /* u16 count; pops count elements */
    JS_OP_ARRAY_APPEND,    /* arr v -> arr */
    JS_OP_ARRAY_SPREAD,    /* arr iterable -> arr */
    JS_OP_ARGS_SPREAD,     /* arr iterable -> arr (a call's ...args: V8's spread-call errors) */
    JS_OP_OBJ_SPREAD,      /* obj src -> obj */
    JS_OP_DEFINE_PROP,     /* obj k v -> obj */
    JS_OP_GET_PROP,        /* obj k -> v */
    JS_OP_SET_PROP,        /* obj k v -> v */
    JS_OP_GET_PROP_ATOM,   /* u16; obj -> v */
    JS_OP_SET_PROP_ATOM,   /* u16; obj v -> v */
    JS_OP_DELETE_PROP,     /* obj k -> bool */
    JS_OP_ITER_NEW,        /* iterable -> it 0 (a Map or Set becomes an iterator over it) */
    JS_OP_ITER_NEXT,       /* u32 done target; it i -> it i' v | (pops both, jumps) */
    JS_OP_ITER_STEP,       /* it i -> it i' v (undefined once done; destructuring) */
    JS_OP_ITER_REST,       /* it i -> it i' restArray (what is left; destructuring's ...rest) */
    JS_OP_THROW,
    JS_OP_RETURN,          /* pops; closes frame upvalues; pops frame */
    /* phase 4 */
    JS_OP_CLOSURE,         /* u16 proto const idx, u8 flags(1=bind this) -> closure */
    JS_OP_GET_UPVAL,       /* u16; TDZ-checked */
    JS_OP_SET_UPVAL,       /* u16; peeks */
    JS_OP_CLOSE_UPVALS,    /* u16 slot floor (frame-relative) */
    JS_OP_GET_THIS,
    JS_OP_GET_CALLEE,
    JS_OP_CALL,            /* u8 argc; callee this args... -> result */
    JS_OP_CALL_VARARGS,    /* callee this argsArray -> result */
    JS_OP_NEW,             /* u8 argc; callee this(ignored) args... -> result */
    JS_OP_NEW_VARARGS,     /* callee this(ignored) argsArray -> result */
    JS_OP_OPT_CALL_CHECK,  /* u32; if callee (under this) nullish: pop2, push undefined, jump
                            * (to its chain's end, as OPT_CHAIN does) */
    JS_OP_TRY_PUSH,        /* u32 handler ip */
    JS_OP_TRY_POP,
    JS_OP_GOSUB,           /* u32; pushes return ip, jumps */
    JS_OP_RET_SUB,         /* pops return ip, jumps */
    /* phase 6 */
    JS_OP_AWAIT,           /* peeks operand; suspends fiber until it settles */
    /* phase 7: module bindings (via the running frame's fn->module) */
    JS_OP_GET_EXPORT,      /* u16 name-atom const idx -> push module.exports[name]; TDZ-checked */
    JS_OP_SET_EXPORT,      /* u16 name; peeks; module.exports[name] = value; TDZ-checked */
    JS_OP_GET_IMPORT,      /* u16 import idx -> push source.exports[importedName]; TDZ-checked */
    JS_OP_IMPORT_NS,       /* u16 import idx -> push source's namespace object */
    /* phase 10: regex (LAMASSU_HAS_REGEX builds; literals are rejected at
     * compile time elsewhere, so the opcode never reaches other builds) */
    JS_OP_NEW_REGEXP,      /* u16 source const, u16 flags const -> push regexp */
    /* phase 11: dynamic import() — legal in modules AND plain scripts
     * (fn->module NULL = empty referrer), so NOT a module-gated opcode */
    JS_OP_DYNAMIC_IMPORT,  /* pops specifier, pushes the load's promise */
    /* an assignment to a const or an import: throws "TypeError: Assignment to constant
     * variable." when it runs, as V8 does (the value stays, for the validator's sake) */
    JS_OP_THROW_CONST_ASSIGN,
    /* an assignment that may reach a let/const before its declaration has run (written before
     * it in the source, from a closure made before it, or in a switch body): throws
     * "ReferenceError: Cannot access 'x' before initialization" if the slot is still in the
     * TDZ, else stores like SET_LOCAL / SET_UPVAL */
    JS_OP_SET_LOCAL_CHECKED, /* u16 slot; peeks */
    JS_OP_SET_UPVAL_CHECKED, /* u16 upvalue; peeks */
    /* the declaration's own write of an exported binding (SET_EXPORT is an assignment, which
     * throws while the export is still in the TDZ) */
    JS_OP_INIT_EXPORT,       /* u16 name; peeks; module.exports[name] = value */
    /* a module body's end of instantiation: its functions exist and its exported ones are in
     * the exports object, and nothing else has run. The loader runs every body in a graph up to
     * here before any body goes on (a fiber started with stop_at_ready parks here); elsewhere it
     * does nothing */
    JS_OP_MODULE_READY,
    /* stack [key, fn]: an anonymous function defined under a computed (or number) key takes the
     * key, as a string, as its name; peeks both */
    JS_OP_SET_FUNCTION_NAME,
    /* stack [v, C] -> [v instanceof C] */
    JS_OP_INSTANCEOF,
    /* IteratorClose (js_iter_close) of an iterator ITER_NEW opened, unless it is done (the index
     * says so): destructuring that stopped early, for-of left by break or continue (ITER_CLOSE)
     * or by return (ITER_CLOSE_KEEP, under the value returned), and a throw out of either
     * (ITER_CLOSE_THROW, which ignores whatever return() does) */
    JS_OP_ITER_CLOSE,        /* it i -> */
    JS_OP_ITER_CLOSE_THROW,  /* it i exc -> exc */
    JS_OP_ITER_CLOSE_KEEP,   /* it i v -> v */
    /* ++ and -- (u8: 0 increment, 1 decrement): ToNumeric of the value, then one added or taken
     * away in its own type (1 or 1n). UPDATE: v -> v'. UPDATE_POST: v -> old new (old the
     * ToNumeric of v, a postfix expression's value). */
    JS_OP_UPDATE,
    JS_OP_UPDATE_POST,
    /* An object literal's `__proto__: v`: obj v -> obj, the object's prototype v when v is an
     * object, a function or null, and as it was for any other value */
    JS_OP_SET_PROTO,
    /* Fused pairs the compiler emits for the most common statements, one dispatch instead of
     * two or four (the same effects, errors and positions as the instructions they replace):
     * SET_LOCAL_POP is SET_LOCAL then POP (u16 slot; v ->), an assignment or initialiser whose
     * value is unused. INC_LOCAL and DEC_LOCAL are `i++;` and `i--;` on a local whose value is
     * unused (u16 slot; no stack effect), GET_LOCAL, UPDATE, SET_LOCAL, POP: TDZ-checked, then
     * ToNumeric of the value and one added or taken away in its own type. */
    JS_OP_SET_LOCAL_POP,
    JS_OP_INC_LOCAL,
    JS_OP_DEC_LOCAL,
} JsOp;

#define JS_OP__COUNT (JS_OP_DEC_LOCAL + 1)

/*
 * Per-opcode metadata, the single source of truth the bytecode verifier
 * (js_bytecode_read.c) uses to walk and validate code. It MUST stay in lockstep
 * with the interpreter's operand reads and sp arithmetic (js_interp.c) and
 * the compiler's emitted stack deltas (js_compiler.c) — a test
 * (test_bytecode.c) recomputes every function's max stack from this table and
 * checks it against the compiler's, which fails loudly if the table drifts.
 *
 * form   — operand layout (drives decode + index-kind checks)
 * cf     — control-flow shape (fallthrough / jump / branch / return / …)
 * delta  — fall-through operand-stack delta (variable-count ops: see notes)
 * min_in — operand-stack slots read before any push (underflow bound)
 *
 * Variable ops handled specially in the verifier, not by this table's delta:
 *   JS_OP_CALL       delta = -(1+argc),  min_in = argc+2   (argc = u8 operand)
 *   JS_OP_NEW        same shape as JS_OP_CALL (argc = u8 operand)
 *   JS_OP_NEW_ARRAY  delta = 1-count,    min_in = count     (count = u16)
 * Asymmetric branches (taken-edge delta differs from fall-through):
 *   OPT_CALL_CHECK taken -1 · ITER_NEXT taken -2 · TRY_PUSH/GOSUB target +1.
 */
typedef enum JsOpForm {
    OPF_NONE = 0,   /* no operands */
    OPF_U8,         /* 1 byte: CALL argc */
    OPF_CONST,      /* u16 constant index, any kind */
    OPF_CONST_STR,  /* u16 constant index, must be a string */
    OPF_LOCAL,      /* u16 local slot (< n_locals; CLOSE_UPVALS allows == n_locals) */
    OPF_UPVAL,      /* u16 upvalue index (< n_upvals) */
    OPF_U16,        /* u16 raw count (NEW_ARRAY) */
    OPF_JUMP,       /* u32 code offset */
    OPF_CLOSURE,    /* u16 constant (function) + u8 flags */
    OPF_DEFLEX,     /* u16 constant (string) + u8 is_const */
    OPF_REGEXP,     /* u16 constant (string) + u16 constant (string) */
    OPF_IMPORT_IDX, /* u16 index into the module's imports[] (module bodies only) */
} JsOpForm;

typedef enum JsOpCf {
    CF_NEXT = 0, /* falls through only */
    CF_JUMP,     /* unconditional (target only) */
    CF_BRANCH,   /* fall-through + conditional target */
    CF_GOSUB,    /* fall-through + subroutine target (pushes return addr) */
    CF_RETSUB,   /* no static successor (returns to a pushed address) */
    CF_RETURN,   /* ends the frame */
    CF_THROW,    /* transfers to a handler */
} JsOpCf;

typedef struct JsOpInfo {
    uint8_t form;
    uint8_t cf;
    int8_t delta;
    uint8_t min_in;
    uint8_t operand_bytes;
    bool valid; /* false = not a real opcode (gap / unused) */
} JsOpInfo;

/* Defined in js_bytecode_read.c; NULL entry (valid=false) for any unknown byte. */
extern const JsOpInfo js_op_info[JS_OP__COUNT];

/* TDZ sentinel: internal special value, never exposed to scripts. */
#define JS_SPECIAL_TDZ (JS_TAG_SPECIAL | 4)
/* An accessor property's value in a property map: a marker naming its getter and its setter, two
 * of the engine's own accessor functions (JsAccessorId, lamassu_internal.h; 0 for none: a script
 * cannot write an accessor of its own). Object.prototype's `__proto__`, Map.prototype's `size`, a
 * regexp's `source`, an error's `stack` are such entries, as they are accessors in V8, and
 * Object.defineProperty copies them elsewhere. Internal too: a read that finds one runs the
 * getter with the receiver the read began at, an assignment that finds one runs the setter, and
 * every reader that hands a property's value to a script does one or the other first. It holds no
 * pointer, so the collector has nothing to follow. */
#define JS_ACCESSOR_BASE (JS_TAG_SPECIAL | 0x10000)
static inline bool js_is_accessor(JsValue v) { return v.bits - JS_ACCESSOR_BASE < 0x10000; }
static inline JsValue js_accessor(unsigned getter, unsigned setter) {
    JsValue v;
    v.bits = JS_ACCESSOR_BASE | (uint64_t)setter << 8 | getter;
    return v;
}
static inline unsigned js_accessor_getter(JsValue v) { return (unsigned)(v.bits & 0xFF); }
static inline unsigned js_accessor_setter(JsValue v) { return (unsigned)(v.bits >> 8 & 0xFF); }
/* Either of the two: one test where a property's value is about to reach a script */
static inline bool js_is_marker(JsValue v) {
    return v.bits - JS_SPECIAL_TDZ <= JS_ACCESSOR_BASE + 0xFFFF - JS_SPECIAL_TDZ;
}

/* Runs fn on a fresh fiber. False -> *result is the error value. */
bool js_interp_run(JsContext *ctx, JsFunctionCell *fn, JsValue *result);

/* Runtime conversions shared beyond the interpreter. */
bool      js_to_boolean(JsValue v);
/*
 * The spec's conversions of a value that may be an object, as V8 has them: an object, function or
 * promise goes through ToPrimitive, which calls its own (or inherited) valueOf and toString, so guest
 * code can run, throw, or fail to give a primitive (TypeError). Each reports failure, an exception
 * or out of memory, by its return value and leaves the error in the context: take it with
 * js_take_error (the out-of-memory error when nothing is pending). Anything unrooted the caller
 * holds across one of these can be collected, and arrays it is iterating can change.
 */
enum { JS_HINT_DEFAULT, JS_HINT_NUMBER, JS_HINT_STRING };
__attribute__((warn_unused_result))
bool      js_to_primitive(JsContext *ctx, JsValue v, int hint, JsValue *out);
JsString *js_op_to_string(JsContext *ctx, JsValue v); /* NULL: failed */
__attribute__((warn_unused_result))
bool      js_op_to_number(JsContext *ctx, JsValue v, double *out);
JsValue   js_take_error(JsContext *ctx);
/* base[key] as the language reads it (prototype chain, a primitive's methods); false: error pending */
bool      js_get_property(JsContext *ctx, JsValue base, JsValue key, JsValue *out);
/* the same read of a key [[GetOwnProperty]] found on BASE; they differ in one error's words */
bool      js_get_own_property(JsContext *ctx, JsValue base, JsValue key, JsValue *out);
bool      js_set_property(JsContext *ctx, JsValue base, JsValue key, JsValue val);
/* A property descriptor. HAS says which fields the descriptor object named. An accessor
 * descriptor (JS_DESC_GET or JS_DESC_SET) has the two functions as an accessor marker in VALUE,
 * 0 for the one it does not name or names as undefined: only the engine's own accessor functions
 * can be named, there being no others. */
#define JS_DESC_VALUE 1u
#define JS_DESC_WRITABLE 2u
#define JS_DESC_ENUMERABLE 4u
#define JS_DESC_CONFIGURABLE 8u
#define JS_DESC_GET 16u
#define JS_DESC_SET 32u
typedef struct JsPropDesc {
    uint8_t has;
    bool writable, enumerable, configurable;
    JsValue value;
} JsPropDesc;
/* V's own property KEY (a string; V not undefined or null): 1 with its value and JS_ATTR_* bits,
 * 2 with its accessor marker when it is an accessor property, 0 when it has none, -1 with an
 * error pending */
int       js_own_property(JsContext *ctx, JsValue v, JsValue key, JsValue *value, uint8_t *attrs);
/* [[DefineOwnProperty]] on V (an object, function or promise): false with the TypeError pending */
bool      js_define_own_property(JsContext *ctx, JsValue v, JsValue key, const JsPropDesc *d);
bool      js_has_property(JsContext *ctx, JsValue base, JsValue key, bool *out);
bool      js_delete_property(JsContext *ctx, JsValue base, JsValue key);
bool      js_native_charge(JsContext *ctx);
/* Whether a [[Set]] on O may meet a read-only property or an accessor up its prototype chain
 * (a quick, conservative look at the prototypes' flags) */
bool      js_chain_may_be_read_only(const JsObject *o);
bool      js_native_charge_n(JsContext *ctx, uint64_t n); /* N instructions' worth of a native's work */
uint64_t  js_fuel_remaining(JsContext *ctx); /* what the budget has left; UINT64_MAX with none */
bool      js_is_extensible(JsContext *ctx, JsValue v);
bool      js_function_has_own_special(JsValue fn, bool name);
bool      js_prevent_extensions(JsContext *ctx, JsValue v);
bool      js_template_object(JsContext *ctx, JsValue cooked, JsValue raw);
bool      js_json_parse_text(JsContext *ctx, JsValue text, JsValue *out); /* js_builtins.c */
/* In a native: roots V until the native returns (false: no room, out of memory pending), and
 * js_op_to_string with the result kept so (a string V itself needs no keeping). */
__attribute__((warn_unused_result))
bool      js_native_keep(JsContext *ctx, JsValue v);
JsString *js_native_string(JsContext *ctx, JsValue v);
/* Whether the running native was called with `new`. */
bool      js_native_is_new(const JsContext *ctx);
void      js_set_error(JsContext *ctx, JsValue error);
/* Of a primitive (never runs guest code); NULL on OOM. */
/* ToString of a primitive. NULL with the error pending (a BigInt's: the string length limit, the
 * budget its digits are charged to), or with none pending: out of memory. */
JsString *js_primitive_to_string(JsContext *ctx, JsValue v);
double    js_primitive_to_number(JsValue v);
bool      js_strict_equals(JsValue a, JsValue b);
JsString *js_ascii_cell(JsVm *vm, const char *s); /* <=128 chars */
/* The error kept for a full heap (js_error.c): `Error: out of memory`, where there is no room to
 * make one. Allocates nothing and never fails (undefined only for a context still being made);
 * its stack is the frames running now, at most ten. The value is a cell like any other error:
 * root it across a collection. */
JsValue js_oom_error(JsContext *ctx);
JsString *js_concat_cells(JsVm *vm, const JsString *a, const JsString *b);
/* Copies src's own properties into dst. False on OOM, or with *uninit set when src is a module
 * namespace with an export still in the TDZ (V8: "ReferenceError: x is not defined"). */
bool      js_spread_into_object(JsContext *ctx, JsObject *dst, JsValue src, JsString **uninit);

/* js_builtins.c: installs the standard library into a fresh context. */
bool js_builtins_init(JsContext *ctx);

/* ---- js_promise.c ---- */
JsPromise *js_promise_alloc(JsContext *ctx);              /* NULL on OOM */
void js_promise_fulfill(JsContext *ctx, JsPromise *p, JsValue value);
void js_promise_reject(JsContext *ctx, JsPromise *p, JsValue reason);
/* resolution procedure: adopts the state of a promise argument, else fulfills */
void js_promise_resolve_with(JsContext *ctx, JsPromise *p, JsValue value);
JsPromise *js_promise_then(JsContext *ctx, JsPromise *p, JsValue on_f, JsValue on_r);
bool js_promise_await(JsContext *ctx, JsPromise *p, JsFiber *fiber);
/* Await(V): FIBER resumes with what V settles to. 1 waiting, 0 thrown (the error is in
 * fiber->error), -1 out of memory */
int js_promise_await_value(JsContext *ctx, JsValue v, JsFiber *fiber);
void js_gc_mark_jobs(JsVm *vm);   /* mark the microtask queue */
void js_job_unreserve(JsVm *vm); /* a reaction went with its promise, unsettled */
void js_jobs_free_all(JsVm *vm);  /* free queue + recycled nodes at teardown */
bool js_promise_builtins_init(JsContext *ctx);

/* Resumes a fiber suspended at await (js_interp.c); settles its result promise. */
void js_resume_fiber(JsContext *ctx, JsFiber *fiber, JsValue value, bool is_throw);

/* A module body in two steps (js_interp.c), so a graph's functions all exist before any body
 * runs. js_module_instantiate_body runs the body up to JS_OP_MODULE_READY and returns its parked
 * fiber, or NULL with *error set; js_module_finish_body runs the rest, to its end or to a
 * top-level await that waits, and returns the completion promise (undefined on OOM). Unlike
 * js_run_module it runs no jobs: the modules of a graph run one after the other, as in V8, and
 * the microtasks they queued after them. */
JsFiber *js_module_instantiate_body(JsContext *ctx, JsFunctionCell *body, JsValue *error);
JsValue js_module_finish_body(JsContext *ctx, JsFiber *fiber);

/* ---- js_module.c ---- */

/*
 * Compiler-side module analysis result: the classified top-level bindings and
 * the import/star descriptors. Built during compilation and attached to the
 * module record.
 */
typedef enum JsModBindKind {
    JS_MB_EXPORT = 0,    /* exported top-level binding (lives in exports) */
    JS_MB_IMPORT = 1,    /* named/default import (indexed) */
    JS_MB_IMPORT_NS = 2, /* namespace import (indexed) */
} JsModBindKind;

typedef struct JsModBinding {
    const uint16_t *name; /* local name (points into source) */
    uint32_t len;
    uint8_t kind;
    bool is_const;
    bool lexical;         /* JS_MB_EXPORT of a let/const: in the TDZ until its declaration runs */
    uint16_t import_index; /* JS_MB_IMPORT/NS: index into module->imports */
    const uint16_t *export_name; /* JS_MB_EXPORT: exported-as name */
    uint32_t export_len;
} JsModBinding;

/* Marks a module cell and frees its owned arrays (js_module.c helpers). */
void js_gc_mark_module(JsVm *vm, JsModule *m);
void js_module_free_cell(JsVm *vm, JsModule *m);
/* Live re-exports (js_module.c): the write of an export reaching the namespaces that re-export
 * it, and the collector dropping the mirrors of namespaces about to be swept. */
void js_module_export_written(JsVm *vm, JsModule *m, JsString *name, JsValue v);
void js_module_mirrors_prune(JsVm *vm);
void js_modules_free_registry(JsContext *ctx);
void js_gc_mark_module_registry(JsContext *ctx);

/* Fresh unregistered module cell (no resolution/linking/evaluation). Shared so
 * the frontend's js_bytecode_compile_module can compile one module alone. */
JsModule *js_module_alloc_placeholder(JsContext *ctx, JsString *specifier);

/* ---- module bytecode (js_bytecode_read/write.c <-> js_module.c seam) ---- */

/* Buffer-kind tags in a .jsbc header. */
typedef enum JsBcKind {
    JS_BC_SCRIPT = 0,
    JS_BC_MODULE = 1,
} JsBcKind;

/* Peeks a bytecode buffer's kind; -1 if the header is bad/too short. */
int js_bytecode_peek_kind(const uint8_t *buf, size_t len);

/*
 * Loads + fully validates a module bytecode buffer into the caller-provided
 * module cell (body wired, every nested fn->module set, import indices
 * verified) — `m` is typically a registered FETCHING placeholder, which
 * keeps everything rooted during the load. Only the compile-time fields
 * (imports/stars/dep_specs/exports/body) are touched; specifier and status
 * stay the caller's. Returns false with *err set on any structural problem,
 * leaving any partial fill to the GC.
 */
bool js_bc_load_module(JsContext *ctx, JsModule *m, const uint8_t *buf, size_t len,
                       const char **err);

/*
 * Dynamic import(): ToStrings `spec`, canonicalizes it against `referrer`
 * (NULL = plain script, empty referrer), and starts/joins the module load.
 * Always returns a promise (errors become rejections, matching real
 * import()'s never-throws-synchronously contract); undefined only on OOM.
 * Does NOT drain jobs — the interpreter is mid-fiber when this runs.
 */
JsValue js_module_dynamic_import(JsContext *ctx, JsModule *referrer, JsValue spec);

/* Creates a native function cell (not registered anywhere); undefined on OOM. */
/* js_native_new: public, lamassu.h */
/* Bound native carrying a captured value (js_interp.c). */
JsValue js_bound_native_new(JsContext *ctx, JsBoundFn fn, JsValue bound);
/* Array.fromAsync (js_promise.c) */
bool js_array_from_async(JsContext *ctx, JsValue tv, const JsValue *args, int argc, JsValue *r);
/* The own-property object of a function or promise (js_interp.c), which are not JsObjects: with
 * create, made on first use (NULL on OOM); without, NULL when it has none. Object builtins use it
 * to treat them as objects. */
JsObject *js_cell_props(JsContext *ctx, JsValue v, bool create);
/* V's [[Prototype]] (js_interp.c): an object, function or promise, or null. A function's is
 * Function.prototype (or the constructor it inherits from) and a promise's Promise.prototype
 * until a script sets another; a number's, string's and boolean's their methods' table. */
JsValue js_get_proto(JsContext *ctx, JsValue v);
/* [[SetPrototypeOf]] of an object, function or promise V to PROTO (one of those, or null):
 * 0 done, 1 refused (V is sealed or frozen), 2 refused (PROTO's chain reaches V), 3 refused (V is
 * Object.prototype, whose prototype is fixed), 4 when the walk for a cycle spent the budget
 * (nothing set; the fiber throws the budget's error). */
int js_set_proto(JsContext *ctx, JsValue v, JsValue proto);
/* The engine's accessor functions (js_builtins.c). js_accessor_call runs the one numbered ID
 * (a JsAccessorId) with RECV as its receiver and ARG as its argument (undefined for a getter):
 * false with the error value in *OUT, as a native. js_accessor_function gives the function a
 * descriptor shows for it (made on first use; undefined for 0), false when it could not be made
 * (out of memory, pending), js_accessor_id the number of such a function (0 for any other
 * value). */
bool js_accessor_call(JsContext *ctx, unsigned id, JsValue recv, JsValue arg, JsValue *out);
bool js_accessor_function(JsContext *ctx, unsigned id, JsValue *out);
unsigned js_accessor_id(JsContext *ctx, JsValue fn);
/* What reading the accessor property MARKER on RECV gives (undefined when it has no getter):
 * false with the error value in *OUT */
static inline bool js_accessor_read(JsContext *ctx, JsValue marker, JsValue recv, JsValue *out) {
    unsigned id = js_accessor_getter(marker);
    if (!id) {
        *out = js_undefined();
        return true;
    }
    return js_accessor_call(ctx, id, recv, js_undefined(), out);
}
/* The value of V's property that was read as VAL: VAL, or what its getter gives when VAL is an
 * accessor's marker. False with the getter's error pending. For the readers that take a value
 * out of a property map. */
static inline bool js_prop_value(JsContext *ctx, JsValue v, JsValue val, JsValue *out) {
    if (JS_UNLIKELY(js_is_accessor(val))) {
        if (js_accessor_read(ctx, val, v, out))
            return true;
        js_set_error(ctx, *out);
        return false;
    }
    *out = val;
    return true;
}
/* Whether KEY (a string value) is "__proto__" */
bool js_is_proto_key(JsValue key);
/* Whether V is a function or promise: a value whose own properties are js_cell_props */
static inline bool js_has_cell_props(JsValue v) { return js_is_function(v) || js_is_promise(v); }
/* O's [[Prototype]] becomes P (undefined: none), wherever P may be a function or a promise: that
 * is JS_OBJ_PROTO_CELL, which a write to O or to an object inheriting from it looks for. */
static inline void js_object_set_proto(JsObject *o, JsValue p) {
    o->proto = p;
    o->obj_flags = js_has_cell_props(p) ? (uint8_t)(o->obj_flags | JS_OBJ_PROTO_CELL)
                                        : (uint8_t)(o->obj_flags & ~JS_OBJ_PROTO_CELL);
}
/* A function value's `name` (closure or native); NULL for none, which reads as "". */
JsString *js_function_source(JsContext *ctx, JsValue fn); /* Function.prototype.toString */
JsString *js_function_name(JsValue fn);
/* A function value's `length` (closure or native). */
uint32_t js_function_length(JsValue fn);
/* Gives the builtins V8's `length` (js_builtin_lengths.h); false on OOM. */
bool js_builtin_lengths_apply(JsContext *ctx);
/* The JsBoundFn of every function Function.prototype.bind makes (js_builtins.c); its bound value
 * is the array [target, thisArg, ...presetArgs]. `new` recognises it to construct the target. */
bool js_bind_call(JsContext *ctx, JsValue bound, JsValue this_val, const JsValue *args, int argc,
                  JsValue *r);
/* Defines an own property by ASCII key; false on OOM. */
bool js_object_set_ascii(JsContext *ctx, JsObject *obj, const char *key, JsValue v);
/* Makes the native CTOR a builtin constructor (JS_CTOR_FACTORY) whose read-only `prototype` is
 * PROTO; NULL: one made when first read. No allocation. */
void js_native_builtin_ctor(JsValue ctor, JsObject *proto);
/* Whether `new` may call V (V8's IsConstructor): a script function other than an arrow, a method
 * or an async function, a builtin or host constructor, or a function from bind() of one */
bool js_is_constructor(JsValue v);
/* Construct(F, args): `new F(...args)`. F and ARGS rooted by the caller. False thrown, *result
 * the error. */
bool js_construct(JsContext *ctx, JsValue fn, const JsValue *args, int argc, JsValue *result);
/* Whether FN has `prototype` as its own property: a constructor, other than one from bind() */
bool js_function_has_own_prototype(JsValue fn);
/* js_object_set_ascii, the property not enumerable (JS_ATTR_HIDDEN), as V8 makes a built-in one */
bool js_object_set_hidden(JsContext *ctx, JsObject *obj, const char *key, JsValue v);
/* The same for an accessor property, as a built-in has them: not enumerable, its getter and
 * setter the engine's accessor functions numbered GETTER and SETTER (JsAccessorId; 0 for none) */
bool js_object_set_accessor(JsContext *ctx, JsObject *obj, const char *key, unsigned getter, unsigned setter);

/* js_mathkernel.c — freestanding transcendentals (~1e-12 accuracy). */
double js_k_exp(double x);
double js_k_log(double x);
double js_k_pow(double x, double y);
double js_k_sin(double x);
double js_k_cos(double x);
double js_k_tan(double x);
double js_k_atan(double x);
double js_k_atan2(double y, double x);
double js_k_asin(double x);
double js_k_acos(double x);
double js_k_cbrt(double x);
double js_k_log2(double x);
double js_k_log10(double x);
double js_k_expm1(double x);
double js_k_log1p(double x);
double js_k_sinh(double x);
double js_k_cosh(double x);
double js_k_tanh(double x);
double js_k_asinh(double x);
double js_k_acosh(double x);
double js_k_atanh(double x);

/* js_case.c — Unicode case conversion, over baru-re's UCD tables. `out` holds
 * three code points; the return is how many were written. `final_sigma` is
 * consulted only for U+03A3 when lowercasing, and the CALLER decides it,
 * because it is a fact about what surrounds the character rather than about
 * the character. */
int  js_case_map(uint32_t cp, bool to_upper, bool final_sigma, uint32_t *out);
bool js_case_is_cased(uint32_t cp);
bool js_case_is_ignorable(uint32_t cp);

/* js_number.c */
double  js_make_double(uint64_t mant, int exp10);
/* fdlibm/floatscan.c (musl's decfloat): decimal text already checked as digits, an optional '.',
 * digits and an optional exponent, correctly rounded to the nearest double whatever its length. */
double  js_k_decimal(const uint16_t *s, size_t n);
double  js_units_to_number(const uint16_t *units, size_t len);
/* A String.prototype method's RequireObjectCoercible(this): false with *result V8's TypeError
 * ("String.prototype.trim called on null or undefined") for undefined or null (js_builtins.c) */
bool js_str_this_check(JsContext *ctx, JsValue this_val, JsValue *result);
int32_t js_to_int32(double d);
uint32_t js_to_uint32(double d);
/* X % Y for numbers, exactly (js_number.c) */
double js_fmod(double x, double y);
/* X ** Y for numbers, as the `**` operator computes it (js_interp.c) */
double js_pow_op(double base, double e);
JsString *js_number_to_string(JsVm *vm, double d);
/* D finite and > 0. The shortest digits that read back as D (Number::toString's), and every digit
 * of D's exact value (at most 767 significant), as ASCII into DIGITS without trailing zeros: the
 * count, and the decimal exponent of the first digit in *E10. DIGITS holds 20 / 800. */
int js_number_shortest(double d, char *digits, int *e10);
int js_number_exact(double d, char *digits, int *e10);

#endif /* JS_BYTECODE_H */
