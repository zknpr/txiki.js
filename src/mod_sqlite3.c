/*
 * txiki.js
 *
 * Copyright (c) 2023-present Saúl Ibarra Corretgé <s@saghul.net>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "private.h"

#include <math.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>


typedef struct TJSSqlite3Stmt TJSSqlite3Stmt;

static void *tjs_sqlite3_raw_copy(const void *data, size_t length, bool terminate);

/* A malloc'd copy of SQLite's message for the failure err, such as "no such
   table: x" where the generic text of err is "SQL logic error". NULL means
   the generic text: the copy failed, or the connection's last call did not
   fail with err, so its message describes something else (a failure this
   module detected itself, or a call that succeeded). The connection mutex
   keeps the message alive while it is copied.

   The message can quote SQL and names from the database file, so code that
   displays it must treat it as untrusted text. */
static char *tjs_sqlite3_errmsg_copy(sqlite3 *handle, int err) {
    // SQLite refuses a closed (NULL) connection with SQLITE_MISUSE, but
    // sqlite3_db_mutex would dereference it.
    if (!handle) {
        return NULL;
    }

    char *copy = NULL;
    sqlite3_mutex *mutex = sqlite3_db_mutex(handle);

    sqlite3_mutex_enter(mutex);
    if (sqlite3_errcode(handle) == err) {
        const char *message = sqlite3_errmsg(handle);
        copy = tjs_sqlite3_raw_copy(message, strlen(message), true);
    }
    sqlite3_mutex_leave(mutex);
    return copy;
}

static JSValue tjs_sqlite3_new_integer(JSContext *ctx, int64_t value) {
    if (value < -INT64_C(9007199254740991) || value > INT64_C(9007199254740991)) {
        return JS_NewBigInt64(ctx, value);
    }
    return JS_NewInt64(ctx, value);
}

typedef struct {
    sqlite3 *handle;
    uv_mutex_t mutex;
    uint64_t query_deadline_ns;
    uint64_t async_cancel_epoch;
    uint64_t active_async_cancel_epoch;
    unsigned int async_refs;
    unsigned int stmt_refs;
    TJSSqlite3Stmt *deferred_stmts;
    /* Destination of the VACUUM INTO that vacuum_into is running and the
       thread running it. Borrowed from the caller; NULL when none runs. */
    const char *vacuum_target;
    uv_thread_t vacuum_thread;
    bool closing;
    bool finalized;
} TJSSqlite3Handle;

static int tjs_sqlite3_progress_callback(void *opaque) {
    TJSSqlite3Handle *h = opaque;
    uint64_t deadline;
    bool cancelled;

    uv_mutex_lock(&h->mutex);
    deadline = h->query_deadline_ns;
    cancelled = h->async_refs != 0 && h->async_cancel_epoch != h->active_async_cancel_epoch;
    uv_mutex_unlock(&h->mutex);

    return cancelled || (deadline != 0 && uv_hrtime() >= deadline);
}

/* The pragmas that make the engine touch a path the SQL chose (see the
   authorizer below). A NULL name, which SQLite does not pass, counts as one. */
static bool tjs_sqlite3_path_pragma(const char *name) {
    static const char *const names[] = { "data_store_directory", "lock_proxy_file", "temp_store_directory" };

    if (!name) {
        return true;
    }
    for (size_t i = 0; i < countof(names); i++) {
        if (sqlite3_stricmp(name, names[i]) == 0) {
            return true;
        }
    }

    return false;
}

/* Path authority: ATTACH opens any file the process can reach, so every
   connection refuses it except for two filenames. "" is the private temporary
   database plain VACUUM attaches internally. The other is the destination of
   a running vacuum_into, which attaches its target the same way; it is
   accepted only on the thread running that call and only while it runs, so
   no other statement compiled on the connection, queued or concurrent, can
   borrow it (see vacuum_into_on_thread for what this relies on). VACUUM's internal ATTACH reaches this callback
   with the dequoted target, so SQL-level VACUUM INTO is refused too. A
   filename that is not a string literal arrives as NULL. DETACH has no use
   once ATTACH is closed.

   Pragmas that make the engine touch a path the SQL chose are refused on every
   connection, in the read form as well as the assignment: none has a use
   here. temp_store_directory and data_store_directory act while the statement
   compiles, EXPLAIN included: given a directory, SQLite checks it with the VFS
   access call before anything runs. On Windows a UNC name (\\host\share)
   makes that call open an SMB connection to the host, which can hand it the
   user's NTLM credentials, so SQL alone would reach the network.
   lock_proxy_file, which macOS builds compile, switches the connection to
   proxy locking: compiling it creates a conch file beside the database, and
   the next lock creates the named file and any missing directories and takes
   the database's locks there, where no other process looks for them. SQLite's
   pragma compiler asks this callback before the SQLITE_FCNTL_PRAGMA file
   control, before looking the name up and before the pragma acts, so a
   refusal here leaves the filesystem untouched. arg1 is the pragma's name as
   sqlite3NameFromToken leaves it: without the schema prefix, dequoted, in the
   case it was written. sqlite3_stricmp folds case the way SQLite's own lookup
   of the name does. Because the check precedes that lookup, each name is
   refused on every platform, including the ones that do not compile it.

   This runs inside sqlite3_prepare and, for VACUUM, inside sqlite3_step, with
   SQLite's connection mutex held. Taking the handle mutex here follows the
   same lock order as the progress callback: nothing holds the handle mutex
   while calling into SQLite with a statement able to run concurrently. */
static int tjs_sqlite3_authorizer(void *opaque,
                                  int action,
                                  const char *arg1,
                                  const char *arg2,
                                  const char *db_name,
                                  const char *trigger) {
    TJSSqlite3Handle *h = opaque;
    bool permitted;

    if (action == SQLITE_DETACH) {
        return SQLITE_DENY;
    }
    if (action == SQLITE_PRAGMA) {
        return tjs_sqlite3_path_pragma(arg1) ? SQLITE_DENY : SQLITE_OK;
    }
    if (action != SQLITE_ATTACH) {
        return SQLITE_OK;
    }
    if (!arg1) {
        return SQLITE_DENY;
    }
    if (arg1[0] == '\0') {
        return SQLITE_OK;
    }

    /* Only an ATTACH of a named file gets here, so the callbacks for every
       other action skip uv_thread_self. On Windows its first call on a thread
       libuv did not create, such as the main thread, duplicates a handle and
       aborts the process if that fails. */
    uv_thread_t self = uv_thread_self();

    uv_mutex_lock(&h->mutex);
    permitted = h->vacuum_target && uv_thread_equal(&h->vacuum_thread, &self) && strcmp(h->vacuum_target, arg1) == 0;
    uv_mutex_unlock(&h->mutex);

    return permitted ? SQLITE_OK : SQLITE_DENY;
}

/* VACUUM main INTO target on the calling thread, with the target accepted by
   the authorizer while this call runs. The SQL is fixed, so the exception
   cannot be used for anything but this snapshot.

   Acceptance is "this thread, during this call". That equals "this statement"
   only because nothing SQLite calls back into during the VACUUM can compile
   SQL on this connection: the module registers no SQL functions, collations,
   hooks or busy handler, and the progress callback runs no SQL. A callback
   registered on the connection could run inside this VACUUM, through an
   expression index for example, and its nested ATTACH of the target would be
   accepted. That includes JavaScript callbacks (sqlite3_create_function and
   the like) and functions from an extension loaded with loadExtension that
   run SQL themselves. Refuse nested SQL during vacuum_into before adding
   either. Acceptance is not one-shot: if the VACUUM step returns
   SQLITE_SCHEMA, sqlite3_step re-prepares it and runs OP_Vacuum again, which
   compiles and authorizes a new internal ATTACH of the same target.

   On failure *errmsg receives tjs_sqlite3_errmsg_copy's result, which the
   caller frees. The message belongs to the connection, so it is copied here,
   on the thread that ran the statement. */
static int tjs_sqlite3_vacuum_into_on_thread(TJSSqlite3Handle *h, sqlite3 *handle, const char *target, char **errmsg) {
    sqlite3_stmt *stmt = NULL;

    *errmsg = NULL;

    uv_mutex_lock(&h->mutex);
    if (h->vacuum_target) {
        uv_mutex_unlock(&h->mutex);
        return SQLITE_BUSY;
    }
    h->vacuum_target = target;
    h->vacuum_thread = uv_thread_self();
    uv_mutex_unlock(&h->mutex);

    int r = sqlite3_prepare_v2(handle, "VACUUM main INTO ?", -1, &stmt, NULL);
    if (r == SQLITE_OK) {
        r = sqlite3_bind_text(stmt, 1, target, -1, SQLITE_STATIC);
    }
    if (r == SQLITE_OK) {
        int step_r = sqlite3_step(stmt);
        if (step_r != SQLITE_DONE && step_r != SQLITE_ROW) {
            r = step_r;
        }
    }
    if (stmt) {
        int finalize_r = sqlite3_finalize(stmt);
        if (r == SQLITE_OK && finalize_r != SQLITE_OK) {
            r = finalize_r;
        }
    }
    if (r != SQLITE_OK) {
        // "output file already exists", for example.
        *errmsg = tjs_sqlite3_errmsg_copy(handle, r);
    }

    uv_mutex_lock(&h->mutex);
    h->vacuum_target = NULL;
    uv_mutex_unlock(&h->mutex);

    return r;
}

static int tjs_sqlite3_close_locked(TJSSqlite3Handle *h) {
    sqlite3_progress_handler(h->handle, 0, NULL, NULL);
    h->query_deadline_ns = 0;

    int r = sqlite3_close_v2(h->handle);
    if (r == SQLITE_OK) {
        h->handle = NULL;
    }
    return r;
}

static void tjs_sqlite3_finalizer(JSRuntime *rt, JSValue val) {
    TJSSqlite3Handle *h = JS_GetOpaque(val, tjs__class_id_rt(rt, TJS_CLASS_SQLITE3));
    if (!h) {
        return;
    }
    /* Every async request owns handle_obj, so finalization implies there are
       no async_refs. Statements retain the native owner independently of GC. */
    uv_mutex_lock(&h->mutex);
    h->closing = true;
    h->finalized = true;
    if (h->handle && h->async_refs == 0) {
        tjs_sqlite3_close_locked(h);
    }
    bool can_free = h->stmt_refs == 0;
    uv_mutex_unlock(&h->mutex);
    // GC may finalize an unreachable Database before its statements. Native
    // statement references keep the lifecycle mutex alive through that order.
    if (can_free) {
        uv_mutex_destroy(&h->mutex);
        js_free_rt(rt, h);
    }
}

static JSClassDef tjs_sqlite3_class = {
    "Handle",
    .finalizer = tjs_sqlite3_finalizer,
};

static JSValue tjs_new_sqlite3(JSContext *ctx, sqlite3 *handle) {
    TJSSqlite3Handle *h;
    JSValue obj;

    obj = JS_NewObjectClass(ctx, tjs__class_id(ctx, TJS_CLASS_SQLITE3));
    if (JS_IsException(obj)) {
        return obj;
    }

    h = js_mallocz(ctx, sizeof(*h));
    if (!h) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    h->handle = handle;
    int r = uv_mutex_init(&h->mutex);
    if (r != 0) {
        js_free(ctx, h);
        JS_FreeValue(ctx, obj);
        return tjs_throw_errno(ctx, r);
    }

    JS_SetOpaque(obj, h);
    return obj;
}

static TJSSqlite3Handle *tjs_sqlite3_get(JSContext *ctx, JSValue obj) {
    return JS_GetOpaque2(ctx, obj, tjs__class_id(ctx, TJS_CLASS_SQLITE3));
}

struct TJSSqlite3Stmt {
    sqlite3_stmt *stmt;
    TJSSqlite3Handle *owner;
    TJSSqlite3Stmt *next_deferred;
};

static void tjs_sqlite3_stmt_free(JSRuntime *rt, TJSSqlite3Stmt *h) {
    if (h->stmt) {
        sqlite3_reset(h->stmt);
        sqlite3_finalize(h->stmt);
    }
    TJSSqlite3Handle *owner = h->owner;
    uv_mutex_lock(&owner->mutex);
    owner->stmt_refs--;
    bool can_free = owner->finalized && owner->stmt_refs == 0;
    uv_mutex_unlock(&owner->mutex);
    if (can_free) {
        uv_mutex_destroy(&owner->mutex);
        js_free_rt(rt, owner);
    }
    js_free_rt(rt, h);
}

static void tjs_sqlite3_stmt_finalizer(JSRuntime *rt, JSValue val) {
    TJSSqlite3Stmt *h = JS_GetOpaque(val, tjs__class_id_rt(rt, TJS_CLASS_SQLITE3_STMT));
    if (!h) {
        return;
    }
    TJSSqlite3Handle *owner = h->owner;
    uv_mutex_lock(&owner->mutex);
    if (owner->async_refs != 0) {
        // Finalizers cannot take SQLite's connection mutex on the event-loop
        // thread while a query owns it: that would also prevent cancellation.
        // The async request retains the owner until this list is drained.
        h->next_deferred = owner->deferred_stmts;
        owner->deferred_stmts = h;
        uv_mutex_unlock(&owner->mutex);
        return;
    }
    uv_mutex_unlock(&owner->mutex);
    tjs_sqlite3_stmt_free(rt, h);
}

static JSClassDef tjs_sqlite3_stmt_class = {
    "Statement",
    .finalizer = tjs_sqlite3_stmt_finalizer,
};

static JSValue tjs_new_sqlite3_stmt(JSContext *ctx, sqlite3_stmt *stmt, TJSSqlite3Handle *owner) {
    TJSSqlite3Stmt *h;
    JSValue obj;

    obj = JS_NewObjectClass(ctx, tjs__class_id(ctx, TJS_CLASS_SQLITE3_STMT));
    if (JS_IsException(obj)) {
        return obj;
    }

    h = js_mallocz(ctx, sizeof(*h));
    if (!h) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    h->stmt = stmt;
    h->owner = owner;
    owner->stmt_refs++;

    JS_SetOpaque(obj, h);
    return obj;
}

static TJSSqlite3Stmt *tjs_sqlite3_stmt_get(JSContext *ctx, JSValue obj) {
    return JS_GetOpaque2(ctx, obj, tjs__class_id(ctx, TJS_CLASS_SQLITE3_STMT));
}

/* message is SQLite's own text for the failure when the caller has it, or
   NULL for the generic text of err. */
static JSValue tjs_new_sqlite3_error_with_message(JSContext *ctx, int err, const char *message) {
    JSValue obj = JS_NewError(ctx);
    if (JS_IsException(obj)) {
        return obj;
    }

    if (JS_DefinePropertyValueStr(ctx,
                                  obj,
                                  "message",
                                  JS_NewString(ctx, message ? message : sqlite3_errstr(err)),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0 ||
        JS_DefinePropertyValueStr(ctx, obj, "errno", JS_NewInt32(ctx, err), JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) <
            0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    return obj;
}

static JSValue tjs_throw_sqlite3_error_with_message(JSContext *ctx, int err, const char *message) {
    JSValue obj = tjs_new_sqlite3_error_with_message(ctx, err, message);
    if (JS_IsException(obj)) {
        return obj;
    }
    return JS_Throw(ctx, obj);
}

JSValue tjs_throw_sqlite3_errno(JSContext *ctx, int err) {
    return tjs_throw_sqlite3_error_with_message(ctx, err, NULL);
}

/* Throws err with the message the connection reported for it. The message is
   copied before any JavaScript allocation, which can run finalizers that use
   the connection. */
static JSValue tjs_throw_sqlite3_handle_error(JSContext *ctx, sqlite3 *handle, int err) {
    char *message = tjs_sqlite3_errmsg_copy(handle, err);
    JSValue ret = tjs_throw_sqlite3_error_with_message(ctx, err, message);
    free(message);
    return ret;
}

static JSValue tjs_sqlite3_open(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    const char *db_name = JS_ToCString(ctx, argv[0]);

    if (!db_name) {
        return JS_EXCEPTION;
    }

    int flags;
    if (JS_ToInt32(ctx, &flags, argv[1])) {
        JS_FreeCString(ctx, db_name);
        return JS_EXCEPTION;
    }

    sqlite3 *handle = NULL;
    // A Database may lend its primary connection to the thread pool. Keep
    // SQLite's connection mutex as a backstop to the JavaScript busy guard.
    int r = sqlite3_open_v2(db_name, &handle, flags | SQLITE_OPEN_FULLMUTEX, NULL);

    JS_FreeCString(ctx, db_name);

    if (r != SQLITE_OK) {
        // A handle is usually allocated even when open fails and must still be
        // released; sqlite3_close_v2(NULL) is a harmless no-op.
        sqlite3_close_v2(handle);
        return tjs_throw_sqlite3_errno(ctx, r);
    }

    // Enable sqlite extensions (but only via C calls)
    r = sqlite3_db_config(handle, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    if (r != SQLITE_OK) {
        sqlite3_close_v2(handle);
        return tjs_throw_sqlite3_errno(ctx, r);
    }

    JSValue obj = tjs_new_sqlite3(ctx, handle);
    if (JS_IsException(obj)) {
        sqlite3_close_v2(handle);
        return obj;
    }

    // Installed before JavaScript can reach the handle, so it covers every
    // statement the connection compiles, including on the thread pool.
    r = sqlite3_set_authorizer(handle,
                               tjs_sqlite3_authorizer,
                               JS_GetOpaque(obj, tjs__class_id(ctx, TJS_CLASS_SQLITE3)));
    if (r != SQLITE_OK) {
        // The finalizer closes the handle.
        JS_FreeValue(ctx, obj);
        return tjs_throw_sqlite3_errno(ctx, r);
    }

    return obj;
}

static JSValue tjs_sqlite3_vacuum_into(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);
    if (!h) {
        return JS_EXCEPTION;
    }

    const char *target = JS_ToCString(ctx, argv[1]);
    if (!target) {
        return JS_EXCEPTION;
    }

    uv_mutex_lock(&h->mutex);
    sqlite3 *handle = h->closing ? NULL : h->handle;
    bool lent = h->async_refs != 0;
    uv_mutex_unlock(&h->mutex);

    int r;
    char *errmsg = NULL;
    if (!handle) {
        JS_FreeCString(ctx, target);
        return JS_ThrowPlainError(ctx, "Database is closed");
    }
    // A primary connection lent to the thread pool is busy until it returns.
    r = lent ? SQLITE_BUSY : tjs_sqlite3_vacuum_into_on_thread(h, handle, target, &errmsg);
    JS_FreeCString(ctx, target);

    if (r != SQLITE_OK) {
        JSValue ret = tjs_throw_sqlite3_error_with_message(ctx, r, errmsg);
        free(errmsg);
        return ret;
    }

    return JS_UNDEFINED;
}

static JSValue tjs_sqlite3_close(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);

    if (!h) {
        return JS_EXCEPTION;
    }

    uv_mutex_lock(&h->mutex);
    if (!h->handle) {
        uv_mutex_unlock(&h->mutex);
        return JS_UNDEFINED;
    }

    h->closing = true;
    if (h->async_refs != 0) {
        uv_mutex_unlock(&h->mutex);
        return JS_UNDEFINED;
    }

    int r = tjs_sqlite3_close_locked(h);
    uv_mutex_unlock(&h->mutex);
    if (r != SQLITE_OK) {
        return tjs_throw_sqlite3_errno(ctx, r);
    }

    return JS_UNDEFINED;
}

static JSValue tjs_sqlite3_interrupt(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);
    if (!h) {
        return JS_EXCEPTION;
    }

    /* sqlite3_interrupt is thread-safe, but the handle must remain open until
       it returns. The same mutex gates close and deferred close. */
    uv_mutex_lock(&h->mutex);
    if (h->handle) {
        sqlite3_interrupt(h->handle);
    }
    uv_mutex_unlock(&h->mutex);

    return JS_UNDEFINED;
}

static JSValue tjs_sqlite3_cancel_async(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);
    if (!h) {
        return JS_EXCEPTION;
    }

    /* sqlite3_interrupt is discarded while no statement is active (both the
       parser and the first step clear the flag), so an interrupt delivered
       before an async request starts stepping would be lost. Bumping the
       epoch marks every request enqueued so far as cancelled; workers compare
       their enqueue-time snapshot before touching SQLite. */
    uv_mutex_lock(&h->mutex);
    h->async_cancel_epoch++;
    uv_mutex_unlock(&h->mutex);

    return JS_UNDEFINED;
}

static JSValue tjs_sqlite3_set_query_deadline(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);
    if (!h) {
        return JS_EXCEPTION;
    }

    if (!JS_IsNumber(argv[1])) {
        return JS_ThrowTypeError(ctx, "Query deadline must be a number");
    }

    double ms;
    if (JS_ToFloat64(ctx, &ms, argv[1])) {
        return JS_EXCEPTION;
    }
    if (!isfinite(ms) || ms < 0) {
        return JS_ThrowRangeError(ctx, "Query deadline must be finite and nonnegative");
    }

    uint64_t now = uv_hrtime();
    uint64_t deadline;
    if (ms >= (double) (UINT64_MAX - now) / 1000000.0) {
        deadline = UINT64_MAX;
    } else {
        deadline = now + (uint64_t) (ms * 1000000.0);
        /* Zero is reserved for the disabled state. */
        if (deadline == 0) {
            deadline = 1;
        }
    }

    uv_mutex_lock(&h->mutex);
    if (!h->handle || h->closing) {
        uv_mutex_unlock(&h->mutex);
        return JS_ThrowPlainError(ctx, "Database is closed");
    }
    if (h->async_refs != 0) {
        uv_mutex_unlock(&h->mutex);
        return tjs_throw_sqlite3_errno(ctx, SQLITE_BUSY);
    }
    h->query_deadline_ns = deadline;
    sqlite3_progress_handler(h->handle, 1000, tjs_sqlite3_progress_callback, h);
    uv_mutex_unlock(&h->mutex);

    return JS_UNDEFINED;
}

static JSValue tjs_sqlite3_clear_query_deadline(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);
    if (!h) {
        return JS_EXCEPTION;
    }

    uv_mutex_lock(&h->mutex);
    if (!h->handle || h->closing) {
        uv_mutex_unlock(&h->mutex);
        return JS_ThrowPlainError(ctx, "Database is closed");
    }
    if (h->async_refs != 0) {
        uv_mutex_unlock(&h->mutex);
        return tjs_throw_sqlite3_errno(ctx, SQLITE_BUSY);
    }
    sqlite3_progress_handler(h->handle, 0, NULL, NULL);
    h->query_deadline_ns = 0;
    uv_mutex_unlock(&h->mutex);

    return JS_UNDEFINED;
}

static JSValue tjs_sqlite3_load_extension(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);

    if (!h) {
        return JS_EXCEPTION;
    }

    const char *zFile = JS_ToCString(ctx, argv[1]);
    const char *zProc = JS_IsUndefined(argv[2]) ? NULL : JS_ToCString(ctx, argv[2]);

    if (!zFile) {
        return JS_EXCEPTION;
    }

    // zProc can be 0, it means "sqlite, do your best to quess it"

    int r = sqlite3_load_extension(h->handle, zFile, zProc, NULL);

    JS_FreeCString(ctx, zFile);
    if (zProc) {
        JS_FreeCString(ctx, zProc);
    }

    if (r != SQLITE_OK) {
        return tjs_throw_sqlite3_errno(ctx, r);
    }

    return JS_UNDEFINED;
}

static JSValue tjs_sqlite3_exec(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);

    if (!h) {
        return JS_EXCEPTION;
    }

    const char *sql = JS_ToCString(ctx, argv[1]);

    if (!sql) {
        return JS_EXCEPTION;
    }

    int r = sqlite3_exec(h->handle, sql, NULL, NULL, NULL);

    JS_FreeCString(ctx, sql);

    if (r != SQLITE_OK) {
        return tjs_throw_sqlite3_handle_error(ctx, h->handle, r);
    }

    return JS_UNDEFINED;
}

static JSValue tjs_sqlite3_prepare(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);

    if (!h) {
        return JS_EXCEPTION;
    }

    const char *sql = JS_ToCString(ctx, argv[1]);

    if (!sql) {
        return JS_EXCEPTION;
    }

    sqlite3_stmt *stmt = NULL;
    int r = sqlite3_prepare_v2(h->handle, sql, -1, &stmt, NULL);

    JS_FreeCString(ctx, sql);

    if (r != SQLITE_OK) {
        return tjs_throw_sqlite3_handle_error(ctx, h->handle, r);
    }

    JSValue obj = tjs_new_sqlite3_stmt(ctx, stmt, h);
    if (JS_IsException(obj)) {
        sqlite3_finalize(stmt);
    }

    return obj;
}

static JSValue tjs_sqlite3_in_transaction(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);

    if (!h) {
        return JS_EXCEPTION;
    }

    return JS_NewBool(ctx, !sqlite3_get_autocommit(h->handle));
}

static JSValue tjs_sqlite3_stmt_finalize(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Stmt *h = tjs_sqlite3_stmt_get(ctx, argv[0]);

    if (!h) {
        return JS_EXCEPTION;
    }

    if (!h->stmt) {
        return JS_UNDEFINED;
    }

    // Both return the error of the statement's last step, which the call that
    // ran it has already thrown.
    sqlite3_reset(h->stmt);
    sqlite3_finalize(h->stmt);
    h->stmt = NULL;

    return JS_UNDEFINED;
}

static JSValue tjs_sqlite3_stmt_expand(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Stmt *h = tjs_sqlite3_stmt_get(ctx, argv[0]);

    if (!h) {
        return JS_EXCEPTION;
    }

    if (!h->stmt) {
        return JS_NewString(ctx, "");
    }

    char *sql = sqlite3_expanded_sql(h->stmt);
    if (sql == NULL) {
        return JS_ThrowOutOfMemory(ctx);
    }

    // sqlite3_expanded_sql() returns a buffer the caller owns; release it with
    // sqlite3_free() even when JS_NewString fails (ret is then JS_EXCEPTION).
    JSValue ret = JS_NewString(ctx, sql);
    sqlite3_free(sql);
    return ret;
}

static JSValue tjs__stmt2obj(JSContext *ctx, TJSSqlite3Stmt *h) {
    JSValue obj = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(obj)) {
        return obj;
    }
    int count = sqlite3_column_count(h->stmt);

    for (int i = 0; i < count; i++) {
        const char *name = sqlite3_column_name(h->stmt, i);
        JSValue value;

        if (!name) {
            JS_FreeValue(ctx, obj);
            return JS_ThrowOutOfMemory(ctx);
        }

        switch (sqlite3_column_type(h->stmt, i)) {
            case SQLITE_INTEGER: {
                value = tjs_sqlite3_new_integer(ctx, sqlite3_column_int64(h->stmt, i));
                break;
            }
            case SQLITE_FLOAT: {
                value = JS_NewFloat64(ctx, sqlite3_column_double(h->stmt, i));
                break;
            }
            case SQLITE3_TEXT: {
                // By length, as the async path does: TEXT may contain NUL.
                const char *text = (const char *) sqlite3_column_text(h->stmt, i);
                int length = sqlite3_column_bytes(h->stmt, i);
                value = text || length == 0 ? JS_NewStringLen(ctx, text ? text : "", (size_t) length)
                                            : JS_ThrowOutOfMemory(ctx);
                break;
            }
            case SQLITE_BLOB: {
                value = JS_NewUint8ArrayCopy(ctx,
                                             (uint8_t *) sqlite3_column_blob(h->stmt, i),
                                             sqlite3_column_bytes(h->stmt, i));
                break;
            }
            default: {
                value = JS_NULL;
                break;
            }
        }

        if (JS_IsException(value) || JS_DefinePropertyValueStr(ctx, obj, name, value, JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
    }

    return obj;
}

static JSValue tjs__sqlite3_bind_param(JSContext *ctx, sqlite3_stmt *stmt, int idx, JSValue v) {
    int r;

#define CHECK_VALUE(ret, i)                                                                                            \
    if (ret == -1) {                                                                                                   \
        return JS_ThrowTypeError(ctx, "Failed to convert type at position %d", idx);                                   \
    }

#define CHECK_RET(ret)                                                                                                 \
    if (r != SQLITE_OK) {                                                                                              \
        return tjs_throw_sqlite3_errno(ctx, ret);                                                                      \
    }

    switch (JS_VALUE_GET_NORM_TAG(v)) {
        case JS_TAG_BIG_INT: {
            int64_t x;
            r = JS_ToBigInt64(ctx, &x, v);
            CHECK_VALUE(r, idx);
            r = sqlite3_bind_int64(stmt, idx, x);
            CHECK_RET(r);
            break;
        }
        case JS_TAG_STRING: {
            size_t len;
            const char *x = JS_ToCStringLen(ctx, &len, v);
            if (!x) {
                return JS_EXCEPTION;
            }
            r = sqlite3_bind_text(stmt, idx, x, len, SQLITE_TRANSIENT);
            JS_FreeCString(ctx, x);
            CHECK_RET(r);
            break;
        }
        case JS_TAG_OBJECT: {
            size_t len = 0;
            uint8_t *x = JS_GetUint8Array(ctx, &len, v);
            if (!x) {
                return JS_EXCEPTION;
            }
            r = sqlite3_bind_blob(stmt, idx, x, len, SQLITE_TRANSIENT);
            CHECK_RET(r);
            break;
        }
        case JS_TAG_INT: {
            int64_t x;
            r = JS_ToInt64(ctx, &x, v);
            CHECK_VALUE(r, idx);
            if (x < INT_MIN || x > INT_MAX) {
                r = sqlite3_bind_int64(stmt, idx, x);
            } else {
                r = sqlite3_bind_int(stmt, idx, x);
            }
            CHECK_RET(r);
            break;
        }
        case JS_TAG_BOOL: {
            r = JS_ToBool(ctx, v);
            CHECK_VALUE(r, idx);
            r = sqlite3_bind_int(stmt, idx, r);
            CHECK_RET(r);
            break;
        }
        case JS_TAG_NULL: {
            r = sqlite3_bind_null(stmt, idx);
            CHECK_RET(r);
            break;
        }
        case JS_TAG_FLOAT64: {
            double x;
            r = JS_ToFloat64(ctx, &x, v);
            CHECK_VALUE(r, idx);
            r = sqlite3_bind_double(stmt, idx, x);
            CHECK_RET(r);
            break;
        }
        default:
            return JS_ThrowTypeError(ctx, "Invalid bound parameter type at position %d", idx);
    }

    return JS_UNDEFINED;

#undef CHECK_VALUE
#undef CHECK_RET
}

static JSValue tjs__sqlite3_bind_params(JSContext *ctx, sqlite3_stmt *stmt, JSValue params) {
    sqlite3_clear_bindings(stmt);

    if (JS_IsArray(params)) {
        JSValue js_length = JS_GetPropertyStr(ctx, params, "length");
        uint64_t len;
        if (JS_ToIndex(ctx, &len, js_length)) {
            JS_FreeValue(ctx, js_length);
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, js_length);
        for (int i = 0; i < len; i++) {
            JSValue v = JS_GetPropertyUint32(ctx, params, i);
            if (JS_IsException(v)) {
                return v;
            }
            bool is_exception = JS_IsException(tjs__sqlite3_bind_param(ctx, stmt, i + 1, v));
            JS_FreeValue(ctx, v);
            if (is_exception) {
                return JS_EXCEPTION;
            }
        }
    } else if (JS_IsObject(params)) {
        JSPropertyEnum *ptab;
        uint32_t plen;
        if (JS_GetOwnPropertyNames(ctx, &ptab, &plen, params, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY)) {
            return JS_EXCEPTION;
        }
        for (int i = 0; i < plen; i++) {
            JSAtom patom = ptab[i].atom;
            JSValue prop = JS_GetProperty(ctx, params, patom);
            if (JS_IsException(prop)) {
                JS_FreePropertyEnum(ctx, ptab, plen);
                return JS_EXCEPTION;
            }
            const char *key = JS_AtomToCString(ctx, patom);
            int idx = sqlite3_bind_parameter_index(stmt, key);
            if (idx == 0 || JS_IsException(tjs__sqlite3_bind_param(ctx, stmt, idx, prop))) {
                if (idx == 0) {
                    JS_ThrowReferenceError(ctx, "Could not find parameter '%s'", key);
                }
                JS_FreeValue(ctx, prop);
                JS_FreeCString(ctx, key);
                JS_FreePropertyEnum(ctx, ptab, plen);
                return JS_EXCEPTION;
            }
            JS_FreeValue(ctx, prop);
            JS_FreeCString(ctx, key);
        }
        JS_FreePropertyEnum(ctx, ptab, plen);
    } else {
        return JS_ThrowTypeError(ctx, "Invalid bind parameters type: expected object or array");
    }

    return JS_UNDEFINED;
}

typedef enum {
    TJS_SQLITE3_VALUE_NULL,
    TJS_SQLITE3_VALUE_INTEGER,
    TJS_SQLITE3_VALUE_FLOAT,
    TJS_SQLITE3_VALUE_TEXT,
    TJS_SQLITE3_VALUE_BLOB,
} TJSSqlite3ValueType;

typedef struct {
    TJSSqlite3ValueType type;
    char *name;
    union {
        int64_t integer;
        double number;
        struct {
            uint8_t *data;
            int length;
        } bytes;
    } value;
} TJSSqlite3RawValue;

typedef struct {
    TJSSqlite3RawValue *values;
} TJSSqlite3RawRow;

typedef struct {
    uv_work_t req;
    JSContext *ctx;
    TJSPromise result;
    TJSSqlite3Handle *owner;
    sqlite3 *handle;
    JSValue handle_obj;
    char *sql;
    char *vacuum_target;
    TJSSqlite3RawValue *params;
    size_t param_count;
    uint64_t cancel_epoch;
    bool named_params;
    bool all;
    int r;
    /* SQLite's message for r, copied on the worker thread; NULL for the
       generic text. */
    char *errmsg;
    char **column_names;
    int column_count;
    TJSSqlite3RawRow *rows;
    size_t row_count;
    size_t row_capacity;
} TJSSqlite3AsyncReq;

static void tjs_sqlite3_raw_value_free(TJSSqlite3RawValue *value) {
    free(value->name);
    if (value->type == TJS_SQLITE3_VALUE_TEXT || value->type == TJS_SQLITE3_VALUE_BLOB) {
        free(value->value.bytes.data);
    }
}

static void tjs_sqlite3_raw_values_free(TJSSqlite3RawValue *values, size_t count) {
    if (!values) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        tjs_sqlite3_raw_value_free(&values[i]);
    }
    free(values);
}

static void tjs_sqlite3_async_req_free(TJSSqlite3AsyncReq *ar) {
    free(ar->sql);
    free(ar->vacuum_target);
    free(ar->errmsg);
    tjs_sqlite3_raw_values_free(ar->params, ar->param_count);
    if (ar->column_names) {
        for (int i = 0; i < ar->column_count; i++) {
            free(ar->column_names[i]);
        }
        free(ar->column_names);
    }
    if (ar->rows) {
        for (size_t i = 0; i < ar->row_count; i++) {
            tjs_sqlite3_raw_values_free(ar->rows[i].values, ar->column_count);
        }
        free(ar->rows);
    }
    free(ar);
}

static void *tjs_sqlite3_raw_copy(const void *data, size_t length, bool terminate) {
    if (length > SIZE_MAX - (terminate ? 1 : 0)) {
        return NULL;
    }

    size_t allocation = length + (terminate ? 1 : 0);
    if (allocation == 0) {
        return NULL;
    }

    uint8_t *copy = malloc(allocation);
    if (!copy) {
        return NULL;
    }
    if (length != 0) {
        memcpy(copy, data, length);
    }
    if (terminate) {
        copy[length] = '\0';
    }
    return copy;
}

static int tjs_sqlite3_serialize_value(JSContext *ctx, TJSSqlite3RawValue *result, JSValue value, int position) {
    int r;

    switch (JS_VALUE_GET_NORM_TAG(value)) {
        case JS_TAG_BIG_INT:
            r = JS_ToBigInt64(ctx, &result->value.integer, value);
            if (r < 0) {
                return -1;
            }
            result->type = TJS_SQLITE3_VALUE_INTEGER;
            break;
        case JS_TAG_STRING: {
            size_t length;
            const char *text = JS_ToCStringLen(ctx, &length, value);
            if (!text) {
                return -1;
            }
            if (length > INT_MAX) {
                JS_FreeCString(ctx, text);
                JS_ThrowRangeError(ctx, "Bound string at position %d is too large", position);
                return -1;
            }
            result->value.bytes.data = tjs_sqlite3_raw_copy(text, length, true);
            JS_FreeCString(ctx, text);
            if (!result->value.bytes.data) {
                JS_ThrowOutOfMemory(ctx);
                return -1;
            }
            result->value.bytes.length = (int) length;
            result->type = TJS_SQLITE3_VALUE_TEXT;
            break;
        }
        case JS_TAG_OBJECT: {
            size_t length;
            uint8_t *blob = JS_GetUint8Array(ctx, &length, value);
            if (!blob) {
                return -1;
            }
            if (length > INT_MAX) {
                JS_ThrowRangeError(ctx, "Bound blob at position %d is too large", position);
                return -1;
            }
            if (length != 0) {
                result->value.bytes.data = tjs_sqlite3_raw_copy(blob, length, false);
                if (!result->value.bytes.data) {
                    JS_ThrowOutOfMemory(ctx);
                    return -1;
                }
            }
            result->value.bytes.length = (int) length;
            result->type = TJS_SQLITE3_VALUE_BLOB;
            break;
        }
        case JS_TAG_INT:
            r = JS_ToInt64(ctx, &result->value.integer, value);
            if (r < 0) {
                return -1;
            }
            result->type = TJS_SQLITE3_VALUE_INTEGER;
            break;
        case JS_TAG_BOOL:
            r = JS_ToBool(ctx, value);
            if (r < 0) {
                return -1;
            }
            result->value.integer = r;
            result->type = TJS_SQLITE3_VALUE_INTEGER;
            break;
        case JS_TAG_NULL:
            result->type = TJS_SQLITE3_VALUE_NULL;
            break;
        case JS_TAG_FLOAT64:
            r = JS_ToFloat64(ctx, &result->value.number, value);
            if (r < 0) {
                return -1;
            }
            result->type = TJS_SQLITE3_VALUE_FLOAT;
            break;
        default:
            JS_ThrowTypeError(ctx, "Invalid bound parameter type at position %d", position);
            return -1;
    }

    return 0;
}

static int tjs_sqlite3_serialize_params(JSContext *ctx,
                                        JSValue params,
                                        TJSSqlite3RawValue **result,
                                        size_t *result_count,
                                        bool *named) {
    *result = NULL;
    *result_count = 0;
    *named = false;

    if (JS_IsUndefined(params)) {
        return 0;
    }

    int is_array = JS_IsArray(params);
    if (is_array < 0) {
        return -1;
    }
    if (is_array) {
        JSValue js_length = JS_GetPropertyStr(ctx, params, "length");
        uint64_t length;
        if (JS_IsException(js_length) || JS_ToIndex(ctx, &length, js_length)) {
            JS_FreeValue(ctx, js_length);
            return -1;
        }
        JS_FreeValue(ctx, js_length);
        if (length > INT_MAX) {
            JS_ThrowRangeError(ctx, "Too many bound parameters");
            return -1;
        }

        TJSSqlite3RawValue *values = calloc((size_t) length, sizeof(*values));
        if (length != 0 && !values) {
            JS_ThrowOutOfMemory(ctx);
            return -1;
        }
        for (uint64_t i = 0; i < length; i++) {
            JSValue value = JS_GetPropertyUint32(ctx, params, (uint32_t) i);
            if (JS_IsException(value) || tjs_sqlite3_serialize_value(ctx, &values[i], value, (int) i + 1) < 0) {
                JS_FreeValue(ctx, value);
                tjs_sqlite3_raw_values_free(values, (size_t) length);
                return -1;
            }
            JS_FreeValue(ctx, value);
        }
        *result = values;
        *result_count = (size_t) length;
        return 0;
    }

    if (!JS_IsObject(params)) {
        JS_ThrowTypeError(ctx, "Invalid bind parameters type: expected object or array");
        return -1;
    }

    JSPropertyEnum *properties;
    uint32_t property_count;
    if (JS_GetOwnPropertyNames(ctx, &properties, &property_count, params, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY)) {
        return -1;
    }

    TJSSqlite3RawValue *values = calloc(property_count, sizeof(*values));
    if (property_count != 0 && !values) {
        JS_FreePropertyEnum(ctx, properties, property_count);
        JS_ThrowOutOfMemory(ctx);
        return -1;
    }
    for (uint32_t i = 0; i < property_count; i++) {
        JSValue value = JS_GetProperty(ctx, params, properties[i].atom);
        const char *name = NULL;
        if (!JS_IsException(value)) {
            name = JS_AtomToCString(ctx, properties[i].atom);
        }
        if (JS_IsException(value) || !name) {
            JS_FreeValue(ctx, value);
            tjs_sqlite3_raw_values_free(values, property_count);
            JS_FreePropertyEnum(ctx, properties, property_count);
            return -1;
        }

        size_t name_length = strlen(name);
        values[i].name = tjs_sqlite3_raw_copy(name, name_length, true);
        JS_FreeCString(ctx, name);
        if (!values[i].name) {
            JS_FreeValue(ctx, value);
            tjs_sqlite3_raw_values_free(values, property_count);
            JS_FreePropertyEnum(ctx, properties, property_count);
            JS_ThrowOutOfMemory(ctx);
            return -1;
        }
        if (tjs_sqlite3_serialize_value(ctx, &values[i], value, (int) i + 1) < 0) {
            JS_FreeValue(ctx, value);
            tjs_sqlite3_raw_values_free(values, property_count);
            JS_FreePropertyEnum(ctx, properties, property_count);
            return -1;
        }
        JS_FreeValue(ctx, value);
    }
    JS_FreePropertyEnum(ctx, properties, property_count);

    *result = values;
    *result_count = property_count;
    *named = true;
    return 0;
}

static int tjs_sqlite3_bind_raw_value(sqlite3_stmt *stmt, int index, const TJSSqlite3RawValue *value) {
    switch (value->type) {
        case TJS_SQLITE3_VALUE_NULL:
            return sqlite3_bind_null(stmt, index);
        case TJS_SQLITE3_VALUE_INTEGER:
            return sqlite3_bind_int64(stmt, index, value->value.integer);
        case TJS_SQLITE3_VALUE_FLOAT:
            return sqlite3_bind_double(stmt, index, value->value.number);
        case TJS_SQLITE3_VALUE_TEXT:
            return sqlite3_bind_text(stmt,
                                     index,
                                     (const char *) value->value.bytes.data,
                                     value->value.bytes.length,
                                     SQLITE_STATIC);
        case TJS_SQLITE3_VALUE_BLOB:
            if (value->value.bytes.length == 0) {
                return sqlite3_bind_zeroblob(stmt, index, 0);
            }
            return sqlite3_bind_blob(stmt, index, value->value.bytes.data, value->value.bytes.length, SQLITE_STATIC);
    }
    return SQLITE_MISUSE;
}

static int tjs_sqlite3_async_bind(TJSSqlite3AsyncReq *ar, sqlite3_stmt *stmt) {
    for (size_t i = 0; i < ar->param_count; i++) {
        int index = ar->named_params ? sqlite3_bind_parameter_index(stmt, ar->params[i].name) : (int) i + 1;
        if (index == 0) {
            return SQLITE_RANGE;
        }
        int r = tjs_sqlite3_bind_raw_value(stmt, index, &ar->params[i]);
        if (r != SQLITE_OK) {
            return r;
        }
    }
    return SQLITE_OK;
}

static int tjs_sqlite3_async_copy_columns(TJSSqlite3AsyncReq *ar, sqlite3_stmt *stmt) {
    ar->column_count = sqlite3_column_count(stmt);
    if (ar->column_count == 0) {
        return SQLITE_OK;
    }

    ar->column_names = calloc((size_t) ar->column_count, sizeof(*ar->column_names));
    if (!ar->column_names) {
        return SQLITE_NOMEM;
    }
    for (int i = 0; i < ar->column_count; i++) {
        const char *name = sqlite3_column_name(stmt, i);
        if (!name) {
            return SQLITE_NOMEM;
        }
        ar->column_names[i] = tjs_sqlite3_raw_copy(name, strlen(name), true);
        if (!ar->column_names[i]) {
            return SQLITE_NOMEM;
        }
    }
    return SQLITE_OK;
}

static int tjs_sqlite3_async_copy_row(TJSSqlite3AsyncReq *ar, sqlite3_stmt *stmt) {
    if (ar->row_count == ar->row_capacity) {
        size_t capacity = ar->row_capacity == 0 ? 8 : ar->row_capacity * 2;
        if (capacity < ar->row_capacity || capacity > SIZE_MAX / sizeof(*ar->rows)) {
            return SQLITE_NOMEM;
        }
        TJSSqlite3RawRow *rows = realloc(ar->rows, capacity * sizeof(*rows));
        if (!rows) {
            return SQLITE_NOMEM;
        }
        ar->rows = rows;
        ar->row_capacity = capacity;
    }

    TJSSqlite3RawValue *values = calloc((size_t) ar->column_count, sizeof(*values));
    if (ar->column_count != 0 && !values) {
        return SQLITE_NOMEM;
    }
    for (int i = 0; i < ar->column_count; i++) {
        int length;
        switch (sqlite3_column_type(stmt, i)) {
            case SQLITE_INTEGER:
                values[i].type = TJS_SQLITE3_VALUE_INTEGER;
                values[i].value.integer = sqlite3_column_int64(stmt, i);
                break;
            case SQLITE_FLOAT:
                values[i].type = TJS_SQLITE3_VALUE_FLOAT;
                values[i].value.number = sqlite3_column_double(stmt, i);
                break;
            case SQLITE3_TEXT: {
                const uint8_t *text = sqlite3_column_text(stmt, i);
                length = sqlite3_column_bytes(stmt, i);
                if (!text && length != 0) {
                    tjs_sqlite3_raw_values_free(values, ar->column_count);
                    return SQLITE_NOMEM;
                }
                values[i].type = TJS_SQLITE3_VALUE_TEXT;
                values[i].value.bytes.length = length;
                values[i].value.bytes.data = tjs_sqlite3_raw_copy(text, (size_t) length, true);
                if (!values[i].value.bytes.data) {
                    tjs_sqlite3_raw_values_free(values, ar->column_count);
                    return SQLITE_NOMEM;
                }
                break;
            }
            case SQLITE_BLOB: {
                const void *blob = sqlite3_column_blob(stmt, i);
                length = sqlite3_column_bytes(stmt, i);
                if (!blob && length != 0) {
                    tjs_sqlite3_raw_values_free(values, ar->column_count);
                    return SQLITE_NOMEM;
                }
                values[i].type = TJS_SQLITE3_VALUE_BLOB;
                values[i].value.bytes.length = length;
                if (length != 0) {
                    values[i].value.bytes.data = tjs_sqlite3_raw_copy(blob, (size_t) length, false);
                    if (!values[i].value.bytes.data) {
                        tjs_sqlite3_raw_values_free(values, ar->column_count);
                        return SQLITE_NOMEM;
                    }
                }
                break;
            }
            default:
                values[i].type = TJS_SQLITE3_VALUE_NULL;
                break;
        }
    }

    ar->rows[ar->row_count].values = values;
    ar->row_count++;
    return SQLITE_OK;
}

static void tjs_sqlite3_async_work(uv_work_t *req) {
    TJSSqlite3AsyncReq *ar = req->data;
    sqlite3_stmt *stmt = NULL;
    TJSSqlite3Handle *owner = ar->owner;

    /* The owner and its mutex outlive every async request: see the finalizer.
       An epoch mismatch means the caller cancelled after enqueueing this
       request; report SQLITE_INTERRUPT without running anything, since the
       sqlite3_interrupt that accompanied the cancel is cleared whenever no
       statement is active. */
    uv_mutex_lock(&owner->mutex);
    bool cancelled = owner->async_cancel_epoch != ar->cancel_epoch;
    uv_mutex_unlock(&owner->mutex);
    if (cancelled) {
        ar->r = SQLITE_INTERRUPT;
        return;
    }

    if (ar->vacuum_target) {
        ar->r = tjs_sqlite3_vacuum_into_on_thread(owner, ar->handle, ar->vacuum_target, &ar->errmsg);
        return;
    }

    ar->r = sqlite3_prepare_v2(ar->handle, ar->sql, -1, &stmt, NULL);
    if (ar->r == SQLITE_OK) {
        ar->r = tjs_sqlite3_async_bind(ar, stmt);
    }

    if (ar->r == SQLITE_OK && ar->all) {
        ar->r = tjs_sqlite3_async_copy_columns(ar, stmt);
        while (ar->r == SQLITE_OK) {
            int step_r = sqlite3_step(stmt);
            if (step_r == SQLITE_ROW) {
                ar->r = tjs_sqlite3_async_copy_row(ar, stmt);
            } else if (step_r == SQLITE_DONE) {
                break;
            } else {
                ar->r = step_r;
            }
        }
    } else if (ar->r == SQLITE_OK) {
        int step_r = sqlite3_step(stmt);
        if (step_r != SQLITE_DONE && step_r != SQLITE_ROW) {
            ar->r = step_r;
        }
    }

    if (stmt) {
        int finalize_r = sqlite3_finalize(stmt);
        if (ar->r == SQLITE_OK && finalize_r != SQLITE_OK) {
            ar->r = finalize_r;
        }
    }
    // Finalizing a statement whose step failed reports the same error again
    // and keeps its message. Close is deferred while this request runs, so
    // the connection is still open.
    if (ar->r != SQLITE_OK) {
        ar->errmsg = tjs_sqlite3_errmsg_copy(ar->handle, ar->r);
    }
}

static JSValue tjs_sqlite3_async_rows_to_js(JSContext *ctx, const TJSSqlite3AsyncReq *ar) {
    JSValue result = JS_NewArray(ctx);
    if (JS_IsException(result)) {
        return result;
    }

    for (size_t row_index = 0; row_index < ar->row_count; row_index++) {
        if (row_index > UINT32_MAX) {
            JS_FreeValue(ctx, result);
            return JS_ThrowRangeError(ctx, "SQLite result has too many rows");
        }

        JSValue object = JS_NewObjectProto(ctx, JS_NULL);
        if (JS_IsException(object)) {
            JS_FreeValue(ctx, result);
            return object;
        }
        for (int column = 0; column < ar->column_count; column++) {
            const TJSSqlite3RawValue *raw = &ar->rows[row_index].values[column];
            JSValue value;
            switch (raw->type) {
                case TJS_SQLITE3_VALUE_NULL:
                    value = JS_NULL;
                    break;
                case TJS_SQLITE3_VALUE_INTEGER:
                    value = tjs_sqlite3_new_integer(ctx, raw->value.integer);
                    break;
                case TJS_SQLITE3_VALUE_FLOAT:
                    value = JS_NewFloat64(ctx, raw->value.number);
                    break;
                case TJS_SQLITE3_VALUE_TEXT:
                    value =
                        JS_NewStringLen(ctx, (const char *) raw->value.bytes.data, (size_t) raw->value.bytes.length);
                    break;
                case TJS_SQLITE3_VALUE_BLOB:
                    value = JS_NewUint8ArrayCopy(ctx, raw->value.bytes.data, (size_t) raw->value.bytes.length);
                    break;
            }
            if (JS_IsException(value) ||
                JS_DefinePropertyValueStr(ctx, object, ar->column_names[column], value, JS_PROP_C_W_E) < 0) {
                JS_FreeValue(ctx, object);
                JS_FreeValue(ctx, result);
                return JS_EXCEPTION;
            }
        }
        if (JS_DefinePropertyValueUint32(ctx, result, (uint32_t) row_index, object, JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, result);
            return JS_EXCEPTION;
        }
    }

    return result;
}

static void tjs_sqlite3_release_async(JSContext *ctx, TJSSqlite3Handle *h) {
    // Work has finished before any completion or submission-failure path calls
    // here. Drain without the lifecycle mutex: SQLite cleanup may itself invoke
    // the progress callback, which reads that mutex.
    uv_mutex_lock(&h->mutex);
    TJSSqlite3Stmt *stmt = h->deferred_stmts;
    h->deferred_stmts = NULL;
    uv_mutex_unlock(&h->mutex);
    while (stmt) {
        TJSSqlite3Stmt *next = stmt->next_deferred;
        tjs_sqlite3_stmt_free(JS_GetRuntime(ctx), stmt);
        stmt = next;
    }

    uv_mutex_lock(&h->mutex);
    h->async_refs--;
    if (h->async_refs == 0 && h->handle && h->query_deadline_ns == 0) {
        sqlite3_progress_handler(h->handle, 0, NULL, NULL);
    }
    if (h->closing && h->async_refs == 0 && h->handle) {
        tjs_sqlite3_close_locked(h);
    }
    uv_mutex_unlock(&h->mutex);
}

static void tjs_sqlite3_async_after_work(uv_work_t *req, int status) {
    TJSSqlite3AsyncReq *ar = req->data;
    JSContext *ctx = ar->ctx;
    JSValue arg;
    bool reject = false;

    if (status != 0) {
        arg = tjs_new_error(ctx, status);
        reject = true;
    } else if (ar->r != SQLITE_OK) {
        arg = tjs_new_sqlite3_error_with_message(ctx, ar->r, ar->errmsg);
        reject = true;
    } else if (ar->all) {
        arg = tjs_sqlite3_async_rows_to_js(ctx, ar);
    } else {
        arg = JS_UNDEFINED;
    }
    if (JS_IsException(arg)) {
        arg = JS_GetException(ctx);
        reject = true;
    }

    TJS_SettlePromise(ctx, &ar->result, reject, arg);

    TJSSqlite3Handle *owner = ar->owner;
    JSValue handle_obj = ar->handle_obj;
    tjs_sqlite3_async_req_free(ar);
    tjs_sqlite3_release_async(ctx, owner);
    JS_FreeValue(ctx, handle_obj);
}

static void tjs_sqlite3_clear_promise(JSContext *ctx, TJSPromise *promise) {
    JS_FreeValue(ctx, promise->rfuncs[0]);
    JS_FreeValue(ctx, promise->rfuncs[1]);
    JS_FreeValue(ctx, promise->p);
    TJS_ClearPromise(ctx, promise);
}

/* argv[1] is the SQL, or the destination path when vacuum is set. */
static JSValue tjs_sqlite3_async_operation(JSContext *ctx,
                                           JSValue this_val,
                                           int argc,
                                           JSValue *argv,
                                           bool all,
                                           bool vacuum) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);
    if (!h) {
        return JS_EXCEPTION;
    }

    // SQL conversion and parameter getters can synchronously deliver abort.
    // Capture the request epoch before either can run user JavaScript.
    uv_mutex_lock(&h->mutex);
    uint64_t cancel_epoch = h->async_cancel_epoch;
    uv_mutex_unlock(&h->mutex);

    size_t text_length;
    const char *text = JS_ToCStringLen(ctx, &text_length, argv[1]);
    if (!text) {
        return JS_EXCEPTION;
    }

    TJSSqlite3AsyncReq *ar = calloc(1, sizeof(*ar));
    if (!ar) {
        JS_FreeCString(ctx, text);
        return JS_ThrowOutOfMemory(ctx);
    }
    char *copy = tjs_sqlite3_raw_copy(text, text_length, true);
    JS_FreeCString(ctx, text);
    if (!copy) {
        tjs_sqlite3_async_req_free(ar);
        return JS_ThrowOutOfMemory(ctx);
    }
    if (vacuum) {
        ar->vacuum_target = copy;
    } else {
        ar->sql = copy;
        JSValue params = argc >= 3 ? argv[2] : JS_UNDEFINED;
        if (tjs_sqlite3_serialize_params(ctx, params, &ar->params, &ar->param_count, &ar->named_params) < 0) {
            tjs_sqlite3_async_req_free(ar);
            return JS_EXCEPTION;
        }
    }

    uv_mutex_lock(&h->mutex);
    if (!h->handle || h->closing) {
        uv_mutex_unlock(&h->mutex);
        tjs_sqlite3_async_req_free(ar);
        return JS_ThrowPlainError(ctx, "Database is closed");
    }
    if (h->async_refs != 0) {
        uv_mutex_unlock(&h->mutex);
        tjs_sqlite3_async_req_free(ar);
        return tjs_throw_sqlite3_errno(ctx, SQLITE_BUSY);
    }
    h->async_refs++;
    ar->handle = h->handle;
    ar->cancel_epoch = cancel_epoch;
    h->active_async_cancel_epoch = ar->cancel_epoch;
    // Keep cancellation effective across SQLite's prepare/first-step boundary,
    // where sqlite3_interrupt alone can be cleared before a statement runs.
    sqlite3_progress_handler(h->handle, 1000, tjs_sqlite3_progress_callback, h);
    uv_mutex_unlock(&h->mutex);

    ar->ctx = ctx;
    ar->owner = h;
    ar->handle_obj = JS_DupValue(ctx, argv[0]);
    ar->all = all;
    ar->r = SQLITE_OK;
    ar->req.data = ar;

    JSValue promise = TJS_InitPromise(ctx, &ar->result);
    if (JS_IsException(promise)) {
        tjs_sqlite3_release_async(ctx, h);
        JS_FreeValue(ctx, ar->handle_obj);
        tjs_sqlite3_async_req_free(ar);
        return promise;
    }

    int r = uv_queue_work(tjs_get_loop(ctx), &ar->req, tjs_sqlite3_async_work, tjs_sqlite3_async_after_work);
    if (r != 0) {
        JS_FreeValue(ctx, promise);
        tjs_sqlite3_clear_promise(ctx, &ar->result);
        tjs_sqlite3_release_async(ctx, h);
        JS_FreeValue(ctx, ar->handle_obj);
        tjs_sqlite3_async_req_free(ar);
        return tjs_throw_errno(ctx, r);
    }

    return promise;
}

static JSValue tjs_sqlite3_async_run(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    return tjs_sqlite3_async_operation(ctx, this_val, argc, argv, false, false);
}

static JSValue tjs_sqlite3_async_all(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    return tjs_sqlite3_async_operation(ctx, this_val, argc, argv, true, false);
}

static JSValue tjs_sqlite3_async_vacuum_into(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    return tjs_sqlite3_async_operation(ctx, this_val, argc, argv, false, true);
}

static JSValue tjs_sqlite3_stmt_all(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Stmt *h = tjs_sqlite3_stmt_get(ctx, argv[0]);

    if (!h) {
        return JS_EXCEPTION;
    }

    if (!h->stmt) {
        return JS_ThrowPlainError(ctx, "Statement has been finalized");
    }

    // sqlite3_reset returns the error of the previous step, which the previous
    // call has already thrown; it is not a failure of this call.
    sqlite3_reset(h->stmt);

    if (argc == 2) {
        JSValue params = argv[1];

        if (JS_IsException(tjs__sqlite3_bind_params(ctx, h->stmt, params))) {
            return JS_EXCEPTION;
        }
    }

    JSValue result = JS_NewArray(ctx);
    if (JS_IsException(result)) {
        return result;
    }
    uint32_t i = 0;
    int r;

    while ((r = sqlite3_step(h->stmt)) == SQLITE_ROW) {
        JSValue row = tjs__stmt2obj(ctx, h);
        if (JS_IsException(row) || JS_DefinePropertyValueUint32(ctx, result, i, row, JS_PROP_C_W_E) < 0) {
            /* Left mid-step, the statement would keep its read transaction
               open, blocking writers, WAL checkpoints and VACUUM until it is
               reused or finalized. */
            sqlite3_reset(h->stmt);
            JS_FreeValue(ctx, result);
            return JS_EXCEPTION;
        }
        i++;
    }

    if (r != SQLITE_OK && r != SQLITE_DONE) {
        JSValue ret = tjs_throw_sqlite3_handle_error(ctx, sqlite3_db_handle(h->stmt), r);
        JS_FreeValue(ctx, result);
        return ret;
    }

    return result;
}

static JSValue tjs_sqlite3_stmt_run(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Stmt *h = tjs_sqlite3_stmt_get(ctx, argv[0]);

    if (!h) {
        return JS_EXCEPTION;
    }

    if (!h->stmt) {
        return JS_ThrowPlainError(ctx, "Statement has been finalized");
    }

    // sqlite3_reset returns the error of the previous step, which the previous
    // call has already thrown; it is not a failure of this call.
    sqlite3_reset(h->stmt);

    if (argc == 2) {
        JSValue params = argv[1];

        if (JS_IsException(tjs__sqlite3_bind_params(ctx, h->stmt, params))) {
            return JS_EXCEPTION;
        }
    }

    int r = sqlite3_step(h->stmt);
    if (r != SQLITE_OK && r != SQLITE_DONE && r != SQLITE_ROW) {
        return tjs_throw_sqlite3_handle_error(ctx, sqlite3_db_handle(h->stmt), r);
    }

    return JS_UNDEFINED;
}


#ifndef _WIN32
/*
 * A database opened inside a pinned folder (sqlite3.pin_folder). SQLite keeps
 * a database's path as given and names its -journal, -wal and -shm after it,
 * opening, looking up and removing each by that name whenever it needs one,
 * long after the database itself was opened. Once a folder is pinned, each of
 * those calls on a name directly inside the folder's path goes through a
 * descriptor held on the folder instead (openat, fstatat, faccessat, unlinkat),
 * through the system calls the unix VFS lets a program replace, and the VFS
 * that opens databases keeps such a name as given rather than resolve the
 * links on it. A folder on the path that is renamed, or has a link put at its
 * name, after the pin then sends none of the database's files anywhere else.
 * Names anywhere else (temporary files, a VACUUM INTO target in another folder
 * or in a folder below this one) go to the system calls, and to the VFS that
 * was the default, as before.
 *
 * On macOS a folder can be held by the name the system gives it by its
 * identity instead (sqlite3.pin_folder_by_identity, "/.vol/<dev>/<ino>"),
 * where opening the folder itself is what the program must not do: each of
 * those calls on a name directly inside the folder's path goes to the same
 * system call on the identity name plus the entry name, the names SQLite keeps
 * stay as given, and only the flush of the folder (openDirectory) still opens
 * the folder by its path.
 *
 * One folder per process, pinned once and never changed: the overrides read
 * it with no lock, from any thread, after the pin and its publication.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/mount.h>
#endif

static char *tjs_pinned_folder; /* "" for the root folder */
static size_t tjs_pinned_folder_len;
static int tjs_pinned_fd = -1;
/* Instead of a descriptor (pin_folder_by_identity): the name the system gives
   the folder by its identity, "/.vol/<dev>/<ino>" on macOS. A name directly
   inside the folder is then reached as that name plus "/" plus the entry name,
   which leads to the folder wherever it is moved to, whatever is put at its
   path. Set last, as tjs_pinned_fd is for a descriptor. */
static char *tjs_pinned_identity_name;
static sqlite3_vfs tjs_pinned_vfs;
static sqlite3_vfs *tjs_pinned_unix;    /* the default VFS before the pin */
static sqlite3_vfs *tjs_pinned_locking; /* opens the names inside the folder */
static sqlite3_syscall_ptr tjs_real_open;
static sqlite3_syscall_ptr tjs_real_access;
static sqlite3_syscall_ptr tjs_real_stat;
static sqlite3_syscall_ptr tjs_real_lstat;
static sqlite3_syscall_ptr tjs_real_unlink;
static sqlite3_syscall_ptr tjs_real_open_directory;

/* The entry name of path when path names something directly inside the pinned
   folder, else NULL. */
static const char *tjs_pinned_child(const char *path) {
    if ((tjs_pinned_fd < 0 && !tjs_pinned_identity_name) || !path ||
        strncmp(path, tjs_pinned_folder, tjs_pinned_folder_len) != 0 || path[tjs_pinned_folder_len] != '/') {
        return NULL;
    }
    const char *name = path + tjs_pinned_folder_len + 1;
    if (name[0] == '\0' || strchr(name, '/') != NULL || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return NULL;
    }
    return name;
}

/*
 * The folder an export writes in (vacuum_into_folder), reached by a
 * descriptor of its own for the one VACUUM INTO that writes the export, on the
 * thread that runs it and only while it runs: thread-local, set before that
 * statement and cleared after it, so nothing is published across threads. It
 * claims the export's own names alone, the file it makes and the journals
 * SQLite names after that file ("-journal", "-wal", "-shm"), so a database in
 * the same folder keeps the route it has. It is looked at before the pinned
 * folder.
 */
static _Thread_local struct {
    bool active;
    int fd;
    const char *folder; /* "" for the root folder */
    size_t folder_len;
    const char *target; /* the entry name of the file the export makes */
    size_t target_len;
    sqlite3_vfs *locking;
} tjs_export_folder;

/* How a name inside a held folder is reached: the folder's descriptor, the
   VFS that opens it, and whether it is the export's own file. */
typedef struct {
    int fd;
    const char *identity_name; /* reached through this name instead of fd */
    sqlite3_vfs *locking;
    bool export_file;
    bool export_name;
} TJSPinnedEntry;

/* The entry name of path and how to reach it when path names one of the
   export's names on this thread, or something directly inside the pinned
   folder; else NULL. */
static const char *tjs_pinned_entry(const char *path, TJSPinnedEntry *entry) {
    if (!path) {
        return NULL;
    }
    if (tjs_export_folder.active && strncmp(path, tjs_export_folder.folder, tjs_export_folder.folder_len) == 0 &&
        path[tjs_export_folder.folder_len] == '/') {
        const char *name = path + tjs_export_folder.folder_len + 1;
        size_t len = tjs_export_folder.target_len;
        if (strncmp(name, tjs_export_folder.target, len) == 0 &&
            (name[len] == '\0' || strcmp(name + len, "-journal") == 0 || strcmp(name + len, "-wal") == 0 ||
             strcmp(name + len, "-shm") == 0)) {
            entry->fd = tjs_export_folder.fd;
            entry->identity_name = NULL;
            entry->locking = tjs_export_folder.locking;
            entry->export_file = name[len] == '\0';
            entry->export_name = true;
            return name;
        }
    }
    const char *name = tjs_pinned_child(path);
    if (name) {
        entry->fd = tjs_pinned_fd;
        entry->identity_name = tjs_pinned_identity_name;
        entry->locking = tjs_pinned_locking;
        entry->export_file = false;
        entry->export_name = false;
    }
    return name;
}

/* The name an entry of a folder held by its identity name is reached by: that
   name, "/" and the entry name, in buf (PATH_MAX bytes). NULL, with errno set,
   when it does not fit. */
static const char *tjs_pinned_identity_path(const TJSPinnedEntry *entry, const char *name, char *buf) {
    int n = snprintf(buf, PATH_MAX, "%s/%s", entry->identity_name, name);
    if (n < 0 || n >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    return buf;
}

/* An export's names are never followed through a link, and its own file is
   made by this open and no other: O_EXCL, so nothing already at the name
   (a link, a file) is opened. SQLite's retry of a failed open without
   O_CREAT is refused for that file too. */
static int tjs_pinned_open(const char *path, int flags, int mode) {
    TJSPinnedEntry entry;
    const char *name = tjs_pinned_entry(path, &entry);
    if (name && entry.identity_name) {
        char buf[PATH_MAX];
        const char *target = tjs_pinned_identity_path(&entry, name, buf);
        return target ? ((int (*)(const char *, int, int)) tjs_real_open)(target, flags, mode) : -1;
    }
    if (name) {
        if (entry.export_name) {
            flags |= O_NOFOLLOW;
        }
        if (entry.export_file) {
            if (!(flags & O_CREAT)) {
                errno = EEXIST;
                return -1;
            }
            flags |= O_EXCL;
        }
        return openat(entry.fd, name, flags, mode);
    }
    return ((int (*)(const char *, int, int)) tjs_real_open)(path, flags, mode);
}

static int tjs_pinned_access(const char *path, int mode) {
    TJSPinnedEntry entry;
    const char *name = tjs_pinned_entry(path, &entry);
    if (name && entry.identity_name) {
        char buf[PATH_MAX];
        const char *target = tjs_pinned_identity_path(&entry, name, buf);
        return target ? ((int (*)(const char *, int)) tjs_real_access)(target, mode) : -1;
    }
    if (name) {
        return faccessat(entry.fd, name, mode, 0);
    }
    return ((int (*)(const char *, int)) tjs_real_access)(path, mode);
}

static int tjs_pinned_stat(const char *path, struct stat *st) {
    TJSPinnedEntry entry;
    const char *name = tjs_pinned_entry(path, &entry);
    if (name && entry.identity_name) {
        char buf[PATH_MAX];
        const char *target = tjs_pinned_identity_path(&entry, name, buf);
        return target ? ((int (*)(const char *, struct stat *)) tjs_real_stat)(target, st) : -1;
    }
    if (name) {
        return fstatat(entry.fd, name, st, entry.export_name ? AT_SYMLINK_NOFOLLOW : 0);
    }
    return ((int (*)(const char *, struct stat *)) tjs_real_stat)(path, st);
}

static int tjs_pinned_lstat(const char *path, struct stat *st) {
    TJSPinnedEntry entry;
    const char *name = tjs_pinned_entry(path, &entry);
    if (name && entry.identity_name) {
        char buf[PATH_MAX];
        const char *target = tjs_pinned_identity_path(&entry, name, buf);
        return target ? ((int (*)(const char *, struct stat *)) tjs_real_lstat)(target, st) : -1;
    }
    if (name) {
        return fstatat(entry.fd, name, st, AT_SYMLINK_NOFOLLOW);
    }
    return ((int (*)(const char *, struct stat *)) tjs_real_lstat)(path, st);
}

static int tjs_pinned_unlink(const char *path) {
    TJSPinnedEntry entry;
    const char *name = tjs_pinned_entry(path, &entry);
    if (name && entry.identity_name) {
        char buf[PATH_MAX];
        const char *target = tjs_pinned_identity_path(&entry, name, buf);
        return target ? ((int (*)(const char *)) tjs_real_unlink)(target) : -1;
    }
    if (name) {
        return unlinkat(entry.fd, name, 0);
    }
    return ((int (*)(const char *)) tjs_real_unlink)(path);
}

/* SQLite opens the folder of a file it just made or removed to flush it. A
   folder held by its identity name is flushed by its path, as SQLite flushes
   the folder of a database opened at a name inside it: the folder is not
   opened through its identity name. */
static int tjs_pinned_open_directory(const char *path, int *fd) {
    TJSPinnedEntry entry;
    if (tjs_pinned_entry(path, &entry) && !entry.identity_name) {
        *fd = openat(entry.fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        return *fd >= 0 ? SQLITE_OK : SQLITE_CANTOPEN;
    }
    return ((int (*)(const char *, int *)) tjs_real_open_directory)(path, fd);
}

/* A name inside a held folder is kept as given: resolving the links on it
   would look the folder up by its path again. */
static int tjs_pinned_full_pathname(sqlite3_vfs *vfs, const char *name, int n_out, char *out) {
    TJSPinnedEntry entry;
    if (tjs_pinned_entry(name, &entry)) {
        size_t len = strlen(name);
        if (len + 1 > (size_t) n_out) {
            return SQLITE_CANTOPEN;
        }
        memcpy(out, name, len + 1);
        return SQLITE_OK;
    }
    return tjs_pinned_unix->xFullPathname(tjs_pinned_unix, name, n_out, out);
}

#if defined(__APPLE__)
/* The two kinds of locking a folder held by its identity name takes ("unix-posix"
   and "unix-none"), found when it is held, and the one its last database open
   picked (NULL before the first). */
static sqlite3_vfs *tjs_identity_posix;
static sqlite3_vfs *tjs_identity_none;
static sqlite3_vfs *tjs_identity_picked;

/* The VFS that opens target, a name inside a folder held by its identity name
   (that name plus "/" plus the entry name), and whether it was picked from
   target itself.

   A database's own open picks it, by the rules the default VFS applies to a
   database at that name (autolockIoFinderImpl in os_unix.c): no locks on a
   read-only volume, POSIX locks otherwise. Its volume is APFS or HFS+, the only
   volumes that name folders by their identity, where those rules give POSIX
   locks, as F_GETLK answers there; the caller has looked the folder up by that
   name to hold it. The volume is read by a statfs of target, the call the
   default VFS makes on the name it opens: never of the folder's identity name
   alone, which this file does not open or look up. Nothing on the folder's path
   can steer it: target reaches the held folder by its identity, wherever the
   folder is and whatever is put at its path, and the choice is between those
   two kinds alone, each of which locks through the database's own descriptor and
   names no file. A link at the database's own name would be followed by the
   statfs, but SQLite opens that name O_NOFOLLOW, so that open fails and its pick
   is not kept. A journal or log opened after it takes the pick of the
   database's open, as it may not exist yet; a statfs that fails (a database this
   open creates) takes that pick too, else POSIX locks. */
static sqlite3_vfs *tjs_pinned_identity_locking(const char *target, int flags, bool *picked_here) {
    *picked_here = false;
    if (flags & SQLITE_OPEN_MAIN_DB) {
        struct statfs fs;
        if (statfs(target, &fs) == 0) {
            *picked_here = true;
            return (fs.f_flags & MNT_RDONLY) ? tjs_identity_none : tjs_identity_posix;
        }
    }
    return tjs_identity_picked ? tjs_identity_picked : tjs_identity_posix;
}
#endif

/* A name inside a held folder is opened by the VFS picked for that folder's
   volume: once, when a folder is pinned by a descriptor
   (tjs_pinned_locking_name), and at each database's open in a folder held by its
   identity name (tjs_pinned_identity_locking). Every other name, a temporary
   file's NULL included, is opened by the VFS that was the default before, which
   picks the locking of that file's own volume as it always did. */
static int tjs_pinned_vfs_open(sqlite3_vfs *vfs, sqlite3_filename name, sqlite3_file *file, int flags, int *out_flags) {
    TJSPinnedEntry entry;
    const char *leaf = tjs_pinned_entry(name, &entry);
#if defined(__APPLE__)
    if (leaf && entry.identity_name) {
        char buf[PATH_MAX];
        const char *target = tjs_pinned_identity_path(&entry, leaf, buf);
        if (!target) {
            return SQLITE_CANTOPEN;
        }
        bool picked_here;
        sqlite3_vfs *base = tjs_pinned_identity_locking(target, flags, &picked_here);
        int rc = base->xOpen(base, name, file, flags, out_flags);
        if (rc == SQLITE_OK && picked_here) {
            tjs_identity_picked = base;
        }
        return rc;
    }
#endif
    sqlite3_vfs *base = leaf ? entry.locking : tjs_pinned_unix;
    return base->xOpen(base, name, file, flags, out_flags);
}

/* The unix VFS whose locking the folder's volume takes, or NULL where the pin
   cannot hold that locking to the folder.

   Elsewhere than on Apple there is one answer: "unix" takes POSIX locks on the
   database's descriptor. On Apple the default VFS picks the locking at each
   open from a statfs of the database's path, which looks the folder up by its
   path again. Here it is picked once, from the folder's descriptor, by the
   same rules (autolockIoFinderImpl in os_unix.c): no locks on a read-only
   volume or WebDAV, POSIX locks on HFS+ and UFS, and on any other volume
   POSIX locks when F_GETLK answers (the NFS variant on NFS). SQLite asks
   F_GETLK of the database's descriptor; the folder's answers the same on
   APFS, HFS+, exFAT, FAT32 and UDF. Those three kinds of locking go through
   the database's descriptor. The other two do not: AFP and SMB volumes are
   locked by a call that names the database by its path, and a volume where
   F_GETLK fails is locked by a folder made beside the database, by path. A
   database there is left to the default VFS, unpinned. */
static const char *tjs_pinned_locking_name(int fd) {
#if defined(__APPLE__)
    struct statfs fs;
    if (fstatfs(fd, &fs) != 0) {
        return NULL;
    }
    if (fs.f_flags & MNT_RDONLY) {
        return "unix-none";
    }
    if (strcmp(fs.f_fstypename, "hfs") == 0 || strcmp(fs.f_fstypename, "ufs") == 0) {
        return "unix-posix";
    }
    if (strcmp(fs.f_fstypename, "afpfs") == 0 || strcmp(fs.f_fstypename, "smbfs") == 0) {
        return NULL;
    }
    if (strcmp(fs.f_fstypename, "webdav") == 0) {
        return "unix-none";
    }
    struct flock lock = { .l_start = 0, .l_len = 1, .l_whence = SEEK_SET, .l_type = F_RDLCK };
    if (fcntl(fd, F_GETLK, &lock) == -1) {
        return NULL;
    }
    return strcmp(fs.f_fstypename, "nfs") == 0 ? "unix-nfs" : "unix-posix";
#else
    (void) fd;
    return "unix";
#endif
}

/* Puts the system call overrides in and registers the held folders' VFS (not
   as the default: a pin makes it that), once per process, for the pinned
   folder and an export alike, so the calls each records as SQLite's own are
   SQLite's own (or the folder flush map's). NULL once they are in, else why
   not; a refusal leaves the calls as they were. As with pin_folder, make the
   first call before another thread runs a statement: SQLite reads its system
   calls with no lock. */
static const char *tjs_pinned_install_locked(void) {
    if (sqlite3_initialize() != SQLITE_OK) {
        return "SQLite could not be initialized";
    }
    sqlite3_vfs *unix_vfs = sqlite3_vfs_find("unix");
    if (!unix_vfs || unix_vfs != sqlite3_vfs_find(NULL) || unix_vfs->iVersion < 3 || !unix_vfs->xSetSystemCall) {
        return "SQLite's default VFS is not a unix VFS whose system calls can be replaced";
    }
    tjs_real_open = unix_vfs->xGetSystemCall(unix_vfs, "open");
    tjs_real_access = unix_vfs->xGetSystemCall(unix_vfs, "access");
    tjs_real_stat = unix_vfs->xGetSystemCall(unix_vfs, "stat");
    tjs_real_lstat = unix_vfs->xGetSystemCall(unix_vfs, "lstat");
    tjs_real_unlink = unix_vfs->xGetSystemCall(unix_vfs, "unlink");
    tjs_real_open_directory = unix_vfs->xGetSystemCall(unix_vfs, "openDirectory");
    if (!tjs_real_open || !tjs_real_access || !tjs_real_stat || !tjs_real_lstat || !tjs_real_unlink ||
        !tjs_real_open_directory) {
        return "SQLite's unix VFS lacks a system call this needs";
    }
    tjs_pinned_unix = unix_vfs;
    int r = unix_vfs->xSetSystemCall(unix_vfs, "open", (sqlite3_syscall_ptr) tjs_pinned_open);
    if (r == SQLITE_OK) {
        r = unix_vfs->xSetSystemCall(unix_vfs, "access", (sqlite3_syscall_ptr) tjs_pinned_access);
    }
    if (r == SQLITE_OK) {
        r = unix_vfs->xSetSystemCall(unix_vfs, "stat", (sqlite3_syscall_ptr) tjs_pinned_stat);
    }
    if (r == SQLITE_OK) {
        r = unix_vfs->xSetSystemCall(unix_vfs, "lstat", (sqlite3_syscall_ptr) tjs_pinned_lstat);
    }
    if (r == SQLITE_OK) {
        r = unix_vfs->xSetSystemCall(unix_vfs, "unlink", (sqlite3_syscall_ptr) tjs_pinned_unlink);
    }
    if (r == SQLITE_OK) {
        r = unix_vfs->xSetSystemCall(unix_vfs, "openDirectory", (sqlite3_syscall_ptr) tjs_pinned_open_directory);
    }
    if (r == SQLITE_OK) {
        tjs_pinned_vfs = *unix_vfs;
        tjs_pinned_vfs.pNext = NULL;
        tjs_pinned_vfs.zName = "tjs-pinned";
        tjs_pinned_vfs.xOpen = tjs_pinned_vfs_open;
        tjs_pinned_vfs.xFullPathname = tjs_pinned_full_pathname;
        r = sqlite3_vfs_register(&tjs_pinned_vfs, 0);
    }
    if (r != SQLITE_OK) {
        /* Back to the system calls as they were: each one this replaced, by
           name, so another override (the folder flush map) stays in place. */
        unix_vfs->xSetSystemCall(unix_vfs, "open", tjs_real_open);
        unix_vfs->xSetSystemCall(unix_vfs, "access", tjs_real_access);
        unix_vfs->xSetSystemCall(unix_vfs, "stat", tjs_real_stat);
        unix_vfs->xSetSystemCall(unix_vfs, "lstat", tjs_real_lstat);
        unix_vfs->xSetSystemCall(unix_vfs, "unlink", tjs_real_unlink);
        unix_vfs->xSetSystemCall(unix_vfs, "openDirectory", tjs_real_open_directory);
        return "SQLite refused the folder's VFS";
    }
    return NULL;
}

static const char *tjs_pinned_install(void) {
    static pthread_mutex_t install_lock = PTHREAD_MUTEX_INITIALIZER;
    static bool installed;
    const char *refused = NULL;
    pthread_mutex_lock(&install_lock);
    if (!installed) {
        refused = tjs_pinned_install_locked();
        installed = refused == NULL;
    }
    pthread_mutex_unlock(&install_lock);
    return refused;
}

/* Pins the folder. Returns NULL with *pinned set to whether the folder is now
   pinned (false: its volume's locking cannot be held to the folder, and
   nothing has changed), or a static message for a refusal. */
static const char *tjs_sqlite3_pin(const char *path, int fd, bool *pinned) {
    *pinned = false;
    size_t len = strlen(path);
    if (len == 0 || path[0] != '/') {
        return "the folder must be named by an absolute path";
    }
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }
    if (len == 1) {
        len = 0; /* the root folder: its children are "/" + name */
    }
    if (tjs_pinned_folder) {
        if (!tjs_pinned_identity_name && len == tjs_pinned_folder_len && strncmp(path, tjs_pinned_folder, len) == 0) {
            *pinned = true;
            return NULL;
        }
        return "another folder is pinned in this process";
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return "the descriptor does not hold a folder";
    }
    if (sqlite3_initialize() != SQLITE_OK) {
        return "SQLite could not be initialized";
    }
    sqlite3_vfs *unix_vfs = sqlite3_vfs_find("unix");
    if (!unix_vfs || unix_vfs != sqlite3_vfs_find(NULL) || unix_vfs->iVersion < 3 || !unix_vfs->xSetSystemCall) {
        return "SQLite's default VFS is not a unix VFS whose system calls can be replaced";
    }
    const char *locking_name = tjs_pinned_locking_name(fd);
    if (!locking_name) {
        return NULL;
    }
    sqlite3_vfs *locking = sqlite3_vfs_find(locking_name);
    if (!locking) {
        return "SQLite lacks the unix VFS this folder's volume needs";
    }
    const char *refused = tjs_pinned_install();
    if (refused) {
        return refused;
    }
    char *folder = malloc(len + 1);
    if (!folder) {
        return "out of memory";
    }
    memcpy(folder, path, len);
    folder[len] = '\0';
    int held = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (held < 0) {
        free(folder);
        return "the folder's descriptor could not be duplicated";
    }
    /* The descriptor last: the overrides read the folder once it is set. */
    tjs_pinned_folder = folder;
    tjs_pinned_folder_len = len;
    tjs_pinned_locking = locking;
    tjs_pinned_fd = held;
    if (sqlite3_vfs_register(&tjs_pinned_vfs, 1) != SQLITE_OK) {
        tjs_pinned_fd = -1;
        tjs_pinned_folder = NULL;
        tjs_pinned_folder_len = 0;
        close(held);
        free(folder);
        return "SQLite refused the folder's VFS";
    }
    *pinned = true;
    return NULL;
}

#if defined(__APPLE__)
/* "/.vol/<dev>/<ino>": both numbers in decimal, and nothing else. */
static bool tjs_identity_name_valid(const char *name) {
    if (strncmp(name, "/.vol/", 6) != 0) {
        return false;
    }
    const char *p = name + 6;
    for (int part = 0; part < 2; part++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        while (*p >= '0' && *p <= '9') {
            p++;
        }
        if (part == 0) {
            if (*p != '/') {
                return false;
            }
            p++;
        }
    }
    return *p == '\0';
}
#endif

/* Holds the folder path names through identity_name, the name the system gives
   that folder by its identity ("/.vol/<dev>/<ino>", macOS only): a name
   directly inside path is opened, looked up and removed as identity_name plus
   "/" plus the entry name, and the VFS that opens databases keeps it as given.
   The caller has looked the folder up by identity_name (which only APFS and
   HFS+ answer) and checked it is the folder it means: nothing here opens or
   looks up identity_name alone, and a name that does not lead to that folder
   makes every open in it fail. Each database's open picks its locking
   (tjs_pinned_identity_locking). Returns NULL with *pinned set once the folder
   is held, or a static message for a refusal. */
static const char *tjs_sqlite3_pin_identity(const char *path, const char *identity_name, bool *pinned) {
    *pinned = false;
#if !defined(__APPLE__)
    (void) path;
    (void) identity_name;
    return "Holding a folder by its identity name is not available on this system";
#else
    size_t len = strlen(path);
    if (len == 0 || path[0] != '/') {
        return "the folder must be named by an absolute path";
    }
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }
    if (len == 1) {
        len = 0; /* the root folder: its children are "/" + name */
    }
    if (!tjs_identity_name_valid(identity_name)) {
        return "the folder's identity name must be /.vol/<dev>/<ino>";
    }
    if (tjs_pinned_folder) {
        if (tjs_pinned_identity_name && len == tjs_pinned_folder_len && strncmp(path, tjs_pinned_folder, len) == 0 &&
            strcmp(identity_name, tjs_pinned_identity_name) == 0) {
            *pinned = true;
            return NULL;
        }
        return "another folder is pinned in this process";
    }
    sqlite3_vfs *posix = sqlite3_vfs_find("unix-posix");
    sqlite3_vfs *none = sqlite3_vfs_find("unix-none");
    if (!posix || !none) {
        return "SQLite lacks the unix VFS this folder's volume needs";
    }
    const char *refused = tjs_pinned_install();
    if (refused) {
        return refused;
    }
    char *folder = malloc(len + 1);
    char *name = strdup(identity_name);
    if (!folder || !name) {
        free(folder);
        free(name);
        return "out of memory";
    }
    memcpy(folder, path, len);
    folder[len] = '\0';
    /* The identity name last: the overrides read the folder once it is set. */
    tjs_pinned_folder = folder;
    tjs_pinned_folder_len = len;
    tjs_pinned_locking = posix;
    tjs_identity_posix = posix;
    tjs_identity_none = none;
    tjs_pinned_identity_name = name;
    if (sqlite3_vfs_register(&tjs_pinned_vfs, 1) != SQLITE_OK) {
        tjs_pinned_identity_name = NULL;
        tjs_pinned_folder = NULL;
        tjs_pinned_folder_len = 0;
        free(name);
        free(folder);
        return "SQLite refused the folder's VFS";
    }
    *pinned = true;
    return NULL;
#endif
}
#endif

#ifndef _WIN32
#include <pthread.h>

/*
 * The folder flush map.
 *
 * SQLite flushes the folder of a journal it has just made (a rollback journal,
 * a super-journal or a WAL: os_unix.c unixOpen's UNIXFILE_DIRSYNC, at that
 * journal's first sync), and of one it deletes under synchronous=EXTRA
 * (unixDelete), by opening the folder BY NAME, read-only, through the
 * "openDirectory" system call: the journal's name up to its last "/". A
 * database opened at a name inside a folder named by its identity
 * (/.vol/<dev>/<ino> on macOS) has its journals named inside that name, so the
 * folder is opened through it. map_folder_flush(folder, flushed_as) has that
 * flush open flushed_as instead, by name and read-only, as SQLite does for a
 * database opened at a name inside flushed_as. Nothing else SQLite does
 * changes: the journals are made, read, written and deleted at their own
 * names, and a folder not in the map is flushed as SQLite flushes it.
 *
 * Each map of a folder is counted, so two users of one folder (a database and
 * an export beside it) can each map it and undo their own: the same pair again
 * adds one, unmap_folder_flush takes one, and the folder leaves the map when
 * none is left. The folder mapped to another name is refused.
 *
 * The map is a small process-wide table (TJS_FLUSH_MAP_SIZE folders) the
 * override reads under a lock, from whichever thread SQLite flushes on. The
 * override goes in at the first map_folder_flush, once whichever threads make
 * that call, in front of the "openDirectory" call in place then (SQLite's own,
 * or the pinned folder's), and stays; with the table empty it hands every
 * flush on unchanged. It reads the call it hands on to under the table's lock.
 * SQLite itself reads its system calls with no lock, so a flush on another
 * thread during that first call runs the call from before it or this one: as
 * for pin_folder, make the first call before another thread runs a statement.
 */
#define TJS_FLUSH_MAP_SIZE 16

static struct {
    char *folder;       /* "" for the root folder */
    char *flushed_as;   /* "" for the root folder */
    unsigned long maps; /* map_folder_flush calls not yet undone */
} tjs_flush_map[TJS_FLUSH_MAP_SIZE];
static pthread_mutex_t tjs_flush_map_lock = PTHREAD_MUTEX_INITIALIZER;
static sqlite3_syscall_ptr tjs_flush_next_open_directory;

/* SQLite hands openDirectory the journal's name, not the folder's. */
static int tjs_flush_open_directory(const char *path, int *fd) {
    const char *slash = strrchr(path, '/');
    size_t len = slash ? (size_t) (slash - path) : 0;
    bool mapped = false;
    char *rewritten = NULL;
    pthread_mutex_lock(&tjs_flush_map_lock);
    int (*next)(const char *, int *) = (int (*)(const char *, int *)) tjs_flush_next_open_directory;
    for (int i = 0; slash && i < TJS_FLUSH_MAP_SIZE; i++) {
        const char *folder = tjs_flush_map[i].folder;
        if (folder && strlen(folder) == len && strncmp(folder, path, len) == 0) {
            mapped = true;
            size_t as_len = strlen(tjs_flush_map[i].flushed_as);
            rewritten = malloc(as_len + strlen(slash) + 1);
            if (rewritten) {
                memcpy(rewritten, tjs_flush_map[i].flushed_as, as_len);
                strcpy(rewritten + as_len, slash);
            }
            break;
        }
    }
    pthread_mutex_unlock(&tjs_flush_map_lock);
    if (!mapped) {
        return next(path, fd);
    }
    if (!rewritten) {
        /* Never through the folder's own name once it is mapped: no flush, which
           SQLite takes as a folder it cannot open (it goes on without one). */
        *fd = -1;
        return SQLITE_CANTOPEN;
    }
    int rc = next(rewritten, fd);
    free(rewritten);
    return rc;
}

/* An absolute folder name without its trailing slashes ("" for the root
   folder), allocated; NULL when out of memory. */
static char *tjs_flush_folder_name(const char *path) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }
    if (len == 1) {
        len = 0;
    }
    char *name = malloc(len + 1);
    if (name) {
        memcpy(name, path, len);
        name[len] = '\0';
    }
    return name;
}

/* The call the override hands on to, set under the table's lock: the override
   reads it there, on whichever thread SQLite flushes. */
static void tjs_flush_set_next(sqlite3_syscall_ptr next) {
    pthread_mutex_lock(&tjs_flush_map_lock);
    tjs_flush_next_open_directory = next;
    pthread_mutex_unlock(&tjs_flush_map_lock);
}

/* Puts the override in, once: two first calls at the same time (two workers)
   must not each put it in front of the other's. */
static const char *tjs_flush_install(void) {
    static pthread_mutex_t install_lock = PTHREAD_MUTEX_INITIALIZER;
    static bool installed;
    const char *refused = NULL;
    pthread_mutex_lock(&install_lock);
    if (!installed) {
        sqlite3_vfs *unix_vfs = sqlite3_initialize() == SQLITE_OK ? sqlite3_vfs_find("unix") : NULL;
        sqlite3_syscall_ptr next = NULL;
        if (!unix_vfs || unix_vfs->iVersion < 3 || !unix_vfs->xSetSystemCall || !unix_vfs->xGetSystemCall) {
            refused = "SQLite has no unix VFS whose system calls can be replaced";
        } else if (!(next = unix_vfs->xGetSystemCall(unix_vfs, "openDirectory"))) {
            refused = "SQLite's unix VFS has no openDirectory system call";
        } else {
            tjs_flush_set_next(next);
            if (unix_vfs->xSetSystemCall(unix_vfs, "openDirectory", (sqlite3_syscall_ptr) tjs_flush_open_directory) ==
                SQLITE_OK) {
                installed = true;
            } else {
                tjs_flush_set_next(NULL);
                refused = "SQLite refused the folder flush's system call";
            }
        }
    }
    pthread_mutex_unlock(&install_lock);
    return refused;
}

static const char *tjs_flush_map_add(const char *folder_path, const char *flushed_as_path) {
    if (folder_path[0] != '/' || flushed_as_path[0] != '/') {
        return "a folder and the name it is flushed as must be absolute paths";
    }
    const char *refused = tjs_flush_install();
    if (refused) {
        return refused;
    }
    char *folder = tjs_flush_folder_name(folder_path);
    char *flushed_as = tjs_flush_folder_name(flushed_as_path);
    if (!folder || !flushed_as) {
        free(folder);
        free(flushed_as);
        return "out of memory";
    }
    refused = NULL;
    int free_slot = -1;
    bool known = false;
    pthread_mutex_lock(&tjs_flush_map_lock);
    for (int i = 0; i < TJS_FLUSH_MAP_SIZE && !known; i++) {
        if (!tjs_flush_map[i].folder) {
            if (free_slot < 0) {
                free_slot = i;
            }
        } else if (strcmp(tjs_flush_map[i].folder, folder) == 0) {
            known = true;
            if (strcmp(tjs_flush_map[i].flushed_as, flushed_as) != 0) {
                refused = "the folder is already flushed as another folder";
            } else {
                tjs_flush_map[i].maps++;
            }
        }
    }
    if (!known) {
        if (free_slot < 0) {
            refused = "the folder flush map is full";
        } else {
            tjs_flush_map[free_slot].folder = folder;
            tjs_flush_map[free_slot].flushed_as = flushed_as;
            tjs_flush_map[free_slot].maps = 1;
            folder = NULL;
            flushed_as = NULL;
        }
    }
    pthread_mutex_unlock(&tjs_flush_map_lock);
    free(folder);
    free(flushed_as);
    return refused;
}

/* Undoes one map of the folder; the folder leaves the map with its last one.
   False when out of memory; *removed says whether the folder was mapped. */
static bool tjs_flush_map_remove(const char *folder_path, bool *removed) {
    char *folder = tjs_flush_folder_name(folder_path);
    if (!folder) {
        return false;
    }
    *removed = false;
    pthread_mutex_lock(&tjs_flush_map_lock);
    for (int i = 0; i < TJS_FLUSH_MAP_SIZE; i++) {
        if (tjs_flush_map[i].folder && strcmp(tjs_flush_map[i].folder, folder) == 0) {
            if (--tjs_flush_map[i].maps == 0) {
                free(tjs_flush_map[i].folder);
                free(tjs_flush_map[i].flushed_as);
                tjs_flush_map[i].folder = NULL;
                tjs_flush_map[i].flushed_as = NULL;
            }
            *removed = true;
            break;
        }
    }
    pthread_mutex_unlock(&tjs_flush_map_lock);
    free(folder);
    return true;
}
#endif

/* A refusal made before anything was created in the folder: an Error whose
   code is "ERR_EXPORT_FOLDER_REFUSED", so the caller can take another route. */
static JSValue tjs_export_refused(JSContext *ctx, const char *message) {
    JSValue error = JS_NewError(ctx);
    if (JS_IsException(error)) {
        return error;
    }
    if (JS_DefinePropertyValueStr(ctx,
                                  error,
                                  "message",
                                  JS_NewString(ctx, message),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0 ||
        JS_DefinePropertyValueStr(ctx, error, "code", JS_NewString(ctx, "ERR_EXPORT_FOLDER_REFUSED"), JS_PROP_C_W_E) <
            0) {
        JS_FreeValue(ctx, error);
        return JS_EXCEPTION;
    }
    return JS_Throw(ctx, error);
}

#ifndef _WIN32
#if defined(__linux__) && defined(__has_include)
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif
#endif

/* deps/sqlite3/tjs-sqlite3.c, compiled with the amalgamation. */
sqlite3_vfs *tjs_sqlite3_set_connection_vfs(sqlite3 *db, sqlite3_vfs *vfs);

/* Opens folder with no link followed anywhere on its path, or -1 with errno
   set: ENOSYS where the system has no such open, never an open that follows
   one. macOS opens it for search only where it can (O_SEARCH). */
static int tjs_export_open_folder(const char *folder) {
#if defined(__APPLE__) && defined(O_NOFOLLOW_ANY)
#if defined(O_SEARCH)
    return open(folder, O_SEARCH | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
#else
    return open(folder, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
#endif
#elif defined(__linux__) && defined(SYS_openat2) && defined(RESOLVE_NO_SYMLINKS)
    struct open_how how;
    memset(&how, 0, sizeof(how));
    how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    how.resolve = RESOLVE_NO_SYMLINKS;
    return (int) syscall(SYS_openat2, AT_FDCWD, folder, &how, sizeof(how));
#else
    (void) folder;
    errno = ENOSYS;
    return -1;
#endif
}

/* SQLite's unix VFS names a file in at most this many bytes (MAX_PATHNAME). */
#define TJS_EXPORT_MAX_PATH 512

static JSValue tjs_export_into_folder(JSContext *ctx,
                                      TJSSqlite3Handle *h,
                                      const char *folder,
                                      size_t folder_len,
                                      int64_t dev,
                                      uint64_t ino,
                                      const char *name,
                                      size_t name_len) {
    char message[256];
    if (folder_len == 0 || folder[0] != '/' || strlen(folder) != folder_len) {
        return tjs_export_refused(ctx, "the folder must be named by an absolute path");
    }
    if (name_len == 0 || strlen(name) != name_len || strchr(name, '/') != NULL || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0) {
        return tjs_export_refused(ctx, "the export's name must be one entry of its folder");
    }
    size_t prefix_len = folder_len;
    while (prefix_len > 1 && folder[prefix_len - 1] == '/') {
        prefix_len--;
    }
    if (prefix_len == 1) {
        prefix_len = 0; /* the root folder: its children are "/" + name */
    }
    char target[TJS_EXPORT_MAX_PATH];
    if (prefix_len + 1 + name_len + sizeof("-journal") > sizeof(target)) {
        return tjs_export_refused(ctx, "the export's path is longer than SQLite names a file");
    }
    memcpy(target, folder, prefix_len);
    target[prefix_len] = '/';
    memcpy(target + prefix_len + 1, name, name_len + 1);

    uv_mutex_lock(&h->mutex);
    sqlite3 *handle = h->closing ? NULL : h->handle;
    bool lent = h->async_refs != 0;
    uv_mutex_unlock(&h->mutex);
    if (!handle) {
        return JS_ThrowPlainError(ctx, "Database is closed");
    }
    if (lent) {
        // A primary connection lent to the thread pool is busy until it returns.
        return tjs_throw_sqlite3_error_with_message(ctx, SQLITE_BUSY, NULL);
    }

    const char *refused = tjs_pinned_install();
    if (refused) {
        return tjs_export_refused(ctx, refused);
    }
    int fd = tjs_export_open_folder(folder);
    if (fd < 0) {
        snprintf(message,
                 sizeof(message),
                 "the folder could not be opened without following a link: %s",
                 strerror(errno));
        return tjs_export_refused(ctx, message);
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        close(fd);
        return tjs_export_refused(ctx, "the folder could not be examined");
    }
    /* Signed, as main_file_identity spells a device. */
    if ((int64_t) st.st_dev != dev || (uint64_t) st.st_ino != ino) {
        close(fd);
        return tjs_export_refused(ctx, "the folder at that path is not the one named");
    }
    /* Picked as for the pinned folder, from a descriptor that can be asked for
       its locks (a search-only one cannot). */
    int probe = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const char *locking_name = probe >= 0 ? tjs_pinned_locking_name(probe) : NULL;
    if (probe >= 0) {
        close(probe);
    }
    sqlite3_vfs *locking = locking_name ? sqlite3_vfs_find(locking_name) : NULL;
    if (!locking) {
        close(fd);
        return tjs_export_refused(ctx, "the folder's volume locks a file by its path");
    }

    /* The VACUUM's ATTACH opens its target with the connection's VFS, so the
       connection takes the held folders' VFS for this statement: every name
       but the export's goes on to the VFS that was the default, as before.
       The connection is this call's alone while it runs (the busy guard
       above), so no other statement sees the VFS it is given. */
    tjs_export_folder.fd = fd;
    tjs_export_folder.folder = target;
    tjs_export_folder.folder_len = prefix_len;
    tjs_export_folder.target = target + prefix_len + 1;
    tjs_export_folder.target_len = name_len;
    tjs_export_folder.locking = locking;
    tjs_export_folder.active = true;
    sqlite3_vfs *previous = tjs_sqlite3_set_connection_vfs(handle, &tjs_pinned_vfs);
    char *errmsg = NULL;
    int r = tjs_sqlite3_vacuum_into_on_thread(h, handle, target, &errmsg);
    tjs_sqlite3_set_connection_vfs(handle, previous);
    tjs_export_folder.active = false;
    tjs_export_folder.fd = -1;
    tjs_export_folder.folder = NULL;
    tjs_export_folder.target = NULL;
    tjs_export_folder.locking = NULL;

    if (r != SQLITE_OK) {
        close(fd);
        JSValue ret = tjs_throw_sqlite3_error_with_message(ctx, r, errmsg);
        free(errmsg);
        return ret;
    }
    struct stat made;
    int made_r = fstatat(fd, name, &made, AT_SYMLINK_NOFOLLOW);
    int made_errno = errno;
    close(fd);
    if (made_r != 0) {
        return tjs_throw_errno(ctx, -made_errno);
    }
    if (!S_ISREG(made.st_mode)) {
        return JS_ThrowPlainError(ctx, "The export is not a regular file");
    }
    return JS_NewInt64(ctx, (int64_t) made.st_size);
}
#endif

/* vacuum_into_folder(db, folder, dev, ino, name): VACUUM main INTO a new file
   name made directly inside folder, reached through one descriptor on it: the
   folder is opened with no link followed anywhere on its path and must be the
   one dev and ino name (as main_file_identity spells a file's identity). The
   file, made exclusively (O_CREAT|O_EXCL|O_NOFOLLOW), and the journals SQLite
   keeps for it are made, looked up and removed through that descriptor, so a
   rename or a link along the folder's path meanwhile sends nothing elsewhere.
   Returns the size of the file written. A refusal before anything was created
   in the folder throws an Error whose code is "ERR_EXPORT_FOLDER_REFUSED".
   Unix only (the refusal elsewhere). */
static JSValue tjs_sqlite3_vacuum_into_folder(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
#ifdef _WIN32
    return tjs_export_refused(ctx, "Exporting into a held folder is not available on this system");
#else
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);
    if (!h) {
        return JS_EXCEPTION;
    }
    int64_t dev;
    uint64_t ino;
    if (JS_ToBigInt64(ctx, &dev, argv[2]) || JS_ToBigUint64(ctx, &ino, argv[3])) {
        return JS_EXCEPTION;
    }
    size_t folder_len;
    const char *folder = JS_ToCStringLen(ctx, &folder_len, argv[1]);
    if (!folder) {
        return JS_EXCEPTION;
    }
    size_t name_len;
    const char *name = JS_ToCStringLen(ctx, &name_len, argv[4]);
    if (!name) {
        JS_FreeCString(ctx, folder);
        return JS_EXCEPTION;
    }
    JSValue ret = tjs_export_into_folder(ctx, h, folder, folder_len, dev, ino, name, name_len);
    JS_FreeCString(ctx, folder);
    JS_FreeCString(ctx, name);
    return ret;
#endif
}

/* pin_folder(path, fd): every database this process opens at a name directly
   inside the folder path names reaches it, and its journals, through a
   duplicate of fd (a descriptor on that folder), wherever the folder is moved
   to and whatever is put at its path after this call. Once per process: the
   same folder again is accepted, another refused. Returns whether the folder
   is pinned: false, with nothing changed, on a volume whose locking names the
   database by its path (tjs_pinned_locking_name). Unix only. */
static JSValue tjs_sqlite3_pin_folder(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
#ifdef _WIN32
    return JS_ThrowPlainError(ctx, "Pinning a folder is not available on this system");
#else
    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) {
        return JS_EXCEPTION;
    }
    int fd;
    if (JS_ToInt32(ctx, &fd, argv[1])) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }
    bool pinned = false;
    const char *refused = fd < 0 ? "the folder's descriptor is not one" : tjs_sqlite3_pin(path, fd, &pinned);
    JS_FreeCString(ctx, path);
    if (refused) {
        return JS_ThrowPlainError(ctx, "%s", refused);
    }
    return JS_NewBool(ctx, pinned);
#endif
}

/* pin_folder_by_identity(path, identity_name): every database this process
   opens at a name directly inside the folder path names, and its journals, is
   reached through identity_name, the name the system gives that folder by its
   identity, wherever the folder is moved to and whatever is put at its path
   after this call; the names stay as given. Once per process: the same pair
   again is accepted, another refused. macOS only. */
static JSValue tjs_sqlite3_pin_folder_by_identity(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
#ifdef _WIN32
    return JS_ThrowPlainError(ctx, "Holding a folder by its identity name is not available on this system");
#else
    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) {
        return JS_EXCEPTION;
    }
    const char *identity_name = JS_ToCString(ctx, argv[1]);
    if (!identity_name) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }
    bool pinned = false;
    const char *refused = tjs_sqlite3_pin_identity(path, identity_name, &pinned);
    JS_FreeCString(ctx, path);
    JS_FreeCString(ctx, identity_name);
    if (refused) {
        return JS_ThrowPlainError(ctx, "%s", refused);
    }
    return JS_NewBool(ctx, pinned);
#endif
}

/* map_folder_flush(folder, flushed_as): SQLite's flush of folder, for a journal
   named inside it, opens flushed_as by name instead (the folder flush map,
   above). The same pair again is counted; folder mapped to another name, or a
   full map, is refused. Unix only. */
static JSValue tjs_sqlite3_map_folder_flush(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
#ifdef _WIN32
    return JS_ThrowPlainError(ctx, "Mapping a folder's flush is not available on this system");
#else
    const char *folder = JS_ToCString(ctx, argv[0]);
    if (!folder) {
        return JS_EXCEPTION;
    }
    const char *flushed_as = JS_ToCString(ctx, argv[1]);
    if (!flushed_as) {
        JS_FreeCString(ctx, folder);
        return JS_EXCEPTION;
    }
    const char *refused = tjs_flush_map_add(folder, flushed_as);
    JS_FreeCString(ctx, folder);
    JS_FreeCString(ctx, flushed_as);
    if (refused) {
        return JS_ThrowPlainError(ctx, "%s", refused);
    }
    return JS_UNDEFINED;
#endif
}

/* unmap_folder_flush(folder): undoes one map_folder_flush of folder; with its
   last one, folder's flush is SQLite's own again. Returns whether it was
   mapped. Unix only. */
static JSValue tjs_sqlite3_unmap_folder_flush(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
#ifdef _WIN32
    return JS_ThrowPlainError(ctx, "Mapping a folder's flush is not available on this system");
#else
    const char *folder = JS_ToCString(ctx, argv[0]);
    if (!folder) {
        return JS_EXCEPTION;
    }
    bool removed = false;
    bool done = tjs_flush_map_remove(folder, &removed);
    JS_FreeCString(ctx, folder);
    if (!done) {
        return JS_ThrowOutOfMemory(ctx);
    }
    return JS_NewBool(ctx, removed);
#endif
}

#ifndef _WIN32
#include <errno.h>

/* deps/sqlite3/tjs-sqlite3.c, compiled with the amalgamation. */
int tjs_sqlite3_main_file_descriptor(sqlite3 *db);
#endif

/* main_file_identity(db): which file the connection's main database is open
   on, read from SQLite's own descriptor (handle on Windows) rather than from
   its name: { dev, inoHigh, inoLow }, the device or volume serial as a signed
   64-bit BigInt and the file number in two unsigned 64-bit halves. Unix: the
   descriptor's fstat (st_dev, st_ino). Windows: FileIdInfo's 64-bit volume
   serial and 128-bit file id, or, on a volume without file ids (FAT32, exFAT,
   which answer ERROR_INVALID_PARAMETER), the 32-bit volume serial and the
   64-bit file index. Throws for a database with no file (":memory:", a
   temporary one) and for a file that is not a regular file. */
static JSValue tjs_sqlite3_main_file_identity(JSContext *ctx, JSValue this_val, int argc, JSValue *argv) {
    TJSSqlite3Handle *h = tjs_sqlite3_get(ctx, argv[0]);
    if (!h) {
        return JS_EXCEPTION;
    }
    int64_t dev;
    uint64_t ino_high = 0;
    uint64_t ino_low;
#ifdef _WIN32
    HANDLE fh = NULL;
    /* Answered by the Windows VFS only; any other main file is no file here. */
    if (sqlite3_file_control(h->handle, "main", SQLITE_FCNTL_WIN32_GET_HANDLE, &fh) != SQLITE_OK || fh == NULL ||
        fh == INVALID_HANDLE_VALUE) {
        return JS_ThrowPlainError(ctx, "The main database is not open on a file");
    }
    FILE_ID_INFO id_info;
    if (GetFileInformationByHandleEx(fh, FileIdInfo, &id_info, sizeof(id_info))) {
        dev = (int64_t) id_info.VolumeSerialNumber;
        /* The 128-bit id read as its 16 bytes little-endian, as the app's shell reads it. */
        memcpy(&ino_low, id_info.FileId.Identifier, 8);
        memcpy(&ino_high, id_info.FileId.Identifier + 8, 8);
    } else {
        DWORD err = GetLastError();
        if (err != ERROR_INVALID_PARAMETER) {
            return JS_ThrowPlainError(ctx,
                                      "The main database's file id could not be read (error %lu)",
                                      (unsigned long) err);
        }
        BY_HANDLE_FILE_INFORMATION info;
        if (!GetFileInformationByHandle(fh, &info)) {
            return JS_ThrowPlainError(ctx,
                                      "The main database's file index could not be read (error %lu)",
                                      (unsigned long) GetLastError());
        }
        dev = (int64_t) info.dwVolumeSerialNumber;
        ino_low = ((uint64_t) info.nFileIndexHigh << 32) | info.nFileIndexLow;
    }
    if (ino_high == 0 && ino_low == 0) {
        return JS_ThrowPlainError(ctx, "The main database's volume gives it no file identity");
    }
#else
    int fd = tjs_sqlite3_main_file_descriptor(h->handle);
    if (fd < 0) {
        return JS_ThrowPlainError(ctx, "The main database is not open on a file");
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return tjs_throw_errno(ctx, -errno);
    }
    if (!S_ISREG(st.st_mode)) {
        return JS_ThrowPlainError(ctx, "The main database is not open on a regular file");
    }
    /* Signed, as the app's shell spells it: a macOS dev_t is a signed 32-bit value. */
    dev = (int64_t) st.st_dev;
    ino_low = (uint64_t) st.st_ino;
#endif
    JSValue obj = JS_NewObject(ctx);
    if (JS_IsException(obj)) {
        return obj;
    }
    if (JS_DefinePropertyValueStr(ctx, obj, "dev", JS_NewBigInt64(ctx, dev), JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueStr(ctx, obj, "inoHigh", JS_NewBigUint64(ctx, ino_high), JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueStr(ctx, obj, "inoLow", JS_NewBigUint64(ctx, ino_low), JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    return obj;
}

static const JSCFunctionListEntry tjs_sqlite3_funcs[] = {
    TJS_CFUNC_DEF("open", 2, tjs_sqlite3_open),
    TJS_CFUNC_DEF("load_extension", 3, tjs_sqlite3_load_extension),
    TJS_CFUNC_DEF("vacuum_into", 2, tjs_sqlite3_vacuum_into),
    TJS_CFUNC_DEF("vacuum_into_folder", 5, tjs_sqlite3_vacuum_into_folder),
    TJS_CFUNC_DEF("close", 1, tjs_sqlite3_close),
    TJS_CFUNC_DEF("interrupt", 1, tjs_sqlite3_interrupt),
    TJS_CFUNC_DEF("cancel_async", 1, tjs_sqlite3_cancel_async),
    TJS_CFUNC_DEF("set_query_deadline", 2, tjs_sqlite3_set_query_deadline),
    TJS_CFUNC_DEF("clear_query_deadline", 1, tjs_sqlite3_clear_query_deadline),
    TJS_CFUNC_DEF("async_run", 3, tjs_sqlite3_async_run),
    TJS_CFUNC_DEF("async_all", 3, tjs_sqlite3_async_all),
    TJS_CFUNC_DEF("async_vacuum_into", 2, tjs_sqlite3_async_vacuum_into),
    TJS_CFUNC_DEF("exec", 2, tjs_sqlite3_exec),
    TJS_CFUNC_DEF("prepare", 2, tjs_sqlite3_prepare),
    TJS_CFUNC_DEF("in_transaction", 1, tjs_sqlite3_in_transaction),
    TJS_CFUNC_DEF("stmt_finalize", 1, tjs_sqlite3_stmt_finalize),
    TJS_CFUNC_DEF("stmt_expand", 1, tjs_sqlite3_stmt_expand),
    TJS_CFUNC_DEF("stmt_all", 2, tjs_sqlite3_stmt_all),
    TJS_CFUNC_DEF("stmt_run", 2, tjs_sqlite3_stmt_run),
    TJS_CFUNC_DEF("pin_folder", 2, tjs_sqlite3_pin_folder),
    TJS_CFUNC_DEF("pin_folder_by_identity", 2, tjs_sqlite3_pin_folder_by_identity),
    TJS_CFUNC_DEF("map_folder_flush", 2, tjs_sqlite3_map_folder_flush),
    TJS_CFUNC_DEF("unmap_folder_flush", 1, tjs_sqlite3_unmap_folder_flush),
    TJS_CFUNC_DEF("main_file_identity", 1, tjs_sqlite3_main_file_identity),
    TJS_CONST(SQLITE_OPEN_CREATE),
    TJS_CONST(SQLITE_OPEN_READONLY),
    TJS_CONST(SQLITE_OPEN_READWRITE),
};

void tjs__mod_sqlite3_init(JSContext *ctx, JSValue ns) {
    /* Handle object */
    CHECK_EQ(tjs__class_register(ctx, TJS_CLASS_SQLITE3, &tjs_sqlite3_class), 0);
    JS_SetClassProto(ctx, tjs__class_id(ctx, TJS_CLASS_SQLITE3), JS_NULL);

    /* Statement object */
    CHECK_EQ(tjs__class_register(ctx, TJS_CLASS_SQLITE3_STMT, &tjs_sqlite3_stmt_class), 0);
    JS_SetClassProto(ctx, tjs__class_id(ctx, TJS_CLASS_SQLITE3_STMT), JS_NULL);

    JSValue obj = JS_NewObjectProto(ctx, JS_NULL);
    JS_SetPropertyFunctionList(ctx, obj, tjs_sqlite3_funcs, countof(tjs_sqlite3_funcs));

    JS_DefinePropertyValueStr(ctx, ns, "sqlite3", obj, JS_PROP_C_W_E);
}
