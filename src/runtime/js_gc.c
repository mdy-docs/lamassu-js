#include "js_bytecode.h" /* js_gc_mark_jobs */
#include "lamassu_internal.h"
#include "js_date.h"
#include "js_mapobj.h"
#include "js_setobj.h"
#include "js_iter.h"
#include "js_weak.h"
#include "js_bigint.h"
#ifdef LAMASSU_HAS_REGEX
#include "js_regexp.h"
#endif

/*
 * Stop-the-world mark-sweep. Marking uses an explicit stack (no C
 * recursion); if the stack cannot grow, the cycle is abandoned — every
 * cell is treated as live and the threshold backs off, so an OOM during
 * GC is never fatal and never frees a reachable cell.
 *
 * The mark stack is sized AHEAD of marking rather than grown during it, which
 * is what lets heap_limit be a real cap. Growing it mid-cycle meant allocating
 * at the one moment the limit cannot be enforced — a collector that stopped to
 * collect, or that failed, would be reentering or abandoning itself — so that
 * allocation was exempt, and a guest holding many small cells could push the
 * total past the limit by the size of the stack needed to trace them (measured
 * at 12.5% of the cap, with a worst case of 20%: eight bytes per traceable
 * cell against a 40-byte JsPromise).
 *
 * js_gc_new_cell instead keeps `mark_cap >= cell_count` as an invariant, paid
 * for where an allocation failure is an ordinary reportable OOM. That bound is
 * exact: js_gc_mark_cell sets the mark bit BEFORE pushing, so each cell is
 * pushed at most once per cycle and the stack can never hold more entries than
 * there are cells. Marking therefore never needs to grow it, and the tracing
 * cost is charged to the same budget as everything else.
 */

/* Grows to hold `need` entries. Charged, so it is refused like any other
 * allocation once the limit is reached. Off the hot path: js_gc_new_cell tests
 * the capacity itself and only calls this on the rare growth, because it runs
 * once per cell allocated and the common answer is "already big enough". */
static bool mark_grow(JsVm *vm, size_t need) {
    size_t ncap = vm->mark_cap ? vm->mark_cap : 64;
    while (ncap < need)
        ncap *= 2;
    JsGcCell **ns = js_realloc_raw(vm, vm->mark_stack, vm->mark_cap * sizeof *ns,
                                   ncap * sizeof *ns);
    if (!ns)
        return false;
    vm->mark_stack = ns;
    vm->mark_cap = ncap;
    return true;
}

static bool js_mark_push(JsVm *vm, JsGcCell *c) {
    /* Unreachable while the invariant above holds; kept because the cost of it
     * being wrong is freeing a reachable cell, and the fallback is already the
     * sound one (abandon the cycle, free nothing). */
    if (vm->mark_len == vm->mark_cap) {
        vm->mark_overflow = true;
        return false;
    }
    vm->mark_stack[vm->mark_len++] = c;
    return true;
}

void js_gc_mark_cell(JsVm *vm, JsGcCell *c) {
    if (!c || c->mark)
        return;
    c->mark = 1;
    /* strings, bytecode buffers and BigInts have no children */
    if (c->kind != JS_KIND_STRING && c->kind != JS_KIND_BYTECODE && c->kind != JS_KIND_BIGINT)
        js_mark_push(vm, c);
}

void js_gc_mark_value(JsVm *vm, JsValue v) {
    if (js_value_is_cell(v))
        js_gc_mark_cell(vm, js_value_cell(v));
}

static void js_gc_trace(JsVm *vm) {
    while (vm->mark_len) {
        JsGcCell *c = vm->mark_stack[--vm->mark_len];
        switch ((JsGcKind)c->kind) {
        case JS_KIND_OBJECT: {
            JsObject *o = (JsObject *)c;
            for (uint32_t i = 0; i < o->props.capacity; i++) {
                JsMapEntry *e = &o->props.entries[i];
                if (e->key && e->key != JS_MAP_TOMBSTONE) {
                    js_gc_mark_cell(vm, &e->key->gc);
                    js_gc_mark_value(vm, e->value);
                }
            }
            for (uint32_t i = 0; i < o->elem_count; i++)
                js_gc_mark_value(vm, o->elems[i]);
            js_gc_mark_value(vm, o->proto);
#ifdef LAMASSU_HAS_REGEX
            if (o->obj_kind == JS_OBJ_REGEXP)
                js_regexp_mark(vm, o);
#endif
            if (o->obj_kind == JS_OBJ_MAP)
                js_mapobj_mark(vm, o);
            if (o->obj_kind == JS_OBJ_SET)
                js_setobj_mark(vm, o);
            if (o->obj_kind == JS_OBJ_ITER)
                js_iterobj_mark(vm, o);
            if (o->obj_kind >= JS_OBJ_WEAKMAP && o->obj_kind <= JS_OBJ_FINREG)
                js_weak_mark(vm, o);
            if (o->obj_kind == JS_OBJ_ERROR) {
                JsErrorObject *e = (JsErrorObject *)o;
                js_gc_mark_value(vm, e->stack);
                if (e->origin_spec)
                    js_gc_mark_cell(vm, &e->origin_spec->gc);
                for (uint32_t i = 0; i < e->frame_count; i++) {
                    js_gc_mark_value(vm, e->frames[i].fn);
                    js_gc_mark_value(vm, e->frames[i].receiver);
                }
            }
            break;
        }
        case JS_KIND_FUNCTION: {
            JsFunctionCell *f = (JsFunctionCell *)c;
            for (uint32_t i = 0; i < f->const_count; i++)
                js_gc_mark_value(vm, f->consts[i]);
            if (f->name)
                js_gc_mark_cell(vm, &f->name->gc);
            if (f->source)
                js_gc_mark_cell(vm, &f->source->gc);
            if (f->debug_name)
                js_gc_mark_cell(vm, &f->debug_name->gc);
            if (f->module)
                js_gc_mark_cell(vm, &f->module->gc);
            break;
        }
        case JS_KIND_MODULE:
            js_gc_mark_module(vm, (JsModule *)c);
            break;
        case JS_KIND_FIBER: {
            JsFiber *fb = (JsFiber *)c;
            for (uint32_t i = 0; i < fb->sp; i++)
                js_gc_mark_value(vm, fb->stack[i]);
            for (uint32_t i = 0; i < fb->frame_count; i++)
                js_gc_mark_cell(vm, &fb->frames[i].closure->gc);
            for (JsUpvalue *uv = fb->open_upvals; uv; uv = uv->next_open)
                js_gc_mark_cell(vm, &uv->gc);
            if (fb->caller)
                js_gc_mark_cell(vm, &fb->caller->gc);
            if (fb->result_promise)
                js_gc_mark_cell(vm, &fb->result_promise->gc);
            js_gc_mark_value(vm, fb->error);
            for (uint32_t i = 0; i < fb->trace_count; i++) {
                js_gc_mark_value(vm, fb->trace[i].specifier);
                js_gc_mark_value(vm, fb->trace[i].function);
            }
            break;
        }
        case JS_KIND_TRACE: {
            JsTrace *t = (JsTrace *)c;
            for (uint32_t i = 0; i < t->count; i++) {
                js_gc_mark_value(vm, t->frames[i].specifier);
                js_gc_mark_value(vm, t->frames[i].function);
            }
            break;
        }
        case JS_KIND_PROMISE: {
            JsPromise *p = (JsPromise *)c;
            js_gc_mark_value(vm, p->value);
            if (p->trace)
                js_gc_mark_cell(vm, &p->trace->gc);
            if (p->props)
                js_gc_mark_cell(vm, &p->props->gc);
            js_gc_mark_value(vm, p->own_proto);
            for (JsReaction *rx = p->reactions; rx; rx = rx->next) {
                js_gc_mark_value(vm, rx->on_fulfilled);
                js_gc_mark_value(vm, rx->on_rejected);
                if (rx->result)
                    js_gc_mark_cell(vm, &rx->result->gc);
                if (rx->fiber)
                    js_gc_mark_cell(vm, &rx->fiber->gc);
            }
            break;
        }
        case JS_KIND_CLOSURE: {
            JsClosure *cl = (JsClosure *)c;
            js_gc_mark_cell(vm, &cl->fn->gc);
            js_gc_mark_value(vm, cl->this_val);
            js_gc_mark_value(vm, cl->prototype);
            if (cl->props)
                js_gc_mark_cell(vm, &cl->props->gc);
            if (cl->name)
                js_gc_mark_cell(vm, &cl->name->gc);
            js_gc_mark_value(vm, cl->own_proto);
            for (uint16_t i = 0; i < cl->n_upvals; i++) {
                if (cl->upvals[i])
                    js_gc_mark_cell(vm, &cl->upvals[i]->gc);
            }
            break;
        }
        case JS_KIND_UPVALUE: {
            JsUpvalue *uv = (JsUpvalue *)c;
            js_gc_mark_value(vm, uv->closed);
            /* while open, the live value sits in the fiber's stack */
            if (uv->open)
                js_gc_mark_cell(vm, &uv->fiber->gc);
            break;
        }
        case JS_KIND_NATIVE: {
            JsNative *nf = (JsNative *)c;
            if (nf->name)
                js_gc_mark_cell(vm, &nf->name->gc);
            if (nf->statics)
                js_gc_mark_cell(vm, &nf->statics->gc);
            if (nf->props)
                js_gc_mark_cell(vm, &nf->props->gc);
            js_gc_mark_value(vm, nf->prototype);
            if (nf->parent)
                js_gc_mark_cell(vm, &nf->parent->gc);
            js_gc_mark_value(vm, nf->own_proto);
            if (nf->is_bound)
                js_gc_mark_value(vm, nf->bound);
            break;
        }
        case JS_KIND_STRING:
        case JS_KIND_BYTECODE:
        case JS_KIND_BIGINT:
            break;
        }
    }
}

void js_gc_free_cell(JsVm *vm, JsGcCell *c, bool remove_atoms) {
    size_t size = 0;
    switch ((JsGcKind)c->kind) {
    case JS_KIND_STRING: {
        JsString *s = (JsString *)c;
        if (remove_atoms && s->interned)
            js_atoms_remove(vm, s);
        size = sizeof *s + (size_t)s->length * sizeof(uint16_t);
        break;
    }
    case JS_KIND_OBJECT: {
        JsObject *o = (JsObject *)c;
        js_map_free(vm, &o->props);
        js_realloc_raw(vm, o->elems, (size_t)o->elem_cap * sizeof(JsValue), 0);
        size = sizeof *o;
#ifdef LAMASSU_HAS_REGEX
        if (o->obj_kind == JS_OBJ_REGEXP)
            size = js_regexp_release(vm, o);
#endif
        if (o->obj_kind == JS_OBJ_DATE)
            size = sizeof(JsDateObject);
        if (o->obj_kind == JS_OBJ_MAP)
            size = js_mapobj_release(vm, o);
        if (o->obj_kind == JS_OBJ_SET)
            size = js_setobj_release(vm, o);
        if (o->obj_kind == JS_OBJ_ITER)
            size = js_iterobj_release(vm, o);
        if (o->obj_kind >= JS_OBJ_WEAKMAP && o->obj_kind <= JS_OBJ_FINREG)
            size = js_weak_release(vm, o);
        if (o->obj_kind == JS_OBJ_HOST)
            size = js_host_object_release(vm, o);
        if (o->obj_kind == JS_OBJ_ERROR) {
            JsErrorObject *e = (JsErrorObject *)o;
            js_realloc_raw(vm, e->frames, (size_t)e->frame_count * sizeof *e->frames, 0);
            size = sizeof *e;
        }
        break;
    }
    case JS_KIND_FUNCTION: {
        JsFunctionCell *f = (JsFunctionCell *)c;
        js_realloc_raw(vm, f->code, f->code_cap, 0);
        js_realloc_raw(vm, f->consts, (size_t)f->const_cap * sizeof(JsValue), 0);
        js_realloc_raw(vm, f->lines, (size_t)f->line_cap * sizeof(JsLineEntry), 0);
        js_realloc_raw(vm, f->upvals, (size_t)f->upval_cap * sizeof(JsUpvalDesc), 0);
        js_realloc_raw(vm, f->callees, (size_t)f->callee_cap * sizeof(JsCalleeName), 0);
        js_realloc_raw(vm, f->callee_text, (size_t)f->callee_text_cap * sizeof(uint16_t), 0);
        if (f->insn_boundary)
            js_realloc_raw(vm, f->insn_boundary, f->code_len, 0);
        if (f->gosub_rets)
            js_realloc_raw(vm, f->gosub_rets,
                           (size_t)f->gosub_ret_count * 2 * sizeof(uint32_t), 0);
        size = sizeof *f;
        break;
    }
    case JS_KIND_FIBER: {
        JsFiber *fb = (JsFiber *)c;
        js_realloc_raw(vm, fb->stack, (size_t)fb->stack_cap * sizeof(JsValue), 0);
        js_realloc_raw(vm, fb->frames, (size_t)fb->frame_cap * sizeof(JsFrame), 0);
        js_realloc_raw(vm, fb->trys, (size_t)fb->try_cap * sizeof(JsTryEntry), 0);
        size = sizeof *fb;
        break;
    }
    case JS_KIND_CLOSURE: {
        JsClosure *cl = (JsClosure *)c;
        size = sizeof *cl + (size_t)cl->n_upvals * sizeof(JsUpvalue *);
        break;
    }
    case JS_KIND_UPVALUE:
        size = sizeof(JsUpvalue);
        break;
    case JS_KIND_NATIVE:
        size = sizeof(JsNative);
        break;
    case JS_KIND_PROMISE: {
        JsPromise *p = (JsPromise *)c;
        while (p->reactions) {
            JsReaction *rx = p->reactions;
            p->reactions = rx->next;
            js_realloc_raw(vm, rx, sizeof *rx, 0);
        }
        size = sizeof(JsPromise);
        break;
    }
    case JS_KIND_MODULE:
        js_module_free_cell(vm, (JsModule *)c);
        size = sizeof(JsModule);
        break;
    case JS_KIND_BIGINT:
        size = js_bigint_cell_size((JsBigInt *)c);
        break;
    case JS_KIND_TRACE:
        size = sizeof(JsTrace) + (size_t)((JsTrace *)c)->count * sizeof(JsStackFrame);
        break;
    case JS_KIND_BYTECODE: {
        JsBytecode *bc = (JsBytecode *)c;
        size = sizeof *bc + bc->length;
        break;
    }
    }
    vm->cell_count--;
    js_realloc_raw(vm, c, size, 0);
}

void js_gc_collect(JsVm *vm) {
    /* Suspended after a root-array allocation failure: somewhere up the C stack
     * a live value is unrooted, so tracing would free something still in use.
     * See js_gc_protect. */
    if (vm->gc_running || vm->gc_suspended)
        return;
    vm->gc_running = true;
    vm->mark_overflow = false;

    for (size_t i = 0; i < vm->roots_len; i++)
        js_gc_mark_value(vm, *vm->roots[i]);
    for (JsContext *ctx = vm->contexts; ctx; ctx = ctx->next) {
        js_gc_mark_cell(vm, &ctx->globals->gc);
        if (ctx->string_methods)
            js_gc_mark_cell(vm, &ctx->string_methods->gc);
        if (ctx->number_methods)
            js_gc_mark_cell(vm, &ctx->number_methods->gc);
        if (ctx->bigint_methods)
            js_gc_mark_cell(vm, &ctx->bigint_methods->gc);
        if (ctx->boolean_methods)
            js_gc_mark_cell(vm, &ctx->boolean_methods->gc);
        if (ctx->function_methods)
            js_gc_mark_cell(vm, &ctx->function_methods->gc);
        if (ctx->function_proto)
            js_gc_mark_cell(vm, &ctx->function_proto->gc);
        if (ctx->async_function_proto)
            js_gc_mark_cell(vm, &ctx->async_function_proto->gc);
        if (ctx->promise_methods)
            js_gc_mark_cell(vm, &ctx->promise_methods->gc);
        if (ctx->object_proto)
            js_gc_mark_cell(vm, &ctx->object_proto->gc);
        for (int i = 0; i < JS_ACC__COUNT; i++)
            if (ctx->accessor_fns[i])
                js_gc_mark_cell(vm, &ctx->accessor_fns[i]->gc);
        for (int i = 0; i < JS_INTACT__COUNT; i++) {
            if (ctx->intact[i].key) {
                js_gc_mark_cell(vm, &ctx->intact[i].key->gc);
                js_gc_mark_value(vm, ctx->intact[i].value);
            }
        }
        for (int i = 0; i < JS_SPECIES__COUNT; i++)
            if (ctx->species_ctors[i])
                js_gc_mark_cell(vm, &ctx->species_ctors[i]->gc);
        if (ctx->array_proto)
            js_gc_mark_cell(vm, &ctx->array_proto->gc);
        if (ctx->regexp_proto)
            js_gc_mark_cell(vm, &ctx->regexp_proto->gc);
        if (ctx->date_proto)
            js_gc_mark_cell(vm, &ctx->date_proto->gc);
        if (ctx->map_proto)
            js_gc_mark_cell(vm, &ctx->map_proto->gc);
        if (ctx->set_proto)
            js_gc_mark_cell(vm, &ctx->set_proto->gc);
        if (ctx->iterator_proto)
            js_gc_mark_cell(vm, &ctx->iterator_proto->gc);
        if (ctx->iterator_ctor)
            js_gc_mark_cell(vm, &ctx->iterator_ctor->gc);
        for (int k = 0; k < JS_ITER_PROTO_COUNT; k++) {
            if (ctx->iter_protos[k])
                js_gc_mark_cell(vm, &ctx->iter_protos[k]->gc);
        }
        for (int k = 0; k < JS_ERROR_KIND_COUNT; k++) {
            if (ctx->error_protos[k])
                js_gc_mark_cell(vm, &ctx->error_protos[k]->gc);
        }
        if (ctx->repl_scope)
            js_gc_mark_cell(vm, &ctx->repl_scope->gc);
        if (ctx->repl_const)
            js_gc_mark_cell(vm, &ctx->repl_const->gc);
        js_gc_mark_module_registry(ctx);
        if (ctx->fiber)
            js_gc_mark_cell(vm, &ctx->fiber->gc);
        for (uint32_t i = 0; i < ctx->fiber_pool_n; i++)
            js_gc_mark_cell(vm, &ctx->fiber_pool[i]->gc);
        for (uint32_t i = 0; i < ctx->error_trace_count; i++) {
            js_gc_mark_value(vm, ctx->error_trace[i].specifier);
            js_gc_mark_value(vm, ctx->error_trace[i].function);
        }
        js_gc_mark_value(vm, ctx->error_trace_value);
        if (ctx->raise_trace)
            js_gc_mark_cell(vm, &ctx->raise_trace->gc);
        js_gc_mark_value(vm, ctx->pending_error);
        if (ctx->error_ctor)
            js_gc_mark_cell(vm, &ctx->error_ctor->gc);
        if (ctx->math_obj)
            js_gc_mark_cell(vm, &ctx->math_obj->gc);
        if (ctx->json_obj)
            js_gc_mark_cell(vm, &ctx->json_obj->gc);
        JsObject *weak_protos[] = {ctx->weakmap_proto, ctx->weakset_proto, ctx->weakref_proto, ctx->finreg_proto};
        for (int k = 0; k < 4; k++)
            if (weak_protos[k])
                js_gc_mark_cell(vm, &weak_protos[k]->gc);
        if (ctx->weak_kept)
            js_weak_mark_kept(vm, ctx->weak_kept);
        if (ctx->stack_records) /* its records live as long as their objects: js_weak_ephemerons */
            js_gc_mark_cell(vm, &ctx->stack_records->gc);
        if (ctx->callsite_records) /* the same, for CallSites */
            js_gc_mark_cell(vm, &ctx->callsite_records->gc);
        if (ctx->callsite_proto)
            js_gc_mark_cell(vm, &ctx->callsite_proto->gc);
        for (const JsFrameRoot *fr = ctx->frame_roots; fr; fr = fr->next)
            for (uint32_t i = 0; i < fr->count; i++) {
                js_gc_mark_value(vm, fr->frames[i].fn);
                js_gc_mark_value(vm, fr->frames[i].receiver);
            }
        if (ctx->re_subject)
            js_gc_mark_cell(vm, &ctx->re_subject->gc);
        js_gc_mark_value(vm, ctx->re_input);
        /* the natives running now: their receivers and arguments (the callee is on its caller's
         * stack, or held by the host) */
        for (const JsNativeAct *a = ctx->native_act; a; a = a->outer) {
            js_gc_mark_cell(vm, (JsGcCell *)&a->nf->gc);
            js_gc_mark_value(vm, a->this_val);
            for (uint32_t i = 0; i < a->argc; i++)
                js_gc_mark_value(vm, a->args[i]);
            for (uint8_t i = 0; i < a->nkeep; i++)
                js_gc_mark_value(vm, a->keep[i]);
        }
    }
    js_gc_mark_jobs(vm);
    js_gc_trace(vm);
    /* a live weak map's value lives while its key does: mark, trace, until nothing changes */
    while (!vm->mark_overflow && js_weak_ephemerons(vm))
        js_gc_trace(vm);

    if (vm->mark_overflow) {
        for (JsGcCell *c = vm->cells; c; c = c->next)
            c->mark = 0;
        vm->gc_threshold = (vm->bytes_live + vm->external_bytes) * 2;
        vm->gc_running = false;
        return;
    }

    /* the weak list of live collection iterators loses what is about to be swept */
    js_iter_prune(vm);
    js_weak_prune(vm); /* and weak collections, refs and registries their dead entries */
    js_module_mirrors_prune(vm); /* and modules the mirrors of re-exporters that died */

    JsGcCell **link = &vm->cells;
    while (*link) {
        JsGcCell *c = *link;
        if (c->mark) {
            c->mark = 0;
            link = &c->next;
        } else {
            *link = c->next;
            js_gc_free_cell(vm, c, true);
        }
    }

    /* host memory held by what survived paces the next cycle like engine memory does */
    size_t want = (vm->bytes_live + vm->external_bytes) * 2;
    vm->gc_threshold = want > vm->gc_threshold_init ? want : vm->gc_threshold_init;
    /* the sweep's small blocks went back to the pool: its idle chunks go on to the host */
    size_t spare = js_pool_trim(vm);
    if (vm->heap_limit) {
        /* Under a heap limit a block that grows is refused when there is no room, without a
         * collection (see realloc_impl), so garbage must not be left to fill the room: the next
         * cycle comes when half of what is free now has been used. Close to the limit that would
         * be a collection every few cells, so the step has a floor, and past it the limit is
         * met first, as it always was. */
        size_t used = vm->bytes_held - spare;
        size_t step = (vm->heap_limit > used ? vm->heap_limit - used : 0) / 2;
        if (step < vm->heap_limit / 32)
            step = vm->heap_limit / 32;
        size_t now = vm->bytes_live + vm->external_bytes;
        if (vm->gc_threshold - now > step)
            vm->gc_threshold = now + step;
    }
    vm->gc_running = false;
}

void js_gc_maybe(JsVm *vm) {
    if (vm->gc_running)
        return;
    if (vm->gc_stress || vm->bytes_live + vm->external_bytes >= vm->gc_threshold)
        js_gc_collect(vm);
}

/* Makes C, SIZE bytes just allocated, a cell of the heap; frees it and gives NULL when the mark
 * stack cannot take one more. */
static JsGcCell *adopt_cell(JsVm *vm, JsGcCell *c, JsGcKind kind, size_t size);

/*
 * A cell made without a collection, for the few places that hold values nothing roots (a
 * promise being settled). It is counted like any other, so the next safe point collects if it
 * is time; and where js_gc_new_cell would collect to make room, this gives NULL.
 */
JsGcCell *js_gc_new_cell_quiet(JsVm *vm, JsGcKind kind, size_t size) {
    JsGcCell *c = js_realloc_raw(vm, NULL, 0, size);
    return c ? adopt_cell(vm, c, kind, size) : NULL;
}

/*
 * The safe point: the one place a collection starts from, when it is time for one and when the
 * heap limit refuses the cell (js_realloc_raw enforces the limit, for cells and bulk buffers
 * alike, and does not collect to make room: its callers are not all at a safe point, this one
 * is). A cell the budget refuses (JsContext.work_spent) is not what a collection makes room for:
 * the refusal is there to stop the native at once, and a collection of everything the script
 * holds, on a budget that is spent, was most of the time a spent call took to come back.
 */
JsGcCell *js_gc_new_cell(JsVm *vm, JsGcKind kind, size_t size) {
    js_gc_maybe(vm);
    JsGcCell *c = js_gc_new_cell_quiet(vm, kind, size);
    if (!c && !js_work_spent()) {
        js_gc_collect(vm);
        c = js_gc_new_cell_quiet(vm, kind, size);
    }
    return c;
}

static JsGcCell *adopt_cell(JsVm *vm, JsGcCell *c, JsGcKind kind, size_t size) {
    /* Room to trace the cell we are about to add, reserved before it exists.
     * Failing here is an ordinary out-of-memory for the allocation the caller
     * asked for, which is the whole point of doing it at this moment: the
     * alternative is discovering it mid-mark, where nothing can report it. */
    if (vm->cell_count + 1 > vm->mark_cap && !mark_grow(vm, vm->cell_count + 1)) {
        js_realloc_raw(vm, c, size, 0);
        return NULL;
    }
    c->kind = (uint8_t)kind;
    c->mark = 0;
    c->next = vm->cells;
    vm->cells = c;
    vm->cell_count++;
    return c;
}

/*
 * Rooting cannot fail, and that is a deliberate design choice rather than an
 * optimistic one.
 *
 * It used to return false when the root array could not grow, and of its ~149
 * call sites 8 checked. The other 141 carried on with a value they believed was
 * rooted — and since the array grew through the heap-limited allocator, a guest
 * could choose the moment that happened by driving the heap to its cap. That
 * made "unrooted value, then collect, then use" a condition an attacker could
 * schedule, which is the worst shape a use-after-free can have.
 *
 * Two changes remove the failure mode instead of asking 149 sites to handle it.
 * The array is allocated through js_realloc_internal, so the heap limit cannot
 * refuse it (see the rationale there). And if the real allocator refuses — the
 * process is out of memory, nothing to do with the guest — collection is
 * suspended for the VM's lifetime. An unrooted slot is only dangerous because
 * something can collect it; with the collector off, the value survives, the
 * operation unwinds through the ordinary out-of-memory path, and the heap limit
 * still refuses further growth, so the VM fails closed rather than corrupting.
 * js_vm_out_of_memory reports that state so a host can discard the VM.
 */
void js_gc_protect(JsVm *vm, JsValue *slot) {
    if (vm->roots_len == vm->roots_cap) {
        size_t ncap = vm->roots_cap ? vm->roots_cap * 2 : JS_ROOTS_INIT_CAP;
        JsValue **nr = js_realloc_internal(vm, vm->roots,
                                           vm->roots_cap * sizeof *nr, ncap * sizeof *nr);
        if (!nr) {
            vm->gc_suspended = true;
            return;
        }
        vm->roots = nr;
        vm->roots_cap = ncap;
    }
    vm->roots[vm->roots_len++] = slot;
}

void js_gc_unprotect(JsVm *vm, JsValue *slot) {
    for (size_t i = vm->roots_len; i-- > 0;) {
        if (vm->roots[i] == slot) {
            vm->roots[i] = vm->roots[--vm->roots_len];
            return;
        }
    }
}
