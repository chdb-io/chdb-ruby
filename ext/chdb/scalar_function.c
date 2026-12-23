#include "scalar_function.h"

#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ruby.h>

#include "arrow_c_data.h"
#include "chdb_handle.h"
#include "connection.h"
#include "engine_call.h"
#include "exception.h"

// chdb_scalar_function_options and its callback, as chdb.h declares them since
// chDB v26.11.2-rc.3. Declared here so that the extension builds against older
// headers too; the functions themselves are looked up when libchdb loads.
typedef int (*scalar_function_callback)(void *user_data, void *argument_schema, void *arguments,
                                        void *result_schema, void *result, char *error, size_t error_size);

typedef struct
{
    size_t struct_size;
    const char *const *argument_types;
    size_t argument_count;
    const char *return_type;
    uint32_t flags;
    scalar_function_callback callback;
    void *user_data;
    void (*destroy)(void *user_data);
} scalar_function_options;

#define SCALAR_FUNCTION_VOLATILE (1u << 0)
#define SCALAR_FUNCTION_SPECIAL_NULL_HANDLING (1u << 1)
#define SCALAR_FUNCTION_BINARY_STRINGS (1u << 2)

// The Julian day of 1970-01-01, the day Arrow counts dates from.
#define UNIX_EPOCH_JULIAN_DAY 2440588

typedef enum
{
    RESULT_BOOL,
    RESULT_INT64,
    RESULT_UINT64,
    RESULT_DOUBLE,
    RESULT_BINARY,
    RESULT_DATE,
    RESULT_TIMESTAMP
} result_kind;

// The user_data chDB keeps. chDB may destroy it on any thread, so it is plain
// C memory, and its Ruby object is looked up by id.
typedef struct scalar_function
{
    long id;
    result_kind kind;
    int nullable;
    // The Arrow format of the result, and how many timestamp units make a second.
    const char *format;
    int64_t units_per_second;
    char *return_type;
    struct scalar_function *next_dropped;
} scalar_function;

// One call of the callback, for the Ruby thread that evaluates it.
typedef struct
{
    scalar_function *function;
    const struct ArrowSchema *argument_schema;
    const struct ArrowArray *arguments;
    struct ArrowSchema *result_schema;
    struct ArrowArray *result;
} batch;

// The memory of a result array. chDB frees it through release_result, on any thread.
typedef struct
{
    const void *pointers[3];
    void *validity;
    void *values;
    void *data;
} result_buffers;

typedef struct
{
    scalar_function *function;
    VALUE values;
    long rows;
    result_buffers *buffers;
    const char *format;
    int64_t n_buffers;
    int64_t null_count;
} result_writer;

typedef struct
{
    Connection *conn;
    const char *name;
    const scalar_function_options *options;
    scalar_function *function;
    chdb_result *result;
    int ran;
    int closed;
} registration_call;

typedef struct
{
    const char *name;
    chdb_result *result;
} drop_call;

#ifdef CHDB_RUBY_TEST_HOOKS
// A batch that ChDB::ScalarFunction.call_like_chdb evaluates.
typedef struct
{
    scalar_function *function;
    struct ArrowSchema *argument_schema;
    struct ArrowArray *arguments;
    struct ArrowSchema result_schema;
    struct ArrowArray result;
    char *error;
    size_t error_size;
    int failed;
    int destroyed;
} test_call;
#endif

static VALUE cScalarFunction;
// id => the frozen ChDB::ScalarFunction, from registration until chDB destroys it.
static VALUE functions = Qnil;
static long last_function_id = 0;
static VALUE cDate = Qnil;

// What chDB destroyed, to release with the GVL; destroy cannot take it.
static pthread_mutex_t dropped_lock = PTHREAD_MUTEX_INITIALIZER;
static scalar_function *dropped = NULL;

static ID id_bool, id_int, id_uint, id_float, id_string, id_date, id_time;
static ID id_evaluate, id_jd, id_name, id_parameter_types, id_return_type, id_result_layout;
static ID id_volatile_p, id_special_handling_p, id_binary_strings_p;

static int is_valid(const uint8_t *validity, int64_t index)
{
    return !validity || ((validity[index >> 3] >> (index & 7)) & 1);
}

static const void *argument_buffer(const struct ArrowArray *array, int64_t index, long position)
{
    if (array->n_buffers <= index || (!array->buffers[index] && array->length > 0))
    {
        rb_raise(cChDBError, "argument %ld lacks Arrow buffer %ld", position, (long)index);
    }
    return array->buffers[index];
}

#define READ_VALUES(type, convert)                                                    \
    do                                                                                \
    {                                                                                 \
        const type *values = (const type *)argument_buffer(array, 1, position);      \
        for (long i = 0; i < rows; i++)                                               \
        {                                                                             \
            int64_t at = base + i;                                                    \
            rb_ary_push(column, is_valid(validity, at) ? convert(values[at]) : Qnil); \
        }                                                                             \
    } while (0)

// Reads the numbers, whose Arrow formats are one character long. Returns 0
// for another format.
static int read_numbers(VALUE column, const struct ArrowArray *array, const uint8_t *validity, int64_t base,
                        long rows, long position, const char *format)
{
    if (!format[0] || format[1])
    {
        return 0;
    }
    switch (format[0])
    {
        case 'c':
            READ_VALUES(int8_t, INT2FIX);
            return 1;
        case 'C':
            READ_VALUES(uint8_t, INT2FIX);
            return 1;
        case 's':
            READ_VALUES(int16_t, INT2FIX);
            return 1;
        case 'S':
            READ_VALUES(uint16_t, INT2FIX);
            return 1;
        case 'i':
            READ_VALUES(int32_t, INT2NUM);
            return 1;
        case 'I':
            READ_VALUES(uint32_t, UINT2NUM);
            return 1;
        case 'l':
            READ_VALUES(int64_t, LL2NUM);
            return 1;
        case 'L':
            READ_VALUES(uint64_t, ULL2NUM);
            return 1;
        case 'f':
            READ_VALUES(float, DBL2NUM);
            return 1;
        case 'g':
            READ_VALUES(double, DBL2NUM);
            return 1;
        default:
            return 0;
    }
}

static void read_strings(VALUE column, const struct ArrowArray *array, const uint8_t *validity, int64_t base,
                         long rows, long position, int utf8, int large)
{
    const void *offsets = argument_buffer(array, 1, position);
    const char *data = array->n_buffers > 2 ? (const char *)array->buffers[2] : NULL;

    for (long i = 0; i < rows; i++)
    {
        int64_t at = base + i;
        int64_t start, end;

        if (!is_valid(validity, at))
        {
            rb_ary_push(column, Qnil);
            continue;
        }
        start = large ? ((const int64_t *)offsets)[at] : ((const int32_t *)offsets)[at];
        end = large ? ((const int64_t *)offsets)[at + 1] : ((const int32_t *)offsets)[at + 1];
        if (end < start || end - start > LONG_MAX || (end > start && !data))
        {
            rb_raise(cChDBError, "argument %ld has malformed Arrow string offsets", position);
        }
        rb_ary_push(column, utf8 ? rb_utf8_str_new(data + start, end - start) : rb_str_new(data + start, end - start));
    }
}

static void read_dates(VALUE column, const struct ArrowArray *array, const uint8_t *validity, int64_t base,
                       long rows, long position)
{
    const int32_t *days = (const int32_t *)argument_buffer(array, 1, position);

    for (long i = 0; i < rows; i++)
    {
        int64_t at = base + i;
        rb_ary_push(column, is_valid(validity, at)
                    ? rb_funcall(cDate, id_jd, 1, LL2NUM(UNIX_EPOCH_JULIAN_DAY + (int64_t)days[at]))
                    : Qnil);
    }
}

static void read_times(VALUE column, const struct ArrowArray *array, const uint8_t *validity, int64_t base,
                       long rows, long position, int64_t units_per_second)
{
    const int64_t *values = (const int64_t *)argument_buffer(array, 1, position);

    for (long i = 0; i < rows; i++)
    {
        int64_t at = base + i;
        int64_t seconds, rest;
        struct timespec moment;

        if (!is_valid(validity, at))
        {
            rb_ary_push(column, Qnil);
            continue;
        }
        seconds = values[at] / units_per_second;
        rest = values[at] % units_per_second;
        if (rest < 0)
        {
            seconds -= 1;
            rest += units_per_second;
        }
        moment.tv_sec = (time_t)seconds;
        moment.tv_nsec = (long)(rest * (1000000000 / units_per_second));
        // INT_MAX - 1 makes a UTC Time.
        rb_ary_push(column, rb_time_timespec_new(&moment, INT_MAX - 1));
    }
}

static int64_t timestamp_units(const char *format)
{
    if (strncmp(format, "ts", 2) != 0 || format[2] == '\0' || format[3] != ':')
    {
        return 0;
    }
    switch (format[2])
    {
        case 's':
            return 1;
        case 'm':
            return 1000;
        case 'u':
            return 1000000;
        case 'n':
            return 1000000000;
        default:
            return 0;
    }
}

// One argument column as an Array of Ruby values, nil for NULL.
static VALUE read_column(const struct ArrowSchema *schema, const struct ArrowArray *array, int64_t parent_offset,
                         long rows, long position)
{
    const char *format = schema->format;
    const int64_t base = parent_offset + array->offset;
    const uint8_t *validity;
    int64_t units;
    VALUE column = rb_ary_new_capa(rows);

    if (!format || schema->dictionary || array->length < parent_offset + rows)
    {
        rb_raise(cChDBError, "argument %ld arrives in an unexpected Arrow layout", position);
    }
    validity = array->null_count != 0 && array->n_buffers > 0 ? (const uint8_t *)array->buffers[0] : NULL;

    if (read_numbers(column, array, validity, base, rows, position, format))
    {
        return column;
    }
    if (strcmp(format, "n") == 0)
    {
        for (long i = 0; i < rows; i++)
        {
            rb_ary_push(column, Qnil);
        }
    }
    else if (strcmp(format, "b") == 0)
    {
        const uint8_t *bits = (const uint8_t *)argument_buffer(array, 1, position);
        for (long i = 0; i < rows; i++)
        {
            int64_t at = base + i;
            rb_ary_push(column, is_valid(validity, at) ? (is_valid(bits, at) ? Qtrue : Qfalse) : Qnil);
        }
    }
    else if (strcmp(format, "u") == 0 || strcmp(format, "z") == 0)
    {
        read_strings(column, array, validity, base, rows, position, format[0] == 'u', 0);
    }
    else if (strcmp(format, "U") == 0 || strcmp(format, "Z") == 0)
    {
        read_strings(column, array, validity, base, rows, position, format[0] == 'U', 1);
    }
    else if (strcmp(format, "tdD") == 0)
    {
        read_dates(column, array, validity, base, rows, position);
    }
    else if ((units = timestamp_units(format)) != 0)
    {
        read_times(column, array, validity, base, rows, position, units);
    }
    else
    {
        rb_raise(cChDBError, "argument %ld arrives as Arrow format %s, which chdb-ruby does not read",
                 position, format);
    }
    return column;
}

static void *allocate(size_t size)
{
    void *memory = calloc(1, size ? size : 1);

    if (!memory)
    {
        rb_raise(rb_eNoMemError, "failed to allocate %zu bytes for a scalar function result", size);
    }
    return memory;
}

static void free_buffers(result_buffers *buffers)
{
    free(buffers->validity);
    free(buffers->values);
    free(buffers->data);
    free(buffers);
}

static void release_result(struct ArrowArray *array)
{
    free_buffers((result_buffers *)array->private_data);
    array->release = NULL;
}

static void release_result_schema(struct ArrowSchema *schema)
{
    schema->release = NULL;
}

static void invalid_result(result_writer *writer, VALUE value, const char *expected)
{
    rb_raise(rb_eTypeError, "the %s result must be %s, not %+" PRIsVALUE,
             writer->function->return_type, expected, value);
}

// Whether row is NULL; marks it so when its value is nil.
static int write_null(result_writer *writer, long row, VALUE value)
{
    if (!NIL_P(value))
    {
        return 0;
    }
    if (!writer->function->nullable)
    {
        rb_raise(rb_eTypeError, "the function returned nil, but its return type %s is not Nullable",
                 writer->function->return_type);
    }
    ((uint8_t *)writer->buffers->validity)[row >> 3] &= (uint8_t)~(1u << (row & 7));
    writer->null_count++;
    return 1;
}

static void write_bools(result_writer *writer)
{
    uint8_t *bits = writer->buffers->values = allocate(((size_t)writer->rows + 7) / 8);

    for (long i = 0; i < writer->rows; i++)
    {
        VALUE value = RARRAY_AREF(writer->values, i);
        if (write_null(writer, i, value))
        {
            continue;
        }
        if (value == Qtrue)
        {
            bits[i >> 3] |= (uint8_t)(1u << (i & 7));
        }
        else if (value != Qfalse)
        {
            invalid_result(writer, value, "true or false");
        }
    }
}

static void write_integers(result_writer *writer, int is_signed)
{
    int64_t *out = writer->buffers->values = allocate((size_t)writer->rows * sizeof(int64_t));
    int flags = INTEGER_PACK_LSWORD_FIRST | INTEGER_PACK_NATIVE_BYTE_ORDER | (is_signed ? INTEGER_PACK_2COMP : 0);

    for (long i = 0; i < writer->rows; i++)
    {
        VALUE value = RARRAY_AREF(writer->values, i);
        int sign, fits;

        if (write_null(writer, i, value))
        {
            continue;
        }
        if (!RB_INTEGER_TYPE_P(value))
        {
            invalid_result(writer, value, "an Integer");
        }
        // Packing checks the range of 64 unsigned bits: a signed value fits
        // only if the bits keep its sign.
        sign = rb_integer_pack(value, &out[i], 1, sizeof(int64_t), 0, flags);
        fits = is_signed ? sign == 0 || (sign == 1 && out[i] > 0) || (sign == -1 && out[i] < 0)
               : sign == 0 || sign == 1;
        if (!fits)
        {
            rb_raise(rb_eRangeError, "the %s result must fit in a 64-bit %s integer, not %" PRIsVALUE,
                     writer->function->return_type, is_signed ? "signed" : "unsigned", value);
        }
    }
}

static void write_doubles(result_writer *writer)
{
    double *out = writer->buffers->values = allocate((size_t)writer->rows * sizeof(double));

    for (long i = 0; i < writer->rows; i++)
    {
        VALUE value = RARRAY_AREF(writer->values, i);
        if (write_null(writer, i, value))
        {
            continue;
        }
        if (!rb_obj_is_kind_of(value, rb_cNumeric))
        {
            invalid_result(writer, value, "a Float or an Integer");
        }
        out[i] = NUM2DBL(value);
    }
}

static void write_binaries(result_writer *writer)
{
    result_buffers *buffers = writer->buffers;
    size_t total = 0;
    int large;
    char *data;

    for (long i = 0; i < writer->rows; i++)
    {
        VALUE value = RARRAY_AREF(writer->values, i);
        if (write_null(writer, i, value))
        {
            continue;
        }
        if (!RB_TYPE_P(value, T_STRING))
        {
            invalid_result(writer, value, "a String");
        }
        total += (size_t)RSTRING_LEN(value);
    }

    // 32-bit offsets unless the batch holds more bytes than they can count.
    large = total > INT32_MAX;
    writer->format = large ? "Z" : "z";
    writer->n_buffers = 3;
    buffers->values = allocate(((size_t)writer->rows + 1) * (large ? sizeof(int64_t) : sizeof(int32_t)));
    data = buffers->data = allocate(total);

    total = 0;
    for (long i = 0; i < writer->rows; i++)
    {
        VALUE value = RARRAY_AREF(writer->values, i);
        if (!NIL_P(value))
        {
            memcpy(data + total, RSTRING_PTR(value), (size_t)RSTRING_LEN(value));
            total += (size_t)RSTRING_LEN(value);
        }
        if (large)
        {
            ((int64_t *)buffers->values)[i + 1] = (int64_t)total;
        }
        else
        {
            ((int32_t *)buffers->values)[i + 1] = (int32_t)total;
        }
    }
}

static void write_dates(result_writer *writer)
{
    int32_t *out = writer->buffers->values = allocate((size_t)writer->rows * sizeof(int32_t));

    for (long i = 0; i < writer->rows; i++)
    {
        VALUE value = RARRAY_AREF(writer->values, i);
        int64_t days;

        if (write_null(writer, i, value))
        {
            continue;
        }
        if (!rb_obj_is_kind_of(value, cDate))
        {
            invalid_result(writer, value, "a Date");
        }
        days = NUM2LL(rb_funcall(value, id_jd, 0)) - UNIX_EPOCH_JULIAN_DAY;
        if (days < INT32_MIN || days > INT32_MAX)
        {
            rb_raise(rb_eRangeError, "the %s result %" PRIsVALUE " is out of range",
                     writer->function->return_type, value);
        }
        out[i] = (int32_t)days;
    }
}

static void write_times(result_writer *writer)
{
    const int64_t units = writer->function->units_per_second;
    int64_t *out = writer->buffers->values = allocate((size_t)writer->rows * sizeof(int64_t));

    for (long i = 0; i < writer->rows; i++)
    {
        VALUE value = RARRAY_AREF(writer->values, i);
        struct timespec moment;

        if (write_null(writer, i, value))
        {
            continue;
        }
        if (!rb_obj_is_kind_of(value, rb_cTime))
        {
            invalid_result(writer, value, "a Time");
        }
        moment = rb_time_timespec(value);
        if (__builtin_mul_overflow((int64_t)moment.tv_sec, units, &out[i])
                || __builtin_add_overflow(out[i], (int64_t)moment.tv_nsec / (1000000000 / units), &out[i]))
        {
            rb_raise(rb_eRangeError, "the %s result %" PRIsVALUE " is out of range",
                     writer->function->return_type, value);
        }
    }
}

static VALUE write_values(VALUE arg)
{
    result_writer *writer = (result_writer *)arg;
    size_t validity_size = ((size_t)writer->rows + 7) / 8;

    if (writer->function->nullable)
    {
        writer->buffers->validity = allocate(validity_size);
        memset(writer->buffers->validity, 0xFF, validity_size);
    }
    switch (writer->function->kind)
    {
        case RESULT_BOOL:
            write_bools(writer);
            break;
        case RESULT_INT64:
            write_integers(writer, 1);
            break;
        case RESULT_UINT64:
            write_integers(writer, 0);
            break;
        case RESULT_DOUBLE:
            write_doubles(writer);
            break;
        case RESULT_BINARY:
            write_binaries(writer);
            break;
        case RESULT_DATE:
            write_dates(writer);
            break;
        case RESULT_TIMESTAMP:
            write_times(writer);
            break;
    }
    return Qnil;
}

// Fills the zeroed result structs with values, which hold one value per row.
static void write_result(batch *b, VALUE values, long rows)
{
    result_writer writer;
    int state = 0;

    memset(&writer, 0, sizeof(writer));
    writer.function = b->function;
    writer.values = values;
    writer.rows = rows;
    writer.format = b->function->format;
    writer.n_buffers = 2;
    writer.buffers = (result_buffers *)allocate(sizeof(result_buffers));

    rb_protect(write_values, (VALUE)&writer, &state);
    if (state)
    {
        free_buffers(writer.buffers);
        rb_jump_tag(state);
    }
    if (writer.null_count == 0)
    {
        free(writer.buffers->validity);
        writer.buffers->validity = NULL;
    }
    writer.buffers->pointers[0] = writer.buffers->validity;
    writer.buffers->pointers[1] = writer.buffers->values;
    writer.buffers->pointers[2] = writer.buffers->data;

    b->result->length = rows;
    b->result->null_count = writer.null_count;
    b->result->offset = 0;
    b->result->n_buffers = writer.n_buffers;
    b->result->n_children = 0;
    b->result->buffers = writer.buffers->pointers;
    b->result->children = NULL;
    b->result->dictionary = NULL;
    b->result->private_data = writer.buffers;
    b->result->release = release_result;

    b->result_schema->format = writer.format;
    b->result_schema->name = "";
    b->result_schema->metadata = NULL;
    b->result_schema->flags = b->function->nullable ? ARROW_FLAG_NULLABLE : 0;
    b->result_schema->n_children = 0;
    b->result_schema->children = NULL;
    b->result_schema->dictionary = NULL;
    b->result_schema->private_data = NULL;
    b->result_schema->release = release_result_schema;
}

// With the GVL, on the Ruby thread evaluating the batch. May raise.
static VALUE evaluate_batch(VALUE arg)
{
    batch *b = (batch *)arg;
    const struct ArrowSchema *schema = b->argument_schema;
    const struct ArrowArray *arguments = b->arguments;
    VALUE function = rb_hash_lookup2(functions, LONG2NUM(b->function->id), Qundef);
    VALUE columns, values;
    long rows;

    if (function == Qundef)
    {
        rb_raise(cChDBError, "the scalar function is not registered anymore");
    }
    if (!schema->format || strcmp(schema->format, "+s") != 0 || schema->n_children != arguments->n_children
            || (schema->n_children > 0 && (!schema->children || !arguments->children))
            || arguments->length < 0 || arguments->length > LONG_MAX)
    {
        rb_raise(cChDBError, "the arguments arrive in an unexpected Arrow layout");
    }

    rows = (long)arguments->length;
    columns = rb_ary_new_capa((long)schema->n_children);
    for (int64_t i = 0; i < schema->n_children; i++)
    {
        rb_ary_push(columns,
                    read_column(schema->children[i], arguments->children[i], arguments->offset, rows, (long)i + 1));
    }

    values = rb_funcall(function, id_evaluate, 2, columns, LONG2NUM(rows));
    Check_Type(values, T_ARRAY);
    if (RARRAY_LEN(values) != rows)
    {
        rb_raise(cChDBError, "the function returned %ld values for %ld rows", RARRAY_LEN(values), rows);
    }
    // A copy, so that the values cannot change while they are written.
    values = rb_ary_subseq(values, 0, rows);
    write_result(b, values, rows);

    RB_GC_GUARD(function);
    RB_GC_GUARD(columns);
    RB_GC_GUARD(values);
    return Qnil;
}

// The callback chDB calls, on its threads.
static int call_function(void *user_data, void *argument_schema, void *arguments, void *result_schema, void *result,
                         char *error, size_t error_size)
{
    batch b;

    b.function = (scalar_function *)user_data;
    b.argument_schema = (const struct ArrowSchema *)argument_schema;
    b.arguments = (const struct ArrowArray *)arguments;
    b.result_schema = (struct ArrowSchema *)result_schema;
    b.result = (struct ArrowArray *)result;
    return engine_run_in_ruby(evaluate_batch, (VALUE)&b, error, error_size);
}

static void free_function(scalar_function *function)
{
    free(function->return_type);
    free(function);
}

// chDB is done with the function. Any thread, possibly inside another chDB call.
static void destroy_function(void *user_data)
{
    scalar_function *function = (scalar_function *)user_data;

    pthread_mutex_lock(&dropped_lock);
    function->next_dropped = dropped;
    dropped = function;
    pthread_mutex_unlock(&dropped_lock);
}

static void forget_function(scalar_function *function)
{
    rb_hash_delete(functions, LONG2NUM(function->id));
    free_function(function);
}

void scalar_function_release_dropped()
{
    scalar_function *list;

    pthread_mutex_lock(&dropped_lock);
    list = dropped;
    dropped = NULL;
    pthread_mutex_unlock(&dropped_lock);

    while (list)
    {
        scalar_function *next = list->next_dropped;
        forget_function(list);
        list = next;
    }
}

static void require_scalar_function_abi()
{
    const char *version = chdb_version_ptr ? chdb_version_ptr() : NULL;

    if (chdb_create_scalar_function_ptr && chdb_drop_scalar_function_ptr && chdb_result_error_ptr
            && chdb_destroy_query_result_ptr)
    {
        return;
    }
    rb_raise(cChDBError, "this libchdb%s%s%s lacks the scalar function ABI (needs v26.11.2-rc.3 or later)",
             version ? " (" : "", version ? version : "", version ? ")" : "");
}

// The layout is [kind, precision, nullable], from ChDB::ScalarFunction#result_layout.
static scalar_function *new_function(VALUE layout, VALUE return_type)
{
    const char *type = StringValueCStr(return_type);
    VALUE kind_name;
    int precision, nullable;
    scalar_function *function;
    char *type_name;
    ID kind;

    Check_Type(layout, T_ARRAY);
    kind_name = rb_ary_entry(layout, 0);
    Check_Type(kind_name, T_SYMBOL);
    precision = NUM2INT(rb_ary_entry(layout, 1));
    nullable = RTEST(rb_ary_entry(layout, 2));
    kind = SYM2ID(kind_name);
    if (kind != id_bool && kind != id_int && kind != id_uint && kind != id_float && kind != id_string
            && kind != id_date && kind != id_time)
    {
        rb_raise(rb_eArgError, "unknown scalar function result kind %" PRIsVALUE, kind_name);
    }

    function = (scalar_function *)calloc(1, sizeof(scalar_function));
    type_name = function ? strdup(type) : NULL;
    if (!type_name)
    {
        free(function);
        rb_raise(rb_eNoMemError, "failed to allocate a scalar function");
    }
    function->return_type = type_name;
    function->nullable = nullable;
    if (kind == id_bool)
    {
        function->kind = RESULT_BOOL;
        function->format = "b";
    }
    else if (kind == id_int)
    {
        // chDB narrows to the declared integer type and rejects what does not fit.
        function->kind = RESULT_INT64;
        function->format = "l";
    }
    else if (kind == id_uint)
    {
        function->kind = RESULT_UINT64;
        function->format = "L";
    }
    else if (kind == id_float)
    {
        function->kind = RESULT_DOUBLE;
        function->format = "g";
    }
    else if (kind == id_string)
    {
        function->kind = RESULT_BINARY;
        function->format = "z";
    }
    else if (kind == id_date)
    {
        function->kind = RESULT_DATE;
        function->format = "tdD";
    }
    else
    {
        // A UTC timestamp names an instant, which chDB converts to the declared
        // time zone, in the unit that holds the declared precision.
        function->kind = RESULT_TIMESTAMP;
        if (precision == 0)
        {
            function->format = "tss:UTC";
            function->units_per_second = 1;
        }
        else if (precision <= 3)
        {
            function->format = "tsm:UTC";
            function->units_per_second = 1000;
        }
        else if (precision <= 6)
        {
            function->format = "tsu:UTC";
            function->units_per_second = 1000000;
        }
        else
        {
            function->format = "tsn:UTC";
            function->units_per_second = 1000000000;
        }
    }
    return function;
}

static void register_function(void *arg)
{
    registration_call *call = (registration_call *)arg;

    if (!call->conn->c_conn)
    {
        call->closed = 1;
        return;
    }
    call->ran = 1;
    call->result = chdb_create_scalar_function_ptr((chdb_connection)*call->conn->c_conn, call->name, call->options);
}

// chDB owns the function only when the registration succeeded.
static void discard_registration(void *arg)
{
    registration_call *call = (registration_call *)arg;

    if (call->result)
    {
        if (chdb_result_error_ptr(call->result))
        {
            forget_function(call->function);
        }
        chdb_destroy_query_result_ptr(call->result);
    }
    else if (!call->ran)
    {
        forget_function(call->function);
    }
}

// The chdb_scalar_function_flag bits of a ChDB::ScalarFunction.
static uint32_t registration_flags(VALUE function)
{
    uint32_t flags = 0;

    if (RTEST(rb_funcall(function, id_volatile_p, 0)))
    {
        flags |= SCALAR_FUNCTION_VOLATILE;
    }
    if (RTEST(rb_funcall(function, id_special_handling_p, 0)))
    {
        flags |= SCALAR_FUNCTION_SPECIAL_NULL_HANDLING;
    }
    if (RTEST(rb_funcall(function, id_binary_strings_p, 0)))
    {
        flags |= SCALAR_FUNCTION_BINARY_STRINGS;
    }
    return flags;
}

// Connection#create_scalar_function(function), function being the frozen copy
// ChDB::ScalarFunction#registration returns.
static VALUE connection_create_scalar_function(VALUE self, VALUE function)
{
    Connection *conn;
    VALUE name, return_type, parameter_types, argument_types_buffer = 0, message;
    const char **argument_types;
    scalar_function_options options;
    registration_call call;
    long count;

    TypedData_Get_Struct(self, Connection, &ConnectionType, conn);
    require_scalar_function_abi();

    // Frozen copies, which the helper thread reads while other threads run.
    name = rb_funcall(function, id_name, 0);
    name = rb_str_new_frozen(StringValue(name));
    return_type = rb_funcall(function, id_return_type, 0);
    return_type = rb_str_new_frozen(StringValue(return_type));
    parameter_types = rb_funcall(function, id_parameter_types, 0);
    parameter_types = rb_ary_dup(rb_convert_type(parameter_types, T_ARRAY, "Array", "to_ary"));
    count = RARRAY_LEN(parameter_types);
    argument_types = ALLOCV_N(const char *, argument_types_buffer, count > 0 ? count : 1);
    for (long i = 0; i < count; i++)
    {
        VALUE type = rb_ary_entry(parameter_types, i);
        type = rb_str_new_frozen(StringValue(type));
        rb_ary_store(parameter_types, i, type);
        argument_types[i] = StringValueCStr(type);
    }

    memset(&options, 0, sizeof(options));
    options.struct_size = sizeof(options);
    options.argument_types = argument_types;
    options.argument_count = (size_t)count;
    options.return_type = StringValueCStr(return_type);
    options.flags = registration_flags(function);
    options.callback = call_function;
    options.destroy = destroy_function;

    memset(&call, 0, sizeof(call));
    call.conn = conn;
    call.name = StringValueCStr(name);
    call.options = &options;
    call.function = new_function(rb_funcall(function, id_result_layout, 0), return_type);
    call.function->id = ++last_function_id;
    options.user_data = call.function;
    // Before the registration: chDB may call the function as soon as it is registered.
    rb_hash_aset(functions, LONG2NUM(call.function->id), function);

    engine_call(&conn->gate, register_function, discard_registration, &call);
    ALLOCV_END(argument_types_buffer);

    if (call.closed)
    {
        forget_function(call.function);
        rb_raise(cChDBError, "The connection is closed");
    }
    if (!call.result)
    {
        // Whether chDB took the function is unknown, so it stays registered here.
        rb_raise(cChDBError, "chDB returned no result for the registration of %" PRIsVALUE, name);
    }
    if (chdb_result_error_ptr(call.result))
    {
        message = rb_str_new_cstr(chdb_result_error_ptr(call.result));
        chdb_destroy_query_result_ptr(call.result);
        forget_function(call.function);
        rb_raise(cChDBError, "CHDB error: %" PRIsVALUE, message);
    }
    chdb_destroy_query_result_ptr(call.result);

    RB_GC_GUARD(name);
    RB_GC_GUARD(return_type);
    RB_GC_GUARD(parameter_types);
    RB_GC_GUARD(function);
    return self;
}

static void drop_function(void *arg)
{
    drop_call *call = (drop_call *)arg;

    // The registry is process-wide and needs no connection.
    call->result = chdb_drop_scalar_function_ptr(NULL, call->name);
}

static void discard_drop(void *arg)
{
    drop_call *call = (drop_call *)arg;

    if (call->result)
    {
        chdb_destroy_query_result_ptr(call->result);
    }
}

// Connection.drop_scalar_function(name)
static VALUE connection_s_drop_scalar_function(VALUE klass, VALUE name)
{
    drop_call call;
    VALUE message;

    require_scalar_function_abi();
    name = rb_str_new_frozen(StringValue(name));

    memset(&call, 0, sizeof(call));
    call.name = StringValueCStr(name);
    engine_call(NULL, drop_function, discard_drop, &call);

    if (!call.result)
    {
        rb_raise(cChDBError, "chDB returned no result for dropping %" PRIsVALUE, name);
    }
    if (chdb_result_error_ptr(call.result))
    {
        message = rb_str_new_cstr(chdb_result_error_ptr(call.result));
        chdb_destroy_query_result_ptr(call.result);
        rb_raise(cChDBError, "CHDB error: %" PRIsVALUE, message);
    }
    chdb_destroy_query_result_ptr(call.result);

    RB_GC_GUARD(name);
    return Qnil;
}

// How many registered functions chDB has not destroyed yet.
static VALUE scalar_function_s_live_count(VALUE klass)
{
    return SIZET2NUM(RHASH_SIZE(functions));
}

// The rest of this file, up to init_scalar_function, is for the specs:
// ChDB::ScalarFunction.call_like_chdb. It is compiled only with CHDB_RUBY_TEST_HOOKS, which
// extconf.rb defines when CHDB_RUBY_TEST_HOOKS=1 is set, so it never ships in the gem.
#ifdef CHDB_RUBY_TEST_HOOKS

static size_t test_arena_size(size_t size)
{
    return (size + 15) & ~(size_t)15;
}

// Carves aligned blocks out of the memory test_arena_size counted.
static void *test_arena_take(char **arena, size_t size)
{
    void *block = *arena;
    *arena += test_arena_size(size);
    return block;
}

static void release_test_array(struct ArrowArray *array)
{
    array->release = NULL;
}

// The bytes the arena needs for a column, [format, length, null_count, offset, buffers].
static size_t test_column_size(VALUE column)
{
    VALUE buffers;
    size_t size = test_arena_size(sizeof(struct ArrowSchema)) + test_arena_size(sizeof(struct ArrowArray));

    Check_Type(column, T_ARRAY);
    if (RARRAY_LEN(column) != 5)
    {
        rb_raise(rb_eArgError, "a column is [format, length, null_count, offset, buffers]");
    }
    Check_Type(RARRAY_AREF(column, 0), T_STRING);
    for (long i = 1; i < 4; i++)
    {
        NUM2LL(RARRAY_AREF(column, i));
    }
    buffers = RARRAY_AREF(column, 4);
    Check_Type(buffers, T_ARRAY);
    size += test_arena_size((size_t)RSTRING_LEN(RARRAY_AREF(column, 0)) + 1)
            + test_arena_size((size_t)RARRAY_LEN(buffers) * sizeof(void *));
    for (long i = 0; i < RARRAY_LEN(buffers); i++)
    {
        VALUE buffer = RARRAY_AREF(buffers, i);
        if (!NIL_P(buffer))
        {
            Check_Type(buffer, T_STRING);
            size += test_arena_size((size_t)RSTRING_LEN(buffer));
        }
    }
    return size;
}

// Copies a column test_column_size checked into the arena.
static void test_build_column(VALUE column, char **arena, struct ArrowSchema **schema, struct ArrowArray **array)
{
    VALUE format = RARRAY_AREF(column, 0);
    VALUE buffers = RARRAY_AREF(column, 4);
    char *format_copy;
    const void **slots;

    *schema = (struct ArrowSchema *)test_arena_take(arena, sizeof(struct ArrowSchema));
    *array = (struct ArrowArray *)test_arena_take(arena, sizeof(struct ArrowArray));
    format_copy = (char *)test_arena_take(arena, (size_t)RSTRING_LEN(format) + 1);
    memcpy(format_copy, RSTRING_PTR(format), (size_t)RSTRING_LEN(format));
    slots = (const void **)test_arena_take(arena, (size_t)RARRAY_LEN(buffers) * sizeof(void *));
    for (long i = 0; i < RARRAY_LEN(buffers); i++)
    {
        VALUE buffer = RARRAY_AREF(buffers, i);
        if (!NIL_P(buffer))
        {
            void *copy = test_arena_take(arena, (size_t)RSTRING_LEN(buffer));
            memcpy(copy, RSTRING_PTR(buffer), (size_t)RSTRING_LEN(buffer));
            slots[i] = copy;
        }
    }

    (*schema)->format = format_copy;
    (*schema)->name = "";
    (*schema)->release = release_result_schema;
    (*array)->length = NUM2LL(RARRAY_AREF(column, 1));
    (*array)->null_count = NUM2LL(RARRAY_AREF(column, 2));
    (*array)->offset = NUM2LL(RARRAY_AREF(column, 3));
    (*array)->n_buffers = RARRAY_LEN(buffers);
    (*array)->buffers = slots;
    (*array)->release = release_test_array;
}

// On the helper thread, like chDB: evaluates the batch, then destroys the function as
// chDB destroys a dropped one, from its own thread inside a call.
static void run_test_call(void *arg)
{
    test_call *call = (test_call *)arg;

    call->failed = call_function(call->function, call->argument_schema, call->arguments, &call->result_schema,
                                 &call->result, call->error, call->error_size);
    destroy_function(call->function);
    call->destroyed = 1;
}

static VALUE engine_call_test(VALUE arg)
{
    engine_call(NULL, run_test_call, NULL, (test_call *)arg);
    return Qnil;
}

// The buffers of a result array, as String of their bytes, nil for a missing one.
static VALUE test_result_buffers(const struct ArrowSchema *schema, const struct ArrowArray *array)
{
    const char *format = schema->format;
    const long length = (long)array->length;
    const long bitmap_size = (length + 7) / 8;
    VALUE buffers = rb_ary_new_capa(array->n_buffers);

    rb_ary_push(buffers, array->buffers[0] ? rb_str_new(array->buffers[0], bitmap_size) : Qnil);
    if (strcmp(format, "b") == 0)
    {
        rb_ary_push(buffers, rb_str_new(array->buffers[1], bitmap_size));
    }
    else if (strcmp(format, "z") == 0 || strcmp(format, "Z") == 0)
    {
        const int large = format[0] == 'Z';
        const int64_t bytes = large ? ((const int64_t *)array->buffers[1])[length]
                              : ((const int32_t *)array->buffers[1])[length];
        rb_ary_push(buffers, rb_str_new(array->buffers[1], (length + 1) * (large ? 8 : 4)));
        rb_ary_push(buffers, rb_str_new(array->buffers[2], (long)bytes));
    }
    else
    {
        rb_ary_push(buffers, rb_str_new(array->buffers[1], length * (strcmp(format, "tdD") == 0 ? 4 : 8)));
    }
    return buffers;
}

// ChDB::ScalarFunction.call_like_chdb(function, columns, rows, offset, error_size), for the specs:
// has the callback of function, a frozen copy from #registration, evaluate a batch the way chDB
// does, without chDB, from a helper thread inside a call. The batch is a struct array of rows rows
// at offset, whose children columns describes as [format, length, null_count, offset, buffers],
// each buffer a String of its bytes or nil; error_size is the size of the error buffer. The function
// is registered for the call only. Returns {flags:, error:}: the flags chdb_create_scalar_function
// would get, and the message of a failed call or nil; and after a successful one the result array
// too, as format:, length:, null_count:, offset:, nullable:, buffers: and, once its release
// callbacks ran, released:.
static VALUE scalar_function_s_call_like_chdb(VALUE klass, VALUE function, VALUE columns, VALUE rows, VALUE offset,
                                              VALUE error_size)
{
    VALUE return_type = rb_funcall(function, id_return_type, 0);
    VALUE arena_buffer = 0, error_buffer = 0, result;
    struct ArrowSchema *schema, **child_schemas;
    struct ArrowArray *array, **child_arrays;
    test_call call;
    size_t arena_size;
    long count, size;
    char *arena;
    int state = 0;

    Check_Type(columns, T_ARRAY);
    count = RARRAY_LEN(columns);
    size = NUM2LONG(error_size);
    if (size < 1)
    {
        rb_raise(rb_eArgError, "the error buffer needs at least one byte");
    }
    arena_size = 2 * (test_arena_size(sizeof(struct ArrowSchema)) + test_arena_size(sizeof(struct ArrowArray)))
                 + test_arena_size(sizeof(void *)) + 2 * test_arena_size((size_t)count * sizeof(void *));
    for (long i = 0; i < count; i++)
    {
        arena_size += test_column_size(RARRAY_AREF(columns, i));
    }

    arena = (char *)ALLOCV(arena_buffer, arena_size);
    memset(arena, 0, arena_size);
    schema = (struct ArrowSchema *)test_arena_take(&arena, sizeof(struct ArrowSchema));
    array = (struct ArrowArray *)test_arena_take(&arena, sizeof(struct ArrowArray));
    child_schemas = (struct ArrowSchema **)test_arena_take(&arena, (size_t)count * sizeof(void *));
    child_arrays = (struct ArrowArray **)test_arena_take(&arena, (size_t)count * sizeof(void *));
    schema->format = "+s";
    schema->name = "";
    schema->n_children = count;
    schema->children = child_schemas;
    schema->release = release_result_schema;
    array->length = NUM2LONG(rows);
    array->offset = NUM2LONG(offset);
    array->n_buffers = 1;
    array->buffers = (const void **)test_arena_take(&arena, sizeof(void *));
    array->n_children = count;
    array->children = child_arrays;
    array->release = release_test_array;
    for (long i = 0; i < count; i++)
    {
        test_build_column(RARRAY_AREF(columns, i), &arena, &child_schemas[i], &child_arrays[i]);
    }

    memset(&call, 0, sizeof(call));
    call.argument_schema = schema;
    call.arguments = array;
    call.error = ALLOCV_N(char, error_buffer, size);
    call.error[0] = '\0';
    call.error_size = (size_t)size;
    call.function = new_function(rb_funcall(function, id_result_layout, 0), return_type);
    call.function->id = ++last_function_id;
    rb_hash_aset(functions, LONG2NUM(call.function->id), function);

    rb_protect(engine_call_test, (VALUE)&call, &state);
    // engine_call releases what the helper destroyed; a call it refused never got there.
    if (!call.destroyed)
    {
        forget_function(call.function);
    }
    if (state)
    {
        rb_jump_tag(state);
    }

    result = rb_hash_new();
    rb_hash_aset(result, ID2SYM(rb_intern("flags")), UINT2NUM(registration_flags(function)));
    rb_hash_aset(result, ID2SYM(rb_intern("error")), call.failed ? rb_str_new_cstr(call.error) : Qnil);
    if (!call.failed)
    {
        rb_hash_aset(result, ID2SYM(rb_intern("format")), rb_str_new_cstr(call.result_schema.format));
        rb_hash_aset(result, ID2SYM(rb_intern("length")), LL2NUM(call.result.length));
        rb_hash_aset(result, ID2SYM(rb_intern("null_count")), LL2NUM(call.result.null_count));
        rb_hash_aset(result, ID2SYM(rb_intern("offset")), LL2NUM(call.result.offset));
        rb_hash_aset(result, ID2SYM(rb_intern("nullable")),
                     (call.result_schema.flags & ARROW_FLAG_NULLABLE) ? Qtrue : Qfalse);
        rb_hash_aset(result, ID2SYM(rb_intern("buffers")), test_result_buffers(&call.result_schema, &call.result));
        call.result.release(&call.result);
        call.result_schema.release(&call.result_schema);
        rb_hash_aset(result, ID2SYM(rb_intern("released")),
                     !call.result.release && !call.result_schema.release ? Qtrue : Qfalse);
    }
    ALLOCV_END(error_buffer);
    ALLOCV_END(arena_buffer);
    RB_GC_GUARD(return_type);
    return result;
}

#endif

void init_scalar_function()
{
    VALUE mChDB = rb_define_module("ChDB");
    VALUE cConnection = rb_define_class_under(mChDB, "Connection", rb_cObject);

    cScalarFunction = rb_define_class_under(mChDB, "ScalarFunction", rb_cObject);

    rb_require("date");
    cDate = rb_const_get(rb_cObject, rb_intern("Date"));
    rb_global_variable(&cDate);
    functions = rb_hash_new();
    rb_global_variable(&functions);

    id_bool = rb_intern("bool");
    id_int = rb_intern("int");
    id_uint = rb_intern("uint");
    id_float = rb_intern("float");
    id_string = rb_intern("string");
    id_date = rb_intern("date");
    id_time = rb_intern("time");
    id_evaluate = rb_intern("evaluate");
    id_jd = rb_intern("jd");
    id_name = rb_intern("name");
    id_parameter_types = rb_intern("parameter_types");
    id_return_type = rb_intern("return_type");
    id_result_layout = rb_intern("result_layout");
    id_volatile_p = rb_intern("volatile?");
    id_special_handling_p = rb_intern("special_handling?");
    id_binary_strings_p = rb_intern("binary_strings?");

    rb_define_method(cConnection, "create_scalar_function", connection_create_scalar_function, 1);
    rb_define_singleton_method(cConnection, "drop_scalar_function", connection_s_drop_scalar_function, 1);
    rb_define_private_method(rb_singleton_class(cScalarFunction), "live_count", scalar_function_s_live_count, 0);
#ifdef CHDB_RUBY_TEST_HOOKS
    rb_define_private_method(rb_singleton_class(cScalarFunction), "call_like_chdb",
                             scalar_function_s_call_like_chdb, 5);
#endif
}
