#ifndef JS_ERROR_H
#define JS_ERROR_H

/*
 * Error objects: the `Error` global and its standard subclasses
 * (TypeError, RangeError, ReferenceError, SyntaxError, EvalError, URIError,
 * AggregateError).
 *
 * An error is an ordinary JsObject with obj_kind JS_OBJ_ERROR, an own
 * `message` string, and [[Prototype]] = the kind's prototype object (which
 * carries `name` and, for Error.prototype, `message = ""` and `toString`).
 * ToString of an error is "name: message", so string concatenation and
 * template literals render `new TypeError('x')` as "TypeError: x" — the
 * same text the engine used to throw as a bare string.
 *
 * Every engine-raised error goes through js_error_from_ascii /
 * js_error_from_cell, so guest code handles engine and script errors
 * uniformly: `catch (e) { e.name; e.message; }`. When the Error object
 * cannot be allocated (out of memory), both give the error the context keeps
 * for that, `Error: out of memory` (js_oom_error): what is thrown is always
 * an Error.
 */

#include "lamassu_internal.h"

/*
 * The messages of the three engine-imposed stops. Raise sites use these
 * macros, and js_error_from_cell recognizes exactly these texts to stamp the
 * structured cause (js_error_cause) on the Error object — one definition,
 * so the two can never drift apart.
 */
#define JS_MSG_BUDGET "RangeError: execution budget exhausted"
#define JS_MSG_INTERRUPT "Error: execution interrupted"
#define JS_MSG_OOM "out of memory"

/* e.stack (js_error.c over js_interp.c's frames) */
bool js_in_native(const JsContext *ctx);
uint32_t js_capture_frames(JsContext *ctx, JsErrorFrame *out, uint32_t limit, JsValue skip);
bool js_error_capture(JsContext *ctx, JsObject *o, JsValue skip);
bool js_error_capture_pending(JsContext *ctx, JsValue v);
/* A syntax error in a module's source: where it is (js_error_stack), and no frames, as V8 makes
 * it. V is left alone unless it is an error object. */
void js_error_set_origin(JsContext *ctx, JsValue v, JsString *specifier, uint32_t pos);
/* The getter (SET false) and setter of an error's `stack` accessor, for js_accessor_call */
bool js_error_stack_accessor(JsContext *ctx, bool set, JsValue recv, JsValue arg, JsValue *out);

/* The error kept for a full heap: js_oom_error (js_bytecode.h) gives it. Whether V is one, out
 * of memory with no room for its error: */
bool js_error_kept(JsValue v);
bool js_oom_reserve(JsContext *ctx);   /* js_context_new's last step */
void js_oom_gc_given(JsVm *vm);        /* the collector, before its sweep */
void js_oom_gc_refill(JsVm *vm, bool room_wanted); /* and after it */

/* New error object of `kind`; `message` may be NULL (inherits ""). Roots
 * `message` itself. undefined on OOM. */
JsValue js_error_new(JsContext *ctx, JsErrorKind kind, JsString *message);
/* An AggregateError with MESSAGE and ERRORS (an array) as its `errors`, as Promise.any rejects
 * with. Roots ERRORS itself. undefined on OOM. */
JsValue js_aggregate_error_new(JsContext *ctx, JsObject *errors, const char *message);

/* Engine-raised error from "Name: message" text: a leading standard error
 * name selects the kind (else JS_ERROR_PLAIN) and the remainder becomes the
 * message. Returns the error object, or on OOM the error kept for it
 * (js_oom_error). */
JsValue js_error_from_ascii(JsContext *ctx, const char *msg); /* <=128 chars */
JsValue js_error_from_cell(JsContext *ctx, JsString *msg);

/* An engine-raised error from a format, worded as V8 words it: "TypeError: Cannot read
 * properties of %v (reading '%S')". The leading "Name: " selects the kind, as for
 * js_error_from_ascii. Directives: %s ASCII text, %S a JsString, %v a value as V8 shows it in
 * a message (a primitive by ToString, an array as [object Array], another object as
 * #<Object>, a function as its name), %t a value in V8's typed form for built-ins (number 5,
 * string "x", boolean true, object null, undefined, object, function), %% a percent sign. At
 * most 6 arguments; a %S or %v
 * longer than 120 units is cut short with "...". Allocates; the arguments need no rooting. */
JsValue js_error_fmt(JsContext *ctx, const char *fmt, ...);
/* Whether V8 names V in a message that quotes a property key: an object it could only show by
 * its tag ([object Tag]) it leaves out, with the words around it */
bool js_message_names(JsContext *ctx, JsValue v);

/* V8's error for a built-in method called on the wrong kind of value: "Method Map.prototype.get
 * called on incompatible receiver 5". The method's name is the running native's. */
JsValue js_error_receiver(JsContext *ctx, const char *cls, JsValue receiver);

/* Error.prototype.toString's "name: message" (either half left out when empty) of O, which is
 * an object, a function or a promise. NULL: failed, the error pending (js_take_error). */
JsString *js_error_repr(JsContext *ctx, JsValue o);

/* Installs Error/TypeError/RangeError/ReferenceError/SyntaxError and their
 * prototypes. Must run after ctx->object_proto exists. */
bool js_error_builtins_init(JsContext *ctx);

#endif
