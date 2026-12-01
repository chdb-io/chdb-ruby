#ifndef CHDB_ENGINE_CALL_H
#define CHDB_ENGINE_CALL_H

#include <ruby.h>

// chDB evaluates scalar functions on its own threads, which cannot run Ruby.
// So every call into chDB runs on a helper native thread, and the Ruby thread
// that made it waits with the GVL released, evaluating the batches of scalar
// functions that chDB hands over in the meantime. See engine_call.c.

// Serializes the calls on one connection, as the GVL did before calls released
// it. Guarded by the lock in engine_call.c.
typedef struct
{
    int busy;
} engine_gate;

typedef void (*engine_call_func)(void *arg);

void init_engine_call();

// Runs fn(arg) on a helper thread with the GVL released and returns once it
// has, evaluating scalar functions meanwhile. A non-NULL gate makes the call
// wait for the other calls through it. Raises ChDB::Exception inside a scalar
// function, which must not call chDB, and when no thread can be started; when
// a scalar function this thread evaluated left with something other than a
// StandardError (Interrupt, a Timeout, SystemExit, a kill, throw), that exit
// resumes here. Before either, discard(arg), if given, releases what fn
// produced, if it ran.
void engine_call(engine_gate *gate, engine_call_func fn, engine_call_func discard, void *arg);

// For GC free functions, which run with the GVL held and so must not wait on
// the engine: runs fn(arg) on a detached thread, or inline once Ruby is
// exiting and no scalar function can be evaluated anymore.
void engine_call_detached(engine_call_func fn, void *arg);

// For chDB's threads: has a Ruby thread waiting in engine_call run run(arg)
// with the GVL, and waits for it. Returns non-zero, with a message in error,
// when run raises or no Ruby thread can ever run it.
int engine_run_in_ruby(VALUE (*run)(VALUE), VALUE arg, char *error, size_t error_size);

#endif
