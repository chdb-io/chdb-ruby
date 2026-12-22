#include "connection.h"

#include <ruby/encoding.h>

#include "chdb_handle.h"
#include "constants.h"
#include "engine_call.h"
#include "exception.h"
#include "include/chdb.h"
#include "local_result.h"
#include "streaming_result.h"

// One call into chDB, made on a helper thread by engine_call. The connection is
// read there, behind its gate, so that a call cannot race close.
typedef struct
{
    Connection *conn;
    int argc;
    char **argv;
    const char *query;
    const char *format;
    chdb_streaming_result *stream;
    struct local_result_v2 *result;
    chdb_streaming_result *streaming_result;
    int closed;
} connection_call;

static void close_detached(void *c_conn)
{
    close_conn_ptr((struct chdb_conn **)c_conn);
}

void connection_free(void *ptr)
{
    Connection *conn = (Connection *)ptr;
    DEBUG_PRINT("Closing connection in connection_free: %p", (void*)conn->c_conn);

    if (conn->c_conn)
    {
        // Closing cancels a stream left open, which may wait for a scalar
        // function: that needs the GVL this free function holds.
        engine_call_detached(close_detached, conn->c_conn);
        conn->c_conn = NULL;
    }
    free(conn);
}

const rb_data_type_t ConnectionType =
{
    "Connection",
    {NULL, connection_free, NULL},
};

void init_connection()
{
    VALUE mChDB = rb_define_module("ChDB");
    VALUE cConnection = rb_define_class_under(mChDB, "Connection", rb_cObject);
    rb_define_alloc_func(cConnection, connection_alloc);
    rb_define_method(cConnection, "initialize", connection_initialize, 2);
    rb_define_method(cConnection, "query", connection_query, 2);
    rb_define_method(cConnection, "send_query", connection_streaming_query, 2);
    rb_define_method(cConnection, "fetch_streaming_result", connection_streaming_fecth_result, 1);
    rb_define_method(cConnection, "cancel_streaming_query", connection_streaming_cancel_query, 1);
    rb_define_method(cConnection, "close", connection_close, 0);
}

VALUE connection_alloc(VALUE klass)
{
    Connection *conn = ALLOC(Connection);
    DEBUG_PRINT("Allocating Connection: %p", (void*)conn);
    conn->c_conn = NULL;
    conn->gate.busy = 0;
    return rb_data_typed_object_wrap(klass, conn, &ConnectionType);
}

static void raise_if_closed(connection_call *call)
{
    if (call->closed)
    {
        rb_raise(cChDBError, "The connection is closed");
    }
}

static void run_connect(void *arg)
{
    connection_call *call = (connection_call *)arg;
    call->conn->c_conn = connect_chdb_ptr(call->argc, call->argv);
}

static void discard_connect(void *arg)
{
    connection_call *call = (connection_call *)arg;
    if (call->conn->c_conn)
    {
        engine_call_detached(close_detached, call->conn->c_conn);
        call->conn->c_conn = NULL;
    }
}

VALUE connection_initialize(VALUE self, VALUE argc, VALUE argv)
{
    Check_Type(argc, T_FIXNUM);
    Check_Type(argv, T_ARRAY);

    int c_argc = NUM2INT(argc);
    VALUE c_argv_buffer = 0;
    char **c_argv = ALLOCV_N(char *, c_argv_buffer, c_argc > 0 ? c_argc : 1);
    // Frozen copies, which the helper thread reads while other threads run.
    VALUE args = rb_ary_new_capa(c_argc);

    for (int i = 0; i < c_argc; i++)
    {
        VALUE arg = rb_ary_entry(argv, i);
        arg = rb_str_new_frozen(StringValue(arg));
#ifdef _WIN32
        // chDB expects paths in UTF-8.
        arg = rb_str_new_frozen(rb_str_export_to_enc(arg, rb_utf8_encoding()));
#endif
        rb_ary_push(args, arg);
        c_argv[i] = StringValueCStr(arg);
    }

    Connection *conn;
    TypedData_Get_Struct(self, Connection, &ConnectionType, conn);

    connection_call call = {0};
    call.conn = conn;
    call.argc = c_argc;
    call.argv = c_argv;
    engine_call(&conn->gate, run_connect, discard_connect, &call);

    ALLOCV_END(c_argv_buffer);
    RB_GC_GUARD(args);

    if (!conn->c_conn)
    {
        rb_raise(cChDBError, "Failed to connect to chDB");
    }

    return self;
}

static void run_query(void *arg)
{
    connection_call *call = (connection_call *)arg;
    if (!call->conn->c_conn)
    {
        call->closed = 1;
        return;
    }
    call->result = query_conn_ptr(*call->conn->c_conn, call->query, call->format);
}

static void discard_result(void *arg)
{
    connection_call *call = (connection_call *)arg;
    if (call->result)
    {
        free_result_v2_ptr(call->result);
    }
}

VALUE connection_query(VALUE self, VALUE query, VALUE format)
{
    Connection *conn;
    TypedData_Get_Struct(self, Connection, &ConnectionType, conn);

    Check_Type(query, T_STRING);
    Check_Type(format, T_STRING);
    query = rb_str_new_frozen(query);
    format = rb_str_new_frozen(format);

    connection_call call = {0};
    call.conn = conn;
    call.query = StringValueCStr(query);
    call.format = StringValueCStr(format);
    engine_call(&conn->gate, run_query, discard_result, &call);
    RB_GC_GUARD(query);
    RB_GC_GUARD(format);
    raise_if_closed(&call);

    struct local_result_v2 *c_result = call.result;

    if (!c_result)
    {
        rb_raise(cChDBError, "Query failed with nil result");
    }

    if (c_result->error_message)
    {
        VALUE error_message = rb_str_new_cstr(c_result->error_message);
        free_result_v2_ptr(c_result);
        rb_raise(cChDBError, "CHDB error: %s", StringValueCStr(error_message));
    }

    VALUE result_obj = rb_class_new_instance(0, NULL, cLocalResult);
    LocalResult *result;
    TypedData_Get_Struct(result_obj, LocalResult, &LocalResultType, result);
    result->c_result = c_result;

    return result_obj;
}

static void run_streaming_query(void *arg)
{
    connection_call *call = (connection_call *)arg;
    if (!call->conn->c_conn)
    {
        call->closed = 1;
        return;
    }
    call->streaming_result = query_conn_streaming_ptr(*call->conn->c_conn, call->query, call->format);
}

static void discard_streaming_result(void *arg)
{
    connection_call *call = (connection_call *)arg;
    if (call->streaming_result)
    {
        chdb_destroy_result_ptr(call->streaming_result);
    }
}

VALUE connection_streaming_query(VALUE self, VALUE query, VALUE format)
{
    Connection *conn;
    TypedData_Get_Struct(self, Connection, &ConnectionType, conn);

    Check_Type(query, T_STRING);
    Check_Type(format, T_STRING);
    query = rb_str_new_frozen(query);
    format = rb_str_new_frozen(format);

    connection_call call = {0};
    call.conn = conn;
    call.query = StringValueCStr(query);
    call.format = StringValueCStr(format);
    engine_call(&conn->gate, run_streaming_query, discard_streaming_result, &call);
    RB_GC_GUARD(query);
    RB_GC_GUARD(format);
    raise_if_closed(&call);

    chdb_streaming_result *c_result = call.streaming_result;

    if (!c_result)
    {
        rb_raise(cChDBError, "Query failed with nil streaming result");
    }

    const char *error = chdb_streaming_result_error_ptr(c_result);
    if (error)
    {
        VALUE error_message = rb_str_new_cstr(error);
        chdb_destroy_result_ptr(c_result);
        rb_raise(cChDBError, "CHDB error: %s", StringValueCStr(error_message));
    }

    VALUE result_obj = rb_class_new_instance(0, NULL, cStreamingResult);
    StreamingResult *result;
    TypedData_Get_Struct(result_obj, StreamingResult, &StreamingResultType, result);
    result->c_result = c_result;

    return result_obj;
}

static void run_fetch(void *arg)
{
    connection_call *call = (connection_call *)arg;
    if (!call->conn->c_conn)
    {
        call->closed = 1;
        return;
    }
    call->result = chdb_streaming_fetch_result_ptr(*call->conn->c_conn, call->stream);
}

VALUE connection_streaming_fecth_result(VALUE self, VALUE streaming_result)
{
    Connection *conn;
    TypedData_Get_Struct(self, Connection, &ConnectionType, conn);

    StreamingResult *result;
    TypedData_Get_Struct(streaming_result, StreamingResult, &StreamingResultType, result);

    connection_call call = {0};
    call.conn = conn;
    call.stream = result->c_result;
    engine_call(&conn->gate, run_fetch, discard_result, &call);
    RB_GC_GUARD(streaming_result);
    raise_if_closed(&call);

    struct local_result_v2 *c_result = call.result;

    if (!c_result)
    {
        rb_raise(cChDBError, "Failed to fetch streaming result");
    }

    if (c_result->error_message)
    {
        VALUE error_message = rb_str_new_cstr(c_result->error_message);
        free_result_v2_ptr(c_result);
        rb_raise(cChDBError, "CHDB error: %s", StringValueCStr(error_message));
    }

    VALUE result_obj = rb_class_new_instance(0, NULL, cLocalResult);
    LocalResult *local_result;
    TypedData_Get_Struct(result_obj, LocalResult, &LocalResultType, local_result);
    local_result->c_result = c_result;

    return result_obj;
}

static void run_cancel(void *arg)
{
    connection_call *call = (connection_call *)arg;
    if (!call->conn->c_conn)
    {
        call->closed = 1;
        return;
    }
    chdb_streaming_cancel_query_ptr(*call->conn->c_conn, call->stream);
}

VALUE connection_streaming_cancel_query(VALUE self, VALUE streaming_result)
{
    Connection *conn;
    TypedData_Get_Struct(self, Connection, &ConnectionType, conn);

    StreamingResult *result;
    TypedData_Get_Struct(streaming_result, StreamingResult, &StreamingResultType, result);

    connection_call call = {0};
    call.conn = conn;
    call.stream = result->c_result;
    engine_call(&conn->gate, run_cancel, NULL, &call);
    RB_GC_GUARD(streaming_result);
    raise_if_closed(&call);
    return Qnil;
}

static void run_close(void *arg)
{
    connection_call *call = (connection_call *)arg;
    if (call->conn->c_conn)
    {
        close_conn_ptr(call->conn->c_conn);
        call->conn->c_conn = NULL;
    }
}

VALUE connection_close(VALUE self)
{
    Connection *conn;
    TypedData_Get_Struct(self, Connection, &ConnectionType, conn);
    DEBUG_PRINT("Closing connection in connection_close: %p", (void*)conn->c_conn);

    connection_call call = {0};
    call.conn = conn;
    engine_call(&conn->gate, run_close, NULL, &call);
    return Qnil;
}
