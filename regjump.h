// Copyright (c) 2026 Soyo-Wind
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE or copy at https://www.boost.org/LICENSE_1_0.txt)

#ifndef REGJUMP_H
#define REGJUMP_H

/*
- REGJUMP 2.0
 *
- C11 / Clang / GCC
 *
- Compile:
-   gcc   -std=c11 -O3 -flto -foptimize-sibling-calls
-   clang -std=c11 -O3 -flto
 *
- Optional:
-   -DRJ_ENABLE_MUSTTAIL
 *
- Design:
-   - Type-safe continuation dispatch
-   - Tail-call-oriented execution
-   - Double-buffer arena
-   - LIFO continuation stack
-   - Fixed-capacity task scheduler
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdalign.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================
- 1. Core
- ============================================================ */

typedef uint64_t rj_word_t;

typedef struct rj_pingpong rj_pingpong_t;
typedef struct rj_stack rj_stack_t;
typedef struct rj_cont rj_cont_t;
typedef struct rj_sched rj_sched_t;

typedef rj_word_t (*rj_fn_t)(
    rj_word_t arg1,
    rj_word_t arg2
);

typedef enum {
    RJ_KIND_VALUE = 0,
    RJ_KIND_FUNC  = 1
} rj_kind_t;

/*
- Function pointers are NEVER converted to integers.
 */
typedef struct {
    rj_kind_t kind;

    union {
        rj_word_t value;
        rj_fn_t fn;
    } as;

} rj_step_t;

/* Constructors */

static inline rj_step_t
rj_value(rj_word_t value)
{
    rj_step_t s;
    s.kind = RJ_KIND_VALUE;
    s.as.value = value;
    return s;
}

static inline rj_step_t
rj_func(rj_fn_t fn)
{
    rj_step_t s;
    s.kind = RJ_KIND_FUNC;
    s.as.fn = fn;
    return s;
}

#define RJ_VALUE(v) rj_value((rj_word_t)(v))
#define RJ_FUNC(fn) rj_func((fn))

#define RJ_PTR(p) ((rj_word_t)(uintptr_t)(p))
#define RJ_AS(type, w) ((type)(uintptr_t)(w))

#define RJ_IS_FUNC(s) ((s).kind == RJ_KIND_FUNC)
#define RJ_IS_VAL(s)  ((s).kind == RJ_KIND_VALUE)

/* ============================================================
- 2. Tail Call
- ============================================================ */

/*
- Tail-call optimization is a compiler optimization.
 *
- Default mode:
-   GCC / Clang -O2 or -O3
 *
- Optional musttail mode:
-   Compiler/version-specific.
 *
- Do not enable unless the compiler supports the attribute
- and accepts the calling convention used by the application.
 */

#ifndef RJ_MUSTTAIL
    #if defined(RJ_ENABLE_MUSTTAIL) && \
        (defined(__clang__) || (defined(__GNUC__) && __GNUC__ >= 15))
        #define RJ_MUSTTAIL __attribute__((musttail))
    #else
        #define RJ_MUSTTAIL
    #endif
#endif

/*
- RJ_JUMP:
 *
-   Function -> tail-call next continuation.
-   Value    -> return result.
 *
- All continuation functions must use rj_fn_t signature.
 */

#define RJ_JUMP(target, next_arg1, next_arg2)                  \
    do {                                                       \
        rj_step_t _rj_t = (target);                            \
        rj_word_t _rj_a1 = (next_arg1);                        \
        rj_word_t _rj_a2 = (next_arg2);                        \
                                                               \
        if (_rj_t.kind == RJ_KIND_FUNC) {                      \
            RJ_MUSTTAIL return _rj_t.as.fn(_rj_a1, _rj_a2);    \
        }                                                      \
                                                               \
        return _rj_t.as.value;                                 \
    } while (0)

/*
- Direct jump without tagged step.
 */
#define RJ_JUMP_FN(fn, a1, a2)                                 \
    do {                                                       \
        rj_fn_t _rj_fn = (fn);                                 \
        rj_word_t _rj_a1 = (a1);                               \
        rj_word_t _rj_a2 = (a2);                               \
        RJ_MUSTTAIL return _rj_fn(_rj_a1, _rj_a2);             \
    } while (0)

/* ============================================================
- 3. Ping-Pong Arena
- ============================================================ */

#ifndef RJ_PINGPONG_SIZE
    #define RJ_PINGPONG_SIZE 4096
#endif

struct rj_pingpong {
    alignas(max_align_t)
    uint8_t buf[2][RJ_PINGPONG_SIZE];

    size_t offset;
    unsigned current;
};

static inline void
rj_pingpong_init(rj_pingpong_t* a)
{
    if(!a) return;
    a->offset = 0;
    a->current = 0;
}

/*
- Generic aligned allocation.
 *
- alignment must be a nonzero power of two.
- Returns NULL on overflow or insufficient capacity.
 */

static inline void*
rj_pingpong_alloc_aligned(
    rj_pingpong_t* a,
    size_t size,
    size_t alignment
)
{
    if (!a || alignment == 0)
        return NULL;

    if ((alignment & (alignment - 1)) != 0)
        return NULL;

    if (a->current > 1)
        return NULL;

    if (a->offset > RJ_PINGPONG_SIZE)
        return NULL;

    size_t mask = alignment - 1;

    if (a->offset > SIZE_MAX - mask)
        return NULL;

    size_t aligned = (a->offset + mask) & ~mask;

    if (aligned > RJ_PINGPONG_SIZE)
        return NULL;

    if (size > RJ_PINGPONG_SIZE - aligned)
        return NULL;

    void* ptr = &a->buf[a->current][aligned];

    a->offset = aligned + size;

    return ptr;
}

static inline void*
rj_pingpong_alloc(rj_pingpong_t* a, size_t size)
{
    return rj_pingpong_alloc_aligned(
        a,
        size,
        alignof(max_align_t)
    );
}

/*
- Switch active buffers.
 *
- Old buffer becomes inactive.
- New buffer starts at offset zero.
 */

static inline void
rj_pingpong_swap(rj_pingpong_t* a)
{
    if (!a)
        return;

    a->current ^= 1u;
    a->offset = 0;
}

static inline void
rj_pingpong_reset(rj_pingpong_t* a)
{
    if (!a)
        return;

    a->offset = 0;
    a->current = 0;
}

/*
- Jump and swap.
 *
- The previous buffer is preserved for one generation.
 * IMPORTANT:
 * - `next_arg1` is evaluated BEFORE `rj_pingpong_swap` runs.
 * - Allocate and populate the context in the active buffer first,
 *   then pass the resulting pointer as `next_arg1`.
 */

#define RJ_JUMP_WIPE(target, next_arg1, arena_ptr)              \
    do {                                                       \
        rj_step_t _rj_t = (target);                            \
        rj_word_t _rj_a1 = (next_arg1);                        \
        rj_pingpong_t* _rj_ar = (arena_ptr);                   \
                                                               \
        if (_rj_t.kind == RJ_KIND_FUNC) {                      \
            rj_pingpong_swap(_rj_ar);                          \
            RJ_MUSTTAIL return _rj_t.as.fn(                    \
                _rj_a1, RJ_PTR(_rj_ar));                       \
        }                                                      \
                                                               \
        return _rj_t.as.value;                                 \
    } while (0)

/* ============================================================
- 4. Continuation Stack Arena
- ============================================================ */

struct rj_cont {
    rj_fn_t next_fn;
    rj_cont_t* prev;
    rj_word_t data;
};

struct rj_stack {
    uint8_t* base;
    size_t offset;
    size_t capacity;
};

static inline int
rj_stack_init(rj_stack_t* s, size_t bytes)
{
    if (!s || bytes < sizeof(rj_cont_t))
        return -1;

    s->base = (uint8_t*)malloc(bytes);

    if (!s->base) {
        s->offset = 0;
        s->capacity = 0;
        return -1;
    }

    s->offset = 0;
    s->capacity = bytes;

    return 0;
}

static inline void
rj_stack_free(rj_stack_t* s)
{
    if (!s)
        return;

    free(s->base);

    s->base = NULL;
    s->offset = 0;
    s->capacity = 0;
}

static inline rj_cont_t*
rj_cont_push(
    rj_stack_t* s,
    rj_fn_t next_fn,
    rj_cont_t* prev,
    rj_word_t data
)
{
    if (!s || !s->base || !next_fn)
        return NULL;

    if (s->offset > s->capacity)
        return NULL;

    if (sizeof(rj_cont_t) > s->capacity - s->offset)
        return NULL;

    rj_cont_t* c = (rj_cont_t*)(
        s->base + s->offset
    );

    c->next_fn = next_fn;
    c->prev = prev;
    c->data = data;

    s->offset += sizeof(rj_cont_t);

    return c;
}

/*
- Strict LIFO pop.
 *
- Invalid or non-top frame returns NULL.
 * In debug builds (without NDEBUG), invalidates popped frame metadata.
 */

static inline rj_cont_t*
rj_cont_pop(rj_stack_t* s, rj_cont_t* c)
{
    if (!s || !s->base || !c)
        return NULL;

    if (s->offset < sizeof(rj_cont_t))
        return NULL;

    rj_cont_t* top = (rj_cont_t*)(
        s->base + s->offset - sizeof(rj_cont_t)
    );

    if (top != c)
        return NULL;

    s->offset -= sizeof(rj_cont_t);
#ifndef NDEBUG
    top->next_fn = NULL;
    top->data = 0;
#endif

    return c->prev;
}

static inline void
rj_stack_reset(rj_stack_t* s)
{
    if (!s)
        return;

    s->offset = 0;
}

/* ============================================================
- 5. Scheduler
- ============================================================ */

#ifndef RJ_QUEUE_CAP
    #define RJ_QUEUE_CAP (1u << 17)
#endif

#if defined(__cplusplus)
    #define RJ_STATIC_ASSERT(c, m) static_assert(c, m)
#else
    #define RJ_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

RJ_STATIC_ASSERT(
    RJ_QUEUE_CAP > 1,
    "RJ_QUEUE_CAP must be greater than one"
);

RJ_STATIC_ASSERT(
    (RJ_QUEUE_CAP & (RJ_QUEUE_CAP - 1)) == 0,
    "RJ_QUEUE_CAP must be a power of two"
);

RJ_STATIC_ASSERT(
    RJ_QUEUE_CAP <= INT32_MAX,
    "RJ_QUEUE_CAP is too large"
);

#define RJ_QUEUE_MASK (RJ_QUEUE_CAP - 1u)

typedef struct {
    rj_fn_t fn;
    rj_word_t arg1;
    rj_word_t arg2;
} rj_task_t;

struct rj_sched {
    rj_task_t ring[RJ_QUEUE_CAP];

    uint32_t head;
    uint32_t tail;

    uint64_t switches;
    uint64_t spawned;

    rj_word_t accumulator;
};

static inline void
rj_sched_init(rj_sched_t* s)
{
    if (!s)
        return;

    s->head = 0;
    s->tail = 0;

    s->switches = 0;
    s->spawned = 0;

    s->accumulator = 0;
}

static inline uint32_t
rj_sched_count(const rj_sched_t* s)
{
    if (!s)
        return 0;

    return s->tail - s->head;
}

static inline bool
rj_sched_empty(const rj_sched_t* s)
{
    return !s || s->head == s->tail;
}

static inline bool
rj_sched_full(const rj_sched_t* s)
{
    if (!s)
        return true;

    return rj_sched_count(s) >= RJ_QUEUE_CAP;
}

/*
- Enqueue.
 *
- Returns false when full or invalid.
 */

static inline bool
rj_sched_spawn(
    rj_sched_t* s,
    rj_fn_t fn,
    rj_word_t arg1,
    rj_word_t arg2
)
{
    if (!s || !fn)
        return false;

    if (rj_sched_full(s))
        return false;

    s->ring[s->tail & RJ_QUEUE_MASK] = (rj_task_t) {
        fn,
        arg1,
        arg2
    };

    s->tail++;
    s->spawned++;

    return true;
}

/*
- Pop a task.
 */

static inline bool
rj_sched_pop(rj_sched_t* s, rj_task_t* out)
{
    if (!s || !out || rj_sched_empty(s))
        return false;

    *out = s->ring[s->head & RJ_QUEUE_MASK];

    s->head++;

    return true;
}

/*
- Run one task.
 *
- Empty queue returns accumulator.
 * Note: Uses a regular call. To execute via tail-call when supported,
 * prefer `RJ_SCHED_RUN(sched_ptr)` inside a continuation function.
 */

static inline rj_word_t
rj_sched_run(rj_sched_t* s)
{
    rj_task_t task;

    if (!rj_sched_pop(s, &task) || !task.fn)
        return s ? s->accumulator : 0;

    s->switches++;

    return task.fn(
        task.arg1,
        task.arg2
    );
}

#define RJ_SCHED_RUN(sched_ptr)                                   \
    do {                                                          \
        rj_sched_t* _rj_s = (sched_ptr);                          \
        rj_task_t _rj_task;                                       \
                                                                  \
        if (!rj_sched_pop(_rj_s, &_rj_task) || !_rj_task.fn) {    \
            return _rj_s ? _rj_s->accumulator : 0;                \
        }                                                         \
                                                                  \
        _rj_s->switches++;                                        \
                                                                  \
        RJ_MUSTTAIL return _rj_task.fn(                           \
            _rj_task.arg1,                                        \
            _rj_task.arg2                                         \
        );                                                        \
    } while (0)

/*
- Yield to the next queued task.
 *
- IMPORTANT:
- This does not automatically enqueue the currently
- executing task. The task must explicitly save/reschedule
- its continuation when necessary.
 */

#define RJ_YIELD(sched_ptr)                                       \
    do {                                                          \
        rj_sched_t* _rj_s = (sched_ptr);                          \
                                                                  \
        if (!_rj_s || _rj_s->head == _rj_s->tail) {              \
            return _rj_s ? _rj_s->accumulator : 0;               \
        }                                                         \
                                                                  \
        rj_task_t _rj_next =                                     \
            _rj_s->ring[_rj_s->head & RJ_QUEUE_MASK];            \
                                                                  \
        _rj_s->head++;                                            \
        _rj_s->switches++;                                        \
        if (!_rj_next.fn) {                                       \
            return _rj_s->accumulator;                            \
        }                                                         \
                                                                  \
                                                                  \
        RJ_MUSTTAIL return _rj_next.fn(                           \
            _rj_next.arg1,                                        \
            _rj_next.arg2                                        \
        );                                                        \
    } while (0)

/* ============================================================
- 6. Utility
- ============================================================ */

static inline size_t
rj_stack_used(const rj_stack_t* s)
{
    return s ? s->offset : 0;
}

static inline size_t
rj_stack_remaining(const rj_stack_t* s)
{
    if (!s || s->offset > s->capacity)
        return 0;

    return s->capacity - s->offset;
}

static inline size_t
rj_pingpong_used(const rj_pingpong_t* a)
{
    return a ? a->offset : 0;
}

#ifdef __cplusplus
}
#endif

#endif /* REGJUMP_H */
