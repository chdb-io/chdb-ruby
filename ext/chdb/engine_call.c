#include "engine_call.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <ruby/thread.h>

#include "exception.h"
#include "scalar_function.h"

// chDB parses and analyzes a query on the thread that calls it, and ClickHouse
// refuses to use more than half of that thread's stack: the 1 MiB machine stack
// of a Ruby thread is too small for that, a helper thread gets this much.
#define ENGINE_CALL_STACK_SIZE (16 * 1024 * 1024)

// How it works:
//
// engine_call runs the chDB call on a helper thread, which waits for the next
// call once done. The Ruby thread that made it releases the GVL and waits until
// the helper returns, and meanwhile takes
// the batches that chDB's threads queue through engine_run_in_ruby: for each it
// takes the GVL back, evaluates the batch and releases the GVL again.
//
// It cannot deadlock: a chDB thread only waits for a batch of a query, the
// query only runs inside a chDB call, and the Ruby thread that made that call
// waits without the GVL, holds no lock while it does, and needs nothing but
// the GVL to evaluate the batch. No other code of this extension waits on
// chDB with the GVL held: free functions use engine_call_detached. Any Ruby
// thread that waits evaluates any queued batch, so a batch chDB produces
// between two fetches of a stream is evaluated by the next call. A function
// that calls chDB itself gets an exception instead of a call that would wait
// on the very query it is part of. Once the VM finalizes its objects at exit,
// the threads that could evaluate batches are gone, and a batch nobody waits
// for fails at once.

static const char exiting_message[] =
    "Ruby is exiting: no Ruby thread is left to evaluate this scalar function";

// A batch a chDB thread waits on; lives on that thread's stack.
typedef struct engine_request
{
    VALUE (*run)(VALUE);
    VALUE arg;
    char *error;
    size_t error_size;
    int failed;
    int done;
    pthread_cond_t done_cond;
    struct engine_request *next;
} engine_request;

// A Ruby thread in engine_call; lives on that thread's stack.
typedef struct engine_waiter
{
    VALUE thread;
    engine_gate *gate;
    engine_call_func fn;
    void *arg;
    int started;
    int done;
    int thread_error;
    // The first exit other than a StandardError that a scalar function took on
    // this thread (an Interrupt, a Timeout, SystemExit, a kill, a throw). It
    // resumes once the call has returned, and until then this thread runs no
    // Ruby code: the batches it takes fail, which ends the query soon.
    int pending_state;
    VALUE pending_exception;
    int unwinding;
    struct engine_waiter *next;
} engine_waiter;

// A helper thread. It is kept for later calls, since ClickHouse sets up its
// state for a thread on the thread's first call, which costs more than a
// short query.
typedef struct engine_helper
{
    pthread_cond_t cond;
    engine_waiter *call;
    struct engine_helper *next;
} engine_helper;

typedef struct
{
    engine_call_func fn;
    void *arg;
} detached_call;

typedef struct
{
    engine_waiter *waiter;
    engine_request *request;
} evaluation;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
// Signalled when a request is queued and when a call returns.
static pthread_cond_t work_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t gate_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t detached_cond = PTHREAD_COND_INITIALIZER;
static engine_request *queue_head = NULL;
static engine_request *queue_tail = NULL;
static engine_helper *idle_helpers = NULL;
// Ruby threads waiting for a call, which evaluate the queued requests.
static int waiting = 0;
static int detached_calls = 0;
// Set when the VM finalizes its objects at exit: no Ruby thread but the main
// one is left, and it is running finalizers.
static int exiting = 0;

// The Ruby threads in engine_call, to refuse a call from inside a scalar
// function; guarded by the GVL.
static engine_waiter *waiters = NULL;
static VALUE exit_sentinel = Qnil;

static void set_error(char *error, size_t error_size, const char *message, size_t length)
{
    if (!error || error_size == 0)
    {
        return;
    }
    if (length >= error_size)
    {
        // Cut before a UTF-8 sequence rather than inside it.
        length = error_size - 1;
        while (length > 0 && ((unsigned char)message[length] & 0xC0) == 0x80)
        {
            length--;
        }
    }
    for (size_t i = 0; i < length; i++)
    {
        error[i] = message[i] ? message[i] : ' ';
    }
    error[length] = '\0';
}

// With the lock held.
static void fail_queued_requests(const char *message)
{
    while (queue_head)
    {
        engine_request *request = queue_head;
        queue_head = request->next;
        set_error(request->error, request->error_size, message, strlen(message));
        request->failed = 1;
        request->done = 1;
        pthread_cond_signal(&request->done_cond);
    }
    queue_tail = NULL;
}

int engine_run_in_ruby(VALUE (*run)(VALUE), VALUE arg, char *error, size_t error_size)
{
    static const char ruby_thread_message[] =
        "chdb-ruby evaluates scalar functions for its own chDB calls only, which never run on a Ruby thread";
    engine_request request;

    // Called on a Ruby thread, chDB was called from outside this extension,
    // and that thread may hold the GVL the waiting thread would need.
    if (ruby_native_thread_p())
    {
        set_error(error, error_size, ruby_thread_message, sizeof(ruby_thread_message) - 1);
        return 1;
    }

    memset(&request, 0, sizeof(request));
    request.run = run;
    request.arg = arg;
    request.error = error;
    request.error_size = error_size;
    pthread_cond_init(&request.done_cond, NULL);

    pthread_mutex_lock(&lock);
    if (exiting && waiting == 0)
    {
        set_error(error, error_size, exiting_message, sizeof(exiting_message) - 1);
        request.failed = 1;
    }
    else
    {
        if (queue_tail)
        {
            queue_tail->next = &request;
        }
        else
        {
            queue_head = &request;
        }
        queue_tail = &request;
        pthread_cond_broadcast(&work_cond);
        while (!request.done)
        {
            pthread_cond_wait(&request.done_cond, &lock);
        }
    }
    pthread_mutex_unlock(&lock);

    pthread_cond_destroy(&request.done_cond);
    return request.failed;
}

static VALUE describe_exception(VALUE exception)
{
    VALUE text = rb_str_dup(rb_class_name(rb_obj_class(exception)));
    VALUE message = rb_obj_as_string(rb_funcall(exception, rb_intern("message"), 0));

    // Bytes, whatever the encodings: chDB reports them as they are.
    rb_str_buf_cat(text, ": ", 2);
    rb_str_buf_cat(text, RSTRING_PTR(message), RSTRING_LEN(message));
    return text;
}

static void report_exception(engine_request *request, VALUE exception)
{
    static const char unreadable[] = "the scalar function raised an exception whose message cannot be read";
    int state = 0;
    VALUE text = rb_protect(describe_exception, exception, &state);

    if (state)
    {
        rb_set_errinfo(Qnil);
        set_error(request->error, request->error_size, unreadable, sizeof(unreadable) - 1);
        return;
    }
    set_error(request->error, request->error_size, RSTRING_PTR(text), (size_t)RSTRING_LEN(text));
    RB_GC_GUARD(text);
}

// With the GVL. Nothing may escape to the chDB thread that waits.
static void *evaluate(void *data)
{
    static const char interrupted[] =
        "the scalar function was interrupted: its thread was killed, or it left through throw, break or return";
    evaluation *e = (evaluation *)data;
    int state = 0;
    VALUE error;
    int is_exception;

    rb_protect(e->request->run, e->request->arg, &state);
    if (!state)
    {
        return NULL;
    }

    e->request->failed = 1;
    error = rb_errinfo();
    is_exception = RB_TYPE_P(error, T_OBJECT) && rb_obj_is_kind_of(error, rb_eException);
    if (is_exception)
    {
        rb_set_errinfo(Qnil);
        report_exception(e->request, error);
        if (rb_obj_is_kind_of(error, rb_eStandardError))
        {
            return NULL;
        }
    }
    else
    {
        // A kill, or a throw, break or return to a frame of this thread, whose
        // state stays in place for rb_jump_tag.
        set_error(e->request->error, e->request->error_size, interrupted, sizeof(interrupted) - 1);
    }
    e->waiter->pending_state = state;
    e->waiter->pending_exception = is_exception ? error : Qnil;
    e->waiter->unwinding = 1;
    return NULL;
}

static void run_request(engine_waiter *waiter, engine_request *request)
{
    static const char unwinding_message[] =
        "the Ruby thread evaluating this scalar function was interrupted, killed, or left through throw";
    evaluation e;

    if (waiter->unwinding)
    {
        set_error(request->error, request->error_size, unwinding_message, sizeof(unwinding_message) - 1);
        request->failed = 1;
        return;
    }
    e.waiter = waiter;
    e.request = request;
    rb_thread_call_with_gvl(evaluate, &e);
}

static int start_thread(pthread_t *thread, int detached, void *(*start)(void *), void *arg)
{
    pthread_attr_t attributes;
    int error = pthread_attr_init(&attributes);

    if (error)
    {
        return error;
    }
    pthread_attr_setstacksize(&attributes, ENGINE_CALL_STACK_SIZE);
    if (detached)
    {
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    }
    error = pthread_create(thread, &attributes, start, arg);
    pthread_attr_destroy(&attributes);
    return error;
}

static void *run_helper(void *data)
{
    engine_helper *helper = (engine_helper *)data;

    pthread_mutex_lock(&lock);
    for (;;)
    {
        engine_waiter *waiter;

        while (!helper->call)
        {
            pthread_cond_wait(&helper->cond, &lock);
        }
        waiter = helper->call;
        pthread_mutex_unlock(&lock);

        waiter->fn(waiter->arg);

        pthread_mutex_lock(&lock);
        waiter->done = 1;
        pthread_cond_broadcast(&work_cond);
        helper->call = NULL;
        helper->next = idle_helpers;
        idle_helpers = helper;
    }
    return NULL;
}

// Has an idle helper, or a new one, make the call; with the lock held.
// Returns 0, or the error number of a helper that could not be started.
static int hand_to_helper(engine_waiter *waiter)
{
    engine_helper *helper = idle_helpers;
    pthread_t thread;
    int error;

    if (helper)
    {
        idle_helpers = helper->next;
    }
    else
    {
        helper = (engine_helper *)calloc(1, sizeof(engine_helper));
        if (!helper)
        {
            return ENOMEM;
        }
        pthread_cond_init(&helper->cond, NULL);
        error = start_thread(&thread, 1, run_helper, helper);
        if (error)
        {
            pthread_cond_destroy(&helper->cond);
            free(helper);
            return error;
        }
    }
    helper->call = waiter;
    pthread_cond_signal(&helper->cond);
    return 0;
}

// Without the GVL, on the Ruby thread.
static void *wait_for_call(void *data)
{
    engine_waiter *waiter = (engine_waiter *)data;

    waiter->started = 1;

    // Waiting for the gate is not waiting for a query: the holder evaluates
    // the batches of its own call.
    pthread_mutex_lock(&lock);
    if (waiter->gate)
    {
        while (waiter->gate->busy)
        {
            pthread_cond_wait(&gate_cond, &lock);
        }
        waiter->gate->busy = 1;
    }
    waiting++;
    waiter->thread_error = hand_to_helper(waiter);
    if (waiter->thread_error)
    {
        waiter->done = 1;
    }
    while (!waiter->done)
    {
        engine_request *request = queue_head;
        if (!request)
        {
            pthread_cond_wait(&work_cond, &lock);
            continue;
        }
        queue_head = request->next;
        if (!queue_head)
        {
            queue_tail = NULL;
        }
        pthread_mutex_unlock(&lock);

        run_request(waiter, request);

        pthread_mutex_lock(&lock);
        request->done = 1;
        pthread_cond_signal(&request->done_cond);
    }
    waiting--;
    if (waiter->gate)
    {
        waiter->gate->busy = 0;
        pthread_cond_broadcast(&gate_cond);
    }
    if (exiting && waiting == 0)
    {
        fail_queued_requests(exiting_message);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

void engine_call(engine_gate *gate, engine_call_func fn, engine_call_func discard, void *arg)
{
    VALUE thread = rb_thread_current();
    engine_waiter waiter;
    engine_waiter **link;

    // This thread waits in engine_call already only while it evaluates a
    // scalar function, whose query would never finish if it waited here.
    for (engine_waiter *other = waiters; other; other = other->next)
    {
        if (other->thread == thread)
        {
            rb_raise(cChDBError, "chDB cannot be called from inside a scalar function");
        }
    }

    memset(&waiter, 0, sizeof(waiter));
    waiter.thread = thread;
    waiter.gate = gate;
    waiter.fn = fn;
    waiter.arg = arg;
    waiter.pending_exception = Qnil;

    // The wait cannot be interrupted, since the helper uses what the caller
    // passed it: an interrupt pending at the start is raised before the call,
    // and one arriving later after it, by Ruby or in a scalar function.
    while (!waiter.started)
    {
        rb_thread_check_ints();
        waiter.next = waiters;
        waiters = &waiter;
        rb_nogvl(wait_for_call, &waiter, NULL, NULL, RB_NOGVL_INTR_FAIL);
        for (link = &waiters; *link != &waiter; link = &(*link)->next)
        {
        }
        *link = waiter.next;
    }

    scalar_function_release_dropped();

    if (waiter.thread_error)
    {
        if (discard)
        {
            discard(arg);
        }
        rb_raise(cChDBError, "cannot start a thread for the chDB call: %s", strerror(waiter.thread_error));
    }
    if (waiter.pending_state)
    {
        if (discard)
        {
            discard(arg);
        }
        if (!NIL_P(waiter.pending_exception))
        {
            rb_exc_raise(waiter.pending_exception);
        }
        rb_jump_tag(waiter.pending_state);
    }
    RB_GC_GUARD(thread);
}

static void *run_detached(void *data)
{
    detached_call *call = (detached_call *)data;

    call->fn(call->arg);
    free(call);

    pthread_mutex_lock(&lock);
    detached_calls--;
    pthread_cond_broadcast(&detached_cond);
    pthread_mutex_unlock(&lock);
    return NULL;
}

void engine_call_detached(engine_call_func fn, void *arg)
{
    detached_call *call = (detached_call *)malloc(sizeof(detached_call));
    pthread_t thread;
    int now;

    pthread_mutex_lock(&lock);
    now = exiting || !call;
    if (!now)
    {
        detached_calls++;
    }
    pthread_mutex_unlock(&lock);

    if (!now)
    {
        call->fn = fn;
        call->arg = arg;
        if (start_thread(&thread, 1, run_detached, call) == 0)
        {
            return;
        }
        pthread_mutex_lock(&lock);
        detached_calls--;
        pthread_cond_broadcast(&detached_cond);
        pthread_mutex_unlock(&lock);
    }
    free(call);
    fn(arg);
}

static VALUE finish_at_exit(RB_BLOCK_CALL_FUNC_ARGLIST(object_id, data))
{
    pthread_mutex_lock(&lock);
    exiting = 1;
    if (waiting == 0)
    {
        fail_queued_requests(exiting_message);
    }
    while (detached_calls > 0)
    {
        pthread_cond_wait(&detached_cond, &lock);
    }
    pthread_mutex_unlock(&lock);
    return Qnil;
}

void init_engine_call()
{
    // The VM runs the finalizer of this object, which nothing releases, only
    // when it finalizes every object at exit: after the other threads are gone,
    // and before the free functions of the extension's objects, which close
    // connections then.
    exit_sentinel = rb_obj_alloc(rb_cObject);
    rb_global_variable(&exit_sentinel);
    rb_define_finalizer(exit_sentinel, rb_proc_new(finish_at_exit, Qnil));
}
