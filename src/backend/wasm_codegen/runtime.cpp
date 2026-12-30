// The WebAssembly backend's linear-memory runtime, kept verbatim: each
// function group is included in a module only when the code uses it.
#include "backend/wasm_codegen.h"

#include "base/text.h"

namespace azora {

// The heap is a table of free-list heads followed by blocks. A block is an
// 8-byte header - its size class, then a live/free tag - and a payload of
// `1 << class` bytes, so every payload is 8-aligned. `__alloc` reuses a freed
// block of the same class (zeroing it, as fresh memory is) or takes new
// memory, growing it when needed. `__free` accepts null and a constant, which
// lies below the heap, and traps on a pointer whose block is not live: a double
// purge, an interior pointer or memory the allocator never handed out. A text
// may have several owners: how many besides the first is counted above the size
// class, and `__free` is then one owner less. A block of values that `__holds`
// was told of has a flag there, and above it what they are: `__free` destroys
// them with it. Exhaustion traps like LLVM's abort.
const std::string& wasmAllocatorRuntime() {
    static const std::string text = std::string(R"WAT(
  (func $__heap_take (param $bytes i32) (result i32)
    (local $p i32) (local $end i64) (local $have i64)
    (local.set $p (global.get $__heap))
    (local.set $end (i64.add (i64.extend_i32_u (local.get $p)) (i64.extend_i32_u (local.get $bytes))))
    (if (i64.ge_u (local.get $end) (i64.const 4294967296)) (then unreachable))
    (local.set $have (i64.shl (i64.extend_i32_u (memory.size)) (i64.const 16)))
    (if (i64.gt_u (local.get $end) (local.get $have))
      (then
        (if (i32.eq
              (memory.grow (i32.wrap_i64 (i64.shr_u (i64.add (i64.sub (local.get $end) (local.get $have)) (i64.const 65535)) (i64.const 16))))
              (i32.const -1))
          (then unreachable))))
    (global.set $__heap (i32.wrap_i64 (local.get $end)))
    (local.get $p))
  (func $__alloc (param $size i32) (result i32)
    (local $class i32) (local $head i32) (local $block i32)
    (if (i32.gt_u (local.get $size) (i32.const )WAT") +
        str(WASM_MAX_ALLOC) +
        R"WAT()) (then unreachable))
    (local.set $class (i32.const )WAT" +
        str(WASM_MIN_CLASS) +
        R"WAT())
    (if (i32.gt_u (local.get $size) (i32.const )WAT" +
        str(1 << WASM_MIN_CLASS) +
        R"WAT())
      (then (local.set $class (i32.sub (i32.const 32) (i32.clz (i32.sub (local.get $size) (i32.const 1)))))))
    (local.set $head (i32.add (global.get $__free_lists) (i32.shl (local.get $class) (i32.const 2))))
    (local.set $block (i32.load (local.get $head)))
    (if (local.get $block)
      (then
        (i32.store (local.get $head) (i32.load offset=8 (local.get $block)))
        (memory.fill (i32.add (local.get $block) (i32.const 8)) (i32.const 0) (local.get $size)))
      (else
        (local.set $block (call $__heap_take (i32.add (i32.const 8) (i32.shl (i32.const 1) (local.get $class)))))))
    (i32.store (local.get $block) (local.get $class))
    (i32.store offset=4 (local.get $block) (i32.const )WAT" +
        str(WASM_BLOCK_LIVE) +
        R"WAT())
    (i32.add (local.get $block) (i32.const 8)))
  (func $__free (param $p i32)
    (local $block i32) (local $class i32) (local $head i32)
    (if (i32.lt_u (local.get $p) (global.get $__free_lists)) (then (return)))
    (if (i32.or
          (i32.or
            (i32.lt_u (local.get $p) (i32.add (global.get $__free_lists) (i32.const )WAT" +
        str(WASM_FREE_LIST_BYTES + 8) +
        R"WAT()))
            (i32.ge_u (local.get $p) (global.get $__heap)))
          (i32.and (local.get $p) (i32.const 7)))
      (then unreachable))
    (local.set $block (i32.sub (local.get $p) (i32.const 8)))
    (if (i32.ne (i32.load offset=4 (local.get $block)) (i32.const )WAT" +
        str(WASM_BLOCK_LIVE) +
        R"WAT()) (then unreachable))
    (local.set $class (i32.load (local.get $block)))
    (if (i32.gt_u (local.get $class) (i32.const 255))
      (then
        (if (i32.eqz (i32.and (local.get $class) (i32.const )WAT" +
        str(WASM_BLOCK_HOLDS) +
        R"WAT()))
          (then (i32.store (local.get $block) (i32.sub (local.get $class) (i32.const 256))) (return)))
        (call $__drop_elements (i32.shr_u (local.get $class) (i32.const 8)) (local.get $p))
        (local.set $class (i32.and (local.get $class) (i32.const 31)))
        (i32.store (local.get $block) (local.get $class))))
    (local.set $class (i32.and (local.get $class) (i32.const )WAT" +
        str(~WASM_ARRAY_EIGHT) +
        R"WAT()))
    (if (i32.or (i32.lt_u (local.get $class) (i32.const )WAT" +
        str(WASM_MIN_CLASS) +
        R"WAT()) (i32.gt_u (local.get $class) (i32.const )WAT" +
        str(WASM_MAX_CLASS) +
        R"WAT()))
      (then unreachable))
    (i32.store offset=4 (local.get $block) (i32.const )WAT" +
        str(WASM_BLOCK_FREE) +
        R"WAT())
    (local.set $head (i32.add (global.get $__free_lists) (i32.shl (local.get $class) (i32.const 2))))
    (i32.store (local.get $p) (i32.load (local.get $head)))
    (i32.store (local.get $head) (local.get $block)))
  (func $__block_bytes (param $p i32) (result i32)
    (i32.shl (i32.const 1) (i32.and (i32.load (i32.sub (local.get $p) (i32.const 8))) (i32.const 31))))
  (func $__holds (param $p i32) (param $kind i32)
    (local $block i32)
    (if (i32.lt_u (local.get $p) (global.get $__free_lists)) (then (return)))
    (local.set $block (i32.sub (local.get $p) (i32.const 8)))
    (if (i32.ne (i32.load offset=4 (local.get $block)) (i32.const )WAT" +
        str(WASM_BLOCK_LIVE) +
        R"WAT()) (then (return)))
    (i32.store (local.get $block)
      (i32.or
        (i32.and (i32.load (local.get $block)) (i32.const )WAT" +
        str(31 | WASM_ARRAY_EIGHT) +
        R"WAT())
        (i32.or (i32.const )WAT" +
        str(WASM_BLOCK_HOLDS) +
        R"WAT() (i32.shl (local.get $kind) (i32.const 8))))))
  (func $__holds_as (param $p i32) (param $old i32) (result i32)
    (local $held i32)
    (if (i32.ge_u (local.get $old) (global.get $__free_lists))
      (then
        (local.set $held (i32.load (i32.sub (local.get $old) (i32.const 8))))
        (if (i32.and
              (i32.eq (i32.load (i32.sub (local.get $old) (i32.const 4))) (i32.const )WAT" +
        str(WASM_BLOCK_LIVE) +
        R"WAT())
              (i32.eq (i32.and (local.get $held) (i32.const )WAT" +
        str(WASM_BLOCK_HOLDS) +
        R"WAT()) (i32.const )WAT" +
        str(WASM_BLOCK_HOLDS) +
        R"WAT()))
          (then (call $__holds (local.get $p) (i32.shr_u (local.get $held) (i32.const 8)))))))
    (local.get $p))
  (func $__array_alloc (param $count i32) (param $stride i32) (result i32)
    (local $p i32) (local $block i32)
    (if (i32.gt_u (local.get $count) (i32.div_u (i32.const )WAT" +
        str(WASM_MAX_ALLOC - 4) +
        R"WAT() (local.get $stride))) (then unreachable))
    (local.set $p (call $__alloc (i32.add (i32.const 4) (i32.mul (local.get $count) (local.get $stride)))))
    (if (i32.eq (local.get $stride) (i32.const 8)) (then
      (local.set $block (i32.sub (local.get $p) (i32.const 8)))
      (i32.store (local.get $block) (i32.or (i32.load (local.get $block)) (i32.const )WAT" +
        str(WASM_ARRAY_EIGHT) +
        R"WAT()))))
    (i32.store (local.get $p) (local.get $count))
    (local.get $p))
  (func $__array_stride (param $p i32) (result i32)
    (if (i32.lt_u (local.get $p) (global.get $__free_lists)) (then (return (i32.const 4))))
    (select (i32.const 8) (i32.const 4) (i32.and (i32.load (i32.sub (local.get $p) (i32.const 8))) (i32.const )WAT" +
        str(WASM_ARRAY_EIGHT) +
        R"WAT())))
  (func $__alloc_buffer (param $count i32) (param $stride i32) (result i32)
    (local $bytes i32) (local $p i32)
    (if (i32.gt_u (local.get $count) (i32.div_u (i32.const )WAT" +
        str(WASM_MAX_ALLOC) +
        R"WAT() (local.get $stride)))
      (then unreachable))
    (local.set $bytes (i32.mul (local.get $count) (local.get $stride)))
    (local.set $p (call $__alloc (local.get $bytes)))
    (memory.fill (i32.add (local.get $p) (local.get $bytes)) (i32.const 0) (i32.sub (call $__block_bytes (local.get $p)) (local.get $bytes)))
    (local.get $p))
)WAT";
    return text;
}

// A dynamic array is a length followed by slots. Reuse the size class until
// the next slot would exceed it. Move the descriptor with the slots and clear
// the old length before free so a generic block cannot drop transferred data.
const std::string& wasmArrayGrowth() {
    static const std::string text = R"WAT(
  (func $__array_room (param $old i32) (param $stride i32) (result i32)
    (local $length i32) (local $used i32) (local $bytes i32) (local $new i32)
    (local.set $length (i32.load (local.get $old)))
    (if (i32.ge_u (local.get $length) (i32.div_u (i32.const )WAT" + str(WASM_MAX_ALLOC - 4) + R"WAT() (local.get $stride)))
      (then unreachable))
    (local.set $used (i32.add (i32.const 4) (i32.mul (local.get $length) (local.get $stride))))
    (local.set $bytes (i32.add (local.get $used) (local.get $stride)))
    (if (i32.le_u (local.get $bytes) (call $__block_bytes (local.get $old))) (then (return (local.get $old))))
    (local.set $new (call $__holds_as (call $__array_alloc (i32.add (local.get $length) (i32.const 1)) (local.get $stride)) (local.get $old)))
    (memory.copy (local.get $new) (local.get $old) (local.get $used))
    (i32.store (local.get $old) (i32.const 0))
    (call $__free (local.get $old))
    (local.get $new))
)WAT";
    return text;
}

// The list of what a function reached that runs as it ends: `__defer` puts a
// block with [code] before [list], `__defer_drop` takes out the ones the end of
// a block of the program made needless, those with an odd code, back to the one
// with the code [last] or to [mark]. Both answer the list as it is then.
const std::string& wasmDeferRuntime() {
    static const std::string text = R"WAT(
  (func $__defer (param $list i32) (param $code i32) (param $size i32) (result i32)
    (local $node i32)
    (local.set $node (call $__alloc (local.get $size)))
    (i32.store (local.get $node) (local.get $list))
    (i32.store offset=4 (local.get $node) (local.get $code))
    (local.get $node))
  (func $__defer_drop (param $list i32) (param $mark i32) (param $last i32) (result i32)
    (local $node i32) (local $next i32) (local $from i32)
    (local.set $node (local.get $list))
    (block $done
      (loop $look
        (br_if $done (i32.eq (local.get $node) (local.get $mark)))
        (br_if $done (i32.eq (i32.load offset=4 (local.get $node)) (local.get $last)))
        (local.set $next (i32.load (local.get $node)))
        (if (i32.and (i32.load offset=4 (local.get $node)) (i32.const 1))
          (then
            (if (local.get $from)
              (then (i32.store (local.get $from) (local.get $next)))
              (else (local.set $list (local.get $next))))
            (call $__free (local.get $node)))
          (else (local.set $from (local.get $node))))
        (local.set $node (local.get $next))
        (br $look)))
    (local.get $list))
)WAT";
    return text;
}

std::string wasmHeapGlobals(int32_t heapBase) {
    return "  (global $__free_lists i32 (i32.const " + str(heapBase) + "))\n" +
           "  (global $__heap (mut i32) (i32.const " + str(heapBase + WASM_FREE_LIST_BYTES) + "))\n";
}

/**
 * A host's `String` as one Azora owns: a fresh length-prefixed copy. A
 * `String` is never null, so a host that answers 0 traps.
 */
// static
const std::string& WasmCodegen::rtOwnForeign() {
    static const std::string text = R"WAT(
  (func $__str_own_foreign (param $s i32) (result i32)
    (local $len i32) (local $p i32)
    (if (i32.eqz (local.get $s)) (then unreachable))
    (local.set $len (i32.load (local.get $s)))
    (local.set $p (call $__alloc (i32.add (i32.const 4) (local.get $len))))
    (i32.store (local.get $p) (local.get $len))
    (memory.copy (i32.add (local.get $p) (i32.const 4)) (i32.add (local.get $s) (i32.const 4)) (local.get $len))
    (local.get $p))
)WAT";
    return text;
}

/** One owner of a text more, and that text. A constant, or none, needs no owner: those lie below the heap. */
// static
const std::string& WasmCodegen::rtTextKeep() {
    static const std::string text = R"WAT(
  (func $__text_keep (param $s i32) (result i32)
    (local $block i32)
    (if (i32.ge_u (local.get $s) (global.get $__free_lists))
      (then
        (local.set $block (i32.sub (local.get $s) (i32.const 8)))
        (i32.store (local.get $block) (i32.add (i32.load (local.get $block)) (i32.const 256)))))
    (local.get $s))
)WAT";
    return text;
}

// static
const std::string& WasmCodegen::rtConcat() {
    static const std::string text = R"WAT(
  (func $__str_concat (param $a i32) (param $b i32) (result i32)
    (local $la i32) (local $lb i32) (local $p i32)
    (local.set $la (i32.load (local.get $a)))
    (local.set $lb (i32.load (local.get $b)))
    (local.set $p (call $__alloc (i32.add (i32.const 4) (i32.add (local.get $la) (local.get $lb)))))
    (i32.store (local.get $p) (i32.add (local.get $la) (local.get $lb)))
    (memory.copy (i32.add (local.get $p) (i32.const 4)) (i32.add (local.get $a) (i32.const 4)) (local.get $la))
    (memory.copy (i32.add (local.get $p) (i32.add (i32.const 4) (local.get $la))) (i32.add (local.get $b) (i32.const 4)) (local.get $lb))
    (local.get $p))
)WAT";
    return text;
}

/** 64-bit FNV-1a over a string's bytes; the interpreter and LLVM use the same. */
// static
const std::string& WasmCodegen::rtStrHash() {
    static const std::string text = R"WAT(
  (func $__str_hash (param $s i32) (result i64)
    (local $h i64) (local $i i32) (local $n i32)
    (local.set $h (i64.const -3750763034362895579))
    (local.set $n (i32.load (local.get $s)))
    (local.set $i (i32.const 0))
    (block $d (loop $l
      (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
      (local.set $h (i64.mul
        (i64.xor (local.get $h) (i64.extend_i32_u (i32.load8_u (i32.add (i32.add (local.get $s) (i32.const 4)) (local.get $i)))))
        (i64.const 1099511628211)))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $l)))
    (local.get $h))
)WAT";
    return text;
}

/**
 * -1, 0 or 1: [a] before, equal to or after [b] by code point. UTF-8
 * keeps code point order byte by byte, so the first differing byte (as
 * unsigned) decides, and a proper prefix comes first.
 */
// static
const std::string& WasmCodegen::rtStrCmp() {
    static const std::string text = R"WAT(
  (func $__str_cmp (param $a i32) (param $b i32) (result i32)
    (local $la i32) (local $lb i32) (local $i i32) (local $x i32) (local $y i32)
    (local.set $la (i32.load (local.get $a)))
    (local.set $lb (i32.load (local.get $b)))
    (local.set $i (i32.const 0))
    (block $c (loop $l
      (br_if $c (i32.ge_s (local.get $i) (local.get $la)))
      (br_if $c (i32.ge_s (local.get $i) (local.get $lb)))
      (local.set $x (i32.load8_u (i32.add (i32.add (local.get $a) (i32.const 4)) (local.get $i))))
      (local.set $y (i32.load8_u (i32.add (i32.add (local.get $b) (i32.const 4)) (local.get $i))))
      (if (i32.lt_u (local.get $x) (local.get $y)) (then (return (i32.const -1))))
      (if (i32.gt_u (local.get $x) (local.get $y)) (then (return (i32.const 1))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $l)))
    (if (i32.lt_s (local.get $la) (local.get $lb)) (then (return (i32.const -1))))
    (if (i32.gt_s (local.get $la) (local.get $lb)) (then (return (i32.const 1))))
    (i32.const 0))
)WAT";
    return text;
}

// static
const std::string& WasmCodegen::rtStrEq() {
    static const std::string text = R"WAT(
  (func $__str_eq (param $a i32) (param $b i32) (result i32)
    (local $la i32) (local $i i32)
    (local.set $la (i32.load (local.get $a)))
    (if (i32.ne (local.get $la) (i32.load (local.get $b))) (then (return (i32.const 0))))
    (local.set $i (i32.const 0))
    (block $c (loop $l
      (br_if $c (i32.ge_s (local.get $i) (local.get $la)))
      (if (i32.ne (i32.load8_u (i32.add (i32.add (local.get $a) (i32.const 4)) (local.get $i)))
                  (i32.load8_u (i32.add (i32.add (local.get $b) (i32.const 4)) (local.get $i))))
        (then (return (i32.const 0))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $l)))
    (i32.const 1))
)WAT";
    return text;
}

// static
const std::string& WasmCodegen::rtNullableStrEq() {
    static const std::string text = R"WAT(
  (func $__nullable_str_eq (param $a i32) (param $b i32) (result i32)
    (if (result i32) (i32.or (i32.eqz (local.get $a)) (i32.eqz (local.get $b)))
      (then (i32.eq (local.get $a) (local.get $b)))
      (else (call $__str_eq (local.get $a) (local.get $b)))))
)WAT";
    return text;
}

// static
const std::string& WasmCodegen::rtIsCheck() {
    static const std::string text = R"WAT(
  (func $__isCheck (param $slot i32) (param $tag i32) (result i32)
    (if (result i32) (i32.lt_u (local.get $slot) (global.get $__free_lists))
      (then (i32.const 0))
      (else (call $__str_eq (i32.load (local.get $slot)) (local.get $tag)))))
)WAT";
    return text;
}

// static
const std::string& WasmCodegen::rtRepeat() {
    static const std::string text = R"WAT(
  (func $__str_repeat (param $s i32) (param $n i32) (result i32)
    (local $ls i32) (local $p i32) (local $i i32)
    ;; a negative count stops the program, as on every backend
    (if (i32.lt_s (local.get $n) (i32.const 0)) (then unreachable))
    (local.set $ls (i32.load (local.get $s)))
    (local.set $p (call $__alloc (i32.add (i32.const 4) (i32.mul (local.get $ls) (local.get $n)))))
    (i32.store (local.get $p) (i32.mul (local.get $ls) (local.get $n)))
    (local.set $i (i32.const 0))
    (block $c (loop $l
      (br_if $c (i32.ge_s (local.get $i) (local.get $n)))
      (memory.copy (i32.add (i32.add (local.get $p) (i32.const 4)) (i32.mul (local.get $i) (local.get $ls)))
                   (i32.add (local.get $s) (i32.const 4)) (local.get $ls))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $l)))
    (local.get $p))
)WAT";
    return text;
}

/**
 * `x % y` for floats: the exact remainder with the sign of `x`, NaN for a
 * zero `y` or an infinite `x`. `y` is doubled up to just below `|x|`, then
 * taken off and halved back down; each subtraction is between values
 * within a factor of two of each other, so it is exact (Sterbenz).
 */
// static
const std::string& WasmCodegen::rtFmod() {
    static const std::string text = R"WAT(
  (func $__fmod (param $x f64) (param $y f64) (result f64)
    (local $r f64) (local $ay f64) (local $t f64)
    (if (i32.or (f64.ne (local.get $x) (local.get $x)) (f64.ne (local.get $y) (local.get $y)))
      (then (return (f64.add (local.get $x) (local.get $y)))))
    (if (i32.or (f64.eq (local.get $y) (f64.const 0)) (f64.eq (f64.abs (local.get $x)) (f64.const inf)))
      (then (return (f64.const nan))))
    (local.set $r (f64.abs (local.get $x)))
    (local.set $ay (f64.abs (local.get $y)))
    (if (f64.lt (local.get $r) (local.get $ay)) (then (return (local.get $x))))
    (local.set $t (local.get $ay))
    (block $up (loop $double
      (br_if $up (f64.gt (f64.mul (local.get $t) (f64.const 2)) (local.get $r)))
      (local.set $t (f64.mul (local.get $t) (f64.const 2)))
      (br $double)))
    (block $down (loop $halve
      (br_if $down (f64.lt (local.get $t) (local.get $ay)))
      (if (f64.ge (local.get $r) (local.get $t))
        (then (local.set $r (f64.sub (local.get $r) (local.get $t)))))
      (local.set $t (f64.mul (local.get $t) (f64.const 0.5)))
      (br $halve)))
    (f64.copysign (local.get $r) (local.get $x)))
)WAT";
    return text;
}

/**
 * `Cent` and `UCent` at 128 bits, in a `v128` (low half in lane 0, high in
 * lane 1): WebAssembly's integers stop at 64. Arithmetic wraps modulo
 * 2^128, division truncates toward zero and traps on zero, conversions to
 * float round once, and text is decimal.
 */
// static
const std::string& WasmCodegen::rtWide() {
    static const std::string text = R"WAT(
  (func $__w_make (param $lo i64) (param $hi i64) (result v128)
    (i64x2.replace_lane 1 (i64x2.splat (local.get $lo)) (local.get $hi)))
  (func $__w_add (param $a v128) (param $b v128) (result v128)
    (local $al i64) (local $lo i64)
    (local.set $al (i64x2.extract_lane 0 (local.get $a)))
    (local.set $lo (i64.add (local.get $al) (i64x2.extract_lane 0 (local.get $b))))
    (call $__w_make (local.get $lo)
      (i64.add (i64.add (i64x2.extract_lane 1 (local.get $a)) (i64x2.extract_lane 1 (local.get $b)))
        (i64.extend_i32_u (i64.lt_u (local.get $lo) (local.get $al))))))
  (func $__w_sub (param $a v128) (param $b v128) (result v128)
    (local $al i64) (local $bl i64)
    (local.set $al (i64x2.extract_lane 0 (local.get $a)))
    (local.set $bl (i64x2.extract_lane 0 (local.get $b)))
    (call $__w_make (i64.sub (local.get $al) (local.get $bl))
      (i64.sub (i64.sub (i64x2.extract_lane 1 (local.get $a)) (i64x2.extract_lane 1 (local.get $b)))
        (i64.extend_i32_u (i64.lt_u (local.get $al) (local.get $bl))))))
  ;; The high 64 bits of the unsigned product of two 64-bit values, from 32-bit halves.
  (func $__w_mulhi (param $a i64) (param $b i64) (result i64)
    (local $al i64) (local $ah i64) (local $bl i64) (local $bh i64)
    (local $p0 i64) (local $p1 i64) (local $p2 i64) (local $p3 i64) (local $mid i64)
    (local.set $al (i64.and (local.get $a) (i64.const 0xFFFFFFFF)))
    (local.set $ah (i64.shr_u (local.get $a) (i64.const 32)))
    (local.set $bl (i64.and (local.get $b) (i64.const 0xFFFFFFFF)))
    (local.set $bh (i64.shr_u (local.get $b) (i64.const 32)))
    (local.set $p0 (i64.mul (local.get $al) (local.get $bl)))
    (local.set $p1 (i64.mul (local.get $al) (local.get $bh)))
    (local.set $p2 (i64.mul (local.get $ah) (local.get $bl)))
    (local.set $p3 (i64.mul (local.get $ah) (local.get $bh)))
    (local.set $mid (i64.add (i64.add (i64.shr_u (local.get $p0) (i64.const 32))
        (i64.and (local.get $p1) (i64.const 0xFFFFFFFF)))
      (i64.and (local.get $p2) (i64.const 0xFFFFFFFF))))
    (i64.add (i64.add (local.get $p3) (i64.shr_u (local.get $p1) (i64.const 32)))
      (i64.add (i64.shr_u (local.get $p2) (i64.const 32)) (i64.shr_u (local.get $mid) (i64.const 32)))))
  (func $__w_mul (param $a v128) (param $b v128) (result v128)
    (local $al i64) (local $bl i64)
    (local.set $al (i64x2.extract_lane 0 (local.get $a)))
    (local.set $bl (i64x2.extract_lane 0 (local.get $b)))
    (call $__w_make (i64.mul (local.get $al) (local.get $bl))
      (i64.add (call $__w_mulhi (local.get $al) (local.get $bl))
        (i64.add (i64.mul (local.get $al) (i64x2.extract_lane 1 (local.get $b)))
          (i64.mul (i64x2.extract_lane 1 (local.get $a)) (local.get $bl))))))
  (func $__w_lt_u (param $a v128) (param $b v128) (result i32)
    (local $ah i64) (local $bh i64)
    (local.set $ah (i64x2.extract_lane 1 (local.get $a)))
    (local.set $bh (i64x2.extract_lane 1 (local.get $b)))
    (if (result i32) (i64.eq (local.get $ah) (local.get $bh))
      (then (i64.lt_u (i64x2.extract_lane 0 (local.get $a)) (i64x2.extract_lane 0 (local.get $b))))
      (else (i64.lt_u (local.get $ah) (local.get $bh)))))
  (func $__w_lt_s (param $a v128) (param $b v128) (result i32)
    (local $ah i64) (local $bh i64)
    (local.set $ah (i64x2.extract_lane 1 (local.get $a)))
    (local.set $bh (i64x2.extract_lane 1 (local.get $b)))
    (if (result i32) (i64.eq (local.get $ah) (local.get $bh))
      (then (i64.lt_u (i64x2.extract_lane 0 (local.get $a)) (i64x2.extract_lane 0 (local.get $b))))
      (else (i64.lt_s (local.get $ah) (local.get $bh)))))
  (func $__w_shl (param $a v128) (param $n i32) (result v128)
    (local $lo i64) (local $hi i64) (local $k i64)
    (if (i32.gt_u (local.get $n) (i32.const 127)) (then unreachable))
    (if (i32.eqz (local.get $n)) (then (return (local.get $a))))
    (local.set $lo (i64x2.extract_lane 0 (local.get $a)))
    (local.set $hi (i64x2.extract_lane 1 (local.get $a)))
    (local.set $k (i64.extend_i32_u (local.get $n)))
    (if (result v128) (i64.ge_u (local.get $k) (i64.const 64))
      (then (call $__w_make (i64.const 0) (i64.shl (local.get $lo) (i64.sub (local.get $k) (i64.const 64)))))
      (else (call $__w_make (i64.shl (local.get $lo) (local.get $k))
        (i64.or (i64.shl (local.get $hi) (local.get $k)) (i64.shr_u (local.get $lo) (i64.sub (i64.const 64) (local.get $k))))))))
  (func $__w_shr (param $a v128) (param $n i32) (param $signed i32) (result v128)
    (local $lo i64) (local $hi i64) (local $k i64)
    (if (i32.gt_u (local.get $n) (i32.const 127)) (then unreachable))
    (if (i32.eqz (local.get $n)) (then (return (local.get $a))))
    (local.set $lo (i64x2.extract_lane 0 (local.get $a)))
    (local.set $hi (i64x2.extract_lane 1 (local.get $a)))
    (local.set $k (i64.extend_i32_u (local.get $n)))
    (if (result v128) (i64.ge_u (local.get $k) (i64.const 64))
      (then (call $__w_make
        (if (result i64) (local.get $signed)
          (then (i64.shr_s (local.get $hi) (i64.sub (local.get $k) (i64.const 64))))
          (else (i64.shr_u (local.get $hi) (i64.sub (local.get $k) (i64.const 64)))))
        (if (result i64) (local.get $signed) (then (i64.shr_s (local.get $hi) (i64.const 63))) (else (i64.const 0)))))
      (else (call $__w_make
        (i64.or (i64.shr_u (local.get $lo) (local.get $k)) (i64.shl (local.get $hi) (i64.sub (i64.const 64) (local.get $k))))
        (if (result i64) (local.get $signed)
          (then (i64.shr_s (local.get $hi) (local.get $k)))
          (else (i64.shr_u (local.get $hi) (local.get $k))))))))
  (func $__w_bit (param $a v128) (param $i i32) (result i64)
    (if (result i64) (i32.ge_u (local.get $i) (i32.const 64))
      (then (i64.and (i64.shr_u (i64x2.extract_lane 1 (local.get $a)) (i64.extend_i32_u (i32.sub (local.get $i) (i32.const 64)))) (i64.const 1)))
      (else (i64.and (i64.shr_u (i64x2.extract_lane 0 (local.get $a)) (i64.extend_i32_u (local.get $i))) (i64.const 1)))))
  ;; Unsigned division by shifting and subtracting, one bit of the quotient a step.
  ;; A remainder past 2^127 shifts out its top bit: it is then past the divisor too.
  (func $__w_divu (param $a v128) (param $b v128) (param $rem i32) (result v128)
    (local $q v128) (local $r v128) (local $i i32) (local $top i64)
    (if (i64x2.all_true (i64x2.eq (local.get $b) (v128.const i64x2 0 0))) (then unreachable))
    (local.set $q (v128.const i64x2 0 0))
    (local.set $r (v128.const i64x2 0 0))
    (local.set $i (i32.const 127))
    (loop $l
      (local.set $top (i64.shr_u (i64x2.extract_lane 1 (local.get $r)) (i64.const 63)))
      (local.set $r (v128.or (call $__w_shl (local.get $r) (i32.const 1))
        (call $__w_make (call $__w_bit (local.get $a) (local.get $i)) (i64.const 0))))
      (if (i32.or (i32.wrap_i64 (local.get $top)) (i32.eqz (call $__w_lt_u (local.get $r) (local.get $b))))
        (then
          (local.set $r (call $__w_sub (local.get $r) (local.get $b)))
          (local.set $q (v128.or (local.get $q) (call $__w_shl (v128.const i64x2 1 0) (local.get $i))))))
      (local.set $i (i32.sub (local.get $i) (i32.const 1)))
      (br_if $l (i32.ge_s (local.get $i) (i32.const 0))))
    (if (result v128) (local.get $rem) (then (local.get $r)) (else (local.get $q))))
  ;; Signed division truncates toward zero; the remainder takes the dividend's sign.
  (func $__w_div (param $a v128) (param $b v128) (param $signed i32) (param $rem i32) (result v128)
    (local $na i32) (local $nb i32) (local $res v128)
    (if (i32.eqz (local.get $signed)) (then (return (call $__w_divu (local.get $a) (local.get $b) (local.get $rem)))))
    (local.set $na (i64.lt_s (i64x2.extract_lane 1 (local.get $a)) (i64.const 0)))
    (local.set $nb (i64.lt_s (i64x2.extract_lane 1 (local.get $b)) (i64.const 0)))
    (local.set $res (call $__w_divu
      (if (result v128) (local.get $na) (then (call $__w_sub (v128.const i64x2 0 0) (local.get $a))) (else (local.get $a)))
      (if (result v128) (local.get $nb) (then (call $__w_sub (v128.const i64x2 0 0) (local.get $b))) (else (local.get $b)))
      (local.get $rem)))
    (if (result v128)
      (if (result i32) (local.get $rem) (then (local.get $na)) (else (i32.xor (local.get $na) (local.get $nb))))
      (then (call $__w_sub (v128.const i64x2 0 0) (local.get $res)))
      (else (local.get $res))))
  (func $__w_from_i64 (param $x i64) (param $signed i32) (result v128)
    (call $__w_make (local.get $x)
      (if (result i64) (local.get $signed) (then (i64.shr_s (local.get $x) (i64.const 63))) (else (i64.const 0)))))
  ;; A float truncated toward zero: the high half, then what is left below it.
  (func $__w_from_f64 (param $x f64) (result v128)
    (local $t f64) (local $hi f64)
    (if (f64.ne (local.get $x) (local.get $x)) (then (return (v128.const i64x2 0 0))))
    (local.set $t (f64.trunc (local.get $x)))
    (local.set $hi (f64.floor (f64.div (local.get $t) (f64.const 0x1p64))))
    (call $__w_make
      (i64.trunc_sat_f64_u (f64.sub (local.get $t) (f64.mul (local.get $hi) (f64.const 0x1p64))))
      (i64.trunc_sat_f64_s (local.get $hi))))
  ;; The top 64 bits of a magnitude past 64 bits, the bits shifted out kept as one sticky
  ;; bit, so the single rounding of the conversion is the correct one.
  (func $__w_top64 (param $a v128) (param $n i64) (result i64)
    (local $lo i64)
    (local.set $lo (i64x2.extract_lane 0 (local.get $a)))
    (i64.or (i64x2.extract_lane 0 (call $__w_shr (local.get $a) (i32.wrap_i64 (local.get $n)) (i32.const 0)))
      (if (result i64) (i64.eq (local.get $n) (i64.const 64))
        (then (i64.extend_i32_u (i64.ne (local.get $lo) (i64.const 0))))
        (else (i64.extend_i32_u (i64.ne (i64.and (local.get $lo) (i64.sub (i64.shl (i64.const 1) (local.get $n)) (i64.const 1))) (i64.const 0)))))))
  (func $__w_to_f64u (param $a v128) (result f64)
    (local $hi i64) (local $n i64)
    (local.set $hi (i64x2.extract_lane 1 (local.get $a)))
    (if (i64.eqz (local.get $hi)) (then (return (f64.convert_i64_u (i64x2.extract_lane 0 (local.get $a))))))
    (local.set $n (i64.sub (i64.const 64) (i64.clz (local.get $hi))))
    (f64.mul (f64.convert_i64_u (call $__w_top64 (local.get $a) (local.get $n)))
      (f64.reinterpret_i64 (i64.shl (i64.add (i64.const 1023) (local.get $n)) (i64.const 52)))))
  (func $__w_to_f64 (param $a v128) (param $signed i32) (result f64)
    (if (result f64) (i32.and (local.get $signed) (i64.lt_s (i64x2.extract_lane 1 (local.get $a)) (i64.const 0)))
      (then (f64.neg (call $__w_to_f64u (call $__w_sub (v128.const i64x2 0 0) (local.get $a)))))
      (else (call $__w_to_f64u (local.get $a)))))
  (func $__w_to_f32u (param $a v128) (result f32)
    (local $hi i64) (local $n i64)
    (local.set $hi (i64x2.extract_lane 1 (local.get $a)))
    (if (i64.eqz (local.get $hi)) (then (return (f32.convert_i64_u (i64x2.extract_lane 0 (local.get $a))))))
    (local.set $n (i64.sub (i64.const 64) (i64.clz (local.get $hi))))
    (f32.mul (f32.convert_i64_u (call $__w_top64 (local.get $a) (local.get $n)))
      (f32.reinterpret_i32 (i32.shl (i32.add (i32.const 127) (i32.wrap_i64 (local.get $n))) (i32.const 23)))))
  (func $__w_to_f32 (param $a v128) (param $signed i32) (result f32)
    (if (result f32) (i32.and (local.get $signed) (i64.lt_s (i64x2.extract_lane 1 (local.get $a)) (i64.const 0)))
      (then (f32.neg (call $__w_to_f32u (call $__w_sub (v128.const i64x2 0 0) (local.get $a)))))
      (else (call $__w_to_f32u (local.get $a)))))
  ;; A magnitude divided by ten, by long division over its four 32-bit limbs.
  (func $__w_div10 (param $a v128) (result v128)
    (local $lo i64) (local $hi i64) (local $cur i64) (local $q3 i64) (local $q2 i64) (local $q1 i64) (local $q0 i64)
    (local.set $lo (i64x2.extract_lane 0 (local.get $a)))
    (local.set $hi (i64x2.extract_lane 1 (local.get $a)))
    (local.set $cur (i64.shr_u (local.get $hi) (i64.const 32)))
    (local.set $q3 (i64.div_u (local.get $cur) (i64.const 10)))
    (local.set $cur (i64.or (i64.shl (i64.rem_u (local.get $cur) (i64.const 10)) (i64.const 32)) (i64.and (local.get $hi) (i64.const 0xFFFFFFFF))))
    (local.set $q2 (i64.div_u (local.get $cur) (i64.const 10)))
    (local.set $cur (i64.or (i64.shl (i64.rem_u (local.get $cur) (i64.const 10)) (i64.const 32)) (i64.shr_u (local.get $lo) (i64.const 32))))
    (local.set $q1 (i64.div_u (local.get $cur) (i64.const 10)))
    (local.set $cur (i64.or (i64.shl (i64.rem_u (local.get $cur) (i64.const 10)) (i64.const 32)) (i64.and (local.get $lo) (i64.const 0xFFFFFFFF))))
    (local.set $q0 (i64.div_u (local.get $cur) (i64.const 10)))
    (call $__w_make (i64.or (i64.shl (local.get $q1) (i64.const 32)) (local.get $q0))
      (i64.or (i64.shl (local.get $q3) (i64.const 32)) (local.get $q2))))
  ;; Decimal text: the digits counted, then written right to left.
  (func $__w_to_str (param $a v128) (param $signed i32) (result i32)
    (local $neg i32) (local $m v128) (local $q v128) (local $count i32) (local $len i32) (local $p i32) (local $i i32)
    (local.set $neg (i32.and (local.get $signed) (i64.lt_s (i64x2.extract_lane 1 (local.get $a)) (i64.const 0))))
    (local.set $m (if (result v128) (local.get $neg)
      (then (call $__w_sub (v128.const i64x2 0 0) (local.get $a))) (else (local.get $a))))
    (local.set $q (local.get $m))
    (local.set $count (i32.const 0))
    (loop $c
      (local.set $q (call $__w_div10 (local.get $q)))
      (local.set $count (i32.add (local.get $count) (i32.const 1)))
      (br_if $c (i32.eqz (i64x2.all_true (i64x2.eq (local.get $q) (v128.const i64x2 0 0))))))
    (local.set $len (i32.add (local.get $count) (local.get $neg)))
    (local.set $p (call $__alloc (i32.add (i32.const 4) (local.get $len))))
    (i32.store (local.get $p) (local.get $len))
    (if (local.get $neg) (then (i32.store8 offset=4 (local.get $p) (i32.const 45))))
    (local.set $i (i32.add (i32.add (local.get $p) (i32.const 4)) (local.get $len)))
    (local.set $q (local.get $m))
    (loop $w
      (local.set $i (i32.sub (local.get $i) (i32.const 1)))
      (local.set $m (call $__w_div10 (local.get $q)))
      (i32.store8 (local.get $i) (i32.add (i32.const 48)
        (i32.wrap_i64 (i64.sub (i64x2.extract_lane 0 (local.get $q)) (i64.mul (i64x2.extract_lane 0 (local.get $m)) (i64.const 10))))))
      (local.set $q (local.get $m))
      (br_if $w (i32.eqz (i64x2.all_true (i64x2.eq (local.get $q) (v128.const i64x2 0 0))))))
    (local.get $p))
  ;; Sixteen bytes in a cell, for an erased slot or an optional to point at.
  (func $__w_box (param $a v128) (result i32)
    (local $p i32)
    (local.set $p (call $__alloc (i32.const 16)))
    (v128.store (local.get $p) (local.get $a))
    (local.get $p))
)WAT";
    return text;
}

// static
const std::string& WasmCodegen::rtOptionalCell() {
    static const std::string text = R"WAT(
  ;; An optional that carries a flag, as an erased slot holds it: 0, or a cell of the value's bits.
  (func $__optional_cell (param $value v128) (result i64)
    (local $cell i32)
    (if (i64.eqz (i64x2.extract_lane 1 (local.get $value))) (then (return (i64.const 0))))
    (local.set $cell (call $__alloc (i32.const 8)))
    (i64.store (local.get $cell) (i64x2.extract_lane 0 (local.get $value)))
    (i64.extend_i32_u (local.get $cell)))
  (func $__optional_read (param $slot i64) (result v128)
    (if (i64.eqz (local.get $slot)) (then (return (v128.const i64x2 0 0))))
    (i64x2.replace_lane 1 (i64x2.splat (i64.load (i32.wrap_i64 (local.get $slot)))) (i64.const 1)))
)WAT";
    return text;
}

// static
const std::string& WasmCodegen::rtWideOptionalCell() {
    static const std::string text = R"WAT(
  ;; The same for an optional of a sixteen-byte value, whose bits are already the address of a cell:
  ;; the slot and the optional each have one of their own.
  (func $__wide_optional_cell (param $value v128) (result i64)
    (if (i64.eqz (i64x2.extract_lane 1 (local.get $value))) (then (return (i64.const 0))))
    (i64.extend_i32_u (call $__w_box (v128.load (i32.wrap_i64 (i64x2.extract_lane 0 (local.get $value)))))))
  (func $__wide_optional_copy (param $value v128) (result v128)
    (if (i64.eqz (i64x2.extract_lane 1 (local.get $value))) (then (return (v128.const i64x2 0 0))))
    (i64x2.replace_lane 1 (i64x2.splat (call $__wide_optional_cell (local.get $value))) (i64.const 1)))
  (func $__wide_optional_replace (param $old v128) (param $next v128) (result v128)
    (call $__free (i32.wrap_i64 (i64x2.extract_lane 0 (local.get $old))))
    (local.get $next))
  (func $__wide_optional_store (param $at i32) (param $value v128)
    (v128.store (local.get $at)
      (call $__wide_optional_replace (v128.load (local.get $at)) (call $__wide_optional_copy (local.get $value)))))
  (func $__wide_optional_read (param $slot i64) (result v128)
    (if (i64.eqz (local.get $slot)) (then (return (v128.const i64x2 0 0))))
    (call $__wide_optional_copy (i64x2.replace_lane 1 (i64x2.splat (local.get $slot)) (i64.const 1))))
)WAT";
    return text;
}

// static
const std::string& WasmCodegen::rtIntToStr() {
    static const std::string text = R"WAT(
  (func $__int_to_str (param $n i32) (result i32)
    (local $neg i32) (local $len i32) (local $x i32) (local $p i32) (local $i i32)
    (if (i32.eqz (local.get $n))
      (then
        (local.set $p (call $__alloc (i32.const 5)))
        (i32.store (local.get $p) (i32.const 1))
        (i32.store8 (i32.add (local.get $p) (i32.const 4)) (i32.const 48))
        (return (local.get $p))))
    (local.set $neg (i32.lt_s (local.get $n) (i32.const 0)))
    (local.set $x (if (result i32) (local.get $neg) (then (i32.sub (i32.const 0) (local.get $n))) (else (local.get $n))))
    (local.set $len (i32.const 0))
    (local.set $i (local.get $x))
    (block $c (loop $l
      (br_if $c (i32.eqz (local.get $i)))
      (local.set $len (i32.add (local.get $len) (i32.const 1)))
      (local.set $i (i32.div_u (local.get $i) (i32.const 10)))
      (br $l)))
    (local.set $len (i32.add (local.get $len) (local.get $neg)))
    (local.set $p (call $__alloc (i32.add (i32.const 4) (local.get $len))))
    (i32.store (local.get $p) (local.get $len))
    (local.set $i (i32.sub (local.get $len) (i32.const 1)))
    (block $c2 (loop $l2
      (br_if $c2 (i32.eqz (local.get $x)))
      (i32.store8 (i32.add (i32.add (local.get $p) (i32.const 4)) (local.get $i))
                  (i32.add (i32.rem_u (local.get $x) (i32.const 10)) (i32.const 48)))
      (local.set $x (i32.div_u (local.get $x) (i32.const 10)))
      (local.set $i (i32.sub (local.get $i) (i32.const 1)))
      (br $l2)))
    (if (local.get $neg) (then (i32.store8 (i32.add (local.get $p) (i32.const 4)) (i32.const 45))))
    (local.get $p))
)WAT";
    return text;
}

/**
 * `__long_to_str` and `__ulong_to_str` - the same decimal conversion as
 * rtIntToStr() in 64-bit arithmetic, so a `Long` interpolates to its full
 * value rather than being truncated through i32. Both write the digits of a
 * magnitude read as unsigned: a `ULong` past `Long.MAX` keeps its value, and
 * `Long.MIN`'s magnitude is the same bits.
 */
// static
const std::string& WasmCodegen::rtLongToStr() {
    static const std::string text = R"WAT(
  (func $__digits_to_str (param $x i64) (param $neg i32) (result i32)
    (local $len i32) (local $y i64) (local $p i32) (local $i i32)
    (if (i64.eqz (local.get $x))
      (then
        (local.set $p (call $__alloc (i32.const 5)))
        (i32.store (local.get $p) (i32.const 1))
        (i32.store8 (i32.add (local.get $p) (i32.const 4)) (i32.const 48))
        (return (local.get $p))))
    (local.set $len (i32.const 0))
    (local.set $y (local.get $x))
    (block $c (loop $l
      (br_if $c (i64.eqz (local.get $y)))
      (local.set $len (i32.add (local.get $len) (i32.const 1)))
      (local.set $y (i64.div_u (local.get $y) (i64.const 10)))
      (br $l)))
    (local.set $len (i32.add (local.get $len) (local.get $neg)))
    (local.set $p (call $__alloc (i32.add (i32.const 4) (local.get $len))))
    (i32.store (local.get $p) (local.get $len))
    (local.set $i (i32.sub (local.get $len) (i32.const 1)))
    (local.set $y (local.get $x))
    (block $c2 (loop $l2
      (br_if $c2 (i64.eqz (local.get $y)))
      (i32.store8 (i32.add (i32.add (local.get $p) (i32.const 4)) (local.get $i))
                  (i32.wrap_i64 (i64.add (i64.rem_u (local.get $y) (i64.const 10)) (i64.const 48))))
      (local.set $y (i64.div_u (local.get $y) (i64.const 10)))
      (local.set $i (i32.sub (local.get $i) (i32.const 1)))
      (br $l2)))
    (if (local.get $neg) (then (i32.store8 (i32.add (local.get $p) (i32.const 4)) (i32.const 45))))
    (local.get $p))
  (func $__long_to_str (param $n i64) (result i32)
    (if (result i32) (i64.lt_s (local.get $n) (i64.const 0))
      (then (call $__digits_to_str (i64.sub (i64.const 0) (local.get $n)) (i32.const 1)))
      (else (call $__digits_to_str (local.get $n) (i32.const 0)))))
  (func $__ulong_to_str (param $n i64) (result i32)
    (call $__digits_to_str (local.get $n) (i32.const 0)))
)WAT";
    return text;
}

}  // namespace azora
