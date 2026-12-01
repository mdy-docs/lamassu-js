#include "js_bytecode.h" /* js_builtins_init */
#include "lamassu_internal.h"
#include "js_error.h"
#include "js_weak.h" /* js_weak_vm_free */
#include "js_pool.h"

#define JS_GC_DEFAULT_THRESHOLD ((size_t)256 * 1024)

#include <stdlib.h>

static void *js_default_realloc(void *ud, void *ptr, size_t old_size, size_t new_size) {
    (void)ud;
    (void)old_size;
    if (new_size == 0) {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, new_size);
}

/* The heap limit has no room for NEED more bytes from the host. */
static bool over_limit(const JsVm *vm, size_t need) {
    return need && (vm->bytes_held > vm->heap_limit || need > vm->heap_limit - vm->bytes_held);
}

static void *realloc_impl(JsVm *vm, void *ptr, size_t old_size, size_t new_size,
                          bool limited) {
    if (new_size == 0) {
        if (ptr) {
            pool_realloc(vm, ptr, old_size, 0, false);
            vm->bytes_live -= old_size;
        }
        return NULL;
    }
    /* A budget spent by a native's work (JsContext.work_spent): refused as the heap limit
     * refuses, so the native stops here; the fiber throws the budget's error for it. */
    if (limited && new_size > old_size && js_running_ctx && js_running_ctx->work_spent)
        return NULL;
    /* A large block whose own charge (below) would spend the budget is not made at all: the
     * charge follows the allocation, and filling 128 MB of string is not something to do on credit. */
    if (limited && new_size > old_size && new_size >= JS_WORK_SETTLE &&
        js_work_refuse(JS_WORK_ALLOC + new_size))
        return NULL;
    /* Enforce the heap limit at the single byte-accounting choke point so that
     * bulk allocations (array/string buffers, hash tables) are capped too, not
     * just cell headers. What it caps is bytes_held, what the host has handed
     * out: a request is measured by what the host would have to add for it
     * (pool_need), which is nothing for a small block the pool has room for,
     * and a chunk for one it has not. That includes a large block shrinking to
     * a small one, which moves into the pool: the one shrink that can be
     * refused.
     *
     * In the way of a request, the limit first sends the pool's empty chunks
     * back to the host, which is what makes room for a large block where the
     * garbage was small ones. It does NOT collect. It used to, which made
     * every block that grows a GC safe point that only happened at the limit:
     * gc_stress collects where cells are made, so no test stood on those, and
     * the callers hold what they hold (the string being interned while the
     * atom table grows, the key going into a property map). A guest picks the
     * moment by filling the heap, and the cell is freed under its user. The
     * safe points are the ones the rooting contract names, where cells are
     * made: js_gc_new_cell collects and tries again when it is refused, and
     * the collector paces itself by the limit (js_gc_collect) so that garbage
     * does not stand in a block's way for long. A block asked for where
     * everything is rooted says so itself (js_realloc_safe and the other
     * named safe points of js_gc.c), and gets the same collection and second
     * try, with gc_stress collecting there as it does where a cell is made.
     *
     * The check applies while the collector is running as well. It used to be
     * skipped there, which is how the accounted total could exceed the limit:
     * the mark stack grew during marking and so was never charged. Nothing
     * allocates during a collection any more (the mark stack is sized ahead of
     * it, and sweep only frees), so the exemption bought nothing but a hole. */
    bool tight = false;
    if (limited && vm->heap_limit && over_limit(vm, pool_need(vm, ptr, old_size, new_size, false))) {
        pool_release(vm);
        if (over_limit(vm, pool_need(vm, ptr, old_size, new_size, false))) {
            /* no room for the host's memory: a run of empty pages, however well it fits (js_pool.h) */
            tight = true;
            if (over_limit(vm, pool_need(vm, ptr, old_size, new_size, true))) {
                vm->gc_wanted = true; /* the next safe point collects (js_gc_maybe) */
                return NULL;
            }
        }
    }
    void *p = pool_realloc(vm, ptr, old_size, new_size, tight);
    if (p)
        vm->bytes_live = vm->bytes_live - old_size + new_size;
    if (p && limited && new_size > old_size) /* guest data: the allocation and what it holds (or,
                                               * grown, what was copied into it) */
        js_work(JS_WORK_ALLOC + new_size);
    return p;
}

void *js_realloc_raw(JsVm *vm, void *ptr, size_t old_size, size_t new_size) {
    return realloc_impl(vm, ptr, old_size, new_size, true);
}

/*
 * For the collector's own bookkeeping — the root array and the mark stack.
 * Still counted in bytes_live, but NOT refused by heap_limit, because these are
 * not guest data: they are what makes guest data safe to trace. Refusing them
 * does not decline an allocation, it leaves a live value unrooted or a live
 * cell unmarked, which is a use-after-free rather than a clean error. Both are
 * small and bounded by C-stack depth, which is already capped (JS_MAX_FRAMES,
 * JS_MAX_REENTRY, JSBC_MAX_FN_DEPTH), so exempting them cannot become an
 * unbounded hole in the limit — and a guest can no longer pick the moment
 * rooting fails by driving the heap to its cap.
 */
void *js_realloc_internal(JsVm *vm, void *ptr, size_t old_size, size_t new_size) {
    return realloc_impl(vm, ptr, old_size, new_size, false);
}

JsVm *js_vm_new(const JsVmConfig *cfg) {
    JsReallocFn fn = cfg ? cfg->realloc_fn : NULL;
    void *ud = cfg ? cfg->alloc_ud : NULL;
    if (!fn)
        fn = js_default_realloc;

    JsVm *vm = fn(ud, NULL, 0, sizeof *vm);
    if (!vm)
        return NULL;
    memset(vm, 0, sizeof *vm);
    vm->realloc_fn = fn;
    vm->alloc_ud = ud;
    vm->bytes_live = sizeof *vm;
    vm->bytes_held = sizeof *vm;
    vm->gc_threshold_init =
        cfg && cfg->gc_threshold ? cfg->gc_threshold : JS_GC_DEFAULT_THRESHOLD;
    vm->gc_threshold = vm->gc_threshold_init;
    vm->gc_stress = cfg && cfg->gc_stress;
    vm->slice = vm->gc_stress ? 3 : JS_SLICE;
    vm->heap_limit = cfg ? cfg->heap_limit : 0;
    /* under a limit the collector paces itself by the room left (js_gc_collect): from the start */
    if (vm->heap_limit && vm->gc_threshold > vm->heap_limit / 2)
        vm->gc_threshold = vm->heap_limit / 2;
    vm->rng_state = cfg && cfg->rng_seed ? cfg->rng_seed
                                         : UINT64_C(0x9E3779B97F4A7C15);
    /* Derive a fixed string-hash seed only when the embedder supplied a seed.
     * Left 0 by default so hashing (and thus property/atom iteration order) is
     * byte-for-byte the historical FNV-1a; a supplied seed both randomizes
     * Math.random and hardens hashing against HashDoS. splitmix64 finalizer
     * spreads the 64-bit seed into the 32-bit basis. */
    if (cfg && cfg->rng_seed) {
        uint64_t z = cfg->rng_seed + UINT64_C(0x9E3779B97F4A7C15);
        z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
        z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
        z = z ^ (z >> 31);
        vm->hash_seed = (uint32_t)z;
    } else {
        vm->hash_seed = 0;
    }
    /* Reserve the root array now, while the allocator is fresh, so ordinary
     * nesting never grows it mid-operation. Failing here is a clean "no VM"
     * for the host; failing later would mean suspending the collector. */
    vm->roots = js_realloc_internal(vm, NULL, 0, JS_ROOTS_INIT_CAP * sizeof *vm->roots);
    if (!vm->roots) {
        fn(ud, vm, sizeof *vm, 0);
        return NULL;
    }
    vm->roots_cap = JS_ROOTS_INIT_CAP;
    return vm;
}

void js_vm_free(JsVm *vm) {
    if (!vm)
        return;
    js_jobs_free_all(vm); /* microtask queue holds raw job nodes */
    while (vm->contexts)
        js_context_free(vm->contexts);
    JsGcCell *c = vm->cells;
    while (c) {
        JsGcCell *next = c->next;
        js_gc_free_cell(vm, c, false); /* atom table torn down below */
        c = next;
    }
    vm->cells = NULL;
    js_atoms_free(vm);
    js_realloc_internal(vm, vm->roots, vm->roots_cap * sizeof *vm->roots, 0);
    js_realloc_internal(vm, vm->mark_stack, vm->mark_cap * sizeof *vm->mark_stack, 0);
    js_weak_vm_free(vm);
    /* The pool's chunks, now empty. One with a block still in use (a leak) stays with the host,
     * where whoever counts the host's blocks finds it. */
    pool_release(vm);
    JsReallocFn fn = vm->realloc_fn;
    void *ud = vm->alloc_ud;
    fn(ud, vm, sizeof *vm, 0);
}

JsVm *js_context_vm(JsContext *ctx) {
    return ctx->vm;
}

size_t js_vm_allocated_bytes(const JsVm *vm) {
    return vm->bytes_live;
}

size_t js_vm_held_bytes(const JsVm *vm) {
    return vm->bytes_held;
}

void js_vm_set_heap_limit(JsVm *vm, size_t bytes) {
    vm->heap_limit = bytes;
    /* The collector paced itself by the room the old limit left: by what this one leaves, as
     * at the end of a collection. Not by the limit alone (half of it, as js_vm_new starts a VM
     * that holds nothing): with more than half of it live that was a cycle due at once, which
     * paced the next above half the limit again, and so a collection of the whole heap for
     * every call from a host that sets its share after each of its own allocations. */
    js_gc_pace(vm);
}

size_t js_vm_heap_limit(const JsVm *vm) {
    return vm->heap_limit;
}

bool js_vm_out_of_memory(const JsVm *vm) {
    return vm->gc_suspended;
}

/* Async-signal-safe by construction: a single store to a sig_atomic_t. */
void js_vm_interrupt(JsVm *vm) {
    vm->interrupt = 1;
}

void js_vm_clear_interrupt(JsVm *vm) {
    vm->interrupt = 0;
}

bool js_vm_interrupted(const JsVm *vm) {
    return vm->interrupt != 0;
}

size_t js_gc_live_cells(const JsVm *vm) {
    return vm->cell_count;
}

static bool js_define_global(JsVm *vm, JsObject *globals, const char *name,
                             JsValue v, uint8_t attrs) {
    uint16_t units[16];
    size_t n = 0;
    while (name[n] && n < 16) {
        units[n] = (uint16_t)(unsigned char)name[n];
        n++;
    }
    JsValue key = js_atom(vm, units, n);
    if (!js_is_string(key))
        return false;
    if (!js_map_set(vm, &globals->props, js_value_string(key), v))
        return false;
    if (attrs) {
        js_map_add_attrs(&globals->props, js_value_string(key), attrs);
        globals->obj_flags |= JS_OBJ_ATTRS;
    }
    return true;
}

JsContext *js_context_new(JsVm *vm) {
    /* Raw allocation cannot collect, so it's safe to build ctx here, before
     * globals — js_object_new needs a JsContext (globals' [[Prototype]] is
     * ctx->object_proto), and this is the only way to have one to give it.
     * ctx isn't linked into vm->contexts (so not GC-visited) until after
     * globals is created below, so its not-yet-initialized fields are never
     * read by a collection that allocation might trigger. */
    JsContext *ctx = js_realloc_raw(vm, NULL, 0, sizeof *ctx);
    if (!ctx)
        return NULL;
#if JS_ASAN
    /* Each field is set by its own line below, and the allocator hands back what it likes: zeroes
     * on one platform, the last occupant's bytes on another. Under the address sanitizer the
     * block starts as all ones, so a field without its line fails the tests everywhere, not on
     * the one platform whose heap happened to hold the wrong thing. */
    memset(ctx, 0xff, sizeof *ctx);
#endif
    ctx->vm = vm;
    /* The host's, and nobody sets it but the host. */
    ctx->host_ud = NULL;
    ctx->string_methods = NULL;
    ctx->number_methods = NULL;
    ctx->boolean_methods = NULL;
    ctx->function_methods = NULL;
    ctx->function_proto = NULL;
    ctx->async_function_proto = NULL;
    ctx->promise_methods = NULL;
    ctx->object_proto = NULL;
    memset(ctx->accessor_fns, 0, sizeof ctx->accessor_fns);
    memset(ctx->intact, 0, sizeof ctx->intact);
    memset(ctx->species_ctors, 0, sizeof ctx->species_ctors);
    ctx->oom_spare = ctx->oom_given = NULL;
    memset(ctx->oom_strs, 0, sizeof ctx->oom_strs);
    memset(ctx->typeof_strs, 0, sizeof ctx->typeof_strs);
    ctx->array_proto = NULL;
    ctx->regexp_proto = NULL;
    ctx->date_proto = NULL;
    ctx->map_proto = NULL;
    ctx->set_proto = NULL;
    ctx->iterator_proto = NULL;
    ctx->iterator_ctor = NULL;
    for (int k = 0; k < JS_ITER_PROTO_COUNT; k++)
        ctx->iter_protos[k] = NULL;
    for (int k = 0; k < JS_ERROR_KIND_COUNT; k++)
        ctx->error_protos[k] = NULL;
    ctx->repl_scope = NULL;
    ctx->repl_const = NULL;
    ctx->modules = NULL;
    ctx->module_count = ctx->module_cap = 0;
    js_map_init(&ctx->module_index);
    /* NULL until the frontend's js_enable_source_modules grants it; a
     * runtime-only build has no way to set it at all. Field-by-field init
     * here means a new field is a deliberate line, not a silent garbage read
     * — this one is dereferenced through, so it must be set before use. */
    ctx->compile_source = NULL;
    ctx->entry_spec = NULL;
    ctx->async_evaluations = 0;
    ctx->eval_passes = 0;
    ctx->loader = NULL;
    ctx->canon = NULL;
    ctx->loader_ud = NULL;
    ctx->fiber = NULL;
    ctx->fuel = 0;
    ctx->fuel_left = 0;
    ctx->fuel_rest = 0;
    ctx->work_spent = false;
    ctx->fiber_pool_n = 0;
    ctx->error_pos = 0;
    ctx->running_native = NULL;
    ctx->native_act = NULL;
    ctx->error_ctor = NULL;
    ctx->builtins_ready = false;
    ctx->math_obj = ctx->json_obj = NULL;
    ctx->weakmap_proto = ctx->weakset_proto = ctx->weakref_proto = ctx->finreg_proto = NULL;
    ctx->weak_kept = NULL;
    ctx->stack_records = NULL;
    ctx->frame_roots = NULL;
    ctx->callsite_proto = NULL;
    ctx->callsite_records = NULL;
    ctx->formatting_stack = false;
    ctx->bigint_methods = NULL;
    ctx->regexp_ctor = NULL;
    ctx->re_subject = NULL;
    ctx->re_input = js_undefined();
    for (int i = 0; i < 20; i++)
        ctx->re_caps[i] = -1;
    ctx->re_last_paren[0] = ctx->re_last_paren[1] = -1;
    ctx->error_trace_count = 0;
    ctx->error_trace_value = js_undefined();
    ctx->raise_fresh = false;
    ctx->raise_trace = NULL;
    ctx->rejection_fn = NULL;
    ctx->rejection_ud = NULL;
    ctx->pending_error = js_undefined();
    ctx->join_stack = NULL;
    ctx->join_len = ctx->join_cap = 0;
    ctx->reentry_depth = 0;

    JsValue globals = js_object_new(ctx); /* safe point; ctx->object_proto is
                                           * still NULL, so this correctly
                                           * comes back prototype-less — see
                                           * the globalThis wiring below */
    if (!js_is_object(globals)) {
        js_realloc_raw(vm, ctx, sizeof *ctx, 0);
        return NULL;
    }
    ctx->globals = js_value_object(globals);
    ctx->next = vm->contexts;
    ctx->prev_link = &vm->contexts;
    if (vm->contexts)
        vm->contexts->prev_link = &ctx->next;
    vm->contexts = ctx;
    /* Global constants (globals are rooted via the context now). */
    /* undefined, NaN and Infinity read-only and not configurable, as V8's */
    const uint8_t fixed = JS_ATTR_READONLY | JS_ATTR_FIXED;
    if (!js_define_global(vm, ctx->globals, "undefined", js_undefined(), fixed) ||
        !js_define_global(vm, ctx->globals, "NaN", js_number(__builtin_nan("")), fixed) ||
        !js_define_global(vm, ctx->globals, "Infinity", js_number(__builtin_inf()), fixed) ||
        !js_define_global(vm, ctx->globals, "globalThis",
                          js_value_from_cell(&ctx->globals->gc), 0)) {
        js_context_free(ctx);
        return NULL;
    }
    if (!js_builtins_init(ctx) || !js_builtin_lengths_apply(ctx)) {
        js_context_free(ctx);
        return NULL;
    }
    ctx->builtins_ready = true; /* natives made from here on are the host's (or bind's) */
    /* globalThis is ctx->globals itself, created above before
     * ctx->object_proto existed (js_builtins_init creates it) — real JS has
     * it inherit Object.prototype like any other ordinary object, so wire
     * it up now that one exists. */
    ctx->globals->proto = js_value_from_cell(&ctx->object_proto->gc);
    /* `typeof`'s answers, each rooted by the context before the next is made */
    static const char *const type_names[JS_TYPEOF__COUNT] = {
        "number", "string", "boolean", "undefined", "function", "bigint", "object"};
    for (int i = 0; i < JS_TYPEOF__COUNT; i++) {
        uint16_t u[10];
        size_t n = strlen(type_names[i]);
        for (size_t k = 0; k < n; k++)
            u[k] = (uint16_t)type_names[i][k];
        JsValue s = js_atom(vm, u, n);
        if (!js_is_string(s)) {
            js_context_free(ctx);
            return NULL;
        }
        ctx->typeof_strs[i] = js_value_string(s);
    }
    /* The error out of memory is reported with, made while there is room for it */
    if (!js_oom_reserve(ctx)) {
        js_context_free(ctx);
        return NULL;
    }
    return ctx;
}

void js_context_free(JsContext *ctx) {
    if (!ctx)
        return;
    js_modules_free_registry(ctx); /* module cells are freed via the GC sweep */
    js_realloc_raw(ctx->vm, ctx->join_stack, ctx->join_cap * sizeof *ctx->join_stack, 0);
    *ctx->prev_link = ctx->next;
    if (ctx->next)
        ctx->next->prev_link = ctx->prev_link;
    js_realloc_raw(ctx->vm, ctx, sizeof *ctx, 0);
}

void js_set_module_loader(JsContext *ctx, JsModuleLoader load,
                          JsModuleCanonicalizer canon, void *ud) {
    ctx->loader = load;
    ctx->canon = canon;
    ctx->loader_ud = ud;
}

JsValue js_context_globals(JsContext *ctx) {
    return js_value_from_cell(&ctx->globals->gc);
}

void js_set_rejection_tracker(JsContext *ctx, JsRejectionTracker fn, void *userdata) {
    ctx->rejection_fn = fn;
    ctx->rejection_ud = userdata;
}

uint32_t js_context_error_pos(const JsContext *ctx) {
    return ctx->error_pos;
}

void js_context_set_fuel(JsContext *ctx, uint64_t fuel) {
    ctx->fuel = fuel;
    ctx->fuel_left = fuel; /* arms a fresh turn */
    ctx->work_spent = false;
}

/* Public: 1-based line/column of a source offset. Shared with the frontend's error reporting. */
void js_source_line_col(const uint16_t *src, size_t len, uint32_t pos,
                        uint32_t *line, uint32_t *col) {
    uint32_t ln = 1, c = 1;
    if (pos > len)
        pos = (uint32_t)len;
    for (uint32_t i = 0; i < pos; i++) {
        if ((src[i] == '\n' || src[i] == '\r' || src[i] == 0x2028 || src[i] == 0x2029)) {
            if (src[i] == '\r' && i + 1 < pos && src[i + 1] == '\n')
                i++;
            ln++;
            c = 1;
        } else {
            c++;
        }
    }
    *line = ln;
    *col = c;
}
