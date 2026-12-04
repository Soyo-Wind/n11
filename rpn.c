#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "regjump.h"

#define MAX_TOKENS 256
#define STACK_SIZE 256

// VMの状態管理構造体
typedef struct {
    char* tokens[MAX_TOKENS];
    size_t count;
    size_t pc; // プログラムカウンタ（現在のトークン位置）

    int64_t stack[STACK_SIZE];
    size_t sp; // データスタックポインタ

    int error; // 0: 正常, 1: エラー
} rpn_vm_t;

// 各ハンドラのプロトタイプ宣言（すべて rj_fn_t シグネチャ）
static rj_word_t step_dispatch(rj_word_t vm_ptr, rj_word_t unused);
static rj_word_t op_push(rj_word_t vm_ptr, rj_word_t val);
static rj_word_t op_add(rj_word_t vm_ptr, rj_word_t unused);
static rj_word_t op_sub(rj_word_t vm_ptr, rj_word_t unused);
static rj_word_t op_mul(rj_word_t vm_ptr, rj_word_t unused);
static rj_word_t op_div(rj_word_t vm_ptr, rj_word_t unused);
static rj_word_t step_halt(rj_word_t vm_ptr, rj_word_t unused);

// 1. ディスパッチャ：次のトークンを見て適切な関数へジャンプ
static rj_word_t step_dispatch(rj_word_t vm_ptr, rj_word_t unused) {
    (void)unused;
    rpn_vm_t* vm = RJ_AS(rpn_vm_t*, vm_ptr);

    if (vm->error || vm->pc >= vm->count) {
        RJ_JUMP_FN(step_halt, vm_ptr, 0);
    }

    const char* tok = vm->tokens[vm->pc++];

    // 演算子の判定とジャンプ
    if (strcmp(tok, "+") == 0) RJ_JUMP_FN(op_add, vm_ptr, 0);
    if (strcmp(tok, "-") == 0) RJ_JUMP_FN(op_sub, vm_ptr, 0);
    if (strcmp(tok, "*") == 0) RJ_JUMP_FN(op_mul, vm_ptr, 0);
    if (strcmp(tok, "/") == 0) RJ_JUMP_FN(op_div, vm_ptr, 0);

    // 数値のパース（負数対応）
    char* endptr;
    int64_t val = strtoll(tok, &endptr, 10);
    if (*endptr == '\0') {
        RJ_JUMP_FN(op_push, vm_ptr, (rj_word_t)val);
    }

    // 不正なトークン
    fprintf(stderr, "Error: Unknown token '%s'\n", tok);
    vm->error = 1;
    RJ_JUMP_FN(step_halt, vm_ptr, 0);
}

// 2. 数値プッシュ処理
static rj_word_t op_push(rj_word_t vm_ptr, rj_word_t val) {
    rpn_vm_t* vm = RJ_AS(rpn_vm_t*, vm_ptr);
    if (vm->sp >= STACK_SIZE) {
        fprintf(stderr, "Error: Stack overflow\n");
        vm->error = 1;
        RJ_JUMP_FN(step_halt, vm_ptr, 0);
    }
    vm->stack[vm->sp++] = (int64_t)val;
    RJ_JUMP_FN(step_dispatch, vm_ptr, 0);
}

// 3. 四則演算ハンドラ
#define DEFINE_BINOP(name, op)                                      \
static rj_word_t name(rj_word_t vm_ptr, rj_word_t unused) {         \
    (void)unused;                                                   \
    rpn_vm_t* vm = RJ_AS(rpn_vm_t*, vm_ptr);                        \
    if (vm->sp < 2) {                                               \
        fprintf(stderr, "Error: Stack underflow\n");                \
        vm->error = 1;                                              \
        RJ_JUMP_FN(step_halt, vm_ptr, 0);                           \
    }                                                               \
    int64_t b = vm->stack[--vm->sp];                                \
    int64_t a = vm->stack[--vm->sp];                                \
    if (#op[0] == '/' && b == 0) {                                  \
        fprintf(stderr, "Error: Division by zero\n");               \
        vm->error = 1;                                              \
        RJ_JUMP_FN(step_halt, vm_ptr, 0);                           \
    }                                                               \
    vm->stack[vm->sp++] = a op b;                                   \
    RJ_JUMP_FN(step_dispatch, vm_ptr, 0);                           \
}

DEFINE_BINOP(op_add, +)
DEFINE_BINOP(op_sub, -)
DEFINE_BINOP(op_mul, *)
DEFINE_BINOP(op_div, /)

// 4. 終了処理：最終結果を rj_word_t として返す
static rj_word_t step_halt(rj_word_t vm_ptr, rj_word_t unused) {
    (void)unused;
    rpn_vm_t* vm = RJ_AS(rpn_vm_t*, vm_ptr);
    if (vm->error) return 0;
    if (vm->sp != 1) {
        fprintf(stderr, "Error: Invalid expression (remaining items: %zu)\n", vm->sp);
        vm->error = 1;
        return 0;
    }
    return (rj_word_t)vm->stack[0];
}

int main(void) {
    // テスト式: (3 + 4) * 2 - 7 = 7
    char input[] = "3 4 + 2 * 7 -";
    rpn_vm_t vm = {0};

    // スペース区切りでトークン化
    char* p = strtok(input, " \t\r\n");
    while (p && vm.count < MAX_TOKENS) {
        vm.tokens[vm.count++] = p;
        p = strtok(NULL, " \t\r\n");
    }

    // 実行開始
    rj_word_t res = step_dispatch(RJ_PTR(&vm), 0);

    if (!vm.error) {
        printf("Result: %lld\n", (long long)(int64_t)res);
    }
    return vm.error;
}
