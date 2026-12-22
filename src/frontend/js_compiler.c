#include <string.h>
#include "js_compile.h"
#include "js_bigint.h"
#include "lamassu_compile.h"
#ifdef LAMASSU_HAS_REGEX
#include "js_regexp.h"
#endif

/*
 * AST -> bytecode.
 *
 * Each function compiles into its own JsFunctionCell with an independent
 * JsFuncState (locals, operand-depth simulation, loops, finally chain).
 * States link to their parent so free-variable references resolve to
 * upvalues that capture an enclosing local or a parent upvalue. Every
 * function cell under construction is GC-protected via its state's
 * fn_value, so constant interning may collect safely.
 *
 * Closures over loop variables get per-iteration freshness by closing the
 * loop's upvalues (JS_OP_CLOSE_UPVALS) at each iteration boundary and on
 * block exit; captured locals are tracked to emit those closes only when
 * needed. try/finally lowers finally to a GOSUB subroutine that every exit
 * path (normal, exception, break/continue/return) routes through.
 *
 * A block's slots are taken again by the next block, so leaving one does two
 * things: its captured locals' upvalues are closed (they still hold their
 * values) and its slots are set to undefined (so a frame that goes on does not
 * keep alive what they held). The end of a block does both for its own; a jump
 * that skips the ends of blocks (break, a throw to a handler in this function,
 * a break or return through a finally) has them done where it lands, for every
 * slot the statement it leaves used (JsRegion). A continue closes, and the
 * loop clears its slots once when it ends. A loop's body is not cleared each
 * time round, nor a function's or module's body that returns next.
 *
 * What an exit has to undo is kept on one stack of cleanups, innermost last: a
 * try's handlers that are installed (TRY_POP each, then GOSUB its finally if it
 * has one) and a for-of's iterator (TRY_POP the handler that closes it on a
 * throw, then ITER_CLOSE). break, continue and return unwind it down to their
 * target in that order, so a finally runs with its own handler gone (a throw
 * in it is not caught by its own try) and nothing is left installed after the
 * jump. Each cleanup runs with the operand stack popped down to where its
 * statement keeps it (under a return's value), so a for-of finds its [it i] on
 * top and a finally body always starts at one depth: [pending, return address],
 * the pending value being what is thrown or returned through it, or undefined.
 * A break or a continue inside the finally then pops exactly what is there.
 */

#define JS_MAX_LOCALS 60000
#define JS_MAX_CONSTS 60000
#define JS_MAX_LOOPS 128
#define JS_MAX_CLEANUPS 128
#define JS_COMPLETION_SLOT 0

typedef struct JsPatchList {
    uint32_t *offs;
    uint32_t count, cap;
} JsPatchList;

/* The slots a statement used and whether a closure captured one in it: where it can be left with
 * a jump (break, a throw to a handler), the landing closes their upvalues and clears them, since
 * the blocks inside that the jump skipped did neither (region_begin, region_exit) */
typedef struct JsRegion {
    uint16_t floor;    /* slot_count where it begins */
    uint16_t hw_saved; /* the enclosing statement's slot_hw */
    uint32_t captures; /* JsFuncState.captures where it begins */
} JsRegion;

typedef struct JsLoopInfo {
    const JsAstNode *labels;   /* the outermost of the statement's nlabels JS_AST_LABELED nodes */
    uint32_t nlabels;          /* (`a: b: for` is one loop with two labels) */
    bool is_loop;
    bool is_label_only;
    int entry_depth;
    int continue_depth;
    uint32_t continue_target;
    JsPatchList breaks, continues;
    int cleanup_floor;         /* cleanup-stack height at entry: what break unwinds to */
    int continue_floor;        /* what continue unwinds to (a for-of's iterator stays open) */
    int loopvar_slot;          /* -1, else slot floor to close per iteration */
    JsRegion region;           /* its slots: a break lands where they are closed and cleared */
} JsLoopInfo;

enum { CLEANUP_TRY, CLEANUP_ITER };

typedef struct JsCleanup {
    uint8_t kind;              /* CLEANUP_TRY: handlers are installed; CLEANUP_ITER: a for-of */
    bool has_finally;          /* CLEANUP_TRY: GOSUB its finally after the TRY_POPs */
    uint8_t handlers;          /* how many are installed: 2 in a try block with a catch and a finally */
    int depth;                 /* the operand depth its statement runs at: a try's as it began, a
                                * for-of's with its [it i] on top */
    JsPatchList gosubs;        /* GOSUB operand offsets to patch to the finally body */
} JsCleanup;

typedef struct JsLocalVar {
    const uint16_t *name;      /* NULL/len 0: anonymous (unnamed param slot) */
    uint32_t len;
    uint16_t slot;
    bool is_const;
    bool captured;             /* an inner function closes over it */
    bool pending;              /* let/const not yet initialized here: a read may hit the TDZ */
    bool tdz_anywhere;         /* let/const of a switch body: a later case can run without its
                                  declaration, so any access may hit the TDZ */
    bool is_param;             /* a name the parameters bind: a `let` in the body may not take it */
    uint32_t pos;              /* where it is declared */
} JsLocalVar;

typedef struct JsUpName {
    const uint16_t *name;
    uint32_t len;
    bool is_const;
} JsUpName;

typedef struct JsFuncState {
    struct JsFuncState *parent;
    JsFunctionCell *fn;
    JsValue fn_value;          /* GC root while building */
    bool is_module;
    bool is_arrow;
    /* a named function expression: its name is bound inside it to the function itself */
    bool binds_own_name;
    /* Hidden local named `arguments` (non-arrow functions only): index into
     * locals, or -1. uses_arguments flips when any lookup resolves to it,
     * including an inner arrow capturing it as an upvalue. */
    int arguments_local;
    bool uses_arguments;
    bool uses_new_target; /* new.target in the local after arguments (JS_FN_NEW_TARGET) */
    JsLocalVar *locals;
    uint32_t local_count, local_cap;
    uint16_t slot_count, slot_max;
    uint16_t slot_hw;  /* the most slots in use since the innermost region began */
    uint32_t captures; /* how many times a closure captured a local of this function */
    int scratch_slot;
    int depth, max_depth;
    JsLoopInfo loops[JS_MAX_LOOPS];
    int loop_count;
    JsUpName *upnames;
    uint16_t upname_cap;
    JsCleanup cleanups[JS_MAX_CLEANUPS];
    int cleanup_count;
    int scope_depth; /* nesting of blocks/loops within this function */
    int pattern_depth; /* nesting of destructuring patterns being compiled */
    uint32_t last_line_pos;
    /* The position the next instruction that can throw is placed at, as V8's bytecode builder
     * keeps one (its "latent source info"): see stmt_pos and expr_pos */
    uint32_t latent_pos;
    uint8_t latent; /* JS_LATENT_* */
    /* the last expression position set (expr_pos), whether or not it was kept: a store with no
     * position of its own shows it, as V8's does (see compile_pattern_store) */
    uint32_t last_expr_pos;
    bool load_checked; /* the GET_LOCAL / GET_UPVAL about to be emitted can throw (the TDZ) */
    /* For emit_op's fusion of SET_LOCAL and POP: where the last instruction starts, and the last
     * offset a jump lands on (here) */
    uint32_t last_op_off;
    uint32_t label_off;
} JsFuncState;

enum { JS_LATENT_NONE, JS_LATENT_EXPR, JS_LATENT_STMT };

/* An assignment pattern's member target whose object (and computed key) were evaluated ahead
 * into hidden locals (pre_member_begin) */
typedef struct JsPreMember {
    const JsAstNode *node;
    uint16_t obj, key;
    uint32_t at; /* the last expression position set while they were evaluated */
} JsPreMember;

typedef struct JsCompiler {
    JsContext *ctx;
    JsVm *vm;
    JsArena arena;
    JsFuncState *cur;
    bool repl;       /* REPL: top-level declarations join the lexical scope */
    bool decl_const; /* const-ness of the declaration currently being compiled */
    bool binding_params; /* declaring a function's parameters */
    bool body_lexical;   /* declaring a let/const of a function body's own block */
    /* The expression a destructuring pattern about to be compiled takes apart (`o.b` in
     * `const { a } = o.b`), for the error's wording; read and cleared by the pattern. */
    const JsAstNode *pattern_src;
    JsPreMember pre_member;
    /* a for-of statement's own target, which V8 places at its property (compile_pattern_store) */
    const JsAstNode *for_of_target;
    const char *err_msg;
    uint32_t err_pos;
    int func_depth;
    int expr_depth; /* compile_expr recursion; see JS_COMPILE_MAX_EXPR_DEPTH */
    /* module compilation (NULL if compiling a plain script) */
    JsModule *module;
    JsObject *meta_obj; /* import.meta of a unit with no module record (a constant) */
    JsModBinding *mbind; /* top-level module bindings (exports/imports) */
    uint32_t mbind_count;
    /* the unit's source (the parser's buffer) and the root function, which holds the copy of
     * it every function's text slices, made when the first function is compiled */
    const uint16_t *src;
    uint32_t src_len;
    JsFunctionCell *root;
    /* the name V8 infers for the anonymous function INFER_NODE (a member assignment's target,
     * `x.y`), which a stack trace shows when its `name` is "" */
    const JsAstNode *infer_node;
    const uint16_t *infer_units;
    uint32_t infer_len;
} JsCompiler;

#define FN (cx->cur->fn)

static bool compile_stmt(JsCompiler *cx, const JsAstNode *n);
static bool compile_expr(JsCompiler *cx, const JsAstNode *n);
static bool compile_pattern_store(JsCompiler *cx, const JsAstNode *pat, bool declaring);
static bool compile_array_pattern_items(JsCompiler *cx, const JsAstNode *pat, bool declaring);
static bool compile_object_pattern_items(JsCompiler *cx, const JsAstNode *pat, bool declaring,
                                         const JsAstNode *src, bool outer);
static JsString *intern_atom(JsCompiler *cx, const uint16_t *u, uint32_t len);
static bool mod_add_dyn(JsCompiler *cx, JsModule *m, JsString *spec);
static JsModuleImport *mod_add_import(JsCompiler *cx, JsModule *m, JsString *spec,
                                      JsString *imported, uint8_t kind, uint32_t pos);
static bool compile_function(JsCompiler *cx, const JsAstNode *fnode);
/* The hidden local a function keeps new.target in for its arrows: no identifier can name it */
static const uint16_t new_target_name[] = {'%', 'n', 'e', 'w', '.', 't', 'a', 'r', 'g', 'e', 't'};
static int emit_module_load(JsCompiler *cx, const JsAstNode *n);
static bool compile_function(JsCompiler *cx, const JsAstNode *fnode);
static bool compile_function_as(JsCompiler *cx, const JsAstNode *fnode, const uint16_t *name,
                                uint32_t name_len);
static bool compile_named_value(JsCompiler *cx, const JsAstNode *value, const uint16_t *name,
                                uint32_t name_len);

/* An anonymous function definition (a function expression without a name, or an arrow; a
 * parenthesized one too): the kind that takes its name from where it is defined. */
static bool is_anonymous_function(const JsAstNode *n) {
    return n->kind == JS_AST_FUNC_EXPR && (n->len == 0 || (n->flags & JS_F_ARROW));
}

static bool cerr(JsCompiler *cx, uint32_t pos, const char *msg) {
    if (!cx->err_msg) {
        cx->err_msg = msg;
        cx->err_pos = pos;
    }
    return false;
}

/* ---- emission ---- */

static bool emit8(JsCompiler *cx, uint8_t b) {
    JsFunctionCell *f = FN;
    if (f->code_len == f->code_cap) {
        uint32_t ncap = f->code_cap ? f->code_cap * 2 : 256;
        uint8_t *nc = js_realloc_raw(cx->vm, f->code, f->code_cap, ncap);
        if (!nc)
            return cerr(cx, 0, "out of memory");
        f->code = nc;
        f->code_cap = ncap;
    }
    f->code[f->code_len++] = b;
    return true;
}

static void adjust(JsCompiler *cx, int delta) {
    cx->cur->depth += delta;
    if (cx->cur->depth > cx->cur->max_depth)
        cx->cur->max_depth = cx->cur->depth;
}

static void set_depth(JsCompiler *cx, int d) {
    cx->cur->depth = d;
    if (d > cx->cur->max_depth)
        cx->cur->max_depth = d;
}

static void note_pos(JsCompiler *cx, uint32_t pos);

/* Whether OP cannot throw or call out: V8's "without external side effects" bytecodes (constant
 * and register loads and stores, context-slot loads, plain jumps), which an expression's position
 * passes over to the next instruction. A local's load is one unless it checks the TDZ. */
static bool op_without_effects(JsCompiler *cx, JsOp op) {
    switch (op) {
    case JS_OP_NOP: case JS_OP_CONST: case JS_OP_UNDEFINED: case JS_OP_NULL: case JS_OP_TRUE:
    case JS_OP_FALSE: case JS_OP_POP: case JS_OP_DUP: case JS_OP_DUP2: case JS_OP_SWAP:
    case JS_OP_ROT3: case JS_OP_SET_LOCAL: case JS_OP_TDZ: case JS_OP_GET_THIS:
    case JS_OP_GET_CALLEE: case JS_OP_JUMP: case JS_OP_JUMP_IF_FALSE: case JS_OP_JUMP_IF_TRUE:
    case JS_OP_JNN_PEEK: case JS_OP_OPT_CHAIN: case JS_OP_OPT_CALL_CHECK: case JS_OP_CLOSE_UPVALS:
    case JS_OP_TRY_PUSH: case JS_OP_TRY_POP: case JS_OP_GOSUB: case JS_OP_RET_SUB:
        return true;
    case JS_OP_GET_LOCAL: case JS_OP_GET_UPVAL:
        return !cx->cur->load_checked;
    default:
        return false;
    }
}

/* A literal's truth (V8's ToBooleanIsTrue / ToBooleanIsFalse): 1 or 0, or -1 when N is not a
 * literal */
static int literal_truth(const JsAstNode *n) {
    switch ((JsAstKind)n->kind) {
    case JS_AST_NUMBER:
        return n->number != 0 && n->number == n->number;
    case JS_AST_STRING:
        return n->len != 0;
    case JS_AST_TEMPLATE:
        return n->count == 1 ? n->items[0]->len != 0 : -1;
    case JS_AST_NULL_LIT:
        return 0;
    case JS_AST_BOOL_LIT:
        return (n->flags & JS_F_TRUE) != 0;
    case JS_AST_BIGINT: {
        uint32_t i = 0;
        if (n->len > 1 && n->units[0] == '0' &&
            (n->units[1] == 'x' || n->units[1] == 'X' || n->units[1] == 'o' ||
             n->units[1] == 'O' || n->units[1] == 'b' || n->units[1] == 'B'))
            i = 2;
        for (; i < n->len; i++) {
            uint16_t c = n->units[i];
            if ((c >= '1' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))
                return 1;
        }
        return 0;
    }
    default:
        return -1;
    }
}

/* Where V8 places a property read: its name or `[`, or past a call or a `?.` its dot */
static uint32_t member_pos(const JsAstNode *n) {
    return n->src_start ? n->src_start : n->pos2 ? n->pos2 : n->pos;
}

/* V8's position of an expression (Expression::position()), which a loop's clauses are placed at
 * as statements: an operator's, a property read's, a call's or `new`'s; else where it starts
 * (inside any parentheses, which V8 does not keep) */
static uint32_t v8_expr_pos(const JsAstNode *n) {
    switch ((JsAstKind)n->kind) {
    case JS_AST_MEMBER:
        return member_pos(n);
    case JS_AST_CALL: case JS_AST_TAGGED_TEMPLATE: case JS_AST_ASSIGN: case JS_AST_BINARY:
    case JS_AST_LOGICAL: case JS_AST_UPDATE:
        return n->pos2 ? n->pos2 : n->pos;
    default:
        return n->pos;
    }
}

/* Where an expression starts in the source: its outer `(` when it has one */
static uint32_t expr_start_pos(const JsAstNode *n) {
    return (n->flags & JS_F_PAREN) ? n->paren_pos : n->pos;
}

/* Source positions follow V8's bytecode builder. A statement's position is placed at its first
 * instruction, whatever that is, and while it waits no expression position replaces it; an
 * expression's position waits for the next instruction that can throw (op_without_effects), and a
 * later one replaces it. An error or a stack frame shows the position of the last placed one at
 * or before the instruction that was running. */
static void stmt_pos(JsCompiler *cx, uint32_t pos) {
    cx->cur->latent_pos = pos;
    cx->cur->latent = JS_LATENT_STMT;
}

static void expr_pos(JsCompiler *cx, uint32_t pos) {
    cx->cur->last_expr_pos = pos;
    if (cx->cur->latent == JS_LATENT_STMT)
        return;
    cx->cur->latent_pos = pos;
    cx->cur->latent = JS_LATENT_EXPR;
}

/* Whether an instruction emitted now could not be fused with the one before it: a jump lands here,
 * or a position or a name is already recorded against it */
static bool fusion_barrier(JsCompiler *cx) {
    JsFunctionCell *f = FN;
    return cx->cur->label_off == f->code_len || cx->cur->latent == JS_LATENT_STMT ||
           (f->line_count && f->lines[f->line_count - 1].off == f->code_len) ||
           (f->callee_count && f->callees[f->callee_count - 1].off == f->code_len);
}

static bool emit_op(JsCompiler *cx, JsOp op, int delta) {
    JsFuncState *fs = cx->cur;
    /* SET_LOCAL then POP, an assignment or initialiser whose value is unused, is one instruction */
    if (op == JS_OP_POP && fs->last_op_off + 3 == FN->code_len && FN->code_len >= 3 &&
        FN->code[fs->last_op_off] == JS_OP_SET_LOCAL && !fusion_barrier(cx)) {
        FN->code[fs->last_op_off] = JS_OP_SET_LOCAL_POP;
        fs->load_checked = false;
        adjust(cx, delta);
        return true;
    }
    fs->last_op_off = FN->code_len;
    if (fs->latent && (fs->latent == JS_LATENT_STMT || !op_without_effects(cx, op))) {
        note_pos(cx, fs->latent_pos);
        fs->latent = JS_LATENT_NONE;
    }
    fs->load_checked = false;
    if (!emit8(cx, (uint8_t)op))
        return false;
    adjust(cx, delta);
    return true;
}

static bool emit_u16(JsCompiler *cx, uint16_t v) {
    return emit8(cx, (uint8_t)(v & 0xFF)) && emit8(cx, (uint8_t)(v >> 8));
}

static bool emit_u32(JsCompiler *cx, uint32_t v) {
    return emit8(cx, (uint8_t)(v & 0xFF)) && emit8(cx, (uint8_t)((v >> 8) & 0xFF)) &&
           emit8(cx, (uint8_t)((v >> 16) & 0xFF)) && emit8(cx, (uint8_t)(v >> 24));
}

static bool emit_op_u16(JsCompiler *cx, JsOp op, uint16_t arg, int delta) {
    return emit_op(cx, op, delta) && emit_u16(cx, arg);
}

static bool emit_jump(JsCompiler *cx, JsOp op, int delta, uint32_t *patch) {
    if (!emit_op(cx, op, delta))
        return false;
    *patch = FN->code_len;
    return emit_u32(cx, 0xFFFFFFFF);
}

static void patch_at(JsCompiler *cx, uint32_t operand_off, uint32_t target) {
    if (target == FN->code_len)
        cx->cur->label_off = target;
    FN->code[operand_off] = (uint8_t)(target & 0xFF);
    FN->code[operand_off + 1] = (uint8_t)((target >> 8) & 0xFF);
    FN->code[operand_off + 2] = (uint8_t)((target >> 16) & 0xFF);
    FN->code[operand_off + 3] = (uint8_t)(target >> 24);
}

static void patch_here(JsCompiler *cx, uint32_t operand_off) {
    patch_at(cx, operand_off, FN->code_len);
}

/* The offset the next instruction is emitted at, as a jump's target */
static uint32_t here(JsCompiler *cx) {
    return cx->cur->label_off = FN->code_len;
}

static bool emit_jump_to(JsCompiler *cx, JsOp op, int delta, uint32_t target) {
    return emit_op(cx, op, delta) && emit_u32(cx, target);
}

static void note_pos(JsCompiler *cx, uint32_t pos) {
    JsFunctionCell *f = FN;
    if (f->line_count && cx->cur->last_line_pos == pos)
        return;
    if (f->line_count == f->line_cap) {
        uint32_t ncap = f->line_cap ? f->line_cap * 2 : 64;
        JsLineEntry *nl = js_realloc_raw(cx->vm, f->lines,
                                         (size_t)f->line_cap * sizeof(JsLineEntry),
                                         (size_t)ncap * sizeof(JsLineEntry));
        if (!nl)
            return;
        f->lines = nl;
        f->line_cap = ncap;
    }
    f->lines[f->line_count].off = f->code_len;
    f->lines[f->line_count].pos = pos;
    f->line_count++;
    cx->cur->last_line_pos = pos;
}

/* ---- callee names ---- */

/* Longest callee text recorded; a longer one is left out and the error says "value". */
#define JS_CALLEE_MAX 120

typedef struct CalleeBuf {
    uint16_t u[JS_CALLEE_MAX];
    uint32_t n;
    bool ok;
    JsVm *vm; /* for printing number literals */
} CalleeBuf;

static void cb_units(CalleeBuf *b, const uint16_t *u, uint32_t len) {
    if (!b->ok || b->n + len > JS_CALLEE_MAX) { b->ok = false; return; }
    for (uint32_t i = 0; i < len; i++)
        b->u[b->n++] = u[i];
}
static void cb_ascii(CalleeBuf *b, const char *s) {
    while (*s && b->ok) {
        uint16_t c = (uint16_t)(unsigned char)*s++;
        cb_units(b, &c, 1);
    }
}

/* ---- V8's call printer ----
 *
 * An error about an expression ("x is not a function", "x is not iterable", "Cannot destructure
 * property 'a' of 'x'") shows the expression as V8's CallPrinter prints it from V8's AST. That
 * AST is the parser's, which folds literals as it goes (ShortcutLiteralBinaryExpression,
 * BuildUnaryExpression), so the printer folds them here the same way: `(1 % 2)` shows as 1,
 * `!0` as true, `"a" + "b"` as "ab". What V8 does not print shows as "(intermediate value)": a
 * function, a `new` expression, a conditional (one for each of its three parts), each property
 * of an object literal, a BigInt, `await`, `import.meta`, and an optional chain that is part of
 * what is printed rather than the chain the failing call belongs to. */

/* A literal, after folding */
typedef enum { LIT_NONE, LIT_NUMBER, LIT_STRING, LIT_BOOL, LIT_NULL, LIT_BIGINT } LitKind;

typedef struct Lit {
    LitKind kind;
    double num;               /* NUMBER */
    bool truthy;              /* BOOL; a BIGINT's truthiness */
    const uint16_t *su;       /* STRING: its units, NULL when longer than JS_CALLEE_MAX after folding */
    uint32_t sn;              /* STRING: its length */
    uint16_t buf[JS_CALLEE_MAX]; /* STRING: a concatenation's units */
} Lit;

/* *DST = *SRC, a concatenation's units moved into DST's own buffer: a Lit may point into itself */
static void lit_assign(Lit *dst, const Lit *src) {
    *dst = *src;
    if (src->su == src->buf)
        dst->su = dst->buf;
}

static bool lit_truthy(const Lit *l) {
    switch (l->kind) {
    case LIT_NUMBER: return l->num == l->num && l->num != 0.0;
    case LIT_STRING: return l->sn != 0;
    case LIT_BOOL: case LIT_BIGINT: return l->truthy;
    default: return false;
    }
}

static bool fold_lit(const JsAstNode *n, Lit *l, int depth);

/* X op Y for two number literals, as V8's parser folds them; false for an op it leaves alone */
static bool fold_numbers(uint8_t op, double x, double y, double *r) {
    switch (op) {
    case JS_T_PLUS: *r = x + y; return true;
    case JS_T_MINUS: *r = x - y; return true;
    case JS_T_STAR: *r = x * y; return true;
    case JS_T_SLASH: *r = x / y; return true;
    case JS_T_PERCENT: *r = js_fmod(x, y); return true;
    case JS_T_POW: *r = js_pow_op(x, y); return true;
    case JS_T_BAR: *r = (double)(js_to_int32(x) | js_to_int32(y)); return true;
    case JS_T_AMP: *r = (double)(js_to_int32(x) & js_to_int32(y)); return true;
    case JS_T_CARET: *r = (double)(js_to_int32(x) ^ js_to_int32(y)); return true;
    case JS_T_SHL: *r = (double)(int32_t)((uint32_t)js_to_int32(x) << (js_to_uint32(y) & 31)); return true;
    case JS_T_SHR: *r = (double)(js_to_int32(x) >> (js_to_uint32(y) & 31)); return true;
    case JS_T_USHR: *r = (double)(js_to_uint32(x) >> (js_to_uint32(y) & 31)); return true;
    default: return false;
    }
}

/* A string literal L followed by R's units, into L */
static void lit_concat(Lit *l, const Lit *r) {
    uint32_t n = l->sn + r->sn;
    if (!l->su || !r->su || n > JS_CALLEE_MAX) {
        l->su = NULL; /* too long to print: only its truthiness is left */
        l->sn = n;
        return;
    }
    if (l->su != l->buf)
        for (uint32_t i = 0; i < l->sn; i++)
            l->buf[i] = l->su[i];
    for (uint32_t i = 0; i < r->sn; i++)
        l->buf[l->sn + i] = r->su[i];
    l->su = l->buf;
    l->sn = n;
}

static bool bigint_truthy(const JsAstNode *n) {
    uint32_t i = n->len > 1 && n->units[0] == '0' && n->units[1] > '9' ? 2 : 0; /* 0x, 0o, 0b */
    for (; i < n->len; i++)
        if (n->units[i] != '0' && n->units[i] != '_')
            return true;
    return false;
}

/* N as a literal, folded as V8's parser folds it; false when it is not one */
static bool fold_lit(const JsAstNode *n, Lit *l, int depth) {
    if (depth > 32)
        return false;
    switch (n->kind) {
    case JS_AST_NUMBER:
        l->kind = LIT_NUMBER;
        l->num = n->number;
        return true;
    case JS_AST_STRING:
        l->kind = LIT_STRING;
        l->su = n->units;
        l->sn = n->len;
        return true;
    case JS_AST_TEMPLATE: /* one without substitutions is a string literal */
        if (n->count != 1 || (n->items[0]->flags & JS_F_BAD_COOK))
            return false;
        l->kind = LIT_STRING;
        l->su = n->items[0]->units;
        l->sn = n->items[0]->len;
        return true;
    case JS_AST_BOOL_LIT:
        l->kind = LIT_BOOL;
        l->truthy = (n->flags & JS_F_TRUE) != 0;
        return true;
    case JS_AST_NULL_LIT:
        l->kind = LIT_NULL;
        return true;
    case JS_AST_BIGINT:
        l->kind = LIT_BIGINT;
        l->truthy = bigint_truthy(n);
        return true;
    case JS_AST_UNARY: {
        if (n->op != JS_T_NOT && n->op != JS_T_MINUS && n->op != JS_T_PLUS && n->op != JS_T_TILDE)
            return false;
        if (!fold_lit(n->a, l, depth + 1))
            return false;
        if (n->op == JS_T_NOT) {
            l->truthy = !lit_truthy(l);
            l->kind = LIT_BOOL;
            return true;
        }
        if (l->kind != LIT_NUMBER)
            return false;
        if (n->op == JS_T_MINUS)
            l->num = -l->num;
        else if (n->op == JS_T_TILDE)
            l->num = (double)~js_to_int32(l->num);
        return true;
    }
    case JS_AST_BINARY: {
        Lit r;
        if (!fold_lit(n->a, l, depth + 1) || !fold_lit(n->b, &r, depth + 1))
            return false;
        if (l->kind == LIT_NUMBER && r.kind == LIT_NUMBER)
            return fold_numbers(n->op, l->num, r.num, &l->num);
        if (l->kind == LIT_STRING && r.kind == LIT_STRING && n->op == JS_T_PLUS) {
            lit_concat(l, &r);
            return true;
        }
        return false;
    }
    default:
        return false;
    }
}

static void cb_intermediate(CalleeBuf *b) {
    cb_ascii(b, "(intermediate value)");
}

static void cb_number(CalleeBuf *b, double d) {
    JsString *s = b->vm ? js_number_to_string(b->vm, d) : NULL;
    if (s)
        cb_units(b, s->units, s->length);
    else
        b->ok = false;
}

/* A literal as V8 prints it: a string in double quotes, its units as they are */
static void cb_lit(CalleeBuf *b, const Lit *l) {
    switch (l->kind) {
    case LIT_NUMBER: cb_number(b, l->num); break;
    case LIT_STRING:
        if (!l->su) {
            b->ok = false;
            break;
        }
        cb_ascii(b, "\"");
        cb_units(b, l->su, l->sn);
        cb_ascii(b, "\"");
        break;
    case LIT_BOOL: cb_ascii(b, l->truthy ? "true" : "false"); break;
    case LIT_NULL: cb_ascii(b, "null"); break;
    default: cb_intermediate(b); break; /* a BigInt */
    }
}

static const char *op_text(uint8_t op) {
    switch (op) {
    case JS_T_PLUS: return "+";
    case JS_T_MINUS: return "-";
    case JS_T_STAR: return "*";
    case JS_T_SLASH: return "/";
    case JS_T_PERCENT: return "%";
    case JS_T_POW: return "**";
    case JS_T_SHL: return "<<";
    case JS_T_SHR: return ">>";
    case JS_T_USHR: return ">>>";
    case JS_T_AMP: return "&";
    case JS_T_BAR: return "|";
    case JS_T_CARET: return "^";
    case JS_T_ANDAND: return "&&";
    case JS_T_OROR: return "||";
    case JS_T_QUESQUES: return "??";
    case JS_T_EQEQ: return "==";
    case JS_T_EQEQEQ: return "===";
    case JS_T_LT: return "<";
    case JS_T_GT: return ">";
    case JS_T_LE: return "<=";
    case JS_T_GE: return ">=";
    case JS_T_INSTANCEOF: return "instanceof";
    case JS_T_IN: return "in";
    case JS_T_NOT: return "!";
    case JS_T_TILDE: return "~";
    case JS_T_TYPEOF: return "typeof ";
    case JS_T_VOID: return "void ";
    case JS_T_DELETE: return "delete ";
    case JS_T_INC: return "++";
    case JS_T_DEC: return "--";
    default: return NULL;
    }
}

/* A comparison is a CompareOperation in V8, printed as it stands; the other binary operators
 * are BinaryOperations, which collapse into one n-ary operation along their left operands */
static bool is_compare(uint8_t op) {
    switch (op) {
    case JS_T_EQEQ: case JS_T_NE: case JS_T_EQEQEQ: case JS_T_STRICT_NE: case JS_T_LT:
    case JS_T_GT: case JS_T_LE: case JS_T_GE: case JS_T_INSTANCEOF: case JS_T_IN:
        return true;
    default:
        return false;
    }
}

/* Whether N, a member or a call, is an optional chain of its own: a `?.` in its links, as far as
 * the chain goes (a parenthesized object or callee is a separate expression) */
static bool chain_optional(const JsAstNode *n) {
    for (const JsAstNode *c = n;;) {
        if (c->flags & JS_F_OPTIONAL)
            return true;
        const JsAstNode *p = c->a;
        if (!p || (p->kind != JS_AST_MEMBER && p->kind != JS_AST_CALL) || (p->flags & JS_F_PAREN))
            return false;
        c = p;
    }
}

static void render_expr(CalleeBuf *b, const JsAstNode *n, int depth, bool in_chain);

/* The object of a member or the callee of a call: the same chain unless parenthesized */
static void render_link(CalleeBuf *b, const JsAstNode *n, int depth) {
    render_expr(b, n, depth + 1, !(n->flags & JS_F_PAREN));
}

/* The operands of an n-ary operation ending in N (op OP), left to right; a string literal that
 * follows another is joined to it, as V8's parser joins `x + "a" + "b"` into (x + "ab") */
static void render_nary(CalleeBuf *b, const JsAstNode *n, uint8_t op, int depth, Lit *last, bool *first) {
    if (depth > 32) {
        b->ok = false;
        return;
    }
    Lit l;
    if ((n->kind == JS_AST_BINARY || n->kind == JS_AST_LOGICAL) && n->op == op && !fold_lit(n, &l, 0)) {
        render_nary(b, n->a, op, depth + 1, last, first);
        Lit r;
        if (fold_lit(n->b, &r, 0) && r.kind == LIT_STRING && op == JS_T_PLUS && last->kind == LIT_STRING) {
            lit_concat(last, &r); /* printed when the run ends */
            return;
        }
        if (last->kind != LIT_NONE) {
            cb_lit(b, last);
            last->kind = LIT_NONE;
        }
        cb_ascii(b, " ");
        cb_ascii(b, op_text(op));
        cb_ascii(b, " ");
        if (fold_lit(n->b, &r, 0) && r.kind == LIT_STRING && op == JS_T_PLUS)
            lit_assign(last, &r); /* may be joined by what follows */
        else
            render_expr(b, n->b, depth + 1, false);
        return;
    }
    /* the first operand */
    *first = false;
    if (fold_lit(n, &l, 0) && l.kind == LIT_STRING && op == JS_T_PLUS)
        lit_assign(last, &l);
    else
        render_expr(b, n, depth + 1, false);
}

/* N as V8's call printer prints it. IN_CHAIN: N is a link of the chain the failing operation
 * belongs to (the callee of `a?.b()`), not an optional chain printed as a whole. */
static void render_expr(CalleeBuf *b, const JsAstNode *n, int depth, bool in_chain) {
    if (!b->ok)
        return;
    if (depth > 32) {
        b->ok = false;
        return;
    }
    Lit l;
    if (fold_lit(n, &l, 0)) {
        cb_lit(b, &l);
        return;
    }
    switch (n->kind) {
    case JS_AST_IDENT:
        cb_units(b, n->units, n->len);
        return;
    case JS_AST_THIS:
        cb_ascii(b, "this");
        return;
    case JS_AST_NEW_TARGET:
        cb_ascii(b, "new.target");
        return;
    case JS_AST_REGEX:
        cb_ascii(b, "/");
        cb_units(b, n->units, n->len);
        cb_ascii(b, "/");
        cb_units(b, n->units2, n->len2);
        return;
    case JS_AST_TEMPLATE: /* its substitutions, one after another */
        for (uint32_t i = 1; i < n->count; i += 2)
            render_expr(b, n->items[i], depth + 1, false);
        return;
    case JS_AST_ARRAY:
    case JS_AST_ARRAY_PATTERN:
        cb_ascii(b, "[");
        for (uint32_t i = 0; i < n->count; i++) {
            const JsAstNode *e = n->items[i];
            if (i)
                cb_ascii(b, ",");
            if (e->kind == JS_AST_HOLE)
                continue;
            if (e->kind == JS_AST_SPREAD || e->kind == JS_AST_REST) {
                cb_ascii(b, "(...");
                render_expr(b, e->a, depth + 1, false);
                cb_ascii(b, ")");
            } else if (e->kind == JS_AST_DEFAULT) { /* `[x = 1] = ...`: an assignment, its target */
                render_expr(b, e->a, depth + 1, false);
            } else {
                render_expr(b, e, depth + 1, false);
            }
        }
        cb_ascii(b, "]");
        return;
    case JS_AST_OBJECT:
    case JS_AST_OBJECT_PATTERN:
        cb_ascii(b, "{");
        for (uint32_t i = 0; i < n->count; i++)
            cb_intermediate(b);
        cb_ascii(b, "}");
        return;
    case JS_AST_COND:
        cb_intermediate(b);
        cb_intermediate(b);
        cb_intermediate(b);
        return;
    case JS_AST_CALL:
        if (!in_chain && chain_optional(n)) {
            cb_intermediate(b);
            return;
        }
        render_link(b, n->a, depth);
        cb_ascii(b, "(...)");
        return;
    case JS_AST_TAGGED_TEMPLATE:
        render_expr(b, n->a, depth + 1, false);
        cb_ascii(b, "(...)");
        return;
    case JS_AST_MEMBER: {
        if (!in_chain && chain_optional(n)) {
            cb_intermediate(b);
            return;
        }
        render_link(b, n->a, depth);
        bool opt = (n->flags & JS_F_OPTIONAL) != 0;
        if (!(n->flags & JS_F_COMPUTED)) {
            cb_ascii(b, opt ? "?." : ".");
            cb_units(b, n->units, n->len);
            return;
        }
        /* a string as written is a property name: o["a b"] shows as o.a b; one folded from a
         * concatenation is not (o["a" + "b"] shows as o["ab"]) */
        Lit k;
        if ((n->b->kind == JS_AST_STRING || n->b->kind == JS_AST_TEMPLATE) && fold_lit(n->b, &k, 0)) {
            cb_ascii(b, opt ? "?." : ".");
            cb_units(b, k.su, k.sn);
            return;
        }
        cb_ascii(b, opt ? "?.[" : "[");
        render_expr(b, n->b, depth + 1, false);
        cb_ascii(b, "]");
        return;
    }
    case JS_AST_UNARY: {
        const char *t = op_text(n->op);
        if (!t) {
            cb_intermediate(b);
            return;
        }
        cb_ascii(b, "(");
        cb_ascii(b, t);
        render_expr(b, n->a, depth + 1, false);
        cb_ascii(b, ")");
        return;
    }
    case JS_AST_UPDATE:
        cb_ascii(b, "(");
        if (n->flags & JS_F_PREFIX)
            cb_ascii(b, op_text(n->op));
        render_expr(b, n->a, depth + 1, false);
        if (!(n->flags & JS_F_PREFIX))
            cb_ascii(b, op_text(n->op));
        cb_ascii(b, ")");
        return;
    case JS_AST_BINARY:
    case JS_AST_LOGICAL: {
        if (n->op == JS_T_NE || n->op == JS_T_STRICT_NE) { /* !(a == b), as V8 parses it */
            cb_ascii(b, "(!(");
            render_expr(b, n->a, depth + 1, false);
            cb_ascii(b, n->op == JS_T_NE ? " == " : " === ");
            render_expr(b, n->b, depth + 1, false);
            cb_ascii(b, "))");
            return;
        }
        const char *t = op_text(n->op);
        if (!t) {
            cb_intermediate(b);
            return;
        }
        cb_ascii(b, "(");
        if (is_compare(n->op)) {
            render_expr(b, n->a, depth + 1, false);
            cb_ascii(b, " ");
            cb_ascii(b, t);
            cb_ascii(b, " ");
            render_expr(b, n->b, depth + 1, false);
        } else {
            Lit last;
            bool first = true;
            last.kind = LIT_NONE;
            render_nary(b, n, n->op, depth + 1, &last, &first);
            if (last.kind != LIT_NONE)
                cb_lit(b, &last);
        }
        cb_ascii(b, ")");
        return;
    }
    case JS_AST_SEQUENCE:
        cb_ascii(b, "(");
        for (uint32_t i = 0; i < n->count; i++) {
            if (i)
                cb_ascii(b, " , ");
            render_expr(b, n->items[i], depth + 1, false);
        }
        cb_ascii(b, ")");
        return;
    case JS_AST_ASSIGN: /* its target */
        render_expr(b, n->a, depth + 1, false);
        return;
    default: /* a function, `new`, `await`, `import.meta`, `import()` */
        cb_intermediate(b);
        return;
    }
}

/* Records the text of N (rendered as the source shows it) against the instruction about to be
 * emitted at FN->code_len, for that instruction's error: the callee of a CALL/NEW ("o.f is not
 * a function"), the operand of ITER_NEW/ARRAY_SPREAD ("o is not iterable"), the source of a
 * destructuring's first property read ("Cannot destructure property 'a' of 'o'"), the name of
 * a binding read that may still be in its TDZ. N NULL records an empty text, which still marks
 * the instruction (a destructuring with no nameable source). Best effort: on OOM, or for an
 * expression with no readable form, nothing is recorded unless EMPTY_OK. */
static void note_units(JsCompiler *cx, const uint16_t *u, uint32_t n) {
    JsFunctionCell *f = FN;
    if (f->callee_count && f->callees[f->callee_count - 1].off >= f->code_len)
        return; /* one text per instruction */
    if (f->callee_count == f->callee_cap) {
        uint32_t ncap = f->callee_cap ? f->callee_cap * 2 : 16;
        JsCalleeName *nc = js_realloc_raw(cx->vm, f->callees, (size_t)f->callee_cap * sizeof *nc,
                                          (size_t)ncap * sizeof *nc);
        if (!nc)
            return;
        f->callees = nc;
        f->callee_cap = ncap;
    }
    if (f->callee_text_len + n > f->callee_text_cap) {
        uint32_t ncap = f->callee_text_cap ? f->callee_text_cap : 256;
        while (ncap < f->callee_text_len + n)
            ncap *= 2;
        uint16_t *nt = js_realloc_raw(cx->vm, f->callee_text, (size_t)f->callee_text_cap * sizeof *nt,
                                      (size_t)ncap * sizeof *nt);
        if (!nt)
            return;
        f->callee_text = nt;
        f->callee_text_cap = ncap;
    }
    JsCalleeName *e = &f->callees[f->callee_count++];
    e->off = f->code_len;
    e->start = f->callee_text_len;
    e->len = n;
    for (uint32_t i = 0; i < n; i++)
        f->callee_text[f->callee_text_len++] = u[i];
}

static void note_text_as(JsCompiler *cx, const JsAstNode *n, bool empty_ok, bool in_chain) {
    CalleeBuf b;
    b.n = 0;
    b.ok = true;
    b.vm = cx->vm;
    if (n)
        render_expr(&b, n, 0, in_chain);
    if (!n || !b.ok || !b.n) {
        if (empty_ok)
            note_units(cx, NULL, 0);
        return;
    }
    note_units(cx, b.u, b.n);
}

static void note_text(JsCompiler *cx, const JsAstNode *n, bool empty_ok) {
    note_text_as(cx, n, empty_ok, false);
}

/* As note_text for a destructuring's first read, where V8 names the whole value and no property
 * ("Cannot destructure 'null' as it is null."): the text after a leading 0 unit, which marks it */
static void note_whole(JsCompiler *cx, const JsAstNode *n) {
    CalleeBuf b;
    b.n = 0;
    b.ok = true;
    b.vm = cx->vm;
    b.u[b.n++] = 0;
    if (n)
        render_expr(&b, n, 0, false);
    note_units(cx, b.u, b.ok ? b.n : 1);
}

/* The callee of a call: a link of the call's own chain unless parenthesized (`a?.b()` shows as
 * a?.b, `(a?.b)()` as (intermediate value)) */
static void note_callee(JsCompiler *cx, const JsAstNode *callee) {
    note_text_as(cx, callee, false, !(callee->flags & JS_F_PAREN));
}

/* The text of N as note_text renders it into B (left empty when it fails) */
static void render_text(CalleeBuf *b, JsVm *vm, const JsAstNode *n, bool in_chain) {
    b->n = 0;
    b->ok = true;
    b->vm = vm;
    if (n)
        render_expr(b, n, 0, in_chain);
    if (!b->ok)
        b->n = 0;
}

/* A call's spread argument: one unit holding the length of the callee's text, that text, then
 * the spread expression's (either may be empty). V8 names the callee when the iterator's `next`
 * cannot be called (`f is not a function`) and the expression when it is null or undefined. */
static void note_spread_arg(JsCompiler *cx, const JsAstNode *operand, const JsAstNode *callee) {
    CalleeBuf c, o;
    render_text(&c, cx->vm, callee, !(callee->flags & JS_F_PAREN));
    render_text(&o, cx->vm, operand, false);
    uint16_t u[1 + 2 * JS_CALLEE_MAX];
    u[0] = (uint16_t)c.n;
    for (uint32_t i = 0; i < c.n; i++)
        u[1 + i] = c.u[i];
    for (uint32_t i = 0; i < o.n; i++)
        u[1 + c.n + i] = o.u[i];
    note_units(cx, u, 1 + c.n + o.n);
}

/* ---- constants ---- */

static bool const_add(JsCompiler *cx, JsValue v, uint16_t *idx) {
    JsFunctionCell *f = FN;
    if (!js_value_is_cell(v)) { /* dedup immediates only (cells vary) */
        for (uint32_t i = 0; i < f->const_count; i++) {
            if (f->consts[i].bits == v.bits) {
                *idx = (uint16_t)i;
                return true;
            }
        }
    } else if (js_is_string(v)) {
        for (uint32_t i = 0; i < f->const_count; i++) {
            if (f->consts[i].bits == v.bits) { /* interned atoms compare by id */
                *idx = (uint16_t)i;
                return true;
            }
        }
    }
    if (f->const_count >= JS_MAX_CONSTS)
        return cerr(cx, 0, "too many constants");
    if (f->const_count == f->const_cap) {
        uint32_t ncap = f->const_cap ? f->const_cap * 2 : 16;
        JsValue *nc = js_realloc_raw(cx->vm, f->consts,
                                     (size_t)f->const_cap * sizeof(JsValue),
                                     (size_t)ncap * sizeof(JsValue));
        if (!nc)
            return cerr(cx, 0, "out of memory");
        f->consts = nc;
        f->const_cap = ncap;
    }
    *idx = (uint16_t)f->const_count;
    f->consts[f->const_count++] = v;
    return true;
}

static bool atom_const(JsCompiler *cx, const uint16_t *units, uint32_t len,
                       uint32_t pos, uint16_t *idx) {
    JsValue a = js_atom(cx->vm, units, len);
    if (!js_is_string(a))
        return cerr(cx, pos, "out of memory");
    return const_add(cx, a, idx);
}

static bool emit_const_value(JsCompiler *cx, JsValue v, uint32_t pos) {
    uint16_t idx;
    if (!const_add(cx, v, &idx))
        return false;
    (void)pos;
    return emit_op_u16(cx, JS_OP_CONST, idx, +1);
}

static bool emit_number(JsCompiler *cx, double d, uint32_t pos) {
    return emit_const_value(cx, js_number(d), pos);
}

static bool emit_string_const(JsCompiler *cx, const uint16_t *units, uint32_t len,
                              uint32_t pos) {
    JsValue s = js_atom(cx->vm, units, len);
    if (!js_is_string(s))
        return cerr(cx, pos, "out of memory");
    return emit_const_value(cx, s, pos);
}

/* ---- locals & scopes ---- */

typedef struct JsScopeMark {
    uint32_t local_count;
    uint16_t slot_count;
} JsScopeMark;

static bool units_equal(const uint16_t *a, uint32_t alen, const uint16_t *b,
                        uint32_t blen) {
    return alen == blen && (alen == 0 || memcmp(a, b, alen * sizeof(uint16_t)) == 0);
}

static JsScopeMark scope_enter(JsCompiler *cx) {
    JsScopeMark m = {cx->cur->local_count, cx->cur->slot_count};
    cx->cur->scope_depth++;
    return m;
}

/* Sets slots FROM up to TO to undefined: one UNDEFINED, a SET_LOCAL each, the last fused with
 * the POP */
static bool emit_clear_slots(JsCompiler *cx, uint16_t from, uint16_t to) {
    if (from >= to)
        return true;
    if (!emit_op(cx, JS_OP_UNDEFINED, +1))
        return false;
    for (uint16_t s = from; s < to; s++)
        if (!emit_op_u16(cx, JS_OP_SET_LOCAL, s, 0))
            return false;
    return emit_op(cx, JS_OP_POP, -1);
}

/* Emits CLOSE_UPVALS if any local being discarded was captured; then, with CLEAR, sets the
 * scope's slots to undefined, so that what they held is not kept alive by a frame that goes on
 * (the next scope to take a slot is not there yet, and maybe never). A scope left by a jump is
 * cleared where the jump lands: see JsRegion. Without CLEAR: a function's or a module's body,
 * which returns next, and a loop's body, cleared once when the loop ends rather than each time
 * round. */
static bool scope_leave_ex(JsCompiler *cx, JsScopeMark m, bool clear) {
    JsFuncState *fs = cx->cur;
    fs->scope_depth--;
    bool captured = false;
    for (uint32_t i = m.local_count; i < fs->local_count; i++) {
        if (fs->locals[i].captured) {
            captured = true;
            break;
        }
    }
    uint16_t used = fs->slot_count;
    fs->local_count = m.local_count;
    fs->slot_count = m.slot_count;
    /* The function-wide scratch slot is allocated on demand via slot_count++.
     * If it was allocated inside the scope now being left, its slot index is
     * reclaimed here and a sibling scope's local would reuse it — so drop the
     * cache and let the next scratch use re-allocate above the live locals. */
    if (fs->scratch_slot >= (int)m.slot_count)
        fs->scratch_slot = -1;
    if (captured && !emit_op_u16(cx, JS_OP_CLOSE_UPVALS, m.slot_count, 0))
        return false;
    return !clear || emit_clear_slots(cx, m.slot_count, used);
}

static bool scope_leave(JsCompiler *cx, JsScopeMark m) {
    return scope_leave_ex(cx, m, true);
}

static JsRegion region_begin(JsFuncState *fs) {
    JsRegion r = {fs->slot_count, fs->slot_hw, fs->captures};
    fs->slot_hw = fs->slot_count;
    return r;
}

/* The end of R's code: the most slots it used */
static uint16_t region_end(JsFuncState *fs, JsRegion r) {
    uint16_t hw = fs->slot_hw;
    if (r.hw_saved > hw)
        fs->slot_hw = r.hw_saved;
    return hw;
}

/* Where a jump out of R lands (and its own end, where this does nothing it needs): the upvalues
 * of its slots are closed while they still hold their values, then the slots are cleared */
static bool region_exit(JsCompiler *cx, JsRegion r, uint16_t hw) {
    if (cx->cur->captures != r.captures && !emit_op_u16(cx, JS_OP_CLOSE_UPVALS, r.floor, 0))
        return false;
    return emit_clear_slots(cx, r.floor, hw);
}

/* REPL top-level scope: declarations here become persistent globals. */
static bool is_repl_top(JsCompiler *cx) {
    return cx->repl && cx->cur->is_module && cx->cur->scope_depth == 1;
}

static int resolve_local_in(JsFuncState *fs, const uint16_t *name, uint32_t len) {
    for (uint32_t i = fs->local_count; i-- > 0;) {
        if (units_equal(fs->locals[i].name, fs->locals[i].len, name, len)) {
            if ((int)i == fs->arguments_local)
                fs->uses_arguments = true;
            return (int)i;
        }
    }
    return -1;
}

static bool declare_local(JsCompiler *cx, const uint16_t *name, uint32_t len,
                          bool is_const, uint32_t pos, uint32_t scope_floor,
                          uint16_t *slot_out) {
    JsFuncState *fs = cx->cur;
    /* a function body's let/const also may not take a parameter's name, a scope out */
    for (uint32_t i = cx->body_lexical ? 0 : scope_floor; len && i < fs->local_count; i++) {
        if (i < scope_floor && !fs->locals[i].is_param)
            continue;
        /* unnamed slots (destructuring parameters) never clash */
        if (!units_equal(fs->locals[i].name, fs->locals[i].len, name, len))
            continue;
        /* the parser reports every clash (as V8 does, where it reads the second name), so one
         * here is the compiler's own mistake */
        return cerr(cx, pos, js_compile_error_fmt(cx->vm, "internal: '%U' declared twice", name, len));
    }
    if (fs->slot_count >= JS_MAX_LOCALS)
        return cerr(cx, pos, "too many local variables");
    if (fs->local_count == fs->local_cap) {
        uint32_t ncap = fs->local_cap ? fs->local_cap * 2 : 16;
        JsLocalVar *nl = js_arena_alloc(&cx->arena, (size_t)ncap * sizeof *nl);
        if (!nl)
            return cerr(cx, pos, "out of memory");
        if (fs->local_count)
            memcpy(nl, fs->locals, fs->local_count * sizeof *nl);
        fs->locals = nl;
        fs->local_cap = ncap;
    }
    JsLocalVar *v = &fs->locals[fs->local_count++];
    v->name = name;
    v->len = len;
    v->slot = fs->slot_count++;
    v->is_const = is_const;
    v->captured = false;
    v->pending = false;
    v->tdz_anywhere = false;
    v->is_param = cx->binding_params;
    v->pos = pos;
    if (fs->slot_count > fs->slot_max)
        fs->slot_max = fs->slot_count;
    if (fs->slot_count > fs->slot_hw)
        fs->slot_hw = fs->slot_count;
    if (slot_out)
        *slot_out = v->slot;
    return true;
}

static bool get_scratch(JsCompiler *cx, uint16_t *slot) {
    JsFuncState *fs = cx->cur;
    if (fs->scratch_slot < 0) {
        if (fs->slot_count >= JS_MAX_LOCALS)
            return cerr(cx, 0, "too many local variables");
        fs->scratch_slot = fs->slot_count++;
        if (fs->slot_count > fs->slot_max)
            fs->slot_max = fs->slot_count;
        if (fs->slot_count > fs->slot_hw)
            fs->slot_hw = fs->slot_count;
    }
    *slot = (uint16_t)fs->scratch_slot;
    return true;
}

/* ---- upvalue resolution ---- */

static int upval_add(JsCompiler *cx, JsFuncState *fs, uint16_t idx, bool from_local,
                     const uint16_t *name, uint32_t len, bool is_const) {
    JsFunctionCell *f = fs->fn;
    for (uint16_t i = 0; i < f->n_upvals; i++) {
        if (f->upvals[i].idx == idx && f->upvals[i].from_local == from_local)
            return i;
    }
    if (f->n_upvals == f->upval_cap) {
        uint16_t ncap = f->upval_cap ? f->upval_cap * 2 : 8;
        JsUpvalDesc *nd = js_realloc_raw(cx->vm, f->upvals,
                                         (size_t)f->upval_cap * sizeof(JsUpvalDesc),
                                         (size_t)ncap * sizeof(JsUpvalDesc));
        JsUpName *nn = js_arena_alloc(&cx->arena, (size_t)ncap * sizeof(JsUpName));
        if (!nd || !nn) {
            cerr(cx, 0, "out of memory");
            return -1;
        }
        if (f->n_upvals) {
            memcpy(nn, fs->upnames, f->n_upvals * sizeof(JsUpName));
        }
        f->upvals = nd;
        fs->upnames = nn;
        f->upval_cap = ncap;
        fs->upname_cap = ncap;
    }
    f->upvals[f->n_upvals].idx = idx;
    f->upvals[f->n_upvals].from_local = from_local ? 1 : 0;
    fs->upnames[f->n_upvals].name = name;
    fs->upnames[f->n_upvals].len = len;
    fs->upnames[f->n_upvals].is_const = is_const;
    return f->n_upvals++;
}

/* Returns upvalue index in fs capturing `name`, or -1. */
static int resolve_upvalue(JsCompiler *cx, JsFuncState *fs, const uint16_t *name,
                           uint32_t len, bool *is_const_out) {
    if (!fs->parent)
        return -1;
    int local = resolve_local_in(fs->parent, name, len);
    if (local >= 0) {
        fs->parent->locals[local].captured = true;
        fs->parent->captures++;
        *is_const_out = fs->parent->locals[local].is_const;
        return upval_add(cx, fs, fs->parent->locals[local].slot, true, name, len,
                         *is_const_out);
    }
    int up = resolve_upvalue(cx, fs->parent, name, len, is_const_out);
    if (up >= 0)
        return upval_add(cx, fs, (uint16_t)up, false, name, len, *is_const_out);
    return -1;
}

/* ---- declaration pre-scan ---- */

static JsModBinding *resolve_module_binding(JsCompiler *cx, const uint16_t *name,
                                            uint32_t len);

static bool pattern_declare(JsCompiler *cx, const JsAstNode *pat, bool is_const,
                            uint32_t scope_floor, bool tdz) {
    switch ((JsAstKind)pat->kind) {
    case JS_AST_IDENT: {
        /* REPL top-level: the binding is a persistent global, not a local */
        if (is_repl_top(cx))
            return true;
        /* module-top-level exported names live in the exports object, not a
         * local slot — skip declaring them here (SET_EXPORT initializes). */
        if (cx->module && cx->cur->is_module) {
            JsModBinding *b = resolve_module_binding(cx, pat->units, pat->len);
            if (b && b->kind == JS_MB_EXPORT)
                return true;
        }
        uint16_t slot;
        if (!declare_local(cx, pat->units, pat->len, is_const, pat->pos,
                           scope_floor, &slot))
            return false;
        cx->cur->locals[cx->cur->local_count - 1].pending = tdz;
        return tdz ? emit_op_u16(cx, JS_OP_TDZ, slot, 0) : true;
    }
    case JS_AST_DEFAULT:
        return pattern_declare(cx, pat->a, is_const, scope_floor, tdz);
    case JS_AST_ARRAY_PATTERN:
        for (uint32_t i = 0; i < pat->count; i++) {
            const JsAstNode *el = pat->items[i];
            if (el->kind == JS_AST_HOLE)
                continue;
            if (el->kind == JS_AST_REST) {
                if (!pattern_declare(cx, el->a, is_const, scope_floor, tdz))
                    return false;
                continue;
            }
            if (!pattern_declare(cx, el, is_const, scope_floor, tdz))
                return false;
        }
        return true;
    case JS_AST_OBJECT_PATTERN:
        for (uint32_t i = 0; i < pat->count; i++) {
            const JsAstNode *prop = pat->items[i];
            if (prop->kind == JS_AST_REST) {
                if (!pattern_declare(cx, prop->a, is_const, scope_floor, tdz))
                    return false;
                continue;
            }
            if (!pattern_declare(cx, prop->b, is_const, scope_floor, tdz))
                return false;
        }
        return true;
    default:
        return cerr(cx, pat->pos, "invalid binding pattern");
    }
}

/* `export default function name() {}`: the declaration's FUNC_EXPR when it has a name, which it
 * binds in the module like any function declaration; else NULL. */
static const JsAstNode *named_default_decl(const JsAstNode *s) {
    if (s->kind == JS_AST_EXPORT_DEFAULT && (s->flags & JS_F_DEFAULT_DECL) && s->a && s->a->len)
        return s->a;
    return NULL;
}

/* Hoists let/const (TDZ) and function-declaration names for one block. */
static bool prescan_declarations(JsCompiler *cx, JsAstNode *const *stmts,
                                 uint32_t count, uint32_t scope_floor) {
    for (uint32_t i = 0; i < count; i++) {
        const JsAstNode *s = stmts[i];
        /* unwrap `export <decl>` */
        if (s->kind == JS_AST_EXPORT_NAMED && s->a)
            s = s->a;
        if (named_default_decl(s) && cx->module && cx->cur->is_module)
            continue; /* the export binding `default` (analyze_module), not a local */
        if (s->kind == JS_AST_LET_DECL) {
            /* the body's own block (a function declaration there may take a parameter's name,
             * as a `var` could) */
            cx->body_lexical = !cx->cur->is_module && cx->cur->scope_depth == 1;
            bool ok = true;
            for (uint32_t d = 0; ok && d < s->count; d++)
                ok = pattern_declare(cx, s->items[d]->a, (s->flags & JS_F_CONST) != 0, scope_floor, true);
            cx->body_lexical = false;
            if (!ok)
                return false;
        } else if (s->kind == JS_AST_FUNC_DECL) {
            /* REPL top-level function -> persistent global (not a local) */
            if (is_repl_top(cx))
                continue;
            /* exported functions become export bindings, not locals */
            if (cx->module && cx->cur->is_module) {
                JsModBinding *b = resolve_module_binding(cx, s->units, s->len);
                if (b && b->kind == JS_MB_EXPORT)
                    continue;
            }
            /* at the top of a function's body a function is a var: a second one of that name
             * is the same binding, which the later one sets (hoist_functions, in source order) */
            if (!cx->cur->is_module && cx->cur->scope_depth == 1) {
                int idx = resolve_local_in(cx->cur, s->units, s->len);
                if (idx >= (int)scope_floor)
                    continue;
            }
            uint16_t slot;
            if (!declare_local(cx, s->units, s->len, false, s->pos, scope_floor, &slot))
                return false;
        }
    }
    return true;
}

/* ---- loops / finally exit ---- */

static JsLoopInfo *loop_push(JsCompiler *cx, bool is_loop, const JsAstNode *labels, uint32_t nlabels) {
    JsFuncState *fs = cx->cur;
    if (fs->loop_count >= JS_MAX_LOOPS) {
        cerr(cx, 0, "loops nested too deeply");
        return NULL;
    }
    JsLoopInfo *l = &fs->loops[fs->loop_count++];
    memset(l, 0, sizeof *l);
    l->is_loop = is_loop;
    l->labels = labels;
    l->nlabels = nlabels;
    l->entry_depth = fs->depth;
    l->continue_depth = fs->depth;
    l->continue_target = 0xFFFFFFFF;
    l->cleanup_floor = fs->cleanup_count;
    l->continue_floor = fs->cleanup_count;
    l->loopvar_slot = -1;
    l->region = region_begin(fs);
    return l;
}

static bool patch_list_add(JsCompiler *cx, JsPatchList *pl, uint32_t off) {
    if (pl->count == pl->cap) {
        uint32_t ncap = pl->cap ? pl->cap * 2 : 8;
        uint32_t *no = js_arena_alloc(&cx->arena, (size_t)ncap * sizeof *no);
        if (!no)
            return cerr(cx, 0, "out of memory");
        if (pl->count)
            memcpy(no, pl->offs, pl->count * sizeof *no);
        pl->offs = no;
        pl->cap = ncap;
    }
    pl->offs[pl->count++] = off;
    return true;
}

static bool loop_pop_patch_breaks(JsCompiler *cx, JsLoopInfo *l) {
    for (uint32_t i = 0; i < l->breaks.count; i++)
        patch_here(cx, l->breaks.offs[i]);
    cx->cur->loop_count--;
    return region_exit(cx, l->region, region_end(cx->cur, l->region));
}

static bool loop_has_label(const JsLoopInfo *l, const uint16_t *label, uint32_t len) {
    const JsAstNode *n = l->labels;
    for (uint32_t i = 0; i < l->nlabels; i++, n = n->a) {
        if (units_equal(n->units, n->len, label, len))
            return true;
    }
    return false;
}

static JsLoopInfo *find_loop(JsCompiler *cx, const uint16_t *label, uint32_t len,
                             bool need_loop) {
    JsFuncState *fs = cx->cur;
    for (int i = fs->loop_count; i-- > 0;) {
        JsLoopInfo *l = &fs->loops[i];
        if (need_loop && !l->is_loop)
            continue;
        if (!label) {
            if (l->is_label_only)
                continue;
            return l;
        }
        if (loop_has_label(l, label, len))
            return l;
    }
    return NULL;
}

/* Pops the operand stack down to TO_DEPTH; with KEEP the value on top stays on top of it. The
 * depth follows: an exit path's caller puts it back for the code after the jump. */
static bool emit_pops_to(JsCompiler *cx, int to_depth, bool keep) {
    while (cx->cur->depth > to_depth + (keep ? 1 : 0)) {
        if ((keep && !emit_op(cx, JS_OP_SWAP, 0)) || !emit_op(cx, JS_OP_POP, -1))
            return false;
    }
    return true;
}

/* A GOSUB to a finally body not yet emitted, its operand added to PL */
static bool emit_gosub(JsCompiler *cx, JsPatchList *pl) {
    if (!emit_op(cx, JS_OP_GOSUB, 0)) /* GOSUB balances via RET_SUB */
        return false;
    uint32_t off = FN->code_len;
    return emit_u32(cx, 0xFFFFFFFF) && patch_list_add(cx, pl, off);
}

/* Unwinds the cleanups [floor, cleanup_count) for an exit, innermost first, popping the operand
 * stack down to each as it goes; KEEP: a return's value is on top and stays there. The depth
 * follows (see emit_pops_to). */
static bool emit_cleanups(JsCompiler *cx, int floor, bool keep) {
    JsFuncState *fs = cx->cur;
    for (int i = fs->cleanup_count; i-- > floor;) {
        JsCleanup *c = &fs->cleanups[i];
        if (!emit_pops_to(cx, c->depth, keep))
            return false;
        for (int h = 0; h < c->handlers; h++) {
            if (!emit_op(cx, JS_OP_TRY_POP, 0))
                return false;
        }
        if (c->kind == CLEANUP_ITER) {
            if (!emit_op(cx, keep ? JS_OP_ITER_CLOSE_KEEP : JS_OP_ITER_CLOSE, -2))
                return false;
        } else if (c->has_finally) {
            /* [pending]: the value returned through it, or nothing */
            if ((!keep && !emit_op(cx, JS_OP_UNDEFINED, +1)) || !emit_gosub(cx, &c->gosubs) ||
                (!keep && !emit_op(cx, JS_OP_POP, -1)))
                return false;
        }
    }
    return true;
}

/* Pushes a cleanup (zeroed); NULL when they nest too deep */
/* A cleanup for the statement beginning here, at the current depth, with one handler. */
static JsCleanup *cleanup_push(JsCompiler *cx, uint32_t pos, uint8_t kind) {
    JsFuncState *fs = cx->cur;
    if (fs->cleanup_count >= JS_MAX_CLEANUPS) {
        cerr(cx, pos, kind == CLEANUP_TRY ? "try/finally nested too deeply" : "for-of nested too deeply");
        return NULL;
    }
    JsCleanup *c = &fs->cleanups[fs->cleanup_count++];
    memset(c, 0, sizeof *c);
    c->kind = kind;
    c->handlers = 1;
    c->depth = fs->depth;
    return c;
}

/* ---- identifiers ---- */

/* Finds a module-level binding (export/import) by local name, or NULL. */
static JsModBinding *resolve_module_binding(JsCompiler *cx, const uint16_t *name,
                                            uint32_t len) {
    for (uint32_t i = 0; i < cx->mbind_count; i++) {
        if (units_equal(cx->mbind[i].name, cx->mbind[i].len, name, len))
            return &cx->mbind[i];
    }
    return NULL;
}

/* Emits access to a module binding; returns 0 not-a-binding, 1 emitted, -1 error. */
static int emit_module_load(JsCompiler *cx, const JsAstNode *n) {
    JsModBinding *b = resolve_module_binding(cx, n->units, n->len);
    if (!b)
        return 0;
    /* A TDZ error names the binding as the source does: the export's own name serves unless
     * the local name differs (`export { a as b }`); an import is always named by its local
     * name, since linking may rename what it reads. */
    if (b->kind == JS_MB_EXPORT) {
        uint16_t c;
        if (!atom_const(cx, b->export_name, b->export_len, n->pos, &c))
            return -1;
        if (!units_equal(b->name, b->len, b->export_name, b->export_len))
            note_units(cx, n->units, n->len);
        return emit_op_u16(cx, JS_OP_GET_EXPORT, c, +1) ? 1 : -1;
    }
    if (b->kind == JS_MB_IMPORT_NS)
        return emit_op_u16(cx, JS_OP_IMPORT_NS, b->import_index, +1) ? 1 : -1;
    note_units(cx, n->units, n->len);
    return emit_op_u16(cx, JS_OP_GET_IMPORT, b->import_index, +1) ? 1 : -1;
}

/* Writes the value on the stack to every name a local is exported as (`export let a` and
 * `export { a as b }` are two names of one binding); `op` is INIT_EXPORT for the declaration's
 * own write, SET_EXPORT for an assignment. Returns 0 if `name` is not an exported binding. */
static int emit_export_writes(JsCompiler *cx, const uint16_t *name, uint32_t len, uint32_t pos,
                              uint8_t op) {
    int n = 0;
    for (uint32_t i = 0; i < cx->mbind_count; i++) {
        JsModBinding *b = &cx->mbind[i];
        if (b->kind != JS_MB_EXPORT || !units_equal(b->name, b->len, name, len))
            continue;
        uint16_t c;
        if (!atom_const(cx, b->export_name, b->export_len, pos, &c))
            return -1;
        if (op == JS_OP_SET_EXPORT && !units_equal(b->name, b->len, b->export_name, b->export_len))
            note_units(cx, name, len);
        if (!emit_op_u16(cx, op, c, 0))
            return -1;
        n = 1;
    }
    return n;
}

static int emit_module_store(JsCompiler *cx, const JsAstNode *target) {
    JsModBinding *b = resolve_module_binding(cx, target->units, target->len);
    if (!b)
        return 0;
    /* an import: a TypeError when the assignment runs, as in V8 */
    if (b->kind != JS_MB_EXPORT)
        return emit_op(cx, JS_OP_THROW_CONST_ASSIGN, 0) ? 1 : -1;
    /* a const: the same, after the TDZ check that comes first */
    if (b->is_const) {
        int m = emit_module_load(cx, target);
        if (m <= 0)
            return m;
        return emit_op(cx, JS_OP_POP, -1) && emit_op(cx, JS_OP_THROW_CONST_ASSIGN, 0) ? 1 : -1;
    }
    return emit_export_writes(cx, target->units, target->len, target->pos, JS_OP_SET_EXPORT);
}

/* Whether the binding NAME resolves to is a let/const whose declaration has not been compiled
 * yet: a read of it here may come before it is initialized. Once the declaration is compiled,
 * any later read in the source (and any closure made after it) sees it initialized, except a
 * fall-through between switch cases, which the error words without the name. */
static bool binding_pending(JsFuncState *fs, const uint16_t *name, uint32_t len) {
    for (; fs; fs = fs->parent) {
        int i = resolve_local_in(fs, name, len);
        if (i >= 0)
            return fs->locals[i].pending || fs->locals[i].tdz_anywhere;
    }
    return false;
}

/* A name's value, with no position of its own: what V8's BuildVariableLoad emits (the old value
 * of a compound assignment or of ++ and --) */
static bool load_ident(JsCompiler *cx, const JsAstNode *n) {
    int idx = resolve_local_in(cx->cur, n->units, n->len);
    if (idx >= 0) {
        if (cx->cur->locals[idx].pending || cx->cur->locals[idx].tdz_anywhere) {
            note_units(cx, n->units, n->len);
            cx->cur->load_checked = true;
        }
        return emit_op_u16(cx, JS_OP_GET_LOCAL, cx->cur->locals[idx].slot, +1);
    }
    bool is_const;
    int up = resolve_upvalue(cx, cx->cur, n->units, n->len, &is_const);
    if (cx->err_msg)
        return false;
    if (up >= 0) {
        if (binding_pending(cx->cur->parent, n->units, n->len)) {
            note_units(cx, n->units, n->len);
            cx->cur->load_checked = true;
        }
        return emit_op_u16(cx, JS_OP_GET_UPVAL, (uint16_t)up, +1);
    }
    if (cx->module) {
        int m = emit_module_load(cx, n);
        if (m != 0)
            return m > 0;
    }
    uint16_t c;
    if (!atom_const(cx, n->units, n->len, n->pos, &c))
        return false;
    /* REPL: names not otherwise bound resolve to the lexical scope, else global */
    return emit_op_u16(cx, cx->repl ? JS_OP_GET_LEXICAL : JS_OP_GET_GLOBAL, c, +1);
}

/* A name read as an expression (V8's VisitVariableProxy): placed at the name */
static bool compile_ident_load(JsCompiler *cx, const JsAstNode *n) {
    expr_pos(cx, n->pos);
    return load_ident(cx, n);
}

/* A store to a name; the caller places it (an assignment at its operator) */
static bool compile_ident_store(JsCompiler *cx, const JsAstNode *target) {
    /* A write that may come before the declaration has run (see binding_pending) is checked:
     * in the TDZ it is a ReferenceError, which V8 reports before a const's TypeError. */
    int idx = resolve_local_in(cx->cur, target->units, target->len);
    if (idx >= 0) {
        JsLocalVar *v = &cx->cur->locals[idx];
        bool maybe_tdz = v->pending || v->tdz_anywhere;
        if (maybe_tdz)
            note_units(cx, target->units, target->len);
        cx->cur->load_checked = maybe_tdz;
        if (v->is_const)
            return (!maybe_tdz || (emit_op_u16(cx, JS_OP_GET_LOCAL, v->slot, +1) &&
                                   emit_op(cx, JS_OP_POP, -1))) &&
                   emit_op(cx, JS_OP_THROW_CONST_ASSIGN, 0);
        return emit_op_u16(cx, maybe_tdz ? JS_OP_SET_LOCAL_CHECKED : JS_OP_SET_LOCAL, v->slot, 0);
    }
    bool is_const;
    int up = resolve_upvalue(cx, cx->cur, target->units, target->len, &is_const);
    if (cx->err_msg)
        return false;
    if (up >= 0) {
        bool maybe_tdz = binding_pending(cx->cur->parent, target->units, target->len);
        if (maybe_tdz)
            note_units(cx, target->units, target->len);
        cx->cur->load_checked = maybe_tdz;
        if (is_const)
            return (!maybe_tdz || (emit_op_u16(cx, JS_OP_GET_UPVAL, (uint16_t)up, +1) &&
                                   emit_op(cx, JS_OP_POP, -1))) &&
                   emit_op(cx, JS_OP_THROW_CONST_ASSIGN, 0);
        return emit_op_u16(cx, maybe_tdz ? JS_OP_SET_UPVAL_CHECKED : JS_OP_SET_UPVAL,
                           (uint16_t)up, 0);
    }
    if (cx->module) {
        int m = emit_module_store(cx, target);
        if (m != 0)
            return m > 0;
    }
    uint16_t c;
    if (!atom_const(cx, target->units, target->len, target->pos, &c))
        return false;
    return emit_op_u16(cx, cx->repl ? JS_OP_SET_LEXICAL : JS_OP_SET_GLOBAL, c, 0);
}

/* ---- member chains (optional chaining aware) ---- */

static bool compile_call_link(JsCompiler *cx, const JsAstNode *n, JsPatchList *opt);
static bool compile_member_chain(JsCompiler *cx, const JsAstNode *n, JsPatchList *opt);
static bool compile_method_callee(JsCompiler *cx, const JsAstNode *callee, JsPatchList *opt);

/* The object or callee of a link in an optional chain: a member or a call that goes on with the
 * same chain (its short-circuits jump to OPT's end), or anything else as an expression of its own.
 * Parentheses end a chain: `(a?.b).c` reads `c` of undefined, and `(a?.b)()` calls it. */
static bool compile_chain_part(JsCompiler *cx, const JsAstNode *n, JsPatchList *opt) {
    if (!(n->flags & JS_F_PAREN)) {
        if (n->kind == JS_AST_MEMBER)
            return compile_member_chain(cx, n, opt);
        if (n->kind == JS_AST_CALL)
            return compile_call_link(cx, n, opt);
    }
    return compile_expr(cx, n);
}

static bool compile_member_chain(JsCompiler *cx, const JsAstNode *n,
                                 JsPatchList *opt) {
    if (n->kind != JS_AST_MEMBER)
        return compile_expr(cx, n);
    if (!compile_chain_part(cx, n->a, opt))
        return false;
    if (n->flags & JS_F_OPTIONAL) {
        uint32_t patch;
        if (!emit_jump(cx, JS_OP_OPT_CHAIN, 0, &patch) ||
            !patch_list_add(cx, opt, patch))
            return false;
    }
    if (n->flags & JS_F_COMPUTED) {
        if (!compile_expr(cx, n->b))
            return false;
        expr_pos(cx, member_pos(n)); /* V8's: the property */
        return emit_op(cx, JS_OP_GET_PROP, -1);
    }
    uint16_t c;
    if (!atom_const(cx, n->units, n->len, n->pos, &c))
        return false;
    expr_pos(cx, member_pos(n));
    return emit_op_u16(cx, JS_OP_GET_PROP_ATOM, c, 0);
}

static bool compile_member_expr(JsCompiler *cx, const JsAstNode *n) {
    JsPatchList opt = {0};
    if (!compile_member_chain(cx, n, &opt))
        return false;
    for (uint32_t i = 0; i < opt.count; i++)
        patch_here(cx, opt.offs[i]);
    return true;
}

static bool compile_member_target_base(JsCompiler *cx, const JsAstNode *m) {
    if (!compile_expr(cx, m->a))
        return false;
    if (m->flags & JS_F_COMPUTED)
        return compile_expr(cx, m->b);
    return true;
}

/* ---- patterns ---- */

static bool compile_pattern_default(JsCompiler *cx, const JsAstNode *def,
                                    bool declaring) {
    uint32_t skip;
    if (!emit_op(cx, JS_OP_DUP, +1) || !emit_op(cx, JS_OP_UNDEFINED, +1) ||
        !emit_op(cx, JS_OP_STRICT_EQ, -1) ||
        !emit_jump(cx, JS_OP_JUMP_IF_FALSE, -1, &skip))
        return false;
    if (!emit_op(cx, JS_OP_POP, -1))
        return false;
    if (def->a->kind == JS_AST_IDENT ? !compile_named_value(cx, def->b, def->a->units, def->a->len)
                                     : !compile_expr(cx, def->b))
        return false;
    patch_here(cx, skip);
    return compile_pattern_store(cx, def->a, declaring);
}

/* Emits the initializing write of an exported binding (bypasses const). */
static int emit_module_init(JsCompiler *cx, const JsAstNode *tgt) {
    JsModBinding *b = resolve_module_binding(cx, tgt->units, tgt->len);
    if (!b || b->kind != JS_MB_EXPORT)
        return 0;
    return emit_export_writes(cx, tgt->units, tgt->len, tgt->pos, JS_OP_INIT_EXPORT);
}

static bool store_target(JsCompiler *cx, const JsAstNode *tgt, bool declaring) {
    if (declaring) {
        int idx = resolve_local_in(cx->cur, tgt->units, tgt->len);
        if (idx < 0) {
            /* REPL top-level declaration -> persistent lexical binding */
            if (is_repl_top(cx)) {
                uint16_t c;
                if (!atom_const(cx, tgt->units, tgt->len, tgt->pos, &c))
                    return false;
                return emit_op_u16(cx, JS_OP_DEFINE_LEXICAL, c, 0) &&
                       emit8(cx, cx->decl_const ? 1 : 0) && emit_op(cx, JS_OP_POP, -1);
            }
            /* an exported top-level binding: initialize the export */
            if (cx->module && cx->cur->is_module) {
                int m = emit_module_init(cx, tgt);
                if (m > 0)
                    return emit_op(cx, JS_OP_POP, -1);
                if (m < 0)
                    return false;
            }
            return cerr(cx, tgt->pos, "internal: undeclared binding");
        }
        cx->cur->locals[idx].pending = false;
        return emit_op_u16(cx, JS_OP_SET_LOCAL, cx->cur->locals[idx].slot, 0) &&
               emit_op(cx, JS_OP_POP, -1);
    }
    expr_pos(cx, tgt->pos);
    if (!compile_ident_store(cx, tgt))
        return false;
    return emit_op(cx, JS_OP_POP, -1);
}

/* An assignment element whose target (under a default) is a member expression has that target's
 * object and computed key evaluated first, as the spec does (before the iterator steps, and
 * before a default), into hidden locals that compile_pattern_store then stores through. *ACTIVE
 * says whether it did; pre_member_end undoes it. */
static bool pre_member_begin(JsCompiler *cx, const JsAstNode *el, bool declaring, JsScopeMark *sm,
                             JsPreMember *saved, bool *active) {
    *active = false;
    const JsAstNode *mem = el->kind == JS_AST_DEFAULT ? el->a : el;
    if (declaring || mem->kind != JS_AST_MEMBER)
        return true;
    *saved = cx->pre_member;
    *sm = scope_enter(cx);
    *active = true;
    JsPreMember pm = {mem, 0, 0, 0};
    if (!declare_local(cx, NULL, 0, false, mem->pos, sm->local_count, &pm.obj) ||
        !compile_expr(cx, mem->a) || !emit_op_u16(cx, JS_OP_SET_LOCAL, pm.obj, 0) ||
        !emit_op(cx, JS_OP_POP, -1))
        return false;
    if (mem->flags & JS_F_COMPUTED) {
        if (!declare_local(cx, NULL, 0, false, mem->pos, sm->local_count, &pm.key) ||
            !compile_expr(cx, mem->b) || !emit_op_u16(cx, JS_OP_SET_LOCAL, pm.key, 0) ||
            !emit_op(cx, JS_OP_POP, -1))
            return false;
    }
    pm.at = cx->cur->last_expr_pos;
    cx->pre_member = pm;
    return true;
}

static bool pre_member_end(JsCompiler *cx, bool active, JsScopeMark sm, JsPreMember saved) {
    if (!active)
        return true;
    cx->pre_member = saved;
    return scope_leave(cx, sm);
}

/* Whether storing into an element of array pattern PAT can throw, which a declared name or a
 * hole cannot */
static bool pattern_may_throw(const JsAstNode *pat, bool declaring) {
    for (uint32_t i = 0; i < pat->count; i++) {
        const JsAstNode *el = pat->items[i];
        if (el->kind == JS_AST_REST)
            el = el->a;
        if (el->kind == JS_AST_HOLE)
            continue;
        if (el->kind != JS_AST_IDENT || !declaring)
            return true;
    }
    return false;
}

static bool compile_pattern_store(JsCompiler *cx, const JsAstNode *pat,
                                  bool declaring) {
    const JsAstNode *src = cx->pattern_src; /* only the outermost pattern has one */
    cx->pattern_src = NULL;
    /* V8 words a failure in a nested pattern as a plain property read */
    bool outer = cx->cur->pattern_depth == 0;
    switch ((JsAstKind)pat->kind) {
    case JS_AST_IDENT:
        return store_target(cx, pat, declaring);
    case JS_AST_MEMBER: {
        if (declaring)
            return cerr(cx, pat->pos, "invalid binding pattern");
        /* V8 gives a pattern's store no position of its own: it shows the last expression
         * position set while its object and key were evaluated (`p` in `[p.x] = a`, `n` in
         * `[p.n.y] = a`, `k` in `[p[k]] = a`). A for-of statement's own target is placed at its
         * property as a statement before its object is evaluated, which a later position
         * replaces in turn (`x` in `for (o.x of a)`, but `n` in `for (o.n.y of a)`). */
        bool for_of = cx->for_of_target == pat;
        cx->for_of_target = NULL;
        if (cx->pre_member.node == pat) {
            /* its object and key were evaluated already (pre_member_begin) */
            JsPreMember pm = cx->pre_member;
            cx->pre_member.node = NULL;
            if (pat->flags & JS_F_COMPUTED) {
                if (!emit_op_u16(cx, JS_OP_GET_LOCAL, pm.obj, +1) ||
                    !emit_op_u16(cx, JS_OP_GET_LOCAL, pm.key, +1) || !emit_op(cx, JS_OP_ROT3, 0) ||
                    (expr_pos(cx, pm.at), !emit_op(cx, JS_OP_SET_PROP, -2)))
                    return false;
            } else {
                uint16_t c;
                if (!atom_const(cx, pat->units, pat->len, pat->pos, &c) ||
                    !emit_op_u16(cx, JS_OP_GET_LOCAL, pm.obj, +1) || !emit_op(cx, JS_OP_SWAP, 0) ||
                    (expr_pos(cx, pm.at), !emit_op_u16(cx, JS_OP_SET_PROP_ATOM, c, -1)))
                    return false;
            }
            return emit_op(cx, JS_OP_POP, -1);
        }
        if (for_of)
            stmt_pos(cx, member_pos(pat));
        if (pat->flags & JS_F_COMPUTED) {
            if (!compile_expr(cx, pat->a) || !compile_expr(cx, pat->b))
                return false;
            if (!emit_op(cx, JS_OP_ROT3, 0) || !emit_op(cx, JS_OP_SET_PROP, -2))
                return false;
        } else {
            if (!compile_expr(cx, pat->a))
                return false;
            uint16_t c;
            if (!atom_const(cx, pat->units, pat->len, pat->pos, &c))
                return false;
            if (!emit_op(cx, JS_OP_SWAP, 0) ||
                !emit_op_u16(cx, JS_OP_SET_PROP_ATOM, c, -1))
                return false;
        }
        return emit_op(cx, JS_OP_POP, -1);
    }
    case JS_AST_DEFAULT:
        return compile_pattern_default(cx, pat, declaring);
    case JS_AST_ARRAY_PATTERN: {
        /* the value must be iterable: ITER_NEW checks it (and turns a Map or Set into an
         * iterator over it), and each element steps it, as V8's iterator protocol does. Only a
         * declaration's value is where V8 places it; elsewhere (an assignment, a nested pattern, a
         * parameter) V8 words it by the value's type */
        if (src)
            note_text(cx, src, false);
        else
            note_units(cx, (const uint16_t[]){0}, 1);
        if (!emit_op(cx, JS_OP_ITER_NEW, +1))
            return false;
        /* [it i]. A pattern that can throw part way (a default, a nested pattern, a store that
         * can fail) is guarded: the throw closes the iterator, as IteratorClose does */
        bool guard = pattern_may_throw(pat, declaring);
        int depth = cx->cur->depth;
        uint32_t handler = 0, end = 0;
        if (guard && !emit_jump(cx, JS_OP_TRY_PUSH, 0, &handler))
            return false;
        cx->cur->pattern_depth++;
        bool ok = compile_array_pattern_items(cx, pat, declaring);
        cx->cur->pattern_depth--;
        if (!ok)
            return false;
        if (guard && !emit_op(cx, JS_OP_TRY_POP, 0))
            return false;
        /* the pattern took what it needed: an iterator not yet done is closed */
        if (!emit_op(cx, JS_OP_ITER_CLOSE, -2))
            return false;
        if (guard) {
            if (!emit_jump(cx, JS_OP_JUMP, 0, &end))
                return false;
            set_depth(cx, depth + 1); /* [it i exc] */
            patch_here(cx, handler);
            if (!emit_op(cx, JS_OP_ITER_CLOSE_THROW, -2) || !emit_op(cx, JS_OP_THROW, -1))
                return false;
            set_depth(cx, depth - 2);
            patch_here(cx, end);
        }
        return true;
    }
    case JS_AST_OBJECT_PATTERN: {
        cx->cur->pattern_depth++;
        bool ok = compile_object_pattern_items(cx, pat, declaring, outer ? src : NULL, outer);
        cx->cur->pattern_depth--;
        return ok;
    }
    default:
        return cerr(cx, pat->pos, "Invalid left-hand side in assignment");
    }
}

static bool compile_array_pattern_items(JsCompiler *cx, const JsAstNode *pat, bool declaring) {
    {
        uint32_t i = 0;
        /* stack [it i]: each element steps the iterator */
        for (; i < pat->count; i++) {
            const JsAstNode *el = pat->items[i];
            bool rest = el->kind == JS_AST_REST;
            const JsAstNode *tgt = rest ? el->a : el;
            if (tgt->kind != JS_AST_HOLE) /* V8 places each element at its target, as a statement */
                stmt_pos(cx, v8_expr_pos(tgt->kind == JS_AST_DEFAULT ? tgt->a : tgt));
            JsScopeMark sm = {0, 0};
            JsPreMember saved = {0};
            bool pre = false;
            if (tgt->kind != JS_AST_HOLE && !pre_member_begin(cx, tgt, declaring, &sm, &saved, &pre))
                return false;
            /* rest: what is left, as a new array */
            if (!emit_op(cx, rest ? JS_OP_ITER_REST : JS_OP_ITER_STEP, +1))
                return false;
            if (tgt->kind == JS_AST_HOLE) {
                if (!emit_op(cx, JS_OP_POP, -1))
                    return false;
                continue;
            }
            if (!compile_pattern_store(cx, tgt, declaring) || !pre_member_end(cx, pre, sm, saved))
                return false;
            if (rest)
                break;
        }
        return true; /* [it i] left for the caller to close */
    }
}

/* An object pattern's `...rest`, with the source on the stack: a new object with the source's own
 * enumerable properties (as spread copies them) less the keys the pattern named before it
 * (CopyDataProperties with those excluded), stored into the rest target. Computed keys were kept
 * in KEY_SLOTS when they were read, converted once. */
static bool compile_object_rest(JsCompiler *cx, const JsAstNode *pat, uint32_t rest_at, bool declaring,
                                const uint16_t *key_slots, const JsAstNode *src, bool outer) {
    const JsAstNode *rest = pat->items[rest_at];
    stmt_pos(cx, v8_expr_pos(rest->a)); /* V8 places it at its target, as a statement */
    if (rest_at == 0) {
        /* nothing read before it: a null or undefined source fails here, as V8 has it */
        static const uint16_t probe[] = {'v', 'a', 'l', 'u', 'e', 'O', 'f'};
        uint16_t c;
        if (!emit_op(cx, JS_OP_DUP, +1) || !atom_const(cx, probe, 7, rest->pos, &c))
            return false;
        if (outer)
            note_whole(cx, src);
        if (!emit_op_u16(cx, JS_OP_GET_PROP_ATOM, c, 0) || !emit_op(cx, JS_OP_POP, -1))
            return false;
    }
    /* [src] -> [src copy] */
    if (!emit_op(cx, JS_OP_DUP, +1) || !emit_op(cx, JS_OP_NEW_OBJECT, +1) || !emit_op(cx, JS_OP_SWAP, 0) ||
        !emit_op(cx, JS_OP_OBJ_SPREAD, -1))
        return false;
    for (uint32_t i = 0, k = 0; i < rest_at; i++) {
        const JsAstNode *prop = pat->items[i];
        if (!emit_op(cx, JS_OP_DUP, +1))
            return false;
        if (prop->flags & JS_F_COMPUTED) {
            if (!emit_op_u16(cx, JS_OP_GET_LOCAL, key_slots[k++], +1))
                return false;
        } else if (prop->a->kind == JS_AST_NUMBER) {
            if (!emit_number(cx, prop->a->number, prop->a->pos))
                return false;
        } else if (!emit_string_const(cx, prop->a->units, prop->a->len, prop->a->pos)) {
            return false;
        }
        if (!emit_op(cx, JS_OP_DELETE_PROP, -1) || !emit_op(cx, JS_OP_POP, -1))
            return false;
    }
    JsScopeMark sm = {0, 0};
    JsPreMember saved = {0};
    bool pre = false;
    return pre_member_begin(cx, rest->a, declaring, &sm, &saved, &pre) &&
           compile_pattern_store(cx, rest->a, declaring) && pre_member_end(cx, pre, sm, saved);
}

static bool compile_object_pattern_items(JsCompiler *cx, const JsAstNode *pat, bool declaring,
                                         const JsAstNode *src, bool outer) {
    {
        /* with a rest, each computed key is converted once and kept, to exclude it after */
        bool has_rest = pat->count && pat->items[pat->count - 1]->kind == JS_AST_REST;
        /* `const {} = v` still requires an object-coercible v, and V8 checks it first, at the
         * pattern, when the first key is computed (reading it runs code) */
        if (!pat->count || (pat->items[0]->kind != JS_AST_REST &&
                            (pat->items[0]->flags & JS_F_COMPUTED))) {
            static const uint16_t probe[] = {'v', 'a', 'l', 'u', 'e', 'O', 'f'};
            uint16_t c;
            if (!emit_op(cx, JS_OP_DUP, +1) || !atom_const(cx, probe, 7, pat->pos, &c))
                return false;
            if (outer)
                note_whole(cx, src);
            expr_pos(cx, pat->pos);
            if (!emit_op_u16(cx, JS_OP_GET_PROP_ATOM, c, 0) || !emit_op(cx, JS_OP_POP, -1))
                return false;
        }
        uint16_t key_slots[64];
        uint32_t n_keys = 0;
        for (uint32_t i = 0; i < pat->count; i++) {
            const JsAstNode *prop = pat->items[i];
            if (prop->kind == JS_AST_REST) {
                if (!compile_object_rest(cx, pat, i, declaring, key_slots, src, outer))
                    return false;
                break;
            }
            if (!emit_op(cx, JS_OP_DUP, +1))
                return false;
            /* V8 places each property at its target, as a statement */
            const JsAstNode *tgt = prop->b->kind == JS_AST_DEFAULT ? prop->b->a : prop->b;
            stmt_pos(cx, v8_expr_pos(tgt));
            /* V8 words the failure as a destructuring only where it is placed at the property's
             * value: not with a default (its value is the `=`), nor in a nested pattern */
            bool worded = i == 0 && outer && prop->b->kind != JS_AST_DEFAULT;
            /* The first read is where a null or undefined source fails: its note (even an
             * empty one) marks it as a destructuring for the error's wording. */
            if (prop->flags & JS_F_COMPUTED) {
                if (!compile_expr(cx, prop->a))
                    return false;
                if (has_rest) {
                    if (n_keys == sizeof key_slots / sizeof key_slots[0])
                        return cerr(cx, prop->pos, "too many computed keys before a rest");
                    if (!declare_local(cx, NULL, 0, false, prop->pos, cx->cur->local_count,
                                       &key_slots[n_keys]) ||
                        !emit_op(cx, JS_OP_TO_STRING, 0) ||
                        !emit_op_u16(cx, JS_OP_SET_LOCAL, key_slots[n_keys], 0))
                        return false;
                    n_keys++;
                }
                if (i == 0 && outer)
                    note_whole(cx, src); /* V8 names no computed key */
                if (!emit_op(cx, JS_OP_GET_PROP, -1))
                    return false;
            } else {
                const JsAstNode *key = prop->a;
                if (key->kind == JS_AST_NUMBER) {
                    if (!emit_number(cx, key->number, key->pos))
                        return false;
                    if (worded)
                        note_text(cx, src, true);
                    if (!emit_op(cx, JS_OP_GET_PROP, -1))
                        return false;
                } else {
                    uint16_t c;
                    if (!atom_const(cx, key->units, key->len, key->pos, &c))
                        return false;
                    if (worded)
                        note_text(cx, src, true);
                    if (!emit_op_u16(cx, JS_OP_GET_PROP_ATOM, c, 0))
                        return false;
                }
            }
            /* the target before a default (reading the property runs no guest code here) */
            JsScopeMark sm = {0, 0};
            JsPreMember saved = {0};
            bool pre = false;
            if (!pre_member_begin(cx, prop->b, declaring, &sm, &saved, &pre) ||
                !compile_pattern_store(cx, prop->b, declaring) || !pre_member_end(cx, pre, sm, saved))
                return false;
        }
        return emit_op(cx, JS_OP_POP, -1);
    }
}

/* ---- operators ---- */

static JsOp binop_opcode(uint8_t op) {
    switch ((JsTokKind)op) {
    case JS_T_PLUS: return JS_OP_ADD;
    case JS_T_MINUS: return JS_OP_SUB;
    case JS_T_STAR: return JS_OP_MUL;
    case JS_T_SLASH: return JS_OP_DIV;
    case JS_T_PERCENT: return JS_OP_MOD;
    case JS_T_POW: return JS_OP_POW;
    case JS_T_AMP: return JS_OP_BITAND;
    case JS_T_BAR: return JS_OP_BITOR;
    case JS_T_CARET: return JS_OP_BITXOR;
    case JS_T_SHL: return JS_OP_SHL;
    case JS_T_SHR: return JS_OP_SHR;
    case JS_T_USHR: return JS_OP_USHR;
    case JS_T_EQEQ: return JS_OP_EQ;
    case JS_T_NE: return JS_OP_NEQ;
    case JS_T_EQEQEQ: return JS_OP_STRICT_EQ;
    case JS_T_STRICT_NE: return JS_OP_STRICT_NEQ;
    case JS_T_LT: return JS_OP_LT;
    case JS_T_GT: return JS_OP_GT;
    case JS_T_LE: return JS_OP_LE;
    case JS_T_GE: return JS_OP_GE;
    case JS_T_IN: return JS_OP_IN;
    case JS_T_INSTANCEOF: return JS_OP_INSTANCEOF;
    default: return JS_OP_NOP;
    }
}

static JsOp compound_opcode(uint8_t op) {
    switch ((JsTokKind)op) {
    case JS_T_PLUS_EQ: return JS_OP_ADD;
    case JS_T_MINUS_EQ: return JS_OP_SUB;
    case JS_T_STAR_EQ: return JS_OP_MUL;
    case JS_T_SLASH_EQ: return JS_OP_DIV;
    case JS_T_PERCENT_EQ: return JS_OP_MOD;
    case JS_T_POW_EQ: return JS_OP_POW;
    case JS_T_SHL_EQ: return JS_OP_SHL;
    case JS_T_SHR_EQ: return JS_OP_SHR;
    case JS_T_USHR_EQ: return JS_OP_USHR;
    case JS_T_AMP_EQ: return JS_OP_BITAND;
    case JS_T_BAR_EQ: return JS_OP_BITOR;
    case JS_T_CARET_EQ: return JS_OP_BITXOR;
    default: return JS_OP_NOP;
    }
}

static bool is_logical_assign(uint8_t op) {
    return op == JS_T_ANDAND_EQ || op == JS_T_OROR_EQ || op == JS_T_QUESQUES_EQ;
}

static JsOp logical_peek_op(uint8_t op) {
    if (op == JS_T_ANDAND_EQ || op == JS_T_ANDAND) return JS_OP_JF_PEEK;
    if (op == JS_T_OROR_EQ || op == JS_T_OROR) return JS_OP_JT_PEEK;
    return JS_OP_JNN_PEEK;
}

/* The name V8's FuncNameInferrer gives an anonymous function assigned to T: its chain of names
 * (`a.b.c`, a string key as a name, `this` and `prototype` left out); false when T is not such
 * a chain. The units are in the compiler's arena. */
static bool inferred_member_name(JsCompiler *cx, const JsAstNode *t, const uint16_t **out, uint32_t *len) {
    const JsAstNode *segs[32];
    uint32_t n = 0, total = 0;
    for (const JsAstNode *c = t;; c = c->a) {
        if (n == 32)
            return false;
        if (c->kind == JS_AST_THIS)
            break;
        if (c->kind == JS_AST_IDENT) {
            segs[n++] = c;
            break;
        }
        if (c->kind != JS_AST_MEMBER)
            return false;
        const JsAstNode *k = (c->flags & JS_F_COMPUTED) ? c->b : c;
        if ((c->flags & JS_F_COMPUTED) && (!k || k->kind != JS_AST_STRING))
            return false;
        static const uint16_t proto[] = {'p', 'r', 'o', 't', 'o', 't', 'y', 'p', 'e'};
        if (!(k->len == 9 && memcmp(k->units, proto, sizeof proto) == 0))
            segs[n++] = k;
    }
    for (uint32_t i = 0; i < n; i++)
        total += segs[i]->len + (i ? 1 : 0);
    if (!n || !total)
        return false;
    uint16_t *u = js_arena_alloc(&cx->arena, (size_t)total * sizeof *u);
    if (!u)
        return false;
    uint32_t at = 0;
    for (uint32_t i = n; i-- > 0;) {
        memcpy(u + at, segs[i]->units, segs[i]->len * sizeof *u);
        at += segs[i]->len;
        if (i)
            u[at++] = '.';
    }
    *out = u;
    *len = total;
    return true;
}

/* VALUE, assigned to the member T: an anonymous function takes V8's inferred name */
static bool compile_member_value(JsCompiler *cx, const JsAstNode *value, const JsAstNode *t) {
    if (is_anonymous_function(value) && inferred_member_name(cx, t, &cx->infer_units, &cx->infer_len))
        cx->infer_node = value;
    return compile_expr(cx, value);
}

static bool compile_assign(JsCompiler *cx, const JsAstNode *n) {
    const JsAstNode *t = n->a;
    /* V8 places the store at the operator, after the value; the old value of a compound or
     * logical assignment has no position of its own */
    uint32_t at = n->pos2;

    if (n->op == JS_T_EQ) {
        if (t->kind == JS_AST_IDENT)
            return compile_named_value(cx, n->b, t->units, t->len) &&
                   (expr_pos(cx, at), compile_ident_store(cx, t));
        if (t->kind == JS_AST_MEMBER) {
            if (!compile_member_target_base(cx, t) || !compile_member_value(cx, n->b, t))
                return false;
            expr_pos(cx, at);
            if (t->flags & JS_F_COMPUTED)
                return emit_op(cx, JS_OP_SET_PROP, -2);
            uint16_t c;
            if (!atom_const(cx, t->units, t->len, t->pos, &c))
                return false;
            return emit_op_u16(cx, JS_OP_SET_PROP_ATOM, c, -1);
        }
        if (!compile_expr(cx, n->b) || !emit_op(cx, JS_OP_DUP, +1))
            return false;
        /* V8 names the value in an object pattern's error, not an array pattern's (placed at
         * the `=`) */
        cx->pattern_src = t->kind == JS_AST_OBJECT_PATTERN ? n->b : NULL;
        expr_pos(cx, at);
        return compile_pattern_store(cx, t, false);
    }

    if (is_logical_assign(n->op)) {
        JsOp peek = logical_peek_op(n->op);
        if (t->kind == JS_AST_IDENT) {
            uint32_t end;
            if (!load_ident(cx, t) || !emit_jump(cx, peek, 0, &end))
                return false;
            if (!emit_op(cx, JS_OP_POP, -1) || !compile_named_value(cx, n->b, t->units, t->len) ||
                (expr_pos(cx, at), !compile_ident_store(cx, t)))
                return false;
            patch_here(cx, end);
            return true;
        }
        if (t->kind == JS_AST_MEMBER && !(t->flags & JS_F_COMPUTED)) {
            uint16_t c;
            uint32_t sc, end;
            if (!atom_const(cx, t->units, t->len, t->pos, &c))
                return false;
            if (!compile_expr(cx, t->a) || !emit_op(cx, JS_OP_DUP, +1) ||
                !emit_op_u16(cx, JS_OP_GET_PROP_ATOM, c, 0))
                return false;
            if (!emit_jump(cx, peek, 0, &sc))
                return false;
            if (!emit_op(cx, JS_OP_POP, -1) || !compile_expr(cx, n->b) ||
                (expr_pos(cx, at), !emit_op_u16(cx, JS_OP_SET_PROP_ATOM, c, -1)))
                return false;
            if (!emit_jump(cx, JS_OP_JUMP, 0, &end))
                return false;
            set_depth(cx, cx->cur->depth + 1);
            patch_here(cx, sc);
            if (!emit_op(cx, JS_OP_SWAP, 0) || !emit_op(cx, JS_OP_POP, -1))
                return false;
            patch_here(cx, end);
            return true;
        }
        if (t->kind == JS_AST_MEMBER) {
            uint32_t sc, end;
            if (!compile_expr(cx, t->a) || !compile_expr(cx, t->b) ||
                !emit_op(cx, JS_OP_DUP2, +2) || !emit_op(cx, JS_OP_GET_PROP, -1))
                return false;
            if (!emit_jump(cx, peek, 0, &sc))
                return false;
            if (!emit_op(cx, JS_OP_POP, -1) || !compile_expr(cx, n->b) ||
                (expr_pos(cx, at), !emit_op(cx, JS_OP_SET_PROP, -2)))
                return false;
            if (!emit_jump(cx, JS_OP_JUMP, 0, &end))
                return false;
            set_depth(cx, cx->cur->depth + 2);
            patch_here(cx, sc);
            if (!emit_op(cx, JS_OP_ROT3, 0) || !emit_op(cx, JS_OP_POP, -1) ||
                !emit_op(cx, JS_OP_SWAP, 0) || !emit_op(cx, JS_OP_POP, -1))
                return false;
            patch_here(cx, end);
            return true;
        }
        return cerr(cx, t->pos, "Invalid left-hand side in assignment");
    }

    JsOp op = compound_opcode(n->op);
    if (op == JS_OP_NOP)
        return cerr(cx, n->pos, "unsupported assignment operator");
    if (t->kind == JS_AST_IDENT) {
        if (!load_ident(cx, t) || !compile_expr(cx, n->b) || !emit_op(cx, op, -1))
            return false;
        expr_pos(cx, at);
        return compile_ident_store(cx, t);
    }
    if (t->kind == JS_AST_MEMBER && !(t->flags & JS_F_COMPUTED)) {
        uint16_t c;
        if (!atom_const(cx, t->units, t->len, t->pos, &c))
            return false;
        if (!compile_expr(cx, t->a) || !emit_op(cx, JS_OP_DUP, +1) ||
            !emit_op_u16(cx, JS_OP_GET_PROP_ATOM, c, 0) ||
            !compile_expr(cx, n->b) || !emit_op(cx, op, -1))
            return false;
        expr_pos(cx, at);
        return emit_op_u16(cx, JS_OP_SET_PROP_ATOM, c, -1);
    }
    if (t->kind == JS_AST_MEMBER) {
        if (!compile_expr(cx, t->a) || !compile_expr(cx, t->b) ||
            !emit_op(cx, JS_OP_DUP2, +2) || !emit_op(cx, JS_OP_GET_PROP, -1) ||
            !compile_expr(cx, n->b) || !emit_op(cx, op, -1))
            return false;
        expr_pos(cx, at);
        return emit_op(cx, JS_OP_SET_PROP, -2);
    }
    return cerr(cx, t->pos, "Invalid left-hand side in assignment");
}

/* An expression whose value is unused (a statement's, a for loop's update): `i++` or `--i` on a
 * local that is neither const nor ever in its TDZ is one INC_LOCAL or DEC_LOCAL, with the
 * positions the four instructions it replaces have; anything else is compiled and popped */
static bool compile_expr_discard(JsCompiler *cx, const JsAstNode *n) {
    if (n->kind == JS_AST_UPDATE && n->a->kind == JS_AST_IDENT) {
        int idx = resolve_local_in(cx->cur, n->a->units, n->a->len);
        if (idx >= 0) {
            const JsLocalVar *v = &cx->cur->locals[idx];
            if (!v->pending && !v->tdz_anywhere && !v->is_const) {
                if (!emit_op_u16(cx, n->op == JS_T_INC ? JS_OP_INC_LOCAL : JS_OP_DEC_LOCAL, v->slot, 0))
                    return false;
                expr_pos(cx, n->pos2);
                return true;
            }
        }
    }
    return compile_expr(cx, n) && emit_op(cx, JS_OP_POP, -1);
}

static bool compile_update(JsCompiler *cx, const JsAstNode *n) {
    const JsAstNode *t = n->a;
    uint8_t dec = n->op == JS_T_INC ? 0 : 1;
    bool prefix = (n->flags & JS_F_PREFIX) != 0;
    /* V8 places only the store, at the operator */

    if (t->kind == JS_AST_IDENT) {
        if (!load_ident(cx, t))
            return false;
        if (prefix) /* [v] -> [v'] */
            return emit_op(cx, JS_OP_UPDATE, 0) && emit8(cx, dec) &&
                   (expr_pos(cx, n->pos2), compile_ident_store(cx, t));
        /* [v] -> [old new]; the new is stored, the old is the value */
        return emit_op(cx, JS_OP_UPDATE_POST, +1) && emit8(cx, dec) &&
               (expr_pos(cx, n->pos2), compile_ident_store(cx, t)) && emit_op(cx, JS_OP_POP, -1);
    }
    if (t->kind != JS_AST_MEMBER)
        return cerr(cx, t->pos, "Invalid left-hand side expression in postfix operation");

    bool computed = (t->flags & JS_F_COMPUTED) != 0;
    uint16_t c = 0;
    if (!computed && !atom_const(cx, t->units, t->len, t->pos, &c))
        return false;
    if (computed) {
        if (!compile_expr(cx, t->a) || !compile_expr(cx, t->b) ||
            !emit_op(cx, JS_OP_DUP2, +2) || !emit_op(cx, JS_OP_GET_PROP, -1))
            return false;
    } else {
        if (!compile_expr(cx, t->a) || !emit_op(cx, JS_OP_DUP, +1) ||
            !emit_op_u16(cx, JS_OP_GET_PROP_ATOM, c, 0))
            return false;
    }
    uint16_t scratch = 0;
    if (prefix) {
        if (!emit_op(cx, JS_OP_UPDATE, 0) || !emit8(cx, dec))
            return false;
    } else { /* [.. v] -> [.. old new] -> the old into the scratch slot -> [.. new] */
        if (!emit_op(cx, JS_OP_UPDATE_POST, +1) || !emit8(cx, dec) || !emit_op(cx, JS_OP_SWAP, 0) ||
            !get_scratch(cx, &scratch) || !emit_op_u16(cx, JS_OP_SET_LOCAL, scratch, 0) ||
            !emit_op(cx, JS_OP_POP, -1))
            return false;
    }
    expr_pos(cx, n->pos2);
    if (computed) {
        if (!emit_op(cx, JS_OP_SET_PROP, -2))
            return false;
    } else {
        if (!emit_op_u16(cx, JS_OP_SET_PROP_ATOM, c, -1))
            return false;
    }
    if (!prefix) {
        if (!get_scratch(cx, &scratch) || !emit_op(cx, JS_OP_POP, -1) ||
            !emit_op_u16(cx, JS_OP_GET_LOCAL, scratch, +1))
            return false;
    }
    return true;
}

static bool compile_template(JsCompiler *cx, const JsAstNode *n) {
    /* an empty first chunk is left out, as V8 does (what runs first shows in positions) */
    bool lead = n->count == 1 || n->items[0]->len;
    if (lead && !emit_string_const(cx, n->items[0]->units, n->items[0]->len, n->pos))
        return false;
    for (uint32_t i = 1; i < n->count; i += 2) {
        if (!compile_expr(cx, n->items[i]) || !emit_op(cx, JS_OP_TO_STRING, 0) ||
            ((lead || i > 1) && !emit_op(cx, JS_OP_ADD, -1)))
            return false;
        const JsAstNode *chunk = n->items[i + 1];
        if (chunk->len) {
            if (!emit_string_const(cx, chunk->units, chunk->len, chunk->pos) ||
                !emit_op(cx, JS_OP_ADD, -1))
                return false;
        }
    }
    return true;
}

static bool compile_object(JsCompiler *cx, const JsAstNode *n) {
    /* `{...x, ...}`: x first, then the object (V8's CloneObject; what runs first shows in
     * positions) */
    bool lead = n->count && n->items[0]->kind == JS_AST_SPREAD;
    if (lead && !compile_expr(cx, n->items[0]->a))
        return false;
    if (!emit_op(cx, JS_OP_NEW_OBJECT, +1))
        return false;
    if (lead && !emit_op(cx, JS_OP_SWAP, 0))
        return false;
    for (uint32_t i = 0; i < n->count; i++) {
        const JsAstNode *prop = n->items[i];
        if (prop->kind == JS_AST_SPREAD) {
            if (((i || !lead) && !compile_expr(cx, prop->a)) || !emit_op(cx, JS_OP_OBJ_SPREAD, -1))
                return false;
            continue;
        }
        if (prop->flags & JS_F_PROTO) { /* `__proto__: v`: no property, and it names no function */
            if (!compile_expr(cx, prop->b) || !emit_op(cx, JS_OP_SET_PROTO, -1))
                return false;
            continue;
        }
        if (prop->flags & JS_F_COMPUTED) {
            if (!compile_expr(cx, prop->a))
                return false;
        } else if (prop->a->kind == JS_AST_NUMBER) {
            if (!emit_number(cx, prop->a->number, prop->a->pos))
                return false;
        } else {
            if (!emit_string_const(cx, prop->a->units, prop->a->len, prop->a->pos))
                return false;
        }
        /* a function value takes the key as its name: a plain key now, a computed or number key
         * at run time (SET_FUNCTION_NAME, from the key under it on the stack) */
        bool static_key = !(prop->flags & JS_F_COMPUTED) && prop->a->kind != JS_AST_NUMBER;
        bool named = (prop->flags & JS_F_METHOD) || is_anonymous_function(prop->b);
        if (named && static_key) {
            if (!compile_function_as(cx, prop->b, prop->a->units, prop->a->len))
                return false;
        } else if (named) {
            if (!compile_function(cx, prop->b) || !emit_op(cx, JS_OP_SET_FUNCTION_NAME, 0))
                return false;
        } else if (!compile_expr(cx, prop->b)) {
            return false;
        }
        if (!emit_op(cx, JS_OP_DEFINE_PROP, -2))
            return false;
    }
    return true;
}

static bool compile_array(JsCompiler *cx, const JsAstNode *n) {
    /* `[...x, ...]`: x first, then the array (V8's CreateArrayFromIterable; what runs first shows
     * in positions) */
    bool lead = n->count && n->items[0]->kind == JS_AST_SPREAD;
    if (lead && !compile_expr(cx, n->items[0]->a))
        return false;
    if (!emit_op(cx, JS_OP_NEW_ARRAY, +1) || !emit_u16(cx, 0))
        return false;
    if (lead && !emit_op(cx, JS_OP_SWAP, 0))
        return false;
    for (uint32_t i = 0; i < n->count; i++) {
        const JsAstNode *el = n->items[i];
        if (el->kind == JS_AST_HOLE) {
            if (!emit_op(cx, JS_OP_UNDEFINED, +1) || !emit_op(cx, JS_OP_ARRAY_APPEND, -1))
                return false;
        } else if (el->kind == JS_AST_SPREAD) {
            if ((i || !lead) && !compile_expr(cx, el->a))
                return false;
            note_text(cx, el->a, false);
            expr_pos(cx, v8_expr_pos(el->a)); /* V8: the iterable */
            if (!emit_op(cx, JS_OP_ARRAY_SPREAD, -1))
                return false;
        } else {
            if (!compile_expr(cx, el) || !emit_op(cx, JS_OP_ARRAY_APPEND, -1))
                return false;
        }
    }
    return true;
}

/* ---- calls ---- */

static bool compile_args(JsCompiler *cx, const JsAstNode *callee, JsAstNode *const *args,
                         uint32_t count, bool *varargs) {
    *varargs = false;
    for (uint32_t i = 0; i < count; i++) {
        if (args[i]->kind == JS_AST_SPREAD) {
            *varargs = true;
            break;
        }
    }
    if (!*varargs) {
        for (uint32_t i = 0; i < count; i++) {
            if (!compile_expr(cx, args[i]))
                return false;
        }
        return true;
    }
    /* build an argument array */
    if (!emit_op(cx, JS_OP_NEW_ARRAY, +1) || !emit_u16(cx, 0))
        return false;
    for (uint32_t i = 0; i < count; i++) {
        if (args[i]->kind == JS_AST_SPREAD) {
            if (!compile_expr(cx, args[i]->a))
                return false;
            note_spread_arg(cx, args[i]->a, callee);
            if (!emit_op(cx, JS_OP_ARGS_SPREAD, -1))
                return false;
        } else {
            if (!compile_expr(cx, args[i]) || !emit_op(cx, JS_OP_ARRAY_APPEND, -1))
                return false;
        }
    }
    return true;
}

/* A tagged template's strings object (per site: one constant), from the TEMPLATE node TPL */
static bool template_object_const(JsCompiler *cx, const JsAstNode *tpl, uint16_t *cidx) {
    JsVm *vm = cx->vm;
    uint32_t n = (tpl->count + 1) / 2;
    JsObject *ca = js_array_new_cell(cx->ctx, n);
    JsValue cooked = ca ? js_value_from_cell(&ca->gc) : js_undefined();
    js_gc_protect(vm, &cooked);
    JsObject *ra = ca ? js_array_new_cell(cx->ctx, n) : NULL;
    JsValue raw = ra ? js_value_from_cell(&ra->gc) : js_undefined();
    js_gc_protect(vm, &raw);
    bool ok = ra != NULL;
    for (uint32_t i = 0; ok && i < tpl->count; i += 2) {
        const JsAstNode *chunk = tpl->items[i];
        JsString *rs = js_string_cell_new(vm, chunk->units2, chunk->len2);
        ok = rs && js_array_append(vm, js_value_object(raw), js_value_from_cell(&rs->gc));
        if (!ok)
            break;
        JsValue cv = js_undefined();
        if (!(chunk->flags & JS_F_BAD_COOK)) {
            JsString *cs = js_string_cell_new(vm, chunk->units, chunk->len);
            ok = cs != NULL;
            cv = cs ? js_value_from_cell(&cs->gc) : cv;
        }
        ok = ok && js_array_append(vm, js_value_object(cooked), cv);
    }
    ok = ok && js_template_object(cx->ctx, cooked, raw) && const_add(cx, cooked, cidx);
    js_gc_unprotect(vm, &raw);
    js_gc_unprotect(vm, &cooked);
    return ok ? true : cerr(cx, tpl->pos, "out of memory");
}

/* tag`a${x}b`: tag(strings, x), with `this` the tag's object for a member tag */
static bool compile_tagged_template(JsCompiler *cx, const JsAstNode *n) {
    const JsAstNode *callee = n->a, *tpl = n->b;
    if (callee->kind == JS_AST_MEMBER) {
        /* an optional chain here is parenthesized (`a?.b```` is a SyntaxError): it ends there */
        if (!compile_method_callee(cx, callee, NULL))
            return false;
    } else if (!compile_expr(cx, callee) || !emit_op(cx, JS_OP_UNDEFINED, +1)) {
        return false;
    }
    uint16_t c;
    if (!template_object_const(cx, tpl, &c) || !emit_op_u16(cx, JS_OP_CONST, c, +1))
        return false;
    uint32_t argc = 1;
    for (uint32_t i = 1; i < tpl->count; i += 2, argc++)
        if (!compile_expr(cx, tpl->items[i]))
            return false;
    if (argc > 255)
        return cerr(cx, n->pos, "too many call arguments");
    note_callee(cx, callee);
    expr_pos(cx, n->pos2 ? n->pos2 : n->pos);
    return emit_op(cx, JS_OP_CALL, -(int)argc) && emit8(cx, (uint8_t)argc);
}

/* [method recv] for a call of the member CALLEE (`a.b()`, `a?.b()`, `a.b?.()`), its short-circuits
 * jumping to OPT's end with the chain. A parenthesized callee (or OPT NULL: a tagged template's)
 * ends its own chain: short-circuited, it is undefined with an undefined receiver, and the call
 * goes ahead, as `(a?.b)()` throws in V8. */
static bool compile_method_callee(JsCompiler *cx, const JsAstNode *callee, JsPatchList *opt) {
    JsPatchList own = {0};
    JsPatchList *links = (!opt || (callee->flags & JS_F_PAREN)) ? &own : opt;
    if (!compile_chain_part(cx, callee->a, links))
        return false;
    if (callee->flags & JS_F_OPTIONAL) {
        uint32_t patch;
        if (!emit_jump(cx, JS_OP_OPT_CHAIN, 0, &patch) || !patch_list_add(cx, links, patch))
            return false;
    }
    if (!emit_op(cx, JS_OP_DUP, +1)) /* [recv recv] */
        return false;
    if (callee->flags & JS_F_COMPUTED) {
        if (!compile_expr(cx, callee->b))
            return false;
        if (callee->pos2)
            expr_pos(cx, member_pos(callee));
        if (!emit_op(cx, JS_OP_GET_PROP, -1))
            return false;
    } else {
        uint16_t c;
        if (callee->pos2)
            expr_pos(cx, member_pos(callee));
        if (!atom_const(cx, callee->units, callee->len, callee->pos, &c) ||
            !emit_op_u16(cx, JS_OP_GET_PROP_ATOM, c, 0))
            return false;
    }
    /* [recv method] -> [method recv] */
    if (!emit_op(cx, JS_OP_SWAP, 0))
        return false;
    if (!own.count)
        return true;
    uint32_t after;
    if (!emit_jump(cx, JS_OP_JUMP, 0, &after))
        return false;
    for (uint32_t i = 0; i < own.count; i++)
        patch_here(cx, own.offs[i]);
    set_depth(cx, cx->cur->depth - 1); /* [undefined] where the receiver goes */
    if (!emit_op(cx, JS_OP_UNDEFINED, +1))
        return false;
    patch_here(cx, after);
    return true;
}

/* A call as a link of the optional chain whose short-circuits jump to OPT's end (`a?.b()`,
 * `f?.()`, and the calls inside `a?.b().c` and `a?.()()`, which the short-circuit skips too). */
static bool compile_call_link(JsCompiler *cx, const JsAstNode *n, JsPatchList *opt) {
    const JsAstNode *callee = n->a;
    if (callee->kind == JS_AST_MEMBER) {
        if (!compile_method_callee(cx, callee, opt))
            return false;
    } else {
        if (!compile_chain_part(cx, callee, opt)) /* value = callee */
            return false;
        if (!emit_op(cx, JS_OP_UNDEFINED, +1)) /* this = undefined */
            return false;
    }

    /* optional call: `f?.()`; a nullish callee leaves undefined where the result goes */
    if (n->flags & JS_F_OPTIONAL) {
        uint32_t patch;
        if (!emit_jump(cx, JS_OP_OPT_CALL_CHECK, 0, &patch) || !patch_list_add(cx, opt, patch))
            return false;
    }

    bool varargs;
    if (!compile_args(cx, callee, n->items, n->count, &varargs))
        return false;
    note_callee(cx, callee);
    expr_pos(cx, n->pos2 ? n->pos2 : n->pos); /* the call itself, where V8 places it */
    if (varargs) {
        if (!emit_op(cx, JS_OP_CALL_VARARGS, -2)) /* [callee this arr] -> [res] */
            return false;
    } else {
        if (n->count > 255)
            return cerr(cx, n->pos, "too many call arguments");
        if (!emit_op(cx, JS_OP_CALL, -(1 + (int)n->count)) || /* pops this+args, callee->res */
            !emit8(cx, (uint8_t)n->count))
            return false;
    }
    return true;
}

static bool compile_call(JsCompiler *cx, const JsAstNode *n) {
    JsPatchList opt = {0};
    if (!compile_call_link(cx, n, &opt))
        return false;
    for (uint32_t i = 0; i < opt.count; i++)
        patch_here(cx, opt.offs[i]);
    return true;
}

static bool compile_new(JsCompiler *cx, const JsAstNode *n) {
    if (!compile_expr(cx, n->a)) /* callee value (member chains ok) */
        return false;
    if (!emit_op(cx, JS_OP_UNDEFINED, +1)) /* this placeholder; NEW overwrites it */
        return false;
    bool varargs;
    if (!compile_args(cx, n->a, n->items, n->count, &varargs))
        return false;
    note_callee(cx, n->a);
    expr_pos(cx, n->pos); /* `new` */
    if (varargs) {
        if (!emit_op(cx, JS_OP_NEW_VARARGS, -2)) /* [callee this arr] -> [res] */
            return false;
    } else {
        if (n->count > 255)
            return cerr(cx, n->pos, "too many constructor arguments");
        if (!emit_op(cx, JS_OP_NEW, -(1 + (int)n->count)) ||
            !emit8(cx, (uint8_t)n->count))
            return false;
    }
    return true;
}

/* ---- expressions ---- */

/*
 * Bound on compile_expr's own recursion, which the parser's JS_PARSE_MAX_DEPTH
 * does NOT cover. The parser deliberately consumes left-associative chains
 * iteratively — `a+b+c+…` unwinds each step, so it costs no parser stack — but
 * the tree it hands back is left-leaning and one node deep per operator, and
 * this walker descends it recursively. `1+1+1+…` therefore reached the C stack
 * limit and killed the process, from source alone: ~600 KB of `+1` was enough.
 * Chains of member accesses, calls, indexing and every binary/logical operator
 * have the same shape.
 *
 * 5000 leaves roughly a 3x margin against the shallowest stack this has been
 * measured to overflow on (an ASan build, where frames are widest), and is far
 * past any chain length real source produces.
 */
#define JS_COMPILE_MAX_EXPR_DEPTH 5000

static bool compile_expr_node(JsCompiler *cx, const JsAstNode *n);

static bool compile_expr(JsCompiler *cx, const JsAstNode *n) {
    if (cx->expr_depth >= JS_COMPILE_MAX_EXPR_DEPTH)
        return cerr(cx, n->pos, "expression nesting too deep");
    cx->expr_depth++;
    bool ok = compile_expr_node(cx, n);
    cx->expr_depth--;
    return ok;
}

static bool compile_expr_node(JsCompiler *cx, const JsAstNode *n) {
    switch ((JsAstKind)n->kind) {
    case JS_AST_NUMBER:
        return emit_number(cx, n->number, n->pos);
    case JS_AST_STRING:
        return emit_string_const(cx, n->units, n->len, n->pos);
    case JS_AST_NULL_LIT:
        return emit_op(cx, JS_OP_NULL, +1);
    case JS_AST_BOOL_LIT:
        return emit_op(cx, (n->flags & JS_F_TRUE) ? JS_OP_TRUE : JS_OP_FALSE, +1);
    case JS_AST_THIS:
        return emit_op(cx, JS_OP_GET_THIS, +1);
    case JS_AST_TAGGED_TEMPLATE:
        return compile_tagged_template(cx, n);
    case JS_AST_BIGINT: {
        JsString *text = js_string_cell_new(cx->vm, n->units, n->len);
        JsValue tv = text ? js_value_from_cell(&text->gc) : js_undefined();
        js_gc_protect(cx->vm, &tv);
        bool bad = false;
        JsBigInt *b = text ? js_bigint_from_string(cx->ctx, text, &bad) : NULL;
        js_gc_unprotect(cx->vm, &tv);
        if (!b && !bad && !js_is_undefined(cx->ctx->pending_error)) {
            /* its digits are charged to the budget (quadratic in their number), which ran out or
             * was interrupted */
            JsErrorCause cause = js_error_cause(cx->ctx, js_take_error(cx->ctx));
            return cerr(cx, n->pos, cause == JS_CAUSE_BUDGET      ? "execution budget exhausted"
                                    : cause == JS_CAUSE_INTERRUPT ? "execution interrupted"
                                                                  : "out of memory");
        }
        if (!b)
            return cerr(cx, n->pos, bad ? "Invalid or unexpected token" : "out of memory");
        uint16_t c;
        return const_add(cx, js_value_from_cell(&b->gc), &c) && emit_op_u16(cx, JS_OP_CONST, c, +1);
    }
    case JS_AST_IMPORT_META: {
        /* a pseudo-import the linker binds to the module's meta object */
        JsModule *mod = cx->module;
        if (!mod) { /* a unit compiled without a module record: one object, among its constants */
            if (!cx->meta_obj) {
                JsValue mo = js_object_new(cx->ctx);
                if (!js_is_object(mo))
                    return cerr(cx, n->pos, "out of memory");
                js_value_object(mo)->proto = js_undefined();
                cx->meta_obj = js_value_object(mo);
            }
            uint16_t c;
            return const_add(cx, js_value_from_cell(&cx->meta_obj->gc), &c) &&
                   emit_op_u16(cx, JS_OP_CONST, c, +1);
        }
        uint32_t idx = 0;
        while (idx < mod->import_count && mod->imports[idx].kind != JS_IMPORT_META)
            idx++;
        if (idx == mod->import_count) {
            static const uint16_t meta_spec[] = {'i', 'm', 'p', 'o', 'r', 't', '.', 'm', 'e', 't', 'a'};
            JsString *spec = intern_atom(cx, meta_spec, 11);
            if (!spec || !mod_add_import(cx, mod, spec, NULL, JS_IMPORT_META, n->pos))
                return cerr(cx, n->pos, "out of memory");
        }
        if (idx > 0xFFFF)
            return cerr(cx, n->pos, "too many imports");
        return emit_op_u16(cx, JS_OP_IMPORT_NS, (uint16_t)idx, +1);
    }
    case JS_AST_NEW_TARGET: {
        /* the hidden local the function keeps it in (frame_setup fills it); an arrow's is its
         * enclosing function's, reached as any captured variable is */
        JsAstNode id = {0};
        id.kind = JS_AST_IDENT;
        id.pos = n->pos;
        id.units = new_target_name;
        id.len = sizeof new_target_name / sizeof new_target_name[0];
        return compile_ident_load(cx, &id);
    }
    case JS_AST_IDENT:
        return compile_ident_load(cx, n);
    case JS_AST_TEMPLATE:
        return compile_template(cx, n);
    case JS_AST_ARRAY:
        return compile_array(cx, n);
    case JS_AST_OBJECT:
        return compile_object(cx, n);
    case JS_AST_MEMBER:
        return compile_member_expr(cx, n);
    case JS_AST_CALL:
        return compile_call(cx, n);
    case JS_AST_NEW:
        return compile_new(cx, n);
    case JS_AST_FUNC_EXPR:
        return compile_function(cx, n);
    case JS_AST_SEQUENCE:
        for (uint32_t i = 0; i < n->count; i++) {
            if (!compile_expr(cx, n->items[i]))
                return false;
            if (i + 1 < n->count && !emit_op(cx, JS_OP_POP, -1))
                return false;
        }
        return true;
    case JS_AST_COND: {
        uint32_t pelse, pend;
        int truth = literal_truth(n->a);
        if (truth >= 0) /* V8 leaves out a literal test and the branch it does not take */
            return compile_expr(cx, truth ? n->b : n->c);
        if (!compile_expr(cx, n->a) || !emit_jump(cx, JS_OP_JUMP_IF_FALSE, -1, &pelse))
            return false;
        int d0 = cx->cur->depth;
        if (!compile_expr(cx, n->b) || !emit_jump(cx, JS_OP_JUMP, 0, &pend))
            return false;
        set_depth(cx, d0);
        patch_here(cx, pelse);
        if (!compile_expr(cx, n->c))
            return false;
        patch_here(cx, pend);
        return true;
    }
    case JS_AST_LOGICAL: {
        uint32_t end;
        /* V8 leaves out what a literal on the left decides */
        int truth = literal_truth(n->a);
        if (truth >= 0) {
            bool left;
            if (n->op == JS_T_QUESQUES)
                left = n->a->kind != JS_AST_NULL_LIT;
            else
                left = n->op == JS_T_ANDAND ? !truth : truth;
            return compile_expr(cx, left ? n->a : n->b);
        }
        if (!compile_expr(cx, n->a) || !emit_jump(cx, logical_peek_op(n->op), 0, &end) ||
            !emit_op(cx, JS_OP_POP, -1) || !compile_expr(cx, n->b))
            return false;
        patch_here(cx, end);
        return true;
    }
    case JS_AST_BINARY: {
        JsOp op = binop_opcode(n->op);
        if (op == JS_OP_NOP)
            return cerr(cx, n->pos, "unsupported operator");
        if (!compile_expr(cx, n->a) || !compile_expr(cx, n->b))
            return false;
        expr_pos(cx, n->pos2); /* the operator */
        return emit_op(cx, op, -1);
    }
    case JS_AST_UNARY:
        /* V8 places - + ~ at the operator; ! typeof void delete have no position of their own */
        switch ((JsTokKind)n->op) {
        case JS_T_MINUS:
            return compile_expr(cx, n->a) && (expr_pos(cx, n->pos), emit_op(cx, JS_OP_NEG, 0));
        case JS_T_PLUS:
            return compile_expr(cx, n->a) && (expr_pos(cx, n->pos), emit_op(cx, JS_OP_POS, 0));
        case JS_T_NOT:
            return compile_expr(cx, n->a) && emit_op(cx, JS_OP_NOT, 0);
        case JS_T_TILDE:
            return compile_expr(cx, n->a) && (expr_pos(cx, n->pos), emit_op(cx, JS_OP_BITNOT, 0));
        case JS_T_VOID:
            return compile_expr(cx, n->a) && emit_op(cx, JS_OP_POP, -1) &&
                   emit_op(cx, JS_OP_UNDEFINED, +1);
        case JS_T_TYPEOF:
            /* a name has no position of its own here (V8 loads it without one) */
            if (n->a->kind == JS_AST_IDENT && !(n->a->flags & JS_F_PAREN) &&
                resolve_local_in(cx->cur, n->a->units, n->a->len) >= 0)
                return load_ident(cx, n->a) && emit_op(cx, JS_OP_TYPEOF, 0);
            if (n->a->kind == JS_AST_IDENT &&
                resolve_local_in(cx->cur, n->a->units, n->a->len) < 0) {
                bool ic;
                int up = resolve_upvalue(cx, cx->cur, n->a->units, n->a->len, &ic);
                if (cx->err_msg)
                    return false;
                if (up >= 0)
                    return load_ident(cx, n->a) && emit_op(cx, JS_OP_TYPEOF, 0);
                if (cx->module && resolve_module_binding(cx, n->a->units, n->a->len)) {
                    int m = emit_module_load(cx, n->a);
                    return m > 0 && emit_op(cx, JS_OP_TYPEOF, 0);
                }
                uint16_t c;
                if (!atom_const(cx, n->a->units, n->a->len, n->a->pos, &c))
                    return false;
                return emit_op_u16(cx, cx->repl ? JS_OP_GET_LEXICAL_SOFT : JS_OP_GET_GLOBAL_SOFT,
                                   c, +1) &&
                       emit_op(cx, JS_OP_TYPEOF, 0);
            }
            return compile_expr(cx, n->a) && emit_op(cx, JS_OP_TYPEOF, 0);
        case JS_T_DELETE: {
            const JsAstNode *m = n->a;
            if (m->kind != JS_AST_MEMBER)
                return compile_expr(cx, m) && emit_op(cx, JS_OP_POP, -1) &&
                       emit_op(cx, JS_OP_TRUE, +1);
            /* `delete a?.b`, `delete a?.b.c`: a nullish link anywhere in the chain makes the whole
             * expression true, as V8 has it; OPT_CHAIN leaves undefined where the result goes */
            JsPatchList opt = {0};
            if (!compile_chain_part(cx, m->a, &opt))
                return false;
            if (m->flags & JS_F_OPTIONAL) {
                uint32_t patch;
                if (!emit_jump(cx, JS_OP_OPT_CHAIN, 0, &patch) || !patch_list_add(cx, &opt, patch))
                    return false;
            }
            if (m->flags & JS_F_COMPUTED) {
                if (!compile_expr(cx, m->b))
                    return false;
            } else {
                if (!emit_string_const(cx, m->units, m->len, m->pos))
                    return false;
            }
            if (!emit_op(cx, JS_OP_DELETE_PROP, -1))
                return false;
            if (!opt.count)
                return true;
            uint32_t done;
            if (!emit_jump(cx, JS_OP_JUMP, 0, &done))
                return false;
            for (uint32_t i = 0; i < opt.count; i++)
                patch_here(cx, opt.offs[i]);
            if (!emit_op(cx, JS_OP_POP, -1) || !emit_op(cx, JS_OP_TRUE, +1))
                return false;
            patch_here(cx, done);
            return true;
        }
        default:
            return cerr(cx, n->pos, "unsupported unary operator");
        }
    case JS_AST_UPDATE:
        return compile_update(cx, n);
    case JS_AST_ASSIGN:
        return compile_assign(cx, n);
    case JS_AST_AWAIT:
        expr_pos(cx, n->pos);
        /* operand in, result out: net stack effect 0 */
        if (!compile_expr(cx, n->a))
            return false;
        expr_pos(cx, n->pos); /* `await`: where an async frame shows it waits */
        return emit_op(cx, JS_OP_AWAIT, 0);
    case JS_AST_IMPORT_CALL:
        /* A literal specifier is knowable now; note it for tooling that
         * bundles a module with what it may load (the opcode is unchanged). */
        if (cx->module && n->a && n->a->kind == JS_AST_STRING) {
            JsString *spec = intern_atom(cx, n->a->units, n->a->len);
            if (!spec || !mod_add_dyn(cx, cx->module, spec))
                return false;
        }
        if (!compile_expr(cx, n->a))
            return false;
        /* the options after the specifier, per spec order; the op takes the pair as one array
         * (its helper reads `with`), so the dispatch loop's case is unchanged */
        if (n->b ? !compile_expr(cx, n->b) : !emit_op(cx, JS_OP_UNDEFINED, +1))
            return false;
        if (!emit_op_u16(cx, JS_OP_NEW_ARRAY, 2, -1))
            return false;
        /* [specifier, options] in, promise out: net stack effect 0 */
        expr_pos(cx, n->pos);
        return emit_op(cx, JS_OP_DYNAMIC_IMPORT, 0);
    case JS_AST_REGEX: {
#ifdef LAMASSU_HAS_REGEX
        /* the parser has checked the pattern (an early error); the opcode compiles it at
         * evaluation (a literal yields a fresh object each time) */
        uint16_t csrc, cflags;
        if (!atom_const(cx, n->units, n->len, n->pos, &csrc) ||
            !atom_const(cx, n->units2, n->len2, n->pos, &cflags))
            return false;
        return emit_op_u16(cx, JS_OP_NEW_REGEXP, csrc, +1) && emit_u16(cx, cflags);
#else
        return cerr(cx, n->pos, "regex support is not compiled into this build");
#endif
    }
    case JS_AST_SPREAD:
        return cerr(cx, n->pos, "spread is not valid here");
    default:
        return cerr(cx, n->pos, "unsupported expression");
    }
}

/* ---- functions ---- */

/* Binds parameters into locals; emits default/destructuring prologue. */
static bool uses_new_target(const JsAstNode *n, int depth);

static bool bind_params_inner(JsCompiler *cx, const JsAstNode *fnode, uint16_t *n_params,
                              bool *has_rest);

static bool bind_params(JsCompiler *cx, const JsAstNode *fnode, uint16_t *n_params,
                        bool *has_rest) {
    bool ok = bind_params_inner(cx, fnode, n_params, has_rest);
    cx->binding_params = false;
    return ok;
}

static bool bind_params_inner(JsCompiler *cx, const JsAstNode *fnode, uint16_t *n_params,
                              bool *has_rest) {
    JsFuncState *fs = cx->cur;
    uint32_t count = fnode->count;
    *has_rest = false;
    uint16_t np = 0;

    /* Pass 1: one slot per positional parameter (the rest parameter, the last, included: the
     * call fills its slot with the array). */
    cx->binding_params = true;
    for (uint32_t i = 0; i < count; i++) {
        const JsAstNode *p = fnode->items[i];
        const JsAstNode *name_node = p;
        if (p->kind == JS_AST_REST) {
            *has_rest = true;
            name_node = p->a;
        } else if (p->kind == JS_AST_DEFAULT) {
            name_node = p->a;
        }
        if (name_node->kind == JS_AST_IDENT) {
            uint16_t slot;
            if (!declare_local(cx, name_node->units, name_node->len, false, name_node->pos, 0, &slot))
                return false;
        } else {
            /* anonymous slot for a destructuring parameter */
            uint16_t slot;
            if (!declare_local(cx, NULL, 0, false, p->pos, 0, &slot))
                return false;
        }
        np++;
    }
    *n_params = np;
    cx->binding_params = false; /* the hidden locals that follow are no parameters */

    /* `arguments`: one hidden local directly after the params (slot == np),
     * declared before pattern names so default-value expressions can read
     * it. Arrows have none — their `arguments` resolves outward. The parser
     * already rejects `arguments` as a binding name, so no clash is possible.
     * frame_setup fills the slot only when JS_FN_USES_ARGUMENTS ends up set. */
    if (!fs->is_arrow) {
        static const uint16_t args_name[] = {'a','r','g','u','m','e','n','t','s'};
        uint16_t slot;
        if (!declare_local(cx, args_name, 9, false, fnode->pos, 0, &slot))
            return false;
        if (slot != np)
            return cerr(cx, fnode->pos, "internal error: arguments slot misplaced");
        fs->arguments_local = (int)fs->local_count - 1;
        /* new.target, when the function (or one of its arrows) reads it: the next slot */
        bool nt = false;
        for (uint32_t i = 0; i < count && !nt; i++)
            nt = uses_new_target(fnode->items[i], 0);
        if (nt || uses_new_target(fnode->a, 0)) {
            if (!declare_local(cx, new_target_name, sizeof new_target_name / sizeof new_target_name[0], true,
                               fnode->pos, 0, &slot))
                return false;
            if (slot != np + 1)
                return cerr(cx, fnode->pos, "internal error: new.target slot misplaced");
            fs->uses_new_target = true;
        }
    }

    /* Pass 2: pre-declare names introduced by patterns (slots after params). */
    cx->binding_params = true;
    for (uint32_t i = 0; i < count; i++) {
        const JsAstNode *p = fnode->items[i];
        const JsAstNode *target = p->kind == JS_AST_DEFAULT || p->kind == JS_AST_REST ? p->a : p;
        if (target->kind == JS_AST_ARRAY_PATTERN || target->kind == JS_AST_OBJECT_PATTERN) {
            if (!pattern_declare(cx, target, false, 0, false))
                return false;
        }
    }
    cx->binding_params = false;

    /* A named function expression sees its own name, as a constant holding the function, unless
     * a parameter has that name (and a declaration in the body shadows it, being a scope in). */
    if (fs->binds_own_name) {
        bool taken = false;
        for (uint32_t i = 0; i < fs->local_count && !taken; i++)
            taken = units_equal(fs->locals[i].name, fs->locals[i].len, fnode->units, fnode->len);
        uint16_t slot;
        if (!taken && (!declare_local(cx, fnode->units, fnode->len, true, fnode->pos, 0, &slot) ||
                       !emit_op(cx, JS_OP_GET_CALLEE, +1) ||
                       !emit_op_u16(cx, JS_OP_SET_LOCAL, slot, 0) || !emit_op(cx, JS_OP_POP, -1)))
            return false;
    }

    /* Pass 3: prologue for defaults and destructuring. */
    for (uint32_t i = 0; i < count; i++) {
        const JsAstNode *p = fnode->items[i];
        const JsAstNode *target = p->kind == JS_AST_DEFAULT || p->kind == JS_AST_REST ? p->a : p;
        bool has_default = p->kind == JS_AST_DEFAULT;
        bool is_pattern = target->kind == JS_AST_ARRAY_PATTERN ||
                          target->kind == JS_AST_OBJECT_PATTERN;
        if (!has_default && !is_pattern)
            continue; /* plain ident: slot already holds the arg */
        if (is_pattern) /* V8's statement that destructures it is at the parameters' `(` */
            stmt_pos(cx, fnode->pos2 ? fnode->pos2 : target->pos);
        if (!emit_op_u16(cx, JS_OP_GET_LOCAL, fs->locals[i].slot, +1))
            return false;
        if (has_default) {
            uint32_t skip;
            if (!emit_op(cx, JS_OP_DUP, +1) || !emit_op(cx, JS_OP_UNDEFINED, +1) ||
                !emit_op(cx, JS_OP_STRICT_EQ, -1) ||
                !emit_jump(cx, JS_OP_JUMP_IF_FALSE, -1, &skip))
                return false;
            if (!emit_op(cx, JS_OP_POP, -1))
                return false;
            if (target->kind == JS_AST_IDENT
                    ? !compile_named_value(cx, p->b, target->units, target->len)
                    : !compile_expr(cx, p->b))
                return false;
            patch_here(cx, skip);
        }
        if (is_pattern) {
            if (!compile_pattern_store(cx, target, true))
                return false;
        } else { /* default on a plain ident: store back to its slot */
            if (!emit_op_u16(cx, JS_OP_SET_LOCAL, fs->locals[i].slot, 0) ||
                !emit_op(cx, JS_OP_POP, -1))
                return false;
        }
    }
    return true;
}

static bool compile_block_stmts(JsCompiler *cx, JsAstNode *const *stmts, uint32_t count, bool clear);

/* V8's NamedEvaluation: `const f = () => {}`, `f = function () {}`, `{ f: () => {} }`, a default
 * `f = () => {}` and `export default () => {}` name the function f (or default). Anything else
 * compiles as it is. */
static bool compile_named_value(JsCompiler *cx, const JsAstNode *value, const uint16_t *name,
                                uint32_t name_len) {
    if (is_anonymous_function(value))
        return compile_function_as(cx, value, name, name_len);
    return compile_expr(cx, value);
}

static bool compile_function(JsCompiler *cx, const JsAstNode *fnode) {
    return compile_function_as(cx, fnode, NULL, 0);
}

/* name: the name the function takes from where it is defined, used when it has none of its own */
/* Whether N uses new.target, itself or in an arrow (an arrow's is its function's), but not in a
 * function of its own: the function being compiled then keeps it in a hidden local */
static bool uses_new_target(const JsAstNode *n, int depth) {
    if (!n || depth > 512)
        return false;
    if (n->kind == JS_AST_NEW_TARGET)
        return true;
    if ((n->kind == JS_AST_FUNC_EXPR || n->kind == JS_AST_FUNC_DECL) && !(n->flags & JS_F_ARROW))
        return false; /* it has a new.target of its own */
    const JsAstNode *kids[4] = {n->a, n->b, n->c, n->d};
    for (int i = 0; i < 4; i++)
        if (uses_new_target(kids[i], depth + 1))
            return true;
    for (uint32_t i = 0; i < n->count; i++)
        if (uses_new_target(n->items[i], depth + 1))
            return true;
    return false;
}

static bool compile_function_as(JsCompiler *cx, const JsAstNode *fnode, const uint16_t *name,
                                uint32_t name_len) {
    if (++cx->func_depth > 200)
        return cerr(cx, fnode->pos, "functions nested too deeply");

    JsGcCell *cell = js_gc_new_cell(cx->vm, JS_KIND_FUNCTION, sizeof(JsFunctionCell));
    if (!cell)
        return cerr(cx, fnode->pos, "out of memory");
    JsFunctionCell *fn = (JsFunctionCell *)cell;
    memset((char *)fn + sizeof(JsGcCell), 0, sizeof *fn - sizeof(JsGcCell));
    fn->module = cx->module; /* nested fns share the module (exports/imports) */

    JsFuncState fs;
    memset(&fs, 0, sizeof fs);
    fs.parent = cx->cur;
    fs.fn = fn;
    fs.fn_value = js_value_from_cell(cell);
    fs.scratch_slot = -1;
    fs.arguments_local = -1;
    fs.is_arrow = (fnode->flags & JS_F_ARROW) != 0;
    /* not for `export default function f` (a declaration: f is the module's binding), which is
     * the one named function compiled with a name given from outside */
    fs.binds_own_name = fnode->kind == JS_AST_FUNC_EXPR && fnode->len && !fs.is_arrow && !name;
    js_gc_protect(cx->vm, &fs.fn_value);
    /* Intern the name only after fn is rooted (interning may collect). */
    if (fnode->len && !fs.is_arrow) {
        name = fnode->units;
        name_len = fnode->len;
    }
    if (name && name_len) {
        JsValue nm = js_atom(cx->vm, name, name_len);
        if (js_is_string(nm))
            ((JsFunctionCell *)js_value_cell(fs.fn_value))->name = js_value_string(nm);
    }
    cx->cur = &fs;

    bool ok = true;
    if (cx->infer_node == fnode) { /* V8's inferred name, for stack traces */
        cx->infer_node = NULL;
        JsValue dn = js_atom(cx->vm, cx->infer_units, cx->infer_len);
        if (js_is_string(dn))
            fn->debug_name = js_value_string(dn);
    }
    /* its text, for Function.prototype.toString: a slice of the one copy of the source */
    if (cx->src && fnode->src_end > fnode->src_start && fnode->src_end <= cx->src_len) {
        if (!cx->root->source) /* the root is rooted; so, through it, is the copy */
            cx->root->source = js_string_cell_new(cx->vm, cx->src, cx->src_len);
        ok = cx->root->source ? true : cerr(cx, fnode->pos, "out of memory");
        fn->source = cx->root->source;
        fn->src_start = fnode->src_start;
        fn->src_end = fnode->src_end;
    }
    uint16_t n_params = 0;
    bool has_rest = false;
    if (ok)
        ok = bind_params(cx, fnode, &n_params, &has_rest);
    if (ok) {
        if (fnode->flags & JS_F_EXPR_BODY) { /* arrow with expression body */
            ok = compile_expr(cx, fnode->a) && emit_op(cx, JS_OP_RETURN, -1);
        } else {
            ok = compile_block_stmts(cx, fnode->a->items, fnode->a->count, false);
            if (ok)
                ok = emit_op(cx, JS_OP_UNDEFINED, +1) && emit_op(cx, JS_OP_RETURN, -1);
        }
    }

    fn->n_params = n_params;
    /* `length`: the parameters before the first default or rest */
    fn->length = 0;
    while (fn->length < fnode->count && fnode->items[fn->length]->kind != JS_AST_DEFAULT &&
           fnode->items[fn->length]->kind != JS_AST_REST)
        fn->length++;
    fn->fn_flags = (uint8_t)((fs.is_arrow ? JS_FN_ARROW : 0) |
                             (has_rest ? JS_FN_HAS_REST : 0) |
                             ((fnode->flags & JS_F_ASYNC) ? JS_FN_ASYNC : 0) |
                             ((fnode->kind == JS_AST_FUNC_EXPR && (fnode->flags & JS_F_METHOD_FN))
                                  ? JS_FN_METHOD : 0) |
                             (fs.uses_arguments ? JS_FN_USES_ARGUMENTS : 0) |
                             (fs.uses_new_target ? JS_FN_NEW_TARGET : 0));
    fn->n_locals = fs.slot_max;
    fn->max_stack = (uint32_t)(fs.max_depth < 0 ? 0 : fs.max_depth) + 8;

    cx->cur = fs.parent;
    cx->func_depth--;
    if (!ok) {
        js_gc_unprotect(cx->vm, &fs.fn_value);
        return false;
    }

    /* Emit CLOSURE in the parent. */
    uint16_t cidx;
    if (!const_add(cx, js_value_from_cell(cell), &cidx)) {
        js_gc_unprotect(cx->vm, &fs.fn_value);
        return false;
    }
    js_gc_unprotect(cx->vm, &fs.fn_value);
    uint8_t flags = fs.is_arrow ? 1 : 0; /* bit0: capture `this` lexically */
    return emit_op_u16(cx, JS_OP_CLOSURE, cidx, +1) && emit8(cx, flags);
}

/* ---- statements ---- */

static bool compile_let_decl(JsCompiler *cx, const JsAstNode *n) {
    cx->decl_const = (n->flags & JS_F_CONST) != 0; /* for REPL DEFINE_LEXICAL */
    for (uint32_t i = 0; i < n->count; i++) {
        const JsAstNode *d = n->items[i];
        /* V8's statement for each declarator starts at its value */
        if (d->b)
            stmt_pos(cx, expr_start_pos(d->b));
        if (d->b) {
            if (d->a->kind == JS_AST_IDENT ? !compile_named_value(cx, d->b, d->a->units, d->a->len)
                                           : !compile_expr(cx, d->b))
                return false;
        } else if (!emit_op(cx, JS_OP_UNDEFINED, +1)) {
            return false;
        }
        cx->pattern_src = d->b;
        if (!compile_pattern_store(cx, d->a, true))
            return false;
    }
    return true;
}

static bool hoist_functions(JsCompiler *cx, JsAstNode *const *stmts, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        const JsAstNode *s = stmts[i];
        /* `export function f(){}` wraps the FUNC_DECL; unwrap it */
        bool exported = false;
        if (s->kind == JS_AST_EXPORT_NAMED && s->a && s->a->kind == JS_AST_FUNC_DECL) {
            if (!cx->module)
                return cerr(cx, s->pos, JS_ERR_NEEDS_MODULE_LOADER);
            s = s->a;
            exported = true;
        }
        if (s->kind == JS_AST_EXPORT_DEFAULT && (s->flags & JS_F_DEFAULT_DECL)) {
            /* `export default function` is a declaration: made at instantiation like the rest */
            if (!cx->module)
                return cerr(cx, s->pos, JS_ERR_NEEDS_MODULE_LOADER);
            static const uint16_t def_name[] = {'d', 'e', 'f', 'a', 'u', 'l', 't'};
            uint16_t c;
            stmt_pos(cx, s->pos);
            if (!compile_function_as(cx, s->a, def_name, 7))
                return false;
            const JsAstNode *f = named_default_decl(s);
            if (f) {
                /* a named one is the binding of its name, exported as `default` (and as
                 * whatever else `export { name }` says): analyze_module */
                if (emit_export_writes(cx, f->units, f->len, f->pos, JS_OP_INIT_EXPORT) <= 0)
                    return cx->err_msg ? false : cerr(cx, f->pos, "internal: export not bound");
            } else if (!atom_const(cx, def_name, 7, s->pos, &c) ||
                       !emit_op_u16(cx, JS_OP_INIT_EXPORT, c, 0)) {
                return false;
            }
            if (!emit_op(cx, JS_OP_POP, -1))
                return false;
            continue;
        }
        if (s->kind != JS_AST_FUNC_DECL)
            continue;
        if (!compile_function(cx, s))
            return false;
        if (!exported && is_repl_top(cx)) {
            /* REPL top-level function -> persistent lexical binding (not const) */
            uint16_t c;
            if (!atom_const(cx, s->units, s->len, s->pos, &c) ||
                !emit_op_u16(cx, JS_OP_DEFINE_LEXICAL, c, 0) || !emit8(cx, 0) ||
                !emit_op(cx, JS_OP_POP, -1))
                return false;
            continue;
        }
        if (exported ||
            (cx->module && cx->cur->is_module && resolve_module_binding(cx, s->units, s->len) &&
             resolve_module_binding(cx, s->units, s->len)->kind == JS_MB_EXPORT)) {
            /* exported function: initialize the export binding (under every name) */
            if (emit_export_writes(cx, s->units, s->len, s->pos, JS_OP_INIT_EXPORT) <= 0 ||
                !emit_op(cx, JS_OP_POP, -1))
                return cx->err_msg ? false : cerr(cx, s->pos, "internal: export not bound");
            continue;
        }
        int idx = resolve_local_in(cx->cur, s->units, s->len);
        if (idx < 0)
            return cerr(cx, s->pos, "internal: function not pre-declared");
        if (!emit_op_u16(cx, JS_OP_SET_LOCAL, cx->cur->locals[idx].slot, 0) ||
            !emit_op(cx, JS_OP_POP, -1))
            return false;
    }
    return true;
}

static bool compile_block_stmts(JsCompiler *cx, JsAstNode *const *stmts, uint32_t count, bool clear) {
    JsScopeMark m = scope_enter(cx);
    if (!prescan_declarations(cx, stmts, count, m.local_count))
        return false;
    if (!hoist_functions(cx, stmts, count))
        return false;
    for (uint32_t i = 0; i < count; i++) {
        if (!compile_stmt(cx, stmts[i]))
            return false;
    }
    return scope_leave_ex(cx, m, clear);
}

/* A block body's slots are cleared when the loop ends (loop_pop_patch_breaks), not each time */
static bool compile_loop_body(JsCompiler *cx, const JsAstNode *body) {
    if (body->kind == JS_AST_BLOCK)
        return compile_block_stmts(cx, body->items, body->count, false);
    return compile_stmt(cx, body);
}

static bool compile_for_of(JsCompiler *cx, const JsAstNode *n, const JsAstNode *labels, uint32_t nlabels) {
    JsFuncState *fs = cx->cur;
    JsScopeMark m = scope_enter(cx);
    stmt_pos(cx, v8_expr_pos(n->b)); /* V8: the subject, as a statement */
    if (!compile_expr(cx, n->b))
        return false;
    note_text(cx, n->b, false);
    if (!emit_op(cx, JS_OP_ITER_NEW, +1))
        return false;
    /* [it i], where an exit that leaves the loop (break, a labelled continue, return) finds
     * them to close the iterator: emit_cleanups pops down to them first */
    JsLoopInfo *loop = loop_push(cx, true, labels, nlabels);
    if (!loop)
        return false;
    loop->entry_depth = fs->depth - 2;
    loop->continue_depth = fs->depth;
    int ci = fs->cleanup_count;
    JsCleanup *cl = cleanup_push(cx, n->pos, CLEANUP_ITER);
    if (!cl)
        return false;
    loop->continue_floor = ci + 1;

    /* a throw out of the body (or its binding) closes the iterator; one from next() finds it
     * done (ITER_NEXT marks it so) */
    uint32_t handler;
    if (!emit_jump(cx, JS_OP_TRY_PUSH, 0, &handler))
        return false;
    uint32_t top = here(cx);
    loop->continue_target = top;

    uint32_t done;
    stmt_pos(cx, n->a->pos); /* each step: the target, as a statement */
    if (!emit_jump(cx, JS_OP_ITER_NEXT, +1, &done))
        return false;

    JsScopeMark body_scope = scope_enter(cx);
    loop->loopvar_slot = fs->slot_count;
    if (n->flags & JS_F_DECL) {
        if (!pattern_declare(cx, n->a, (n->flags & JS_F_CONST) != 0, body_scope.local_count,
                             false) ||
            !compile_pattern_store(cx, n->a, true))
            return false;
    } else {
        cx->for_of_target = n->a;
        if (!compile_pattern_store(cx, n->a, false))
            return false;
    }
    if (!compile_loop_body(cx, n->c))
        return false;
    if (!scope_leave_ex(cx, body_scope, false))
        return false;
    if (!emit_jump_to(cx, JS_OP_JUMP, 0, top))
        return false;
    set_depth(cx, loop->entry_depth);
    patch_here(cx, done);
    fs->cleanup_count = ci;
    uint32_t end;
    if (!emit_op(cx, JS_OP_TRY_POP, 0) || !emit_jump(cx, JS_OP_JUMP, 0, &end))
        return false;
    /* handler: [it i exc] */
    set_depth(cx, loop->entry_depth + 3);
    patch_here(cx, handler);
    if (!emit_op(cx, JS_OP_ITER_CLOSE_THROW, -2) || !emit_op(cx, JS_OP_THROW, -1))
        return false;
    set_depth(cx, loop->entry_depth);
    patch_here(cx, end);
    if (!loop_pop_patch_breaks(cx, loop))
        return false;
    return scope_leave(cx, m);
}

/* Whether a closure captured one of the locals at or above SLOT still in scope */
static bool loop_vars_captured(const JsFuncState *fs, int slot) {
    for (uint32_t i = 0; i < fs->local_count; i++)
        if ((int)fs->locals[i].slot >= slot && fs->locals[i].captured)
            return true;
    return false;
}

/* Whether N makes a function (and so may capture), anywhere inside it */
static bool makes_closure(const JsAstNode *n) {
    if (!n)
        return false;
    if (n->kind == JS_AST_FUNC_EXPR || n->kind == JS_AST_FUNC_DECL)
        return true;
    if (makes_closure(n->a) || makes_closure(n->b) || makes_closure(n->c) || makes_closure(n->d))
        return true;
    for (uint32_t i = 0; i < n->count; i++)
        if (makes_closure(n->items[i]))
            return true;
    return false;
}

static bool compile_for(JsCompiler *cx, const JsAstNode *n, const JsAstNode *labels, uint32_t nlabels) {
    JsScopeMark m = scope_enter(cx);
    bool has_let = n->a && n->a->kind == JS_AST_LET_DECL;
    if (n->a) {
        if (has_let) {
            for (uint32_t d = 0; d < n->a->count; d++) {
                if (!pattern_declare(cx, n->a->items[d]->a, (n->a->flags & JS_F_CONST) != 0,
                                     m.local_count, false))
                    return false;
            }
            if (!compile_let_decl(cx, n->a))
                return false;
        } else {
            stmt_pos(cx, expr_start_pos(n->a->a));
            if (!compile_expr(cx, n->a->a) || !emit_op(cx, JS_OP_POP, -1))
                return false;
        }
    }
    JsLoopInfo *loop = loop_push(cx, true, labels, nlabels);
    if (!loop)
        return false;
    if (has_let)
        loop->loopvar_slot = m.slot_count;

    uint32_t top = here(cx);
    uint32_t exit = 0;
    bool has_test = n->b != NULL;
    if (has_test) {
        stmt_pos(cx, v8_expr_pos(n->b)); /* V8: the condition, as a statement */
        if (!compile_expr(cx, n->b) || !emit_jump(cx, JS_OP_JUMP_IF_FALSE, -1, &exit))
            return false;
    }
    if (!compile_loop_body(cx, n->d))
        return false;
    for (uint32_t i = 0; i < loop->continues.count; i++)
        patch_here(cx, loop->continues.offs[i]);
    /* fresh per-iteration binding for captured loop vars: only when a closure took one, in the
     * head or the body (compiled by now, so their captures are known) or in the update clause
     * (compiled after this, so it is asked whether it makes a closure at all) */
    if (has_let && loop->loopvar_slot >= 0 &&
        (loop_vars_captured(cx->cur, loop->loopvar_slot) || (n->c && makes_closure(n->c)))) {
        if (!emit_op_u16(cx, JS_OP_CLOSE_UPVALS, (uint16_t)loop->loopvar_slot, 0))
            return false;
    }
    if (n->c) {
        stmt_pos(cx, v8_expr_pos(n->c));
        if (!compile_expr_discard(cx, n->c))
            return false;
    }
    if (!emit_jump_to(cx, JS_OP_JUMP, 0, top))
        return false;
    if (has_test)
        patch_here(cx, exit);
    if (!loop_pop_patch_breaks(cx, loop))
        return false;
    return scope_leave(cx, m);
}

static bool compile_while(JsCompiler *cx, const JsAstNode *n, bool is_do,
                          const JsAstNode *labels, uint32_t nlabels) {
    JsLoopInfo *loop = loop_push(cx, true, labels, nlabels);
    if (!loop)
        return false;
    /* V8 places the condition as a statement */
    if (is_do) {
        uint32_t top = here(cx);
        if (!compile_loop_body(cx, n->a))
            return false;
        for (uint32_t i = 0; i < loop->continues.count; i++)
            patch_here(cx, loop->continues.offs[i]);
        stmt_pos(cx, v8_expr_pos(n->b));
        if (!compile_expr(cx, n->b) || !emit_jump_to(cx, JS_OP_JUMP_IF_TRUE, -1, top))
            return false;
    } else {
        uint32_t top = here(cx);
        loop->continue_target = top;
        uint32_t exit;
        stmt_pos(cx, v8_expr_pos(n->a));
        if (!compile_expr(cx, n->a) || !emit_jump(cx, JS_OP_JUMP_IF_FALSE, -1, &exit))
            return false;
        if (!compile_loop_body(cx, n->b) || !emit_jump_to(cx, JS_OP_JUMP, 0, top))
            return false;
        patch_here(cx, exit);
    }
    if (!loop_pop_patch_breaks(cx, loop))
        return false;
    return true;
}

static bool compile_switch(JsCompiler *cx, const JsAstNode *n) {
    JsScopeMark m = scope_enter(cx);
    for (uint32_t i = 0; i < n->count; i++) {
        if (!prescan_declarations(cx, n->items[i]->items, n->items[i]->count, m.local_count))
            return false;
    }
    /* one scope for every case: jumping to a later case skips the declarations before it */
    for (uint32_t i = m.local_count; i < cx->cur->local_count; i++)
        if (cx->cur->locals[i].pending)
            cx->cur->locals[i].tdz_anywhere = true;
    for (uint32_t i = 0; i < n->count; i++) {
        if (!hoist_functions(cx, n->items[i]->items, n->items[i]->count))
            return false;
    }
    stmt_pos(cx, n->pos);
    if (!compile_expr(cx, n->a))
        return false;

    JsLoopInfo *sw = loop_push(cx, false, NULL, 0);
    if (!sw)
        return false;
    sw->entry_depth = cx->cur->depth - 1;

    uint32_t *body_patches = js_arena_alloc(&cx->arena, (size_t)(n->count ? n->count : 1) *
                                                            sizeof(uint32_t));
    if (!body_patches)
        return cerr(cx, n->pos, "out of memory");
    int default_idx = -1;
    for (uint32_t i = 0; i < n->count; i++) {
        const JsAstNode *c = n->items[i];
        if (!c->a) {
            default_idx = (int)i;
            continue;
        }
        if (!compile_expr(cx, c->a) || !emit_jump(cx, JS_OP_CASE, -1, &body_patches[i]))
            return false;
    }
    uint32_t no_match;
    if (!emit_op(cx, JS_OP_POP, -1) || !emit_jump(cx, JS_OP_JUMP, 0, &no_match))
        return false;

    int body_depth = cx->cur->depth;
    for (uint32_t i = 0; i < n->count; i++) {
        const JsAstNode *c = n->items[i];
        set_depth(cx, body_depth);
        if ((int)i == default_idx)
            patch_here(cx, no_match);
        else
            patch_here(cx, body_patches[i]);
        for (uint32_t s = 0; s < c->count; s++) {
            if (!compile_stmt(cx, c->items[s]))
                return false;
        }
    }
    if (default_idx < 0)
        patch_here(cx, no_match);
    if (!loop_pop_patch_breaks(cx, sw))
        return false;
    return scope_leave(cx, m);
}

static bool compile_try(JsCompiler *cx, const JsAstNode *n) {
    JsFuncState *fs = cx->cur;
    bool has_catch = n->c != NULL;
    bool has_finally = n->d != NULL;
    int start_depth = fs->depth;

    /* the try block's handler; under it, with both a catch and a finally, the one that runs
     * the finally for a throw out of the catch block. Both are installed here, at the depth the
     * statement begins at, so either finds the stack as it was and its exception on top */
    int ci = fs->cleanup_count;
    JsCleanup *cl = cleanup_push(cx, n->pos, CLEANUP_TRY);
    if (!cl)
        return false;
    cl->has_finally = has_finally;

    uint32_t handler_patch, catch_handler = 0;
    if (has_catch && has_finally) {
        if (!emit_jump(cx, JS_OP_TRY_PUSH, 0, &catch_handler))
            return false;
        cl->handlers = 2;
    }
    if (!emit_jump(cx, JS_OP_TRY_PUSH, 0, &handler_patch))
        return false;
    JsRegion tr = region_begin(fs);
    if (!compile_stmt(cx, n->a)) /* try block */
        return false;
    uint16_t try_hw = region_end(fs, tr), catch_hw = 0;
    if (!emit_cleanups(cx, ci, false)) /* TRY_POP, and the finally */
        return false;
    uint32_t end_normal;
    if (!emit_jump(cx, JS_OP_JUMP, 0, &end_normal))
        return false;

    /* Handler: thrown value on stack; the unwinder has popped the handler. */
    set_depth(cx, start_depth + 1);
    patch_here(cx, handler_patch);
    if (!region_exit(cx, tr, try_hw)) /* a throw left the try block's scopes behind */
        return false;

    JsPatchList catch_ends = {0};
    if (has_catch) {
        /* a throw from the catch block (its parameter's pattern too) runs the finally: the
         * cleanup now stands for that one handler. Without a finally nothing is installed */
        if (has_finally)
            fs->cleanups[ci].handlers = 1;
        else
            fs->cleanup_count = ci;
        JsRegion cr = region_begin(fs);
        JsScopeMark cm = scope_enter(cx);
        if (n->b) { /* catch binding */
            if (!pattern_declare(cx, n->b, false, cm.local_count, false) ||
                !compile_pattern_store(cx, n->b, true))
                return false;
        } else {
            if (!emit_op(cx, JS_OP_POP, -1)) /* discard thrown value */
                return false;
        }
        /* the block's own declarations are in the parameter's scope: `catch (e) { let e; }`
         * is a redeclaration */
        if (!prescan_declarations(cx, n->c->items, n->c->count, cm.local_count) ||
            !hoist_functions(cx, n->c->items, n->c->count))
            return false;
        for (uint32_t i = 0; i < n->c->count; i++) {
            if (!compile_stmt(cx, n->c->items[i]))
                return false;
        }
        if (!scope_leave(cx, cm))
            return false;
        catch_hw = region_end(fs, cr);
        if (has_finally && !emit_cleanups(cx, ci, false))
            return false;
        uint32_t ce;
        if (!emit_jump(cx, JS_OP_JUMP, 0, &ce) || !patch_list_add(cx, &catch_ends, ce))
            return false;

        if (has_finally) {
            /* exception during catch: run finally, rethrow */
            set_depth(cx, start_depth + 1);
            patch_here(cx, catch_handler);
            if (!region_exit(cx, cr, catch_hw))
                return false;
        }
    }

    if (has_finally) {
        /* the finally body isn't guarded by itself */
        JsPatchList gosubs = fs->cleanups[ci].gosubs;
        fs->cleanup_count = ci;
        /* rethrow path: value on stack, run finally, throw */
        set_depth(cx, start_depth + 1);
        if (!emit_gosub(cx, &gosubs) || !emit_op(cx, JS_OP_THROW, -1))
            return false;
        /* Emit finally body as a subroutine and patch all GOSUBs to it. */
        uint32_t body = here(cx);
        for (uint32_t i = 0; i < gosubs.count; i++)
            patch_at(cx, gosubs.offs[i], body);
        set_depth(cx, start_depth + 2); /* [pending, return address], whichever way it is entered */
        /* a break or a return runs it with the try or catch block's scopes left behind */
        if (!region_exit(cx, tr, try_hw > catch_hw ? try_hw : catch_hw))
            return false;
        if (!compile_stmt(cx, n->d) || !emit_op(cx, JS_OP_RET_SUB, -1))
            return false;
    }

    set_depth(cx, start_depth);
    patch_here(cx, end_normal);
    for (uint32_t i = 0; i < catch_ends.count; i++)
        patch_here(cx, catch_ends.offs[i]);
    return true;
}

static bool compile_stmt_labeled(JsCompiler *cx, const JsAstNode *n) {
    /* every label of a chain names the one statement under it: `a: b: for (...) continue a;` */
    const JsAstNode *body = n->a;
    uint32_t nlabels = 1;
    while (body->kind == JS_AST_LABELED) {
        body = body->a;
        nlabels++;
    }
    switch ((JsAstKind)body->kind) {
    case JS_AST_WHILE:
        return compile_while(cx, body, false, n, nlabels);
    case JS_AST_DO_WHILE:
        return compile_while(cx, body, true, n, nlabels);
    case JS_AST_FOR:
        return compile_for(cx, body, n, nlabels);
    case JS_AST_FOR_OF:
        return compile_for_of(cx, body, n, nlabels);
    default: {
        JsLoopInfo *l = loop_push(cx, false, n, nlabels);
        if (!l)
            return false;
        l->is_label_only = true;
        if (!compile_stmt(cx, body))
            return false;
        if (!loop_pop_patch_breaks(cx, l))
            return false;
        return true;
    }
    }
}

static bool compile_stmt(JsCompiler *cx, const JsAstNode *n) {
    switch ((JsAstKind)n->kind) {
    case JS_AST_EMPTY:
    case JS_AST_FUNC_DECL: /* hoisted at block entry */
        return true;
    case JS_AST_BLOCK:
        return compile_block_stmts(cx, n->items, n->count, true);
    case JS_AST_EXPR_STMT:
        stmt_pos(cx, n->pos);
        if (!cx->cur->is_module)
            return compile_expr_discard(cx, n->a);
        return compile_expr(cx, n->a) && emit_op_u16(cx, JS_OP_SET_LOCAL, JS_COMPLETION_SLOT, 0) &&
               emit_op(cx, JS_OP_POP, -1);
    case JS_AST_LET_DECL:
        return compile_let_decl(cx, n);
    case JS_AST_IF: {
        uint32_t pelse;
        stmt_pos(cx, n->pos);
        if (!compile_expr(cx, n->a) || !emit_jump(cx, JS_OP_JUMP_IF_FALSE, -1, &pelse))
            return false;
        if (!compile_stmt(cx, n->b))
            return false;
        if (n->c) {
            uint32_t pend;
            if (!emit_jump(cx, JS_OP_JUMP, 0, &pend))
                return false;
            patch_here(cx, pelse);
            if (!compile_stmt(cx, n->c))
                return false;
            patch_here(cx, pend);
        } else {
            patch_here(cx, pelse);
        }
        return true;
    }
    case JS_AST_WHILE:
        return compile_while(cx, n, false, NULL, 0);
    case JS_AST_DO_WHILE:
        return compile_while(cx, n, true, NULL, 0);
    case JS_AST_FOR:
        return compile_for(cx, n, NULL, 0);
    case JS_AST_FOR_OF:
        return compile_for_of(cx, n, NULL, 0);
    case JS_AST_SWITCH:
        return compile_switch(cx, n);
    case JS_AST_TRY:
        return compile_try(cx, n);
    case JS_AST_BREAK:
    case JS_AST_CONTINUE: {
        bool is_break = n->kind == JS_AST_BREAK;
        JsLoopInfo *l = find_loop(cx, n->len ? n->units : NULL, n->len, !is_break);
        if (!l)
            return cerr(cx, n->pos, is_break ? "no matching loop or switch for 'break'"
                                             : "no matching loop for 'continue'");
        stmt_pos(cx, n->pos);
        int depth = cx->cur->depth;
        bool unwound = emit_cleanups(cx, is_break ? l->cleanup_floor : l->continue_floor, false) &&
                       emit_pops_to(cx, is_break ? l->entry_depth : l->continue_depth, false);
        cx->cur->depth = depth; /* what follows the jump is where the statement was */
        if (!unwound)
            return false;
        if (is_break) {
            uint32_t patch;
            if (!emit_jump(cx, JS_OP_JUMP, 0, &patch))
                return false;
            return patch_list_add(cx, &l->breaks, patch);
        }
        /* the blocks this continue leaves are not left again: a local a closure took in one
         * (in this time round or one before) is closed here, or the next time round would
         * share it. Their slots are cleared when the loop ends */
        if (cx->cur->captures != l->region.captures) {
            if (!emit_op_u16(cx, JS_OP_CLOSE_UPVALS, l->region.floor, 0))
                return false;
        } else if (l->continue_target != 0xFFFFFFFF && l->loopvar_slot >= 0) {
            /* A direct-jump continue (for-of) bypasses the body scope's
             * scope_leave, which is where the per-iteration loop binding is
             * closed. Close it here too, or a closure captured before the
             * continue would share the next iteration's binding. (do/while set
             * a continue_target but have no per-iteration binding, so their
             * loopvar_slot is -1 and this is skipped.) */
            if (!emit_op_u16(cx, JS_OP_CLOSE_UPVALS, (uint16_t)l->loopvar_slot, 0))
                return false;
        }
        if (l->continue_target != 0xFFFFFFFF)
            return emit_jump_to(cx, JS_OP_JUMP, 0, l->continue_target);
        uint32_t patch;
        if (!emit_jump(cx, JS_OP_JUMP, 0, &patch))
            return false;
        return patch_list_add(cx, &l->continues, patch);
    }
    case JS_AST_RETURN:
        if (cx->cur->is_module && !(cx->module && cx->module->entry))
            return cerr(cx, n->pos, "Illegal return statement");
        stmt_pos(cx, n->pos);
        if (n->a) {
            if (!compile_expr(cx, n->a))
                return false;
        } else if (!emit_op(cx, JS_OP_UNDEFINED, +1)) {
            return false;
        }
        if (cx->cur->cleanup_count) {
            int depth = cx->cur->depth;
            bool unwound = emit_cleanups(cx, 0, true);
            cx->cur->depth = depth;
            if (!unwound)
                return false;
        }
        return emit_op(cx, JS_OP_RETURN, -1);
    case JS_AST_THROW:
        stmt_pos(cx, n->pos);
        return compile_expr(cx, n->a) && emit_op(cx, JS_OP_THROW, -1);
    case JS_AST_LABELED:
        return compile_stmt_labeled(cx, n);
    case JS_AST_IMPORT:
    case JS_AST_EXPORT_ALL:
        if (!cx->module)
            return cerr(cx, n->pos, JS_ERR_NEEDS_MODULE_LOADER);
        /* bindings/deps handled at analyze/link/eval time; no runtime code */
        return true;
    case JS_AST_EXPORT_NAMED:
        if (!cx->module)
            return cerr(cx, n->pos, JS_ERR_NEEDS_MODULE_LOADER);
        if (n->a) /* export <declaration> */
            return compile_stmt(cx, n->a);
        return true; /* export { ... }: bindings resolved by name */
    case JS_AST_EXPORT_DEFAULT: {
        if (!cx->module)
            return cerr(cx, n->pos, JS_ERR_NEEDS_MODULE_LOADER);
        if (n->flags & JS_F_DEFAULT_DECL)
            return true; /* a function declaration: hoisted (hoist_functions) */
        /* exports.default = value (an anonymous function is named default) */
        stmt_pos(cx, n->pos);
        static const uint16_t dflt[] = {'d', 'e', 'f', 'a', 'u', 'l', 't'};
        if (!compile_named_value(cx, n->a, dflt, 7))
            return false;
        uint16_t c;
        static const uint16_t def_name[] = {'d', 'e', 'f', 'a', 'u', 'l', 't'};
        if (!atom_const(cx, def_name, 7, n->pos, &c))
            return false;
        return emit_op_u16(cx, JS_OP_INIT_EXPORT, c, 0) && emit_op(cx, JS_OP_POP, -1);
    }
    default:
        return cerr(cx, n->pos, "unsupported statement");
    }
}

/* ---- entry point ---- */

JsFunctionCell *js_compile_ast(JsContext *ctx, const JsAstNode *module, bool repl,
                               JsCompileError *err) {
    JsVm *vm = ctx->vm;
    JsCompiler cx;
    memset(&cx, 0, sizeof cx);
    cx.ctx = ctx;
    cx.vm = vm;
    cx.repl = repl;
    cx.src = module->units;
    cx.src_len = module->len;
    js_arena_init(&cx.arena, vm);

    JsGcCell *cell = js_gc_new_cell(vm, JS_KIND_FUNCTION, sizeof(JsFunctionCell));
    if (!cell) {
        err->msg = "out of memory";
        err->pos = 0;
        return NULL;
    }
    JsFunctionCell *fn = (JsFunctionCell *)cell;
    memset((char *)fn + sizeof(JsGcCell), 0, sizeof *fn - sizeof(JsGcCell));

    JsFuncState fs;
    memset(&fs, 0, sizeof fs);
    fs.fn = fn;
    fs.fn_value = js_value_from_cell(cell);
    fs.is_module = true;
    cx.root = fn;
    fs.scratch_slot = -1;
    fs.slot_count = 1; /* slot 0: completion value */
    fs.slot_max = 1;
    cx.cur = &fs;
    js_gc_protect(vm, &fs.fn_value);
    /* the unit's source: its functions' text, and every frame's line and column in a trace */
    if (cx.src && cx.src_len)
        fn->source = js_string_cell_new(vm, cx.src, cx.src_len);

    bool ok = compile_block_stmts(&cx, module->items, module->count, false);
    if (ok)
        ok = emit_op_u16(&cx, JS_OP_GET_LOCAL, JS_COMPLETION_SLOT, +1) &&
             emit_op(&cx, JS_OP_RETURN, -1);

    fn->n_locals = fs.slot_max;
    fn->max_stack = (uint32_t)(fs.max_depth < 0 ? 0 : fs.max_depth) + 8;
    fn->n_params = 0;
    /* top-level await makes the module body a suspendable (async) fiber */
    if (module->flags & JS_F_HAS_TLA)
        fn->fn_flags |= JS_FN_ASYNC;

    js_gc_unprotect(vm, &fs.fn_value);
    js_arena_free(&cx.arena);
    if (!ok) {
        err->msg = cx.err_msg ? cx.err_msg : "compile error";
        err->pos = cx.err_pos;
        return NULL;
    }
    return fn;
}

/* ---- module analysis + module-body compilation ---- */

static JsString *intern_atom(JsCompiler *cx, const uint16_t *u, uint32_t len) {
    JsValue a = js_atom(cx->vm, u, len);
    return js_is_string(a) ? js_value_string(a) : NULL;
}

/* Records a dependency specifier (deduplicated). Returns false on OOM. */
static bool mod_add_dep(JsCompiler *cx, JsModule *m, JsString *spec) {
    for (uint32_t i = 0; i < m->dep_spec_count; i++)
        if (m->dep_specs[i] == spec)
            return true;
    JsString **na = js_realloc_raw(cx->vm, m->dep_specs,
                                   (size_t)m->dep_spec_count * sizeof(JsString *),
                                   (size_t)(m->dep_spec_count + 1) * sizeof(JsString *));
    if (!na)
        return false;
    m->dep_specs = na;
    m->dep_specs[m->dep_spec_count++] = spec;
    return true;
}

/* Records the specifier of an `import("literal")` (deduplicated). Returns
 * false on OOM. See JsModule.dyn_specs: tooling metadata, not a link edge. */
static bool mod_add_dyn(JsCompiler *cx, JsModule *m, JsString *spec) {
    for (uint32_t i = 0; i < m->dyn_spec_count; i++)
        if (m->dyn_specs[i] == spec)
            return true;
    JsString **na = js_realloc_raw(cx->vm, m->dyn_specs,
                                   (size_t)m->dyn_spec_count * sizeof(JsString *),
                                   (size_t)(m->dyn_spec_count + 1) * sizeof(JsString *));
    if (!na)
        return false;
    m->dyn_specs = na;
    m->dyn_specs[m->dyn_spec_count++] = spec;
    return true;
}

static JsModuleImport *mod_add_import(JsCompiler *cx, JsModule *m, JsString *spec,
                                      JsString *imported, uint8_t kind, uint32_t pos) {
    JsModuleImport *na = js_realloc_raw(cx->vm, m->imports,
                                        (size_t)m->import_count * sizeof(JsModuleImport),
                                        (size_t)(m->import_count + 1) * sizeof(JsModuleImport));
    if (!na)
        return NULL;
    m->imports = na;
    JsModuleImport *imp = &m->imports[m->import_count];
    imp->specifier = spec;
    imp->imported_name = imported;
    imp->kind = kind;
    imp->source = NULL;
    imp->requested = NULL;
    imp->pos = pos;
    m->import_count++;
    return imp;
}

static bool mod_add_star(JsCompiler *cx, JsModule *m, JsString *spec, uint8_t kind,
                         JsString *imported, JsString *exported, uint32_t pos) {
    JsStarExport *na = js_realloc_raw(cx->vm, m->stars,
                                      (size_t)m->star_count * sizeof(JsStarExport),
                                      (size_t)(m->star_count + 1) * sizeof(JsStarExport));
    if (!na)
        return false;
    m->stars = na;
    JsStarExport *s = &m->stars[m->star_count];
    s->specifier = spec;
    s->source = NULL;
    s->kind = kind;
    s->imported = imported;
    s->exported = exported;
    s->pos = pos;
    m->star_count++;
    return true;
}

static bool mbind_add(JsCompiler *cx, uint32_t *cap, JsModBinding b) {
    if (cx->mbind_count == *cap) {
        uint32_t ncap = *cap ? *cap * 2 : 8;
        JsModBinding *na = js_arena_alloc(&cx->arena, (size_t)ncap * sizeof(JsModBinding));
        if (!na)
            return false;
        if (cx->mbind_count)
            memcpy(na, cx->mbind, cx->mbind_count * sizeof(JsModBinding));
        cx->mbind = na;
        *cap = ncap;
    }
    cx->mbind[cx->mbind_count++] = b;
    return true;
}

/* V8 keeps a module's imports and its re-exports of imported names in maps keyed by the local
 * name, so it links them in the order of those names (code units; a prefix before the longer
 * name), not in source order. That order decides which of two link errors in one module is the
 * one reported and in which order the namespaces of star cycles are made, so the module record
 * is written in it: linking then only follows the arrays. */
typedef struct ModSortItem {
    const uint16_t *key; /* the local name */
    uint32_t len;
    uint32_t seq; /* position in the module record: equal names keep source order */
} ModSortItem;

typedef struct ModAnalysis {
    uint32_t cap; /* of cx->mbind */
    /* the re-exports of imported names (`import { a } from 'm'; export { a as b }`, `import *
     * as w from 'm'; export { w }`, `export * as z from 'm'`): each one's local name and its
     * place in mod->stars, where mod_order_links moves them behind the others */
    ModSortItem *keys;
    uint32_t reexport_count, reexport_cap;
    uint32_t ns_exports; /* `export * as` seen so far: numbers their hidden local names */
} ModAnalysis;

static bool mod_item_less(const ModSortItem *a, const ModSortItem *b) {
    uint32_t n = a->len < b->len ? a->len : b->len;
    for (uint32_t i = 0; i < n; i++)
        if (a->key[i] != b->key[i])
            return a->key[i] < b->key[i];
    if (a->len != b->len)
        return a->len < b->len;
    return a->seq < b->seq;
}

static void mod_sift_down(ModSortItem *v, uint32_t i, uint32_t n) {
    for (;;) {
        uint32_t c = 2 * i + 1;
        if (c >= n)
            return;
        if (c + 1 < n && mod_item_less(&v[c], &v[c + 1]))
            c++;
        if (!mod_item_less(&v[i], &v[c]))
            return;
        ModSortItem t = v[i];
        v[i] = v[c];
        v[c] = t;
        i = c;
    }
}

/* Heapsort: no two items compare equal (seq differs), so the order is the stable one */
static void mod_sort(ModSortItem *v, uint32_t n) {
    for (uint32_t i = n / 2; i-- > 0;)
        mod_sift_down(v, i, n);
    for (uint32_t end = n; end-- > 1;) {
        ModSortItem t = v[0];
        v[0] = v[end];
        v[end] = t;
        mod_sift_down(v, 0, end);
    }
}

/* The two atoms of a record that names two. Atoms are held weakly and a collection can run at
 * any allocation, so the first is rooted while the second is made; the caller stores both in
 * the module record (which is traced) before anything else allocates a cell. */
static bool intern_pair(JsCompiler *cx, const uint16_t *a, uint32_t alen, const uint16_t *b,
                        uint32_t blen, JsString **one, JsString **other) {
    JsValue first = js_atom(cx->vm, a, alen);
    if (!js_is_string(first))
        return false;
    js_gc_protect(cx->vm, &first);
    *other = intern_atom(cx, b, blen);
    js_gc_unprotect(cx->vm, &first);
    *one = js_value_string(first);
    return *other != NULL;
}

/* Records a re-export of an imported name. It goes into the module record at once, where its
 * atoms are traced; only its local name is kept aside, for mod_order_links to place it by. */
static bool mod_add_reexport(JsCompiler *cx, ModAnalysis *an, const uint16_t *key, uint32_t len,
                             JsModule *mod, JsString *spec, uint8_t kind, JsString *imported,
                             JsString *exported, uint32_t pos) {
    if (!mod_add_star(cx, mod, spec, kind, imported, exported, pos))
        return false;
    if (an->reexport_count == an->reexport_cap) {
        uint32_t ncap = an->reexport_cap ? an->reexport_cap * 2 : 8;
        ModSortItem *nk = js_arena_alloc(&cx->arena, (size_t)ncap * sizeof *nk);
        if (!nk)
            return false;
        if (an->reexport_count)
            memcpy(nk, an->keys, an->reexport_count * sizeof *nk);
        an->keys = nk;
        an->reexport_cap = ncap;
    }
    ModSortItem *k = &an->keys[an->reexport_count++];
    k->key = key;
    k->len = len;
    k->seq = mod->star_count - 1;
    return true;
}

/* Puts the imports in the order of their local names, and the re-exports of imported names in
 * the order of theirs behind the `export ... from` declarations, which stay in source order. */
static bool mod_order_links(JsCompiler *cx, ModAnalysis *an, JsModule *mod) {
    uint32_t n = mod->import_count;
    if (n > 1) {
        ModSortItem *v = js_arena_alloc(&cx->arena, (size_t)n * sizeof *v);
        JsModuleImport *old = js_arena_alloc(&cx->arena, (size_t)n * sizeof *old);
        uint16_t *at = js_arena_alloc(&cx->arena, (size_t)n * sizeof *at);
        if (!v || !old || !at)
            return false;
        memcpy(old, mod->imports, (size_t)n * sizeof *old);
        for (uint32_t i = 0; i < cx->mbind_count; i++) { /* every import has one binding */
            JsModBinding *b = &cx->mbind[i];
            if (b->kind == JS_MB_EXPORT)
                continue;
            v[b->import_index].key = b->name;
            v[b->import_index].len = b->len;
            v[b->import_index].seq = b->import_index;
        }
        mod_sort(v, n);
        for (uint32_t i = 0; i < n; i++) {
            mod->imports[i] = old[v[i].seq];
            at[v[i].seq] = (uint16_t)i;
        }
        for (uint32_t i = 0; i < cx->mbind_count; i++)
            if (cx->mbind[i].kind != JS_MB_EXPORT)
                cx->mbind[i].import_index = at[cx->mbind[i].import_index];
    }
    uint32_t stars = mod->star_count, held = an->reexport_count;
    if (held) {
        JsStarExport *old = js_arena_alloc(&cx->arena, (size_t)stars * sizeof *old);
        uint8_t *is_held = js_arena_alloc(&cx->arena, stars);
        if (!old || !is_held)
            return false;
        memcpy(old, mod->stars, (size_t)stars * sizeof *old);
        memset(is_held, 0, stars);
        for (uint32_t i = 0; i < held; i++)
            is_held[an->keys[i].seq] = 1;
        uint32_t out = 0;
        for (uint32_t i = 0; i < stars; i++)
            if (!is_held[i])
                mod->stars[out++] = old[i];
        mod_sort(an->keys, held);
        for (uint32_t i = 0; i < held; i++)
            mod->stars[out++] = old[an->keys[i].seq];
    }
    return true;
}

/* Adds exported names from a declaration (let/const/function) to mbind. */
static bool mbind_add_export(JsCompiler *cx, uint32_t *cap, const uint16_t *local,
                             uint32_t local_len, const uint16_t *exp, uint32_t exp_len,
                             bool is_const, bool lexical) {
    JsModBinding b;
    b.name = local;
    b.len = local_len;
    b.kind = JS_MB_EXPORT;
    b.is_const = is_const;
    b.lexical = lexical;
    b.import_index = 0;
    b.export_name = exp ? exp : local;
    b.export_len = exp ? exp_len : local_len;
    return mbind_add(cx, cap, b);
}

/* Collects binding names of a declaration pattern into the export list. */
static bool export_pattern_names(JsCompiler *cx, uint32_t *cap, const JsAstNode *pat,
                                 bool is_const) {
    switch ((JsAstKind)pat->kind) {
    case JS_AST_IDENT:
        return mbind_add_export(cx, cap, pat->units, pat->len, NULL, 0, is_const, true);
    case JS_AST_DEFAULT:
        return export_pattern_names(cx, cap, pat->a, is_const);
    case JS_AST_ARRAY_PATTERN:
        for (uint32_t i = 0; i < pat->count; i++) {
            const JsAstNode *el = pat->items[i];
            if (el->kind == JS_AST_HOLE)
                continue;
            if (!export_pattern_names(cx, cap, el->kind == JS_AST_REST ? el->a : el, is_const))
                return false;
        }
        return true;
    case JS_AST_OBJECT_PATTERN:
        for (uint32_t i = 0; i < pat->count; i++) {
            const JsAstNode *prop = pat->items[i];
            if (!export_pattern_names(cx, cap, prop->kind == JS_AST_REST ? prop->a : prop->b,
                                      is_const))
                return false;
        }
        return true;
    default:
        return true;
    }
}

/* True if the declaration pattern binds `name`. */
static bool pattern_binds(const JsAstNode *pat, const uint16_t *name, uint32_t len) {
    switch ((JsAstKind)pat->kind) {
    case JS_AST_IDENT:
        return units_equal(pat->units, pat->len, name, len);
    case JS_AST_DEFAULT:
        return pattern_binds(pat->a, name, len);
    case JS_AST_ARRAY_PATTERN:
        for (uint32_t i = 0; i < pat->count; i++) {
            const JsAstNode *el = pat->items[i];
            if (el->kind != JS_AST_HOLE && pattern_binds(el->kind == JS_AST_REST ? el->a : el, name, len))
                return true;
        }
        return false;
    case JS_AST_OBJECT_PATTERN:
        for (uint32_t i = 0; i < pat->count; i++) {
            const JsAstNode *prop = pat->items[i];
            if (pattern_binds(prop->kind == JS_AST_REST ? prop->a : prop->b, name, len))
                return true;
        }
        return false;
    default:
        return false;
    }
}

/*
 * One name of `export { a, b as c }`, resolved as V8 does: an imported name is re-exported
 * (an indirect export, which importers follow to the defining module), a top-level let/const
 * or function becomes an export binding with that declaration's rules, anything else is a
 * SyntaxError.
 */
static bool list_export(JsCompiler *cx, ModAnalysis *an, const JsAstNode *module, JsModule *mod,
                        const JsAstNode *sp) {
    uint32_t *cap = &an->cap;
    const uint16_t *name = sp->units, *exp = sp->units2;
    uint32_t len = sp->len, exp_len = sp->len2;
    for (uint32_t i = 0; i < cx->mbind_count; i++) {
        JsModBinding *b = &cx->mbind[i];
        if (b->kind == JS_MB_EXPORT || !units_equal(b->name, b->len, name, len))
            continue;
        JsModuleImport *imp = &mod->imports[b->import_index];
        JsString *ex = intern_atom(cx, exp, exp_len);
        if (!ex || !mod_add_reexport(cx, an, b->name, b->len, mod, imp->specifier,
                                     b->kind == JS_MB_IMPORT_NS ? JS_REEXP_NS : JS_REEXP_NAMED,
                                     b->kind == JS_MB_IMPORT_NS ? NULL : imp->imported_name, ex,
                                     imp->pos)) /* V8 points a link error at the import */
            return cerr(cx, sp->pos, "out of memory");
        return true;
    }
    for (uint32_t i = 0; i < module->count; i++) {
        const JsAstNode *d = module->items[i];
        if (d->kind == JS_AST_EXPORT_NAMED && d->a)
            d = d->a;
        if (d->kind == JS_AST_LET_DECL) {
            for (uint32_t k = 0; k < d->count; k++)
                if (pattern_binds(d->items[k]->a, name, len))
                    return mbind_add_export(cx, cap, name, len, exp, exp_len,
                                            (d->flags & JS_F_CONST) != 0, true);
        } else if ((d->kind == JS_AST_FUNC_DECL && units_equal(d->units, d->len, name, len)) ||
                   (named_default_decl(d) &&
                    units_equal(named_default_decl(d)->units, named_default_decl(d)->len, name, len))) {
            return mbind_add_export(cx, cap, name, len, exp, exp_len, false, false);
        }
    }
    /* the parser reports an export of an undeclared name (exports_check) */
    return cerr(cx, sp->pos, js_compile_error_fmt(cx->vm, "internal: export '%U' not bound", name, len));
}

/* Gives the exports object every name the module itself exports before anything runs: linking
 * resolves names against it. A let/const export (and an `export default` expression) starts in
 * the TDZ, so that a read ahead of the declaration throws as in V8; a function declaration's
 * is undefined until instantiation makes the function. */
static bool exports_start_in_tdz(JsCompiler *cx, const JsAstNode *module, JsModule *mod) {
    JsValue tdz;
    tdz.bits = JS_SPECIAL_TDZ;
    for (uint32_t i = 0; i < cx->mbind_count; i++) {
        JsModBinding *b = &cx->mbind[i];
        if (b->kind != JS_MB_EXPORT)
            continue;
        JsString *k = intern_atom(cx, b->export_name, b->export_len);
        if (!k || !js_map_set(cx->vm, &mod->exports->props, k, b->lexical ? tdz : js_undefined()))
            return cerr(cx, 0, "out of memory");
    }
    for (uint32_t i = 0; i < module->count; i++) {
        const JsAstNode *n = module->items[i];
        if (n->kind != JS_AST_EXPORT_DEFAULT || named_default_decl(n))
            continue;
        static const uint16_t d[] = {'d', 'e', 'f', 'a', 'u', 'l', 't'};
        JsString *k = intern_atom(cx, d, 7);
        if (!k || !js_map_set(cx->vm, &mod->exports->props, k,
                              (n->flags & JS_F_DEFAULT_DECL) ? js_undefined() : tdz))
            return cerr(cx, 0, "out of memory");
    }
    return true;
}

/* The module request of an import or re-export: its specifier, with the attributes the parser
 * encoded after it (n->d) appended */
static JsString *module_request(JsCompiler *cx, const JsAstNode *n) {
    for (uint32_t i = 0; i < n->len; i++)
        if (!n->units[i]) { /* it would read as the attributes the request carries after one */
            cerr(cx, n->pos, "A module specifier may not contain a NUL character");
            return NULL;
        }
    if (!n->d)
        return intern_atom(cx, n->units, n->len);
    uint32_t len = n->len + n->d->len;
    uint16_t *u = js_arena_alloc(&cx->arena, (size_t)len * sizeof *u);
    if (!u)
        return NULL;
    memcpy(u, n->units, n->len * sizeof *u);
    memcpy(u + n->len, n->d->units, n->d->len * sizeof *u);
    return intern_atom(cx, u, len);
}

static bool analyze_module(JsCompiler *cx, const JsAstNode *module, JsModule *mod) {
    ModAnalysis an;
    memset(&an, 0, sizeof an);
    for (uint32_t i = 0; i < module->count; i++) {
        const JsAstNode *n = module->items[i];
        switch ((JsAstKind)n->kind) {
        case JS_AST_IMPORT: {
            JsString *spec = module_request(cx, n);
            if (!spec || !mod_add_dep(cx, mod, spec))
                return cerr(cx, n->pos, "out of memory");
            for (uint32_t s = 0; s < n->count; s++) {
                const JsAstNode *sp = n->items[s];
                JsModBinding b;
                memset(&b, 0, sizeof b);
                b.name = sp->units2;
                b.len = sp->len2;
                if (sp->flags & JS_F_SPEC_NS) {
                    b.kind = JS_MB_IMPORT_NS;
                    if (!mod_add_import(cx, mod, spec, NULL, JS_IMPORT_NS, sp->pos))
                        return cerr(cx, n->pos, "out of memory");
                } else {
                    b.kind = JS_MB_IMPORT;
                    JsString *imported;
                    if (sp->flags & JS_F_SPEC_DEFAULT) {
                        static const uint16_t d[] = {'d','e','f','a','u','l','t'};
                        imported = intern_atom(cx, d, 7);
                    } else {
                        imported = intern_atom(cx, sp->units, sp->len);
                    }
                    if (!imported ||
                        !mod_add_import(cx, mod, spec, imported,
                                        (sp->flags & JS_F_SPEC_DEFAULT) ? JS_IMPORT_DEFAULT
                                                                        : JS_IMPORT_NAMED,
                                        sp->pos))
                        return cerr(cx, n->pos, "out of memory");
                }
                if (mod->import_count > 0x10000)
                    return cerr(cx, n->pos, "too many imports");
                b.import_index = (uint16_t)(mod->import_count - 1);
                if (!mbind_add(cx, &an.cap, b))
                    return cerr(cx, n->pos, "out of memory");
            }
            break;
        }
        case JS_AST_EXPORT_ALL: {
            JsString *spec = module_request(cx, n);
            if (!spec || !mod_add_dep(cx, mod, spec))
                return cerr(cx, n->pos, "out of memory");
            if (n->len2) {
                /* export * as ns from 'm': as V8 reads it, a namespace import under a local
                 * name no source can spell (".ns-export" and a count) and an export of that
                 * name. The name gives the import and the re-export their places in the
                 * order of linking. */
                static const char prefix[] = ".ns-export";
                char digits[10];
                uint32_t nd = 0, count = an.ns_exports++;
                do
                    digits[nd++] = (char)('0' + count % 10);
                while ((count /= 10) != 0);
                uint32_t klen = (uint32_t)(sizeof prefix - 1) + nd;
                uint16_t *key = js_arena_alloc(&cx->arena, (size_t)klen * sizeof *key);
                JsString *ns = intern_atom(cx, n->units2, n->len2);
                if (!key || !ns || !mod_add_import(cx, mod, spec, NULL, JS_IMPORT_NS, n->pos2))
                    return cerr(cx, n->pos, "out of memory");
                if (mod->import_count > 0x10000)
                    return cerr(cx, n->pos, "too many imports");
                for (uint32_t k = 0; k < klen; k++)
                    key[k] = (uint16_t)(k < sizeof prefix - 1 ? prefix[k] : digits[klen - 1 - k]);
                JsModBinding b;
                memset(&b, 0, sizeof b);
                b.name = key;
                b.len = klen;
                b.kind = JS_MB_IMPORT_NS;
                b.import_index = (uint16_t)(mod->import_count - 1);
                if (!mbind_add(cx, &an.cap, b) ||
                    !mod_add_reexport(cx, &an, key, klen, mod, spec, JS_REEXP_NS, NULL, ns, n->pos2))
                    return cerr(cx, n->pos, "out of memory");
            } else { /* export * from 'm' */
                if (!mod_add_star(cx, mod, spec, JS_REEXP_ALL, NULL, NULL, n->pos2))
                    return cerr(cx, n->pos, "out of memory");
            }
            break;
        }
        case JS_AST_EXPORT_NAMED:
            if (n->a) {
                const JsAstNode *d = n->a;
                if (d->kind == JS_AST_LET_DECL) {
                    bool is_const = (d->flags & JS_F_CONST) != 0;
                    for (uint32_t k = 0; k < d->count; k++)
                        if (!export_pattern_names(cx, &an.cap, d->items[k]->a, is_const))
                            return false;
                } else if (d->kind == JS_AST_FUNC_DECL) {
                    if (!mbind_add_export(cx, &an.cap, d->units, d->len, NULL, 0, false, false))
                        return false;
                }
            } else if (n->flags & JS_F_REEXPORT) { /* export { x as y } from 'm' (re-export) */
                JsString *spec = module_request(cx, n);
                if (!spec || !mod_add_dep(cx, mod, spec))
                    return cerr(cx, n->pos, "out of memory");
                for (uint32_t s = 0; s < n->count; s++) {
                    const JsAstNode *sp = n->items[s];
                    JsString *imp, *exp;
                    if (!intern_pair(cx, sp->units, sp->len, sp->units2, sp->len2, &imp, &exp) ||
                        !mod_add_star(cx, mod, spec, JS_REEXP_NAMED, imp, exp, sp->pos))
                        return cerr(cx, n->pos, "out of memory");
                }
            } /* export { a, b as c } (local): resolved below, once every binding is known */
            break;
        case JS_AST_EXPORT_DEFAULT: {
            /* `export default function f() {}` exports the binding f as `default`: assigning
             * to f changes what importers of the default read, as in V8 */
            static const uint16_t d[] = {'d', 'e', 'f', 'a', 'u', 'l', 't'};
            const JsAstNode *f = named_default_decl(n);
            if (f && !mbind_add_export(cx, &an.cap, f->units, f->len, d, 7, false, false))
                return false;
            break;
        }
        default:
            break;
        }
    }
    for (uint32_t i = 0; i < module->count; i++) {
        const JsAstNode *n = module->items[i];
        if (n->kind != JS_AST_EXPORT_NAMED || n->a || (n->flags & JS_F_REEXPORT))
            continue;
        for (uint32_t s = 0; s < n->count; s++)
            if (!list_export(cx, &an, module, mod, n->items[s]))
                return false;
    }
    if (!mod_order_links(cx, &an, mod))
        return cerr(cx, 0, "out of memory");
    /* a binding exported under several names (`export { x as a, x as b }`): the later names
     * are recorded as names of the first, so that linking knows them for one binding (two
     * `export *` bringing a and b under one name do not conflict) */
    for (uint32_t i = 0; i < cx->mbind_count; i++) {
        JsModBinding *b = &cx->mbind[i];
        if (b->kind != JS_MB_EXPORT)
            continue;
        JsModBinding *first = resolve_module_binding(cx, b->name, b->len);
        if (first == b || first->kind != JS_MB_EXPORT)
            continue;
        JsString *one, *other;
        if (!intern_pair(cx, first->export_name, first->export_len, b->export_name,
                         b->export_len, &one, &other) ||
            !mod_add_star(cx, mod, NULL, JS_REEXP_LOCAL, one, other, 0))
            return cerr(cx, 0, "out of memory");
    }
    return true;
}

JsFunctionCell *js_compile_module_body(JsContext *ctx, const JsAstNode *module,
                                       JsModule *mod, JsCompileError *err) {
    JsVm *vm = ctx->vm;
    JsCompiler cx;
    memset(&cx, 0, sizeof cx);
    cx.ctx = ctx;
    cx.vm = vm;
    cx.module = mod;
    cx.src = module->units;
    cx.src_len = module->len;
    js_arena_init(&cx.arena, vm);

    JsGcCell *cell = js_gc_new_cell(vm, JS_KIND_FUNCTION, sizeof(JsFunctionCell));
    if (!cell) {
        err->msg = "out of memory";
        err->pos = 0;
        return NULL;
    }
    JsFunctionCell *fn = (JsFunctionCell *)cell;
    memset((char *)fn + sizeof(JsGcCell), 0, sizeof *fn - sizeof(JsGcCell));
    fn->module = mod;

    JsFuncState fs;
    memset(&fs, 0, sizeof fs);
    fs.fn = fn;
    fs.fn_value = js_value_from_cell(cell);
    fs.is_module = true;
    cx.root = fn;
    fs.scratch_slot = -1;
    fs.slot_count = 1;
    fs.slot_max = 1;
    cx.cur = &fs;
    js_gc_protect(vm, &fs.fn_value);
    /* the unit's source: its functions' text, and every frame's line and column in a trace */
    if (cx.src && cx.src_len)
        fn->source = js_string_cell_new(vm, cx.src, cx.src_len);

    bool ok = analyze_module(&cx, module, mod) && exports_start_in_tdz(&cx, module, mod);
    if (ok) {
        /* compile_block_stmts, with the end of instantiation marked after the hoisting: the
         * loader runs every body in the graph up to there before any body goes on */
        JsScopeMark m = scope_enter(&cx);
        ok = prescan_declarations(&cx, module->items, module->count, m.local_count) &&
             hoist_functions(&cx, module->items, module->count) &&
             emit_op(&cx, JS_OP_MODULE_READY, 0);
        for (uint32_t i = 0; ok && i < module->count; i++)
            ok = compile_stmt(&cx, module->items[i]);
        ok = ok && scope_leave_ex(&cx, m, false);
    }
    /* an entry that runs off its end returned undefined, not its last expression */
    if (ok)
        ok = (mod->entry ? emit_op(&cx, JS_OP_UNDEFINED, +1)
                         : emit_op_u16(&cx, JS_OP_GET_LOCAL, JS_COMPLETION_SLOT, +1)) &&
             emit_op(&cx, JS_OP_RETURN, -1);

    fn->n_locals = fs.slot_max;
    fn->max_stack = (uint32_t)(fs.max_depth < 0 ? 0 : fs.max_depth) + 8;
    fn->n_params = 0;
    if (module->flags & JS_F_HAS_TLA)
        fn->fn_flags |= JS_FN_ASYNC;

    js_gc_unprotect(vm, &fs.fn_value);
    js_arena_free(&cx.arena);
    if (!ok) {
        err->msg = cx.err_msg ? cx.err_msg : "compile error";
        err->pos = cx.err_pos;
        return NULL;
    }
    return fn;
}
