// Copyright (c) 2026 Soyo-Wind
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE or copy at https://www.boost.org/LICENSE_1_0.txt)

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "regjump.h"

/* ============================================================
 * 1. S式（セル）の表現
 * ============================================================ */
typedef enum {
    CELL_NIL = 0,
    CELL_INT,
    CELL_SYM,
    CELL_CONS,
    CELL_LAMBDA
} cell_type_t;

typedef struct cell cell_t;

struct cell {
    cell_type_t type;
    cell_t* forward; /* ★ GC時の転送先アドレス（重複コピー防止＆循環対応） */
    union {
        int64_t num;
        const char* sym;
        struct { cell_t* car; cell_t* cdr; } pair;
        struct { cell_t* params; cell_t* body; cell_t* env; } lam;
    } as;
};

/* メインセルヒープ（これだけのループでも数万セルあれば十分回る） */
#define MAX_CELLS 200000
static cell_t g_cells[MAX_CELLS];
static size_t g_cell_ptr = 0;
static size_t g_eval_base = 0; /* パース完了後のプログラム本体を保護する境界線 */

static rj_pingpong_t g_pp;
static rj_stack_t    g_kstack;

typedef struct {
    cell_t* expr;
    cell_t* env;
    rj_cont_t* cont;
} eval_ctx_t;

typedef struct {
    cell_t* data1;
    cell_t* data2;
    cell_t* env;
} frame_data_t;

#define FPOOL_SIZE (1024 * 1024 * 16)
static uint8_t* g_fpool = NULL;
static size_t   g_foffset = 0;

/* TCO時の生存セル避難用バッファ（To-Space） */
#define EVAC_CELLS MAX_CELLS
static cell_t g_evac[EVAC_CELLS];
static size_t g_evac_ptr = 0;
#define GC_STEP_THRESHOLD 32768
static size_t g_gc_threshold = GC_STEP_THRESHOLD;

static cell_t* NIL;
static cell_t* T_SYM;

/* シンボルインターンテーブル（登場したものだけ共有） */
#define MAX_SYMBOLS 512
static cell_t* g_sym_table[MAX_SYMBOLS];
static size_t  g_sym_count = 0;

/* 小さな整数キャッシュ（0〜255、必要な分だけ確保） */
#define SMALL_INT_MIN 0
#define SMALL_INT_MAX 255
static cell_t* g_small_ints[SMALL_INT_MAX - SMALL_INT_MIN + 1];

static inline cell_t* alloc_cell(cell_type_t type) {
    if (g_cell_ptr >= MAX_CELLS) {
        fprintf(stderr, "Out of cell memory\n");
        exit(1);
    }
    cell_t* c = &g_cells[g_cell_ptr++];
    c->type = type;
    c->forward = NULL; /* 初期化 */
    return c;
}

static inline cell_t* make_int(int64_t n) {
    if (n >= SMALL_INT_MIN && n <= SMALL_INT_MAX) {
        cell_t* cached = g_small_ints[n - SMALL_INT_MIN];
        if (cached) return cached;
        cell_t* c = alloc_cell(CELL_INT);
        c->as.num = n;
        g_small_ints[n - SMALL_INT_MIN] = c;
        return c;
    }
    cell_t* c = alloc_cell(CELL_INT);
    c->as.num = n;
    return c;
}

static char* rj_strdup(const char* s) {
    size_t len = strlen(s) + 1;
    char* copy = (char*)malloc(len);
    if (copy) memcpy(copy, s, len);
    return copy;
}

static cell_t* make_sym(const char* s) {
    if (strcmp(s, "nil") == 0) return NIL;
    if (strcmp(s, "t") == 0) return T_SYM;

    for (size_t i = 0; i < g_sym_count; i++) {
        if (strcmp(g_sym_table[i]->as.sym, s) == 0) {
            return g_sym_table[i];
        }
    }

    if (g_sym_count >= MAX_SYMBOLS) {
        fprintf(stderr, "Symbol table overflow\n");
        exit(1);
    }
    
    cell_t* c = alloc_cell(CELL_SYM);
    c->as.sym = rj_strdup(s);
    g_sym_table[g_sym_count++] = c;
    return c;
}

static inline cell_t* cons(cell_t* car, cell_t* cdr) {
    cell_t* c = alloc_cell(CELL_CONS);
    c->as.pair.car = car;
    c->as.pair.cdr = cdr;
    return c;
}

static inline cell_t* make_lambda(cell_t* params, cell_t* body, cell_t* env) {
    cell_t* c = alloc_cell(CELL_LAMBDA);
    c->as.lam.params = params;
    c->as.lam.body = body;
    c->as.lam.env = env;
    return c;
}

static inline cell_t* car(cell_t* c) { return (c && c->type == CELL_CONS) ? c->as.pair.car : NIL; }
static inline cell_t* cdr(cell_t* c) { return (c && c->type == CELL_CONS) ? c->as.pair.cdr : NIL; }

/* ============================================================
 * 2. 世代別ウォーターマーク回収（純Lisp専用・高速コピー回収）
 * ============================================================ */
static inline bool is_ephemeral(cell_t* c) {
    /* g_eval_base より後ろにあるセルだけが評価中に作られた回収対象 */
    return c >= &g_cells[g_eval_base] && c < &g_cells[g_cell_ptr];
}

static inline cell_t* evacuate(cell_t* c) {
    if (!c || !is_ephemeral(c)) return c;

    /* すでに避難済みならその転送先を即座に返す */
    if (c->forward != NULL) {
        return c->forward;
    }

    if (g_evac_ptr >= EVAC_CELLS) {
        fprintf(stderr, "GC evacuation buffer overflow\n");
        exit(1);
    }

    cell_t* dst = &g_evac[g_evac_ptr++];
    dst->type = c->type;
    dst->forward = NULL;
    dst->as = c->as;
    c->forward = dst;
    return dst;
}

static size_t g_gc_count = 0;
static void collect_garbage(rj_cont_t* k, cell_t** fn_root, cell_t** args_root) {
    g_gc_count++;
    g_evac_ptr = 0;
    size_t scan_idx = 0;

    /* 1. 現在の実行中の fn と args を避難 */
    if (fn_root)   *fn_root   = evacuate(*fn_root);
    if (args_root) *args_root = evacuate(*args_root);

    /* 2. 継続スタック(g_kstack)上の全フレームが持つセルもすべて避難 */
    for (rj_cont_t* cur = k; cur != NULL; cur = cur->prev) {
        if (cur->data != 0) {
            frame_data_t* fd = RJ_AS(frame_data_t*, cur->data);
            fd->data1 = evacuate(fd->data1);
            fd->data2 = evacuate(fd->data2);
            fd->env   = evacuate(fd->env);
        }
    }

    /* 2.5 評価中に作られたキャッシュ済み整数セルも避難 */
    for (int i = 0; i <= SMALL_INT_MAX - SMALL_INT_MIN; i++) {
        if (g_small_ints[i]) {
            g_small_ints[i] = evacuate(g_small_ints[i]);
        }
    }

    while (scan_idx < g_evac_ptr) {
        cell_t* cur = &g_evac[scan_idx++];
        if (cur->type == CELL_CONS) {
            cur->as.pair.car = evacuate(cur->as.pair.car);
            cur->as.pair.cdr = evacuate(cur->as.pair.cdr);
        } else if (cur->type == CELL_LAMBDA) {
            cur->as.lam.params = evacuate(cur->as.lam.params);
            cur->as.lam.body   = evacuate(cur->as.lam.body);
            cur->as.lam.env    = evacuate(cur->as.lam.env);
        }
    }

    size_t count = g_evac_ptr;
    g_cell_ptr = g_eval_base; /* ヒープを一気に巻き戻す */
    size_t next_thresh = count + GC_STEP_THRESHOLD;
    g_gc_threshold = (next_thresh < MAX_CELLS - g_eval_base) ? next_thresh : (MAX_CELLS - g_eval_base);
    if (count == 0) return;

    ptrdiff_t delta = &g_cells[g_eval_base] - &g_evac[0];
    memcpy(&g_cells[g_eval_base], &g_evac[0], count * sizeof(cell_t));
    g_cell_ptr += count;

    /* 書き戻したセル内のポインタを新アドレスへ補正 */
    for (size_t i = 0; i < count; i++) {
        cell_t* c = &g_cells[g_eval_base + i];
        if (c->type == CELL_CONS) {
            if (c->as.pair.car >= &g_evac[0] && c->as.pair.car < &g_evac[count])
                c->as.pair.car += delta;
            if (c->as.pair.cdr >= &g_evac[0] && c->as.pair.cdr < &g_evac[count])
                c->as.pair.cdr += delta;
        } else if (c->type == CELL_LAMBDA) {
            if (c->as.lam.params >= &g_evac[0] && c->as.lam.params < &g_evac[count])
                c->as.lam.params += delta;
            if (c->as.lam.body >= &g_evac[0] && c->as.lam.body < &g_evac[count])
                c->as.lam.body += delta;
            if (c->as.lam.env >= &g_evac[0] && c->as.lam.env < &g_evac[count])
                c->as.lam.env += delta;
        }
    }

    /* ルートポインタも新アドレスへ補正 */
    if (fn_root && *fn_root >= &g_evac[0] && *fn_root < &g_evac[count])
        *fn_root += delta;
    if (args_root && *args_root >= &g_evac[0] && *args_root < &g_evac[count])
        *args_root += delta;

    for (rj_cont_t* cur = k; cur != NULL; cur = cur->prev) {
        if (cur->data != 0) {
            frame_data_t* fd = RJ_AS(frame_data_t*, cur->data);
            if (fd->data1 >= &g_evac[0] && fd->data1 < &g_evac[count]) fd->data1 += delta;
            if (fd->data2 >= &g_evac[0] && fd->data2 < &g_evac[count]) fd->data2 += delta;
            if (fd->env   >= &g_evac[0] && fd->env   < &g_evac[count]) fd->env   += delta;
        }
    }

    for (int i = 0; i <= SMALL_INT_MAX - SMALL_INT_MIN; i++) {
        if (g_small_ints[i] >= &g_evac[0] && g_small_ints[i] < &g_evac[count]) {
            g_small_ints[i] += delta;
        }
    }
}

/* ============================================================
 * 3. 超ミニマル S式パーサ
 * ============================================================ */
static void skip_ws(const char** p) {
    while (**p) {
        if (isspace((unsigned char)**p)) (*p)++;
        else if (**p == ';') { while (**p && **p != '\n') (*p)++; }
        else break;
    }
}

static cell_t* parse_expr(const char** p);

static cell_t* parse_list(const char** p) {
    skip_ws(p);
    if (**p == ')') { (*p)++; return NIL; }
    if (**p == '\0') return NIL;
    cell_t* head = parse_expr(p);
    cell_t* tail = parse_list(p);
    return cons(head, tail);
}

static cell_t* parse_expr(const char** p) {
    skip_ws(p);
    if (**p == '\0') return NIL;
    if (**p == '(') {
        (*p)++;
        return parse_list(p);
    }
    if (**p == '\'') {
        (*p)++;
        return cons(make_sym("quote"), cons(parse_expr(p), NIL));
    }
    char buf[128];
    size_t i = 0;
    while (**p && !isspace((unsigned char)**p) && **p != '(' && **p != ')' && i < 127) {
        buf[i++] = *(*p)++;
    }
    buf[i] = '\0';
    char* end;
    long long val = strtoll(buf, &end, 10);
    if (*buf != '\0' && *end == '\0') return make_int(val);
    return make_sym(buf);
}

/* ============================================================
 * 4. REGJUMP 2.0 Ping-Pong アリーナ & スタックレス評価器
 * ============================================================ */


#define JUMP_EVAL(next_expr, next_env, next_cont)                          \
    do {                                                                   \
        eval_ctx_t* _ctx = (eval_ctx_t*)rj_pingpong_alloc(                 \
            &g_pp, sizeof(eval_ctx_t));                                    \
            if (!_ctx) {                                                   \
                fprintf(stderr, "Ping-pong arena allocation failed\n");    \
                exit(1);                                                   \
            }                                                              \
        _ctx->expr = (next_expr);                                          \
        _ctx->env  = (next_env);                                           \
        _ctx->cont = (next_cont);                                          \
        RJ_JUMP_WIPE(rj_func(lisp_eval), RJ_PTR(_ctx), &g_pp);             \
    } while (0)

/* lisp_apply へフレームを積まずに直接ジャンプ */
#define JUMP_APPLY(target_fn, target_args, next_cont)                      \
    do {                                                                   \
        eval_ctx_t* _ctx = (eval_ctx_t*)rj_pingpong_alloc(                 \
            &g_pp, sizeof(eval_ctx_t));                                    \
        if (!_ctx) {                                                       \
            fprintf(stderr, "Ping-pong arena allocation failed\n");        \
            exit(1);                                                       \
        }                                                                  \
        _ctx->expr = (target_fn);                                          \
        _ctx->env  = (target_args);                                        \
        _ctx->cont = (next_cont);                                          \
        RJ_JUMP_WIPE(rj_func(lisp_apply), RJ_PTR(_ctx), &g_pp);            \
    } while (0)

static inline rj_cont_t* push_frame(rj_fn_t next_fn, rj_cont_t* prev, cell_t* d1, cell_t* d2, cell_t* env) {
    if (!g_fpool || g_foffset + sizeof(frame_data_t) > FPOOL_SIZE) {
        fprintf(stderr, "Frame pool overflow\n");
        exit(1);
    }
    frame_data_t* fd = (frame_data_t*)(g_fpool + g_foffset);
    g_foffset += sizeof(frame_data_t);
    fd->data1 = d1;
    fd->data2 = d2;
    fd->env   = env;
    rj_cont_t* k = rj_cont_push(&g_kstack, next_fn, prev, RJ_PTR(fd));
    if (!k) {
        fprintf(stderr, "Continuation stack overflow\n");
        exit(1);
    }
    return k;
}

static inline frame_data_t pop_frame(rj_cont_t** cont) {
    rj_cont_t* cur = *cont;
    if (!cur || g_foffset < sizeof(frame_data_t)) {
        fprintf(stderr, "Frame pool underflow\n");
        exit(1);
    }
    frame_data_t fd = *RJ_AS(frame_data_t*, cur->data);
    g_foffset -= sizeof(frame_data_t);
    *cont = rj_cont_pop(&g_kstack, cur);
    return fd;
}

static cell_t* env_lookup(cell_t* sym, cell_t* env) {
    while (env != NIL) {
        cell_t* binding = car(env);
        if (car(binding)->type == CELL_SYM && strcmp(car(binding)->as.sym, sym->as.sym) == 0) {
            return cdr(binding);
        }
        env = cdr(env);
    }
    return sym;
}

static cell_t* env_bind(cell_t* params, cell_t* args, cell_t* env) {
    while (params != NIL && args != NIL) {
        env = cons(cons(car(params), car(args)), env);
        params = cdr(params);
        args = cdr(args);
    }
    return env;
}

rj_word_t lisp_eval(rj_word_t arg1, rj_word_t arg2);
rj_word_t k_if_cond(rj_word_t val, rj_word_t cont_w);
rj_word_t k_eval_fn(rj_word_t fn_val, rj_word_t cont_w);
rj_word_t k_eval_args(rj_word_t arg_val, rj_word_t cont_w);
rj_word_t lisp_apply(rj_word_t arg1, rj_word_t arg2);
rj_word_t k_halt(rj_word_t val, rj_word_t unused);

#define RETURN_VAL(val, cont_ptr) \
    RJ_JUMP_FN((cont_ptr)->next_fn, RJ_PTR(val), RJ_PTR(cont_ptr))

rj_word_t lisp_eval(rj_word_t arg1, rj_word_t arg2) {
    (void)arg2;
    eval_ctx_t* ctx = RJ_AS(eval_ctx_t*, arg1);
    cell_t* e       = ctx->expr;
    cell_t* env     = ctx->env;
    rj_cont_t* k    = ctx->cont;

    if ((g_cell_ptr - g_eval_base) > g_gc_threshold) {
        collect_garbage(k, &e, &env);
    }
    if (e == NIL || e == T_SYM || e->type == CELL_INT || e->type == CELL_LAMBDA) {
        RETURN_VAL(e, k);
    }
    if (e->type == CELL_SYM) {
        RETURN_VAL(env_lookup(e, env), k);
    }

    cell_t* op   = car(e);
    cell_t* args = cdr(e);

    if (op->type == CELL_SYM) {
        if (strcmp(op->as.sym, "quote") == 0) {
            RETURN_VAL(car(args), k);
        }
        if (strcmp(op->as.sym, "if") == 0) {
            rj_cont_t* next_k = push_frame(k_if_cond, k, car(cdr(args)), car(cdr(cdr(args))), env);
            JUMP_EVAL(car(args), env, next_k);
        }
        if (strcmp(op->as.sym, "lambda") == 0) {
            RETURN_VAL(make_lambda(car(args), car(cdr(args)), env), k);
        }
        if (strcmp(op->as.sym, "label") == 0) {
            cell_t* name = car(args);
            cell_t* lam_expr = car(cdr(args));
            cell_t* lam = make_lambda(car(cdr(lam_expr)), car(cdr(cdr(lam_expr))), env);
            lam->as.lam.env = cons(cons(name, lam), env);
            RETURN_VAL(lam, k);
        }
    }

    rj_cont_t* next_k = push_frame(k_eval_fn, k, args, NIL, env);
    JUMP_EVAL(op, env, next_k);
}

rj_word_t k_if_cond(rj_word_t val, rj_word_t cont_w) {
    cell_t* cond_val = RJ_AS(cell_t*, val);
    rj_cont_t* k = RJ_AS(rj_cont_t*, cont_w);
    frame_data_t fd = pop_frame(&k);

    cell_t* branch = (cond_val != NIL) ? fd.data1 : fd.data2;
    JUMP_EVAL(branch, fd.env, k);
}

rj_word_t k_eval_fn(rj_word_t fn_val, rj_word_t cont_w) {
    cell_t* fn = RJ_AS(cell_t*, fn_val);
    rj_cont_t* k = RJ_AS(rj_cont_t*, cont_w);
    frame_data_t fd = pop_frame(&k);

    if (fd.data1 == NIL) {
        JUMP_APPLY(fn, NIL, k);
    }

    rj_cont_t* next_k = push_frame(k_eval_args, k, cons(fn, NIL), cdr(fd.data1), fd.env);
    JUMP_EVAL(car(fd.data1), fd.env, next_k);
}

rj_word_t k_eval_args(rj_word_t arg_val, rj_word_t cont_w) {
    cell_t* val = RJ_AS(cell_t*, arg_val);
    rj_cont_t* k = RJ_AS(rj_cont_t*, cont_w);
    frame_data_t fd = pop_frame(&k);

    /* state の構造: (fn . (head . tail)) または初期状態 (fn . nil) */
    cell_t* state     = fd.data1;
    cell_t* fn        = car(state);
    cell_t* head_tail = cdr(state);
    cell_t* rem       = fd.data2;
    cell_t* node      = cons(val, NIL);
    cell_t* args_head;

    if (head_tail == NIL) {
        args_head = node;
        head_tail = cons(node, node);
        state->as.pair.cdr = head_tail;
    } else {
        args_head = car(head_tail);
        cell_t* tail = cdr(head_tail);
        tail->as.pair.cdr = node;
        head_tail->as.pair.cdr = node;
    }

    if (rem != NIL) {
        rj_cont_t* next_k = push_frame(k_eval_args, k, state, cdr(rem), fd.env);
        JUMP_EVAL(car(rem), fd.env, next_k);
    }

    JUMP_APPLY(fn, args_head, k);
}

rj_word_t lisp_apply(rj_word_t arg1, rj_word_t arg2) {
    (void)arg2;
    eval_ctx_t* ctx = RJ_AS(eval_ctx_t*, arg1);
    cell_t* fn   = ctx->expr;
    cell_t* args = ctx->env;
    rj_cont_t* k = ctx->cont;

    if (fn->type == CELL_SYM) {
        const char* s = fn->as.sym;
        cell_t* a1 = car(args);
        cell_t* a2 = car(cdr(args));

        if (strcmp(s, "car") == 0) {
            if (a1 != NIL && a1->type != CELL_CONS) {
                fprintf(stderr, "Type error: 'car' expects a list or nil\n");
                exit(1);
            }
            RETURN_VAL(car(a1), k);
        }
        if (strcmp(s, "cdr") == 0) {
            if (a1 != NIL && a1->type != CELL_CONS) {
                fprintf(stderr, "Type error: 'cdr' expects a list or nil\n");
                exit(1);
            }
            RETURN_VAL(cdr(a1), k);
        }
        if (strcmp(s, "cons") == 0) RETURN_VAL(cons(a1, a2), k);
        if (strcmp(s, "atom") == 0) RETURN_VAL((a1->type != CELL_CONS) ? T_SYM : NIL, k);
        if (strcmp(s, "eq") == 0) {
            bool eq = (a1 == a2) ||
                      (a1->type == CELL_INT && a2->type == CELL_INT && a1->as.num == a2->as.num) ||
                      (a1->type == CELL_SYM && a2->type == CELL_SYM && strcmp(a1->as.sym, a2->as.sym) == 0);
            RETURN_VAL(eq ? T_SYM : NIL, k);
        }
        if (strcmp(s, "+") == 0 || strcmp(s, "-") == 0 || strcmp(s, "*") == 0) {
            if (a1->type != CELL_INT || a2->type != CELL_INT) {
                fprintf(stderr, "Type error: '%s' expects integers\n", s);
                exit(1);
            }
            int64_t r = 0;
            if (s[0] == '+')      r = a1->as.num + a2->as.num;
            else if (s[0] == '-') r = a1->as.num - a2->as.num;
            else                  r = a1->as.num * a2->as.num;
            RETURN_VAL(make_int(r), k);
        }
    }

    if (fn->type == CELL_LAMBDA) {
        cell_t* new_env = env_bind(fn->as.lam.params, args, fn->as.lam.env);
        JUMP_EVAL(fn->as.lam.body, new_env, k);
    }

    RETURN_VAL(NIL, k);
}

rj_word_t k_halt(rj_word_t val, rj_word_t cont_w) {
    rj_cont_t* k = RJ_AS(rj_cont_t*, cont_w);
    rj_cont_pop(&g_kstack, k);
    return val;
}

/* ============================================================
 * 5. プリティプリンタ & 実行
 * ============================================================ */
static void print_cell(cell_t* c) {
    if (!c || c == NIL) { printf("nil"); return; }
    if (c == T_SYM)     { printf("t"); return; }
    switch (c->type) {
        case CELL_INT: printf("%lld", (long long)c->as.num); break;
        case CELL_SYM: printf("%s", c->as.sym); break;
        case CELL_LAMBDA: printf("<lambda>"); break;
        case CELL_CONS:
            printf("(");
            print_cell(car(c));
            cell_t* cur = cdr(c);
            while (cur != NIL && cur->type == CELL_CONS) {
                printf(" ");
                print_cell(car(cur));
                cur = cdr(cur);
            }
            if (cur != NIL) { printf(" . "); print_cell(cur); }
            printf(")");
            break;
        default: break;
    }
}

static cell_t* run_lisp(const char* code) {
    const char* p = code;
    cell_t* expr = parse_expr(&p);

    /* パース完了時点をウォーターマークとして記録（プログラムコード自体は保護） */
    g_eval_base = g_cell_ptr;

    rj_pingpong_reset(&g_pp);
    rj_cont_t* halt_k = rj_cont_push(&g_kstack, k_halt, NULL, 0);

    eval_ctx_t* init_ctx = (eval_ctx_t*)rj_pingpong_alloc(&g_pp, sizeof(eval_ctx_t));
    if (!init_ctx) {
        fprintf(stderr, "Failed to allocate initial context\n");
        exit(1);
    }
    init_ctx->expr = expr;
    init_ctx->env  = NIL;
    init_ctx->cont = halt_k;

    rj_word_t res = lisp_eval(RJ_PTR(init_ctx), RJ_PTR(&g_pp));
    return RJ_AS(cell_t*, res);
}

char *read_stdin_all(size_t *out_len) {
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;

    for (;;) {
        if (len + 1 >= cap) {
            size_t new_cap = cap * 2;
            char *tmp = realloc(buf, new_cap);
            if (!tmp) {
                free(buf);
                return NULL;
            }
            buf = tmp;
            cap = new_cap;
        }

        size_t n = fread(buf + len, 1, cap - len - 1, stdin);
        len += n;

        if (n == 0) {
            if (ferror(stdin)) {
                free(buf);
                return NULL;
            }
            break; // EOF
        }
    }

    buf[len] = '\0';
    if (out_len) *out_len = len;
    return buf;
}

int main(void) {
    NIL = alloc_cell(CELL_NIL);
    T_SYM = alloc_cell(CELL_SYM);
    T_SYM->as.sym = "t";

    rj_pingpong_init(&g_pp);
    rj_stack_init(&g_kstack, 1024 * 1024 * 16);
    g_fpool = (uint8_t*)malloc(FPOOL_SIZE);

    size_t len = 0;
    char *prog = read_stdin_all(&len);
    if (!prog) {
        perror("read_stdin_all");
        return 1;
    }
    print_cell(run_lisp(prog));
    printf(" (cells used %zu, base %zu, gc %zu)\n", g_cell_ptr, g_eval_base, g_gc_count);
    free(prog);
    free(g_fpool);
    rj_stack_free(&g_kstack);
    return 0;
}
