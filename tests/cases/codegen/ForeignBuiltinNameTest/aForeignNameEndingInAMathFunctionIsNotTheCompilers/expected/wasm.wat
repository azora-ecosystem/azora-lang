(module
  (import "env" "print_i32" (func $print_i32 (param i32)))
  (import "env" "print_i64" (func $print_i64 (param i64)))
  (import "env" "print_f64" (func $print_f64 (param f64)))
  (import "env" "print_f32" (func $print_f32 (param f32)))
  (import "env" "print_bool" (func $print_bool (param i32)))
  (import "env" "print_str" (func $print_str (param i32)))
  (import "env" "write_i32" (func $write_i32 (param i32)))
  (import "env" "write_i64" (func $write_i64 (param i64)))
  (import "env" "write_f64" (func $write_f64 (param f64)))
  (import "env" "write_f32" (func $write_f32 (param f32)))
  (import "env" "write_bool" (func $write_bool (param i32)))
  (import "env" "write_str" (func $write_str (param i32)))
  (import "env" "wave_sin" (func $wave_sin (param f64) (result f64)))
  (import "env" "tile_floor" (func $tile_floor (param f64) (result f64)))
  (func $cos (param $a0 f64) (result f64)
    (call $rm.cos (local.get $a0))
  )
  (memory (export "memory") 16)
  (global $__free_lists i32 (i32.const 4672))
  (global $__heap (mut i32) (i32.const 4800))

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
    (if (i32.gt_u (local.get $size) (i32.const 1073741824)) (then unreachable))
    (local.set $class (i32.const 3))
    (if (i32.gt_u (local.get $size) (i32.const 8))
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
    (i32.store offset=4 (local.get $block) (i32.const 1098542913))
    (i32.add (local.get $block) (i32.const 8)))
  (func $__free (param $p i32)
    (local $block i32) (local $class i32) (local $head i32)
    (if (i32.eqz (local.get $p)) (then (return)))
    (if (i32.or
          (i32.or
            (i32.lt_u (local.get $p) (i32.add (global.get $__free_lists) (i32.const 136)))
            (i32.ge_u (local.get $p) (global.get $__heap)))
          (i32.and (local.get $p) (i32.const 7)))
      (then unreachable))
    (local.set $block (i32.sub (local.get $p) (i32.const 8)))
    (if (i32.ne (i32.load offset=4 (local.get $block)) (i32.const 1098542913)) (then unreachable))
    (local.set $class (i32.load (local.get $block)))
    (if (i32.or (i32.lt_u (local.get $class) (i32.const 3)) (i32.gt_u (local.get $class) (i32.const 30)))
      (then unreachable))
    (i32.store offset=4 (local.get $block) (i32.const 1098542918))
    (local.set $head (i32.add (global.get $__free_lists) (i32.shl (local.get $class) (i32.const 2))))
    (i32.store (local.get $p) (i32.load (local.get $head)))
    (i32.store (local.get $head) (local.get $block)))
  (func $__alloc_buffer (param $count i32) (param $stride i32) (result i32)
    (if (i32.gt_u (local.get $count) (i32.div_u (i32.const 1073741824) (local.get $stride)))
      (then unreachable))
    (call $__alloc (i32.mul (local.get $count) (local.get $stride))))

  (func $__str_concat (param $a i32) (param $b i32) (result i32)
    (local $la i32) (local $lb i32) (local $p i32)
    (local.set $la (i32.load (local.get $a)))
    (local.set $lb (i32.load (local.get $b)))
    (local.set $p (call $__alloc (i32.add (i32.const 4) (i32.add (local.get $la) (local.get $lb)))))
    (i32.store (local.get $p) (i32.add (local.get $la) (local.get $lb)))
    (memory.copy (i32.add (local.get $p) (i32.const 4)) (i32.add (local.get $a) (i32.const 4)) (local.get $la))
    (memory.copy (i32.add (local.get $p) (i32.add (i32.const 4) (local.get $la))) (i32.add (local.get $b) (i32.const 4)) (local.get $lb))
    (local.get $p))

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
  (func $rm.twoSum (param $a f64) (param $b f64) (result f64 f64)
    (local $s f64)
    (local $bb f64)
    local.get $a
    local.get $b
    f64.add
    local.set $s
    local.get $s
    local.get $a
    f64.sub
    local.set $bb
    local.get $s
    local.get $a
    local.get $s
    local.get $bb
    f64.sub
    f64.sub
    local.get $b
    local.get $bb
    f64.sub
    f64.add
    return
    unreachable
  )
  (func $rm.fastTwoSum (param $a f64) (param $b f64) (result f64 f64)
    (local $s f64)
    local.get $a
    local.get $b
    f64.add
    local.set $s
    local.get $s
    local.get $b
    local.get $s
    local.get $a
    f64.sub
    f64.sub
    return
    unreachable
  )
  (func $rm.split (param $a f64) (result f64 f64)
    (local $t f64)
    (local $h f64)
    f64.const 134217729
    local.get $a
    f64.mul
    local.set $t
    local.get $t
    local.get $t
    local.get $a
    f64.sub
    f64.sub
    local.set $h
    local.get $h
    local.get $a
    local.get $h
    f64.sub
    return
    unreachable
  )
  (func $rm.twoProd (param $a f64) (param $b f64) (result f64 f64)
    (local $p f64)
    (local $ah f64)
    (local $al f64)
    (local $bh f64)
    (local $bl f64)
    local.get $a
    local.get $b
    f64.mul
    local.set $p
    local.get $a
    call $rm.split
    local.set $al
    local.set $ah
    local.get $b
    call $rm.split
    local.set $bl
    local.set $bh
    local.get $p
    local.get $ah
    local.get $bh
    f64.mul
    local.get $p
    f64.sub
    local.get $ah
    local.get $bl
    f64.mul
    f64.add
    local.get $al
    local.get $bh
    f64.mul
    f64.add
    local.get $al
    local.get $bl
    f64.mul
    f64.add
    return
    unreachable
  )
  (func $rm.ddMul (param $ah f64) (param $al f64) (param $bh f64) (param $bl f64) (result f64 f64)
    (local $ph f64)
    (local $pl f64)
    local.get $ah
    local.get $bh
    call $rm.twoProd
    local.set $pl
    local.set $ph
    local.get $ph
    local.get $pl
    local.get $ah
    local.get $bl
    f64.mul
    local.get $al
    local.get $bh
    f64.mul
    f64.add
    f64.add
    call $rm.fastTwoSum
    return
    unreachable
  )
  (func $rm.ddAdd (param $ah f64) (param $al f64) (param $bh f64) (param $bl f64) (result f64 f64)
    (local $sh f64)
    (local $sl f64)
    local.get $ah
    local.get $bh
    call $rm.twoSum
    local.set $sl
    local.set $sh
    local.get $sh
    local.get $sl
    local.get $al
    local.get $bl
    f64.add
    f64.add
    call $rm.fastTwoSum
    return
    unreachable
  )
  (func $rm.nearest (param $x f64) (result f64)
    (local $c f64)
    local.get $x
    f64.abs
    f64.const 4503599627370496
    f64.ge
    if
    local.get $x
    return
    end
    f64.const -4503599627370496
    f64.const 4503599627370496
    local.get $x
    f64.const 0
    f64.lt
    select
    local.set $c
    local.get $x
    local.get $c
    f64.add
    local.get $c
    f64.sub
    return
    unreachable
  )
  (func $rm.decided (param $hi f64) (param $lo f64) (param $err f64) (result i32 f64)
    (local $a f64)
    local.get $hi
    local.get $lo
    local.get $err
    f64.add
    f64.add
    local.set $a
    local.get $a
    local.get $hi
    local.get $lo
    local.get $err
    f64.sub
    f64.add
    f64.eq
    local.get $a
    return
    unreachable
  )
  (func $rm.reduce (param $x f64) (result f64 f64 i64)
    (local $n f64)
    (local $sh f64)
    (local $sl f64)
    (local $th f64)
    (local $tl f64)
    (local $rh f64)
    (local $rl f64)
    local.get $x
    f64.abs
    f64.const 0.7853981633974483
    f64.le
    if
    local.get $x
    f64.const 0
    i64.const 0
    return
    end
    local.get $x
    f64.abs
    f64.const 1048576
    f64.lt
    if
    local.get $x
    f64.const 0.6366197723675814
    f64.mul
    call $rm.nearest
    local.set $n
    local.get $x
    local.get $n
    f64.const 1.5707963267341256
    f64.mul
    f64.sub
    local.get $n
    f64.const 6.077100506303966e-11
    f64.mul
    f64.neg
    call $rm.twoSum
    local.set $sl
    local.set $sh
    local.get $sh
    local.get $n
    f64.const 2.0222662487111665e-21
    f64.mul
    f64.neg
    call $rm.twoSum
    local.set $tl
    local.set $th
    local.get $th
    local.get $sl
    local.get $tl
    f64.add
    local.get $n
    f64.const 8.4784276603689e-32
    f64.mul
    f64.sub
    call $rm.fastTwoSum
    local.set $rl
    local.set $rh
    local.get $rh
    local.get $rl
    local.get $n
    i64.trunc_f64_s
    return
    end
    local.get $x
    call $rm.payneHanek
    return
    unreachable
  )
  (func $rm.payneHanek (param $x f64) (result f64 f64 i64)
    (local $b i64)
    (local $e i64)
    (local $m i64)
    (local $mh i64)
    (local $ml i64)
    (local $p0 i64)
    (local $p1 i64)
    (local $p2 i64)
    (local $p3 i64)
    (local $p4 i64)
    (local $p5 i64)
    (local $p6 i64)
    (local $p7 i64)
    (local $pa i64)
    (local $pb i64)
    (local $ppb i64)
    (local $carry i64)
    (local $c i64)
    (local $g i64)
    (local $word i64)
    (local $v i64)
    (local $a i64)
    (local $bp i64)
    (local $acc i64)
    (local $n i64)
    (local $flip i32)
    (local $k i64)
    (local $borrow i64)
    (local $t i64)
    (local $fh f64)
    (local $fl f64)
    (local $scale f64)
    (local $i i64)
    (local $rh f64)
    (local $rl f64)
    local.get $x
    i64.reinterpret_f64
    local.set $b
    local.get $b
    i64.const 52
    i64.shr_u
    i64.const 2047
    i64.and
    i64.const 1075
    i64.sub
    local.set $e
    local.get $b
    i64.const 4503599627370495
    i64.and
    i64.const 4503599627370496
    i64.or
    local.set $m
    local.get $m
    i64.const 32
    i64.shr_u
    local.set $mh
    local.get $m
    i64.const 4294967295
    i64.and
    local.set $ml
    i64.const 0
    local.set $p0
    i64.const 0
    local.set $p1
    i64.const 0
    local.set $p2
    i64.const 0
    local.set $p3
    i64.const 0
    local.set $p4
    i64.const 0
    local.set $p5
    i64.const 0
    local.set $p6
    i64.const 0
    local.set $p7
    i64.const 0
    local.set $pa
    i64.const 0
    local.set $pb
    i64.const 0
    local.set $ppb
    i64.const 0
    local.set $carry
    i64.const 0
    local.set $c
    block $done0
    loop $again0
    local.get $c
    i64.const 8
    i64.lt_s
    i32.eqz
    br_if $done0
    local.get $e
    i64.const 32
    i64.add
    i64.const 32
    i64.const 7
    local.get $c
    i64.sub
    i64.mul
    i64.add
    local.set $g
    local.get $g
    i64.const 5
    i64.shr_u
    i32.wrap_i64
    i32.const 3
    i32.shl
    i64.load offset=1072
    i64.const 32
    i64.shl
    local.get $g
    i64.const 5
    i64.shr_u
    i64.const 1
    i64.add
    i32.wrap_i64
    i32.const 3
    i32.shl
    i64.load offset=1072
    i64.or
    local.set $word
    local.get $word
    local.get $g
    i64.const 31
    i64.and
    i64.shl
    i64.const 32
    i64.shr_u
    local.set $v
    local.get $ml
    local.get $v
    i64.mul
    local.set $a
    local.get $mh
    local.get $v
    i64.mul
    local.set $bp
    local.get $carry
    local.get $a
    i64.const 4294967295
    i64.and
    i64.add
    local.get $pa
    i64.const 32
    i64.shr_u
    i64.add
    local.get $pb
    i64.const 4294967295
    i64.and
    i64.add
    local.get $ppb
    i64.const 32
    i64.shr_u
    i64.add
    local.set $acc
    local.get $p1
    local.set $p0
    local.get $p2
    local.set $p1
    local.get $p3
    local.set $p2
    local.get $p4
    local.set $p3
    local.get $p5
    local.set $p4
    local.get $p6
    local.set $p5
    local.get $p7
    local.set $p6
    local.get $acc
    i64.const 4294967295
    i64.and
    local.set $p7
    local.get $acc
    i64.const 32
    i64.shr_u
    local.set $carry
    local.get $pb
    local.set $ppb
    local.get $a
    local.set $pa
    local.get $bp
    local.set $pb
    local.get $c
    i64.const 1
    i64.add
    local.set $c
    br $again0
    end
    end
    local.get $p7
    i64.const 3
    i64.and
    local.set $n
    local.get $p6
    i64.const 31
    i64.shr_u
    i64.const 1
    i64.eq
    local.set $flip
    local.get $flip
    if
    local.get $n
    i64.const 1
    i64.add
    local.set $n
    i64.const 0
    local.set $k
    i64.const 1
    local.set $borrow
    block $done1
    loop $again1
    local.get $k
    i64.const 7
    i64.lt_s
    i32.eqz
    br_if $done1
    local.get $p0
    i64.const 4294967295
    i64.xor
    local.get $borrow
    i64.add
    local.set $t
    local.get $t
    i64.const 32
    i64.shr_u
    local.set $borrow
    local.get $p1
    local.set $p0
    local.get $p2
    local.set $p1
    local.get $p3
    local.set $p2
    local.get $p4
    local.set $p3
    local.get $p5
    local.set $p4
    local.get $p6
    local.set $p5
    local.get $t
    i64.const 4294967295
    i64.and
    local.set $p6
    local.get $k
    i64.const 1
    i64.add
    local.set $k
    br $again1
    end
    end
    end
    f64.const 0
    local.set $fh
    f64.const 0
    local.set $fl
    f64.const 2.3283064365386963e-10
    local.set $scale
    i64.const 0
    local.set $i
    block $done2
    loop $again2
    local.get $i
    i64.const 7
    i64.lt_s
    i32.eqz
    br_if $done2
    local.get $fh
    local.get $fl
    local.get $p6
    f64.convert_i64_s
    local.get $scale
    f64.mul
    f64.const 0
    call $rm.ddAdd
    local.set $fl
    local.set $fh
    local.get $p5
    local.set $p6
    local.get $p4
    local.set $p5
    local.get $p3
    local.set $p4
    local.get $p2
    local.set $p3
    local.get $p1
    local.set $p2
    local.get $p0
    local.set $p1
    local.get $scale
    f64.const 2.3283064365386963e-10
    f64.mul
    local.set $scale
    local.get $i
    i64.const 1
    i64.add
    local.set $i
    br $again2
    end
    end
    local.get $fh
    local.get $fl
    f64.const 1.5707963267948966
    f64.const 6.123233995736766e-17
    call $rm.ddMul
    local.set $rl
    local.set $rh
    local.get $flip
    if
    local.get $rh
    f64.neg
    local.set $rh
    local.get $rl
    f64.neg
    local.set $rl
    end
    local.get $b
    i64.const 63
    i64.shr_u
    i64.const 1
    i64.eq
    if
    local.get $rh
    f64.neg
    local.get $rl
    f64.neg
    i64.const 0
    local.get $n
    i64.sub
    return
    end
    local.get $rh
    local.get $rl
    local.get $n
    return
    unreachable
  )
  (func $rm.sinCosFast (param $rh f64) (param $rl f64) (result f64 f64 f64 f64)
    (local $kd f64)
    (local $k i64)
    (local $bh f64)
    (local $bl f64)
    (local $z f64)
    (local $sb3 f64)
    (local $cb1 f64)
    (local $sh f64)
    (local $sl f64)
    (local $ch f64)
    (local $cl f64)
    (local $p1h f64)
    (local $p1l f64)
    (local $u1h f64)
    (local $u1l f64)
    (local $p2h f64)
    (local $p2l f64)
    (local $u2h f64)
    (local $u2l f64)
    local.get $rh
    f64.const 128
    f64.mul
    call $rm.nearest
    local.set $kd
    local.get $kd
    i64.trunc_f64_s
    local.set $k
    local.get $rh
    local.get $kd
    f64.const 0.0078125
    f64.mul
    f64.sub
    local.get $rl
    call $rm.fastTwoSum
    local.set $bl
    local.set $bh
    local.get $bh
    local.get $bh
    f64.mul
    f64.const 2
    local.get $bh
    f64.mul
    local.get $bl
    f64.mul
    f64.add
    local.set $z
    local.get $bh
    local.get $z
    f64.mul
    f64.const -0.16666666666666666
    local.get $z
    f64.const 0.008333333333333333
    local.get $z
    f64.const 0.0001984126984126984
    f64.mul
    f64.sub
    f64.mul
    f64.add
    f64.mul
    local.set $sb3
    local.get $z
    f64.const -0.5
    local.get $z
    f64.const 0.041666666666666664
    local.get $z
    f64.const -0.001388888888888889
    local.get $z
    f64.const 2.48015873015873e-05
    f64.mul
    f64.add
    f64.mul
    f64.add
    f64.mul
    f64.add
    f64.mul
    local.set $cb1
    i64.const 4
    local.get $k
    i64.mul
    i32.wrap_i64
    i32.const 3
    i32.shl
    f64.load offset=1408
    local.set $sh
    i64.const 4
    local.get $k
    i64.mul
    i64.const 1
    i64.add
    i32.wrap_i64
    i32.const 3
    i32.shl
    f64.load offset=1408
    local.set $sl
    i64.const 4
    local.get $k
    i64.mul
    i64.const 2
    i64.add
    i32.wrap_i64
    i32.const 3
    i32.shl
    f64.load offset=1408
    local.set $ch
    i64.const 4
    local.get $k
    i64.mul
    i64.const 3
    i64.add
    i32.wrap_i64
    i32.const 3
    i32.shl
    f64.load offset=1408
    local.set $cl
    local.get $ch
    local.get $bh
    call $rm.twoProd
    local.set $p1l
    local.set $p1h
    local.get $sh
    local.get $p1h
    call $rm.twoSum
    local.set $u1l
    local.set $u1h
    local.get $sh
    local.get $bh
    call $rm.twoProd
    local.set $p2l
    local.set $p2h
    local.get $ch
    local.get $p2h
    f64.neg
    call $rm.twoSum
    local.set $u2l
    local.set $u2h
    local.get $u1h
    local.get $u1l
    local.get $p1l
    f64.add
    local.get $ch
    local.get $bl
    f64.mul
    f64.add
    local.get $cl
    local.get $bh
    f64.mul
    f64.add
    local.get $sl
    f64.add
    local.get $sh
    local.get $cb1
    f64.mul
    f64.add
    local.get $ch
    local.get $sb3
    f64.mul
    f64.add
    local.get $u2h
    local.get $u2l
    local.get $p2l
    f64.sub
    local.get $sh
    local.get $bl
    f64.mul
    f64.sub
    local.get $sl
    local.get $bh
    f64.mul
    f64.sub
    local.get $cl
    f64.add
    local.get $ch
    local.get $cb1
    f64.mul
    f64.add
    local.get $sh
    local.get $sb3
    f64.mul
    f64.sub
    return
    unreachable
  )
  (func $rm.sinKernel (param $rh f64) (param $rl f64) (result f64 f64)
    (local $zh f64)
    (local $zl f64)
    (local $t f64)
    (local $ah f64)
    (local $al f64)
    (local $uh f64)
    (local $ul f64)
    local.get $rh
    local.get $rh
    call $rm.twoProd
    local.set $zl
    local.set $zh
    local.get $zh
    local.get $zl
    f64.const 2
    local.get $rh
    f64.mul
    local.get $rl
    f64.mul
    f64.add
    call $rm.fastTwoSum
    local.set $zl
    local.set $zh
    f64.const -9.183689863795546e-29
    local.get $zh
    f64.mul
    f64.const 6.446950284384474e-26
    f64.add
    local.get $zh
    f64.mul
    f64.const 3.868170170630684e-23
    f64.sub
    local.get $zh
    f64.mul
    f64.const 1.9572941063391263e-20
    f64.add
    local.get $zh
    f64.mul
    f64.const 8.22063524662433e-18
    f64.sub
    local.get $zh
    f64.mul
    f64.const 2.8114572543455206e-15
    f64.add
    local.set $t
    local.get $t
    f64.const 0
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const -7.647163731819816e-13
    f64.const -7.03872877733453e-30
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const 1.6059043836821613e-10
    f64.const 1.2585294588752098e-26
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const -2.505210838544172e-08
    f64.const 1.448814070935912e-24
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const 2.7557319223985893e-06
    f64.const -1.858393274046472e-22
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const -0.0001984126984126984
    f64.const -1.7209558293420705e-22
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const 0.008333333333333333
    f64.const 1.1564823173178714e-19
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const -0.16666666666666666
    f64.const -9.25185853854297e-18
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    local.set $ul
    local.set $uh
    local.get $rh
    local.get $rl
    local.get $uh
    local.get $ul
    local.get $rh
    local.get $rl
    call $rm.ddMul
    call $rm.ddAdd
    return
    unreachable
  )
  (func $rm.cosKernel (param $rh f64) (param $rl f64) (result f64 f64)
    (local $zh f64)
    (local $zl f64)
    (local $t f64)
    (local $ah f64)
    (local $al f64)
    local.get $rh
    local.get $rh
    call $rm.twoProd
    local.set $zl
    local.set $zh
    local.get $zh
    local.get $zl
    f64.const 2
    local.get $rh
    f64.mul
    local.get $rl
    f64.mul
    f64.add
    call $rm.fastTwoSum
    local.set $zl
    local.set $zh
    f64.const -2.4795962632247976e-27
    local.get $zh
    f64.mul
    f64.const 1.6117375710961184e-24
    f64.add
    local.get $zh
    f64.mul
    f64.const 8.896791392450574e-22
    f64.sub
    local.get $zh
    f64.mul
    f64.const 4.110317623312165e-19
    f64.add
    local.get $zh
    f64.mul
    f64.const 1.5619206968586225e-16
    f64.sub
    local.set $t
    local.get $t
    f64.const 0
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const 4.779477332387385e-14
    f64.const 4.399205485834081e-31
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const -1.1470745597729725e-11
    f64.const -2.0655512752830745e-28
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const 2.08767569878681e-09
    f64.const -1.20734505911326e-25
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const -2.755731922398589e-07
    f64.const -2.3767714622250297e-23
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const 2.48015873015873e-05
    f64.const 2.1511947866775882e-23
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const -0.001388888888888889
    f64.const 5.300543954373577e-20
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const 0.041666666666666664
    f64.const 2.3129646346357427e-18
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const -0.5
    f64.const 0
    call $rm.ddAdd
    local.set $al
    local.set $ah
    local.get $ah
    local.get $al
    local.get $zh
    local.get $zl
    call $rm.ddMul
    f64.const 1
    f64.const 0
    call $rm.ddAdd
    return
    unreachable
  )
  (func $rm.sinReduced (param $rh f64) (param $rl f64) (param $n i64) (result f64)
    (local $odd i32)
    (local $sign f64)
    (local $h f64)
    (local $l f64)
    (local $sh f64)
    (local $sl f64)
    (local $ch f64)
    (local $cl f64)
    (local $ok i32)
    (local $out f64)
    (local $kh f64)
    (local $kl f64)
    local.get $n
    i64.const 1
    i64.and
    i64.const 1
    i64.eq
    local.set $odd
    f64.const -1
    f64.const 1
    local.get $n
    i64.const 2
    i64.and
    i64.const 2
    i64.eq
    select
    local.set $sign
    local.get $rh
    local.set $h
    local.get $rl
    local.set $l
    local.get $rh
    f64.const 0
    f64.lt
    if
    local.get $rh
    f64.neg
    local.set $h
    local.get $rl
    f64.neg
    local.set $l
    local.get $odd
    i32.eqz
    if
    local.get $sign
    f64.neg
    local.set $sign
    end
    end
    local.get $h
    local.get $l
    call $rm.sinCosFast
    local.set $cl
    local.set $ch
    local.set $sl
    local.set $sh
    local.get $ch
    local.get $sh
    local.get $odd
    select
    local.get $cl
    local.get $sl
    local.get $odd
    select
    local.get $ch
    local.get $sh
    local.get $odd
    select
    f64.abs
    f64.const 1.0842021724855044e-19
    f64.mul
    call $rm.decided
    local.set $out
    local.set $ok
    local.get $ok
    if
    local.get $sign
    local.get $out
    f64.mul
    return
    end
    f64.const 0
    local.set $kh
    f64.const 0
    local.set $kl
    local.get $odd
    if
    local.get $rh
    local.get $rl
    call $rm.cosKernel
    local.set $kl
    local.set $kh
    else
    local.get $rh
    local.get $rl
    call $rm.sinKernel
    local.set $kl
    local.set $kh
    end
    local.get $kh
    f64.neg
    local.get $kh
    local.get $n
    i64.const 2
    i64.and
    i64.const 2
    i64.eq
    select
    return
    unreachable
  )
  (func $rm.cos (param $x f64) (result f64)
    (local $rh f64)
    (local $rl f64)
    (local $n i64)
    local.get $x
    local.get $x
    f64.sub
    f64.const 0
    f64.ne
    if
    local.get $x
    local.get $x
    f64.sub
    return
    end
    local.get $x
    f64.abs
    f64.const 7.450580596923828e-09
    f64.lt
    if
    f64.const 1
    return
    end
    local.get $x
    call $rm.reduce
    local.set $n
    local.set $rl
    local.set $rh
    local.get $rh
    local.get $rl
    local.get $n
    i64.const 1
    i64.add
    call $rm.sinReduced
    return
    unreachable
  )

  (global $__utf8_at (mut i32) (i32.const 0))
  (func $__utf8_cont (param $s i32) (param $len i32) (param $i i32) (result i32)
    (local $b i32)
    (if (i32.ge_u (local.get $i) (local.get $len)) (then (return (i32.const -1))))
    (local.set $b (i32.load8_u (i32.add (i32.add (local.get $s) (i32.const 4)) (local.get $i))))
    (if (result i32) (i32.eq (i32.and (local.get $b) (i32.const 192)) (i32.const 128))
      (then (i32.and (local.get $b) (i32.const 63)))
      (else (i32.const -1))))
  (func $__utf8_next (param $s i32) (param $pos i32) (result i32)
    (local $len i32) (local $b0 i32) (local $c1 i32) (local $c2 i32) (local $c3 i32) (local $cp i32)
    (local.set $len (i32.load (local.get $s)))
    (local.set $b0 (i32.load8_u (i32.add (i32.add (local.get $s) (i32.const 4)) (local.get $pos))))
    (if (i32.lt_u (local.get $b0) (i32.const 128)) (then
      (global.set $__utf8_at (i32.add (local.get $pos) (i32.const 1)))
      (return (local.get $b0))))
    (if (i32.and (i32.ge_u (local.get $b0) (i32.const 194)) (i32.le_u (local.get $b0) (i32.const 223))) (then
      (local.set $c1 (call $__utf8_cont (local.get $s) (local.get $len) (i32.add (local.get $pos) (i32.const 1))))
      (if (i32.ge_s (local.get $c1) (i32.const 0)) (then
        (global.set $__utf8_at (i32.add (local.get $pos) (i32.const 2)))
        (return (i32.or (i32.shl (i32.and (local.get $b0) (i32.const 31)) (i32.const 6)) (local.get $c1)))))))
    (if (i32.and (i32.ge_u (local.get $b0) (i32.const 224)) (i32.le_u (local.get $b0) (i32.const 239))) (then
      (local.set $c1 (call $__utf8_cont (local.get $s) (local.get $len) (i32.add (local.get $pos) (i32.const 1))))
      (if (i32.ge_s (local.get $c1) (i32.const 0)) (then
        (local.set $c2 (call $__utf8_cont (local.get $s) (local.get $len) (i32.add (local.get $pos) (i32.const 2))))
        (if (i32.ge_s (local.get $c2) (i32.const 0)) (then
          (local.set $cp (i32.or (i32.or (i32.shl (i32.and (local.get $b0) (i32.const 15)) (i32.const 12))
                                         (i32.shl (local.get $c1) (i32.const 6))) (local.get $c2)))
          (if (i32.eqz (i32.or (i32.lt_u (local.get $cp) (i32.const 2048))
                               (i32.and (i32.ge_u (local.get $cp) (i32.const 55296)) (i32.le_u (local.get $cp) (i32.const 57343))))) (then
            (global.set $__utf8_at (i32.add (local.get $pos) (i32.const 3)))
            (return (local.get $cp))))))))))
    (if (i32.and (i32.ge_u (local.get $b0) (i32.const 240)) (i32.le_u (local.get $b0) (i32.const 244))) (then
      (local.set $c1 (call $__utf8_cont (local.get $s) (local.get $len) (i32.add (local.get $pos) (i32.const 1))))
      (if (i32.ge_s (local.get $c1) (i32.const 0)) (then
        (local.set $c2 (call $__utf8_cont (local.get $s) (local.get $len) (i32.add (local.get $pos) (i32.const 2))))
        (if (i32.ge_s (local.get $c2) (i32.const 0)) (then
          (local.set $c3 (call $__utf8_cont (local.get $s) (local.get $len) (i32.add (local.get $pos) (i32.const 3))))
          (if (i32.ge_s (local.get $c3) (i32.const 0)) (then
            (local.set $cp (i32.or (i32.or (i32.or (i32.shl (i32.and (local.get $b0) (i32.const 7)) (i32.const 18))
                                                   (i32.shl (local.get $c1) (i32.const 12)))
                                           (i32.shl (local.get $c2) (i32.const 6))) (local.get $c3)))
            (if (i32.eqz (i32.or (i32.lt_u (local.get $cp) (i32.const 65536)) (i32.gt_u (local.get $cp) (i32.const 1114111)))) (then
              (global.set $__utf8_at (i32.add (local.get $pos) (i32.const 4)))
              (return (local.get $cp))))))))))))
    (global.set $__utf8_at (i32.add (local.get $pos) (i32.const 1)))
    (i32.const 65533))
  (func $__str_length (param $s i32) (result i32)
    (local $len i32) (local $pos i32) (local $n i32)
    (local.set $len (i32.load (local.get $s)))
    (block $done (loop $next
      (br_if $done (i32.ge_u (local.get $pos) (local.get $len)))
      (drop (call $__utf8_next (local.get $s) (local.get $pos)))
      (local.set $pos (global.get $__utf8_at))
      (local.set $n (i32.add (local.get $n) (i32.const 1)))
      (br $next)))
    (local.get $n))
  (func $__utf8_offset (param $s i32) (param $index i32) (result i32)
    (local $len i32) (local $pos i32) (local $n i32)
    (local.set $len (i32.load (local.get $s)))
    (block $done (loop $next
      (br_if $done (i32.eq (local.get $n) (local.get $index)))
      (if (i32.ge_u (local.get $pos) (local.get $len)) (then (return (i32.const -1))))
      (drop (call $__utf8_next (local.get $s) (local.get $pos)))
      (local.set $pos (global.get $__utf8_at))
      (local.set $n (i32.add (local.get $n) (i32.const 1)))
      (br $next)))
    (local.get $pos))
  (func $__utf8_index (param $s i32) (param $bytes i32) (result i32)
    (local $pos i32) (local $n i32)
    (block $done (loop $next
      (br_if $done (i32.ge_u (local.get $pos) (local.get $bytes)))
      (drop (call $__utf8_next (local.get $s) (local.get $pos)))
      (local.set $pos (global.get $__utf8_at))
      (local.set $n (i32.add (local.get $n) (i32.const 1)))
      (br $next)))
    (local.get $n))
  (func $__char_at (param $s i32) (param $i i32) (result i32)
    (local $off i32)
    (local.set $off (call $__utf8_offset (local.get $s) (local.get $i)))
    (if (i32.or (i32.lt_s (local.get $off) (i32.const 0)) (i32.ge_u (local.get $off) (i32.load (local.get $s)))) (then unreachable))
    (call $__utf8_next (local.get $s) (local.get $off)))
  (func $__bytes_eq (param $a i32) (param $b i32) (param $n i32) (result i32)
    (local $i i32)
    (block $end (loop $next
      (br_if $end (i32.ge_u (local.get $i) (local.get $n)))
      (if (i32.ne (i32.load8_u (i32.add (local.get $a) (local.get $i))) (i32.load8_u (i32.add (local.get $b) (local.get $i))))
        (then (return (i32.const 0))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $next)))
    (i32.const 1))
  (func $__byte_find (param $s i32) (param $sub i32) (result i32)
    (local $ls i32) (local $lsub i32) (local $i i32)
    (local.set $ls (i32.load (local.get $s)))
    (local.set $lsub (i32.load (local.get $sub)))
    (block $none (loop $scan
      (br_if $none (i32.gt_s (local.get $i) (i32.sub (local.get $ls) (local.get $lsub))))
      (if (call $__bytes_eq (i32.add (i32.add (local.get $s) (i32.const 4)) (local.get $i)) (i32.add (local.get $sub) (i32.const 4)) (local.get $lsub))
        (then (return (local.get $i))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $scan)))
    (i32.const -1))
  (func $__utf8_scalar (param $cp i32) (result i32)
    (if (result i32) (i32.or (i32.or (i32.lt_s (local.get $cp) (i32.const 0)) (i32.gt_s (local.get $cp) (i32.const 1114111)))
                             (i32.and (i32.ge_s (local.get $cp) (i32.const 55296)) (i32.le_s (local.get $cp) (i32.const 57343))))
      (then (i32.const 65533)) (else (local.get $cp))))
  (func $__utf8_width (param $cp i32) (result i32)
    (local $v i32)
    (local.set $v (call $__utf8_scalar (local.get $cp)))
    (if (result i32) (i32.lt_u (local.get $v) (i32.const 128)) (then (i32.const 1))
      (else (if (result i32) (i32.lt_u (local.get $v) (i32.const 2048)) (then (i32.const 2))
        (else (if (result i32) (i32.lt_u (local.get $v) (i32.const 65536)) (then (i32.const 3)) (else (i32.const 4))))))))
  (func $__utf8_put (param $cp i32) (param $dst i32) (result i32)
    (local $v i32)
    (local.set $v (call $__utf8_scalar (local.get $cp)))
    (if (i32.lt_u (local.get $v) (i32.const 128)) (then
      (i32.store8 (local.get $dst) (local.get $v))
      (return (i32.const 1))))
    (if (i32.lt_u (local.get $v) (i32.const 2048)) (then
      (i32.store8 (local.get $dst) (i32.or (i32.shr_u (local.get $v) (i32.const 6)) (i32.const 192)))
      (i32.store8 offset=1 (local.get $dst) (i32.or (i32.and (local.get $v) (i32.const 63)) (i32.const 128)))
      (return (i32.const 2))))
    (if (i32.lt_u (local.get $v) (i32.const 65536)) (then
      (i32.store8 (local.get $dst) (i32.or (i32.shr_u (local.get $v) (i32.const 12)) (i32.const 224)))
      (i32.store8 offset=1 (local.get $dst) (i32.or (i32.and (i32.shr_u (local.get $v) (i32.const 6)) (i32.const 63)) (i32.const 128)))
      (i32.store8 offset=2 (local.get $dst) (i32.or (i32.and (local.get $v) (i32.const 63)) (i32.const 128)))
      (return (i32.const 3))))
    (i32.store8 (local.get $dst) (i32.or (i32.shr_u (local.get $v) (i32.const 18)) (i32.const 240)))
    (i32.store8 offset=1 (local.get $dst) (i32.or (i32.and (i32.shr_u (local.get $v) (i32.const 12)) (i32.const 63)) (i32.const 128)))
    (i32.store8 offset=2 (local.get $dst) (i32.or (i32.and (i32.shr_u (local.get $v) (i32.const 6)) (i32.const 63)) (i32.const 128)))
    (i32.store8 offset=3 (local.get $dst) (i32.or (i32.and (local.get $v) (i32.const 63)) (i32.const 128)))
    (i32.const 4))
  (func $__char_to_str (param $cp i32) (result i32)
    (local $p i32)
    (local.set $p (call $__alloc (i32.const 8)))
    (i32.store (local.get $p) (call $__utf8_put (local.get $cp) (i32.add (local.get $p) (i32.const 4))))
    (local.get $p))
  (func $chr (param $i i32) (result i32)
    (local.get $i))
  (func $toChars (param $s i32) (result i32) (local $n i32) (local $a i32) (local $pos i32) (local $i i32)
    (local.set $n (call $__str_length (local.get $s)))
    (local.set $a (call $__alloc (i32.add (i32.const 4) (i32.mul (local.get $n) (i32.const 4)))))
    (i32.store (local.get $a) (local.get $n))
    (block $done (loop $next
      (br_if $done (i32.ge_s (local.get $i) (local.get $n)))
      (i32.store (i32.add (i32.add (local.get $a) (i32.const 4)) (i32.mul (local.get $i) (i32.const 4)))
        (call $__utf8_next (local.get $s) (local.get $pos)))
      (local.set $pos (global.get $__utf8_at))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $next)))
    (local.get $a))
  (func $fromChars (param $c i32) (result i32) (local $n i32) (local $i i32) (local $bytes i32) (local $p i32) (local $at i32)
    (local.set $n (i32.load (local.get $c)))
    (block $measured (loop $measure
      (br_if $measured (i32.ge_s (local.get $i) (local.get $n)))
      (local.set $bytes (i32.add (local.get $bytes)
        (call $__utf8_width (i32.load (i32.add (i32.add (local.get $c) (i32.const 4)) (i32.mul (local.get $i) (i32.const 4)))))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $measure)))
    (local.set $p (call $__alloc (i32.add (i32.const 4) (local.get $bytes))))
    (i32.store (local.get $p) (local.get $bytes))
    (local.set $i (i32.const 0))
    (block $written (loop $write
      (br_if $written (i32.ge_s (local.get $i) (local.get $n)))
      (local.set $at (i32.add (local.get $at)
        (call $__utf8_put (i32.load (i32.add (i32.add (local.get $c) (i32.const 4)) (i32.mul (local.get $i) (i32.const 4))))
                          (i32.add (i32.add (local.get $p) (i32.const 4)) (local.get $at)))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $write)))
    (local.get $p))
  (func $waveSin (param $x f64) (result f64)
    (return (call $wave_sin (local.get $x)))
  )
  (func $tileFloor (param $x f64) (result f64)
    (return (call $tile_floor (local.get $x)))
  )
  (func $main
    (local $__t0 i32)
    (local $__t1 i32)
    (local $__t2 i32)
    (drop (block (result i32) (block (call $print_str (local.tee $__t0 (call $_doubleText (call $waveSin (f64.const 0.5))))) (call $__free (local.get $__t0))) (i32.const 0)))
    (drop (block (result i32) (block (call $print_str (local.tee $__t1 (call $_doubleText (call $tileFloor (f64.const 1.5))))) (call $__free (local.get $__t1))) (i32.const 0)))
    (drop (block (result i32) (block (call $print_str (local.tee $__t2 (call $_doubleText (call $cos (f64.const 0.0))))) (call $__free (local.get $__t2))) (i32.const 0)))
  )
  (func $_doubleText (param $value f64) (result i32)
    (local $bits i64)
    (local $negative i32)
    (local $biased i32)
    (local $fraction i64)
    (local $__t0 i32)
    (local.set $bits (i64.reinterpret_f64 (local.get $value)))
    (local.set $negative (i64.ne (i64.shr_u (local.get $bits) (i64.const 63)) (i64.const 0)))
    (local.set $biased (i32.wrap_i64 (i64.and (i64.shr_u (local.get $bits) (i64.const 52)) (i64.const 2047))))
    (local.set $fraction (i64.and (local.get $bits) (i64.sub (i64.shl (i64.const 1) (i64.const 52)) (i64.const 1))))
    (if (i32.eq (local.get $biased) (i32.const 2047))
      (then
        (return (call $_specialText (i64.ne (local.get $fraction) (i64.const 0)) (local.get $negative)))
      ))
    (if (if (result i32) (i32.eq (local.get $biased) (i32.const 0)) (then (i64.eq (local.get $fraction) (i64.const 0))) (else (i32.const 0)))
      (then
        (return (call $_decimalLayout (local.get $negative) (block (result i32)
  (local.set $__t0 (call $__alloc (i32.add (i32.const 4) (i32.mul (i32.const 1) (i32.const 4)))))
  (i32.store (local.get $__t0) (i32.const 1))
  (local.get $__t0)) (i32.const 1) (i32.const 0)))
      ))
    (if (i32.eq (local.get $biased) (i32.const 0))
      (then
        (return (call $_realText (local.get $negative) (local.get $fraction) (i32.const -1074) (i32.const 53) (i32.const -1074)))
      ))
    (return (call $_realText (local.get $negative) (i64.or (local.get $fraction) (i64.shl (i64.const 1) (i64.const 52))) (i32.sub (local.get $biased) (i32.const 1075)) (i32.const 53) (i32.const -1074)))
  )
  (func $_floatText (param $value f32) (result i32)
    (local $bits i64)
    (local $negative i32)
    (local $biased i32)
    (local $fraction i64)
    (local $__t0 i32)
    (local.set $bits (i64.extend_i32_u (i32.reinterpret_f32 (local.get $value))))
    (local.set $negative (i64.ne (i64.shr_u (local.get $bits) (i64.const 31)) (i64.const 0)))
    (local.set $biased (i32.wrap_i64 (i64.and (i64.shr_u (local.get $bits) (i64.const 23)) (i64.const 255))))
    (local.set $fraction (i64.and (local.get $bits) (i64.const 8388607)))
    (if (i32.eq (local.get $biased) (i32.const 255))
      (then
        (return (call $_specialText (i64.ne (local.get $fraction) (i64.const 0)) (local.get $negative)))
      ))
    (if (if (result i32) (i32.eq (local.get $biased) (i32.const 0)) (then (i64.eq (local.get $fraction) (i64.const 0))) (else (i32.const 0)))
      (then
        (return (call $_decimalLayout (local.get $negative) (block (result i32)
  (local.set $__t0 (call $__alloc (i32.add (i32.const 4) (i32.mul (i32.const 1) (i32.const 4)))))
  (i32.store (local.get $__t0) (i32.const 1))
  (local.get $__t0)) (i32.const 1) (i32.const 0)))
      ))
    (if (i32.eq (local.get $biased) (i32.const 0))
      (then
        (return (call $_realText (local.get $negative) (local.get $fraction) (i32.const -149) (i32.const 24) (i32.const -149)))
      ))
    (return (call $_realText (local.get $negative) (i64.or (local.get $fraction) (i64.const 8388608)) (i32.sub (local.get $biased) (i32.const 150)) (i32.const 24) (i32.const -149)))
  )
  (func $_specialText (param $nan i32) (param $negative i32) (result i32)
    (return (call $fromChars (call $toChars (if (result i32) (local.get $nan) (then (i32.const 1024)) (else (if (result i32) (local.get $negative) (then (i32.const 1032)) (else (i32.const 1048))))))))
  )
  (func $_decimalLayout (param $negative i32) (param $digits i32) (param $count i32) (param $point i32) (result i32)
    (local $__defer_0 i32)
    (local $chars i32)
    (local $__t0 i32)
    (local $at i32)
    (local $__t1 i32)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local $__t6 i32)
    (local $i i32)
    (local $__range_cursor_0 i64)
    (local $__range_bound_0 i64)
    (local $__range_step_0 i64)
    (local $__t7 i32)
    (local $__t8 i32)
    (local $__range_cursor_2 i64)
    (local $__range_bound_2 i64)
    (local $__range_step_2 i64)
    (local $__t9 i32)
    (local $__t10 i32)
    (local $__t11 i32)
    (local $__t12 i32)
    (local $__t13 i32)
    (local $__t14 i32)
    (local $__t15 i32)
    (local $whole i32)
    (local $__range_cursor_5 i64)
    (local $__range_bound_5 i64)
    (local $__range_step_5 i64)
    (local $__t16 i32)
    (local $__t17 i32)
    (local $__t18 i32)
    (local $__t19 i32)
    (local $__t20 i32)
    (local $__t21 i32)
    (local $__t22 i32)
    (local $__t23 i32)
    (local $__range_cursor_7 i64)
    (local $__range_bound_7 i64)
    (local $__range_step_7 i64)
    (local $__t24 i32)
    (local $__t25 i32)
    (local $__t26 i32)
    (local $__t27 i32)
    (local $__t28 i32)
    (local $__t29 i32)
    (local $__t30 i32)
    (local $__t31 i32)
    (local $__t32 i32)
    (local $__t33 i32)
    (local $__t34 i32)
    (local $__t35 i32)
    (local $__t36 i32)
    (local $__t37 i32)
    (local $__t38 i32)
    (local $__range_cursor_10 i64)
    (local $__range_bound_10 i64)
    (local $__range_step_10 i64)
    (local $__t39 i32)
    (local $__t40 i32)
    (local $__t41 i32)
    (local $__t42 i32)
    (local $__t43 i32)
    (local $__t44 i32)
    (local $__t45 i32)
    (local $__t46 i32)
    (local $__t47 i32)
    (local $__t48 i32)
    (local.set $chars (block (result i32)
  (local.set $__t0 (call $__alloc (i32.add (i32.const 4) (i32.mul (i32.add (local.get $count) (i32.const 12)) (i32.const 4)))))
  (i32.store (local.get $__t0) (i32.add (local.get $count) (i32.const 12)))
  (local.get $__t0)))
    (local.set $__defer_0 (i32.add (local.get $__defer_0) (i32.const 1)))
    (local.set $at (i32.const 0))
    (if (local.get $negative)
      (then
        (i32.store (block (result i32) (local.set $__t1 (local.get $chars)) (local.set $__t2 (i32.const 0)) (if (i32.ge_u (local.get $__t2) (i32.load (local.get $__t1))) (then unreachable)) (i32.add (i32.add (local.get $__t1) (i32.const 4)) (i32.mul (local.get $__t2) (i32.const 4)))) (i32.const 45))
        (local.set $at (i32.const 1))
      ))
    (if (if (result i32) (i32.ge_s (local.get $point) (i32.const -3)) (then (i32.lt_s (local.get $point) (i32.const 7))) (else (i32.const 0)))
      (then
        (if (i32.lt_s (local.get $point) (i32.const 0))
          (then
            (i32.store (block (result i32) (local.set $__t3 (local.get $chars)) (local.set $__t4 (local.get $at)) (if (i32.ge_u (local.get $__t4) (i32.load (local.get $__t3))) (then unreachable)) (i32.add (i32.add (local.get $__t3) (i32.const 4)) (i32.mul (local.get $__t4) (i32.const 4)))) (i32.const 48))
            (i32.store (block (result i32) (local.set $__t5 (local.get $chars)) (local.set $__t6 (i32.add (local.get $at) (i32.const 1))) (if (i32.ge_u (local.get $__t6) (i32.load (local.get $__t5))) (then unreachable)) (i32.add (i32.add (local.get $__t5) (i32.const 4)) (i32.mul (local.get $__t6) (i32.const 4)))) (i32.const 46))
            (local.set $at (i32.add (local.get $at) (i32.const 2)))
            (local.set $__range_cursor_0 (i64.extend_i32_s (i32.const 0)))
            (local.set $__range_bound_0 (i64.extend_i32_s (i32.sub (i32.sub (i32.const 0) (local.get $point)) (i32.const 1))))
            (local.set $__range_step_0 (i64.extend_i32_s (i32.const 1)))
            (if (i64.le_s (local.get $__range_step_0) (i64.const 0)) (then unreachable))
            (block $brk_1
              (loop $loop_1
                (br_if $brk_1 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_0))) (i64.lt_s (local.get $__range_cursor_0) (local.get $__range_bound_0)))))
                (block $cont_1
                  (i32.store (block (result i32) (local.set $__t7 (local.get $chars)) (local.set $__t8 (local.get $at)) (if (i32.ge_u (local.get $__t8) (i32.load (local.get $__t7))) (then unreachable)) (i32.add (i32.add (local.get $__t7) (i32.const 4)) (i32.mul (local.get $__t8) (i32.const 4)))) (i32.const 48))
                  (local.set $at (i32.add (local.get $at) (i32.const 1)))
                )
                (local.set $__range_cursor_0 (i64.add (local.get $__range_cursor_0) (local.get $__range_step_0)))
                (br $loop_1)
              )
            )
            (local.set $__range_cursor_2 (i64.extend_i32_s (i32.const 0)))
            (local.set $__range_bound_2 (i64.extend_i32_s (local.get $count)))
            (local.set $__range_step_2 (i64.extend_i32_s (i32.const 1)))
            (if (i64.le_s (local.get $__range_step_2) (i64.const 0)) (then unreachable))
            (block $brk_3
              (loop $loop_3
                (br_if $brk_3 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_2))) (i64.lt_s (local.get $__range_cursor_2) (local.get $__range_bound_2)))))
                (block $cont_3
                  (i32.store (block (result i32) (local.set $__t9 (local.get $chars)) (local.set $__t10 (local.get $at)) (if (i32.ge_u (local.get $__t10) (i32.load (local.get $__t9))) (then unreachable)) (i32.add (i32.add (local.get $__t9) (i32.const 4)) (i32.mul (local.get $__t10) (i32.const 4)))) (call $chr (i32.add (i32.const 48) (i32.load (block (result i32) (local.set $__t11 (local.get $digits)) (local.set $__t12 (local.get $i)) (if (i32.ge_u (local.get $__t12) (i32.load (local.get $__t11))) (then unreachable)) (i32.add (i32.add (local.get $__t11) (i32.const 4)) (i32.mul (local.get $__t12) (i32.const 4))))))))
                  (local.set $at (i32.add (local.get $at) (i32.const 1)))
                )
                (local.set $__range_cursor_2 (i64.add (local.get $__range_cursor_2) (local.get $__range_step_2)))
                (br $loop_3)
              )
            )
            (local.set $__t15 (call $_charsText (local.get $chars) (i32.const 0) (local.get $at)))
            (block $defer_done_4 (loop $defer_next_4
            (br_if $defer_done_4 (i32.eqz (local.get $__defer_0)))
            (local.set $__defer_0 (i32.sub (local.get $__defer_0) (i32.const 1)))
            (drop (block (result i32) (call $__azora_drop_pack_0 (block (result i32) (local.set $__t14 (local.get $chars)) (local.set $chars (i32.const 0)) (local.get $__t14))) (i32.const 0)))
            (br $defer_next_4)))
            (return (local.get $__t15))
          ))
        (local.set $whole (i32.add (local.get $point) (i32.const 1)))
        (local.set $__range_cursor_5 (i64.extend_i32_s (i32.const 0)))
        (local.set $__range_bound_5 (i64.extend_i32_s (local.get $whole)))
        (local.set $__range_step_5 (i64.extend_i32_s (i32.const 1)))
        (if (i64.le_s (local.get $__range_step_5) (i64.const 0)) (then unreachable))
        (block $brk_6
          (loop $loop_6
            (br_if $brk_6 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_5))) (i64.lt_s (local.get $__range_cursor_5) (local.get $__range_bound_5)))))
            (block $cont_6
              (i32.store (block (result i32) (local.set $__t16 (local.get $chars)) (local.set $__t17 (local.get $at)) (if (i32.ge_u (local.get $__t17) (i32.load (local.get $__t16))) (then unreachable)) (i32.add (i32.add (local.get $__t16) (i32.const 4)) (i32.mul (local.get $__t17) (i32.const 4)))) (if (result i32) (i32.lt_s (local.get $i) (local.get $count)) (then (call $chr (i32.add (i32.const 48) (i32.load (block (result i32) (local.set $__t18 (local.get $digits)) (local.set $__t19 (local.get $i)) (if (i32.ge_u (local.get $__t19) (i32.load (local.get $__t18))) (then unreachable)) (i32.add (i32.add (local.get $__t18) (i32.const 4)) (i32.mul (local.get $__t19) (i32.const 4)))))))) (else (i32.const 48))))
              (local.set $at (i32.add (local.get $at) (i32.const 1)))
            )
            (local.set $__range_cursor_5 (i64.add (local.get $__range_cursor_5) (local.get $__range_step_5)))
            (br $loop_6)
          )
        )
        (i32.store (block (result i32) (local.set $__t20 (local.get $chars)) (local.set $__t21 (local.get $at)) (if (i32.ge_u (local.get $__t21) (i32.load (local.get $__t20))) (then unreachable)) (i32.add (i32.add (local.get $__t20) (i32.const 4)) (i32.mul (local.get $__t21) (i32.const 4)))) (i32.const 46))
        (local.set $at (i32.add (local.get $at) (i32.const 1)))
        (if (i32.le_s (local.get $count) (local.get $whole))
          (then
            (i32.store (block (result i32) (local.set $__t22 (local.get $chars)) (local.set $__t23 (local.get $at)) (if (i32.ge_u (local.get $__t23) (i32.load (local.get $__t22))) (then unreachable)) (i32.add (i32.add (local.get $__t22) (i32.const 4)) (i32.mul (local.get $__t23) (i32.const 4)))) (i32.const 48))
            (local.set $at (i32.add (local.get $at) (i32.const 1)))
          ))
        (local.set $__range_cursor_7 (i64.extend_i32_s (local.get $whole)))
        (local.set $__range_bound_7 (i64.extend_i32_s (local.get $count)))
        (local.set $__range_step_7 (i64.extend_i32_s (i32.const 1)))
        (if (i64.le_s (local.get $__range_step_7) (i64.const 0)) (then unreachable))
        (block $brk_8
          (loop $loop_8
            (br_if $brk_8 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_7))) (i64.lt_s (local.get $__range_cursor_7) (local.get $__range_bound_7)))))
            (block $cont_8
              (i32.store (block (result i32) (local.set $__t24 (local.get $chars)) (local.set $__t25 (local.get $at)) (if (i32.ge_u (local.get $__t25) (i32.load (local.get $__t24))) (then unreachable)) (i32.add (i32.add (local.get $__t24) (i32.const 4)) (i32.mul (local.get $__t25) (i32.const 4)))) (call $chr (i32.add (i32.const 48) (i32.load (block (result i32) (local.set $__t26 (local.get $digits)) (local.set $__t27 (local.get $i)) (if (i32.ge_u (local.get $__t27) (i32.load (local.get $__t26))) (then unreachable)) (i32.add (i32.add (local.get $__t26) (i32.const 4)) (i32.mul (local.get $__t27) (i32.const 4))))))))
              (local.set $at (i32.add (local.get $at) (i32.const 1)))
            )
            (local.set $__range_cursor_7 (i64.add (local.get $__range_cursor_7) (local.get $__range_step_7)))
            (br $loop_8)
          )
        )
        (local.set $__t30 (call $_charsText (local.get $chars) (i32.const 0) (local.get $at)))
        (block $defer_done_9 (loop $defer_next_9
        (br_if $defer_done_9 (i32.eqz (local.get $__defer_0)))
        (local.set $__defer_0 (i32.sub (local.get $__defer_0) (i32.const 1)))
        (drop (block (result i32) (call $__azora_drop_pack_0 (block (result i32) (local.set $__t29 (local.get $chars)) (local.set $chars (i32.const 0)) (local.get $__t29))) (i32.const 0)))
        (br $defer_next_9)))
        (return (local.get $__t30))
      ))
    (i32.store (block (result i32) (local.set $__t31 (local.get $chars)) (local.set $__t32 (local.get $at)) (if (i32.ge_u (local.get $__t32) (i32.load (local.get $__t31))) (then unreachable)) (i32.add (i32.add (local.get $__t31) (i32.const 4)) (i32.mul (local.get $__t32) (i32.const 4)))) (call $chr (i32.add (i32.const 48) (i32.load (block (result i32) (local.set $__t33 (local.get $digits)) (local.set $__t34 (i32.const 0)) (if (i32.ge_u (local.get $__t34) (i32.load (local.get $__t33))) (then unreachable)) (i32.add (i32.add (local.get $__t33) (i32.const 4)) (i32.mul (local.get $__t34) (i32.const 4))))))))
    (i32.store (block (result i32) (local.set $__t35 (local.get $chars)) (local.set $__t36 (i32.add (local.get $at) (i32.const 1))) (if (i32.ge_u (local.get $__t36) (i32.load (local.get $__t35))) (then unreachable)) (i32.add (i32.add (local.get $__t35) (i32.const 4)) (i32.mul (local.get $__t36) (i32.const 4)))) (i32.const 46))
    (local.set $at (i32.add (local.get $at) (i32.const 2)))
    (if (i32.eq (local.get $count) (i32.const 1))
      (then
        (i32.store (block (result i32) (local.set $__t37 (local.get $chars)) (local.set $__t38 (local.get $at)) (if (i32.ge_u (local.get $__t38) (i32.load (local.get $__t37))) (then unreachable)) (i32.add (i32.add (local.get $__t37) (i32.const 4)) (i32.mul (local.get $__t38) (i32.const 4)))) (i32.const 48))
        (local.set $at (i32.add (local.get $at) (i32.const 1)))
      ))
    (local.set $__range_cursor_10 (i64.extend_i32_s (i32.const 1)))
    (local.set $__range_bound_10 (i64.extend_i32_s (local.get $count)))
    (local.set $__range_step_10 (i64.extend_i32_s (i32.const 1)))
    (if (i64.le_s (local.get $__range_step_10) (i64.const 0)) (then unreachable))
    (block $brk_11
      (loop $loop_11
        (br_if $brk_11 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_10))) (i64.lt_s (local.get $__range_cursor_10) (local.get $__range_bound_10)))))
        (block $cont_11
          (i32.store (block (result i32) (local.set $__t39 (local.get $chars)) (local.set $__t40 (local.get $at)) (if (i32.ge_u (local.get $__t40) (i32.load (local.get $__t39))) (then unreachable)) (i32.add (i32.add (local.get $__t39) (i32.const 4)) (i32.mul (local.get $__t40) (i32.const 4)))) (call $chr (i32.add (i32.const 48) (i32.load (block (result i32) (local.set $__t41 (local.get $digits)) (local.set $__t42 (local.get $i)) (if (i32.ge_u (local.get $__t42) (i32.load (local.get $__t41))) (then unreachable)) (i32.add (i32.add (local.get $__t41) (i32.const 4)) (i32.mul (local.get $__t42) (i32.const 4))))))))
          (local.set $at (i32.add (local.get $at) (i32.const 1)))
        )
        (local.set $__range_cursor_10 (i64.add (local.get $__range_cursor_10) (local.get $__range_step_10)))
        (br $loop_11)
      )
    )
    (local.set $__t45 (block (result i32) (local.set $__t48 (call $__str_concat (call $_charsText (local.get $chars) (i32.const 0) (local.get $at)) (block (result i32) (local.set $__t47 (call $__str_concat (i32.const 1060) (local.tee $__t46 (call $__int_to_str (local.get $point))))) (call $__free (local.get $__t46)) (local.get $__t47)))) (call $__free (local.get $__t47)) (local.get $__t48)))
    (block $defer_done_12 (loop $defer_next_12
    (br_if $defer_done_12 (i32.eqz (local.get $__defer_0)))
    (local.set $__defer_0 (i32.sub (local.get $__defer_0) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_0 (block (result i32) (local.set $__t44 (local.get $chars)) (local.set $chars (i32.const 0)) (local.get $__t44))) (i32.const 0)))
    (br $defer_next_12)))
    (return (local.get $__t45))
  )
  (func $_realText (param $negative i32) (param $mantissa i64) (param $exponent i32) (param $precision i32) (param $least i32) (result i32)
    (local $__defer_0 i32)
    (local $__defer_1 i32)
    (local $__defer_2 i32)
    (local $__defer_3 i32)
    (local $__defer_4 i32)
    (local $__defer_5 i32)
    (local $__defer_6 i32)
    (local $__defer_7 i32)
    (local $__defer_8 i32)
    (local $__defer_9 i32)
    (local $even i32)
    (local $shift i32)
    (local $__t0 i64)
    (local $up i32)
    (local $down i32)
    (local $r i32)
    (local $s i32)
    (local $mPlus i32)
    (local $mMinus i32)
    (local $bits i32)
    (local $rest i64)
    (local $binary i32)
    (local $k i32)
    (local $scratch i32)
    (local $reach i32)
    (local $digits i32)
    (local $__t1 i32)
    (local $count i32)
    (local $digit i32)
    (local $low i32)
    (local $below i32)
    (local $high i32)
    (local $above i32)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $last i32)
    (local $half i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local $point i32)
    (local $tenR i32)
    (local $remainder i32)
    (local $t i32)
    (local $ts i32)
    (local $tenMinus i32)
    (local $lowReach i32)
    (local $highReach i32)
    (local $two i32)
    (local $__t6 i32)
    (local $__t7 i32)
    (local $__t8 i32)
    (local $__t9 i32)
    (local $__t10 i32)
    (local $__t11 i32)
    (local $__t12 i32)
    (local $__t13 i32)
    (local $__t14 i32)
    (local $__t15 i32)
    (local $__t16 i32)
    (local $__t17 i32)
    (local $__t18 i32)
    (local $__t19 i32)
    (local $__t20 i32)
    (local $__t21 i32)
    (local $__t22 i32)
    (local $__t23 i32)
    (local $__t24 i32)
    (local $__t25 i32)
    (local $__t26 i32)
    (local $__t27 i32)
    (local $__t28 i32)
    (local $__t29 i32)
    (local $__t30 i32)
    (local $__t31 i32)
    (local $__t32 i32)
    (local $__t33 i32)
    (local $__t34 i32)
    (local $__t35 i32)
    (local $__t36 i32)
    (local $__t37 i32)
    (local $__t38 i32)
    (local $__t39 i32)
    (local $__t40 i32)
    (local $__t41 i32)
    (local $__t42 i32)
    (local.set $even (i64.eq (i64.rem_u (local.get $mantissa) (i64.const 2)) (i64.const 0)))
    (local.set $shift (if (result i32) (if (result i32) (i64.eq (local.get $mantissa) (i64.shl (i64.const 1) (block (result i64) (local.set $__t0 (i64.extend_i32_s (i32.sub (local.get $precision) (i32.const 1)))) (if (i64.ge_u (local.get $__t0) (i64.const 64)) (then unreachable)) (local.get $__t0)))) (then (i32.gt_s (local.get $exponent) (local.get $least))) (else (i32.const 0))) (then (i32.const 2)) (else (i32.const 1))))
    (local.set $up (if (result i32) (i32.gt_s (local.get $exponent) (i32.const 0)) (then (local.get $exponent)) (else (i32.const 0))))
    (local.set $down (if (result i32) (i32.lt_s (local.get $exponent) (i32.const 0)) (then (i32.sub (i32.const 0) (local.get $exponent))) (else (i32.const 0))))
    (local.set $r (call $_bigOf (local.get $mantissa)))
    (local.set $__defer_0 (i32.add (local.get $__defer_0) (i32.const 1)))
    (drop (block (result i32) (call $_bigShift (local.get $r) (i32.add (local.get $up) (local.get $shift))) (i32.const 0)))
    (local.set $s (call $_bigOf (i64.const 1)))
    (local.set $__defer_1 (i32.add (local.get $__defer_1) (i32.const 1)))
    (drop (block (result i32) (call $_bigShift (local.get $s) (i32.add (local.get $shift) (local.get $down))) (i32.const 0)))
    (local.set $mPlus (call $_bigOf (i64.const 1)))
    (local.set $__defer_2 (i32.add (local.get $__defer_2) (i32.const 1)))
    (drop (block (result i32) (call $_bigShift (local.get $mPlus) (i32.sub (i32.add (local.get $up) (local.get $shift)) (i32.const 1))) (i32.const 0)))
    (local.set $mMinus (call $_bigOf (i64.const 1)))
    (local.set $__defer_3 (i32.add (local.get $__defer_3) (i32.const 1)))
    (drop (block (result i32) (call $_bigShift (local.get $mMinus) (local.get $up)) (i32.const 0)))
    (local.set $bits (i32.const 0))
    (local.set $rest (local.get $mantissa))
    (block $brk_0
      (loop $loop_0
        (br_if $brk_0 (i32.eqz (i64.ne (local.get $rest) (i64.const 0))))
        (local.set $bits (i32.add (local.get $bits) (i32.const 1)))
        (local.set $rest (i64.shr_u (local.get $rest) (i64.const 1)))
        (br $loop_0)
      )
    )
    (local.set $binary (i32.mul (i32.sub (i32.add (local.get $exponent) (local.get $bits)) (i32.const 1)) (i32.const 1233)))
    (local.set $k (i32.add (if (result i32) (i32.ge_s (local.get $binary) (i32.const 0)) (then (i32.div_s (local.get $binary) (i32.const 4096))) (else (i32.sub (i32.const 0) (i32.div_s (i32.sub (i32.const 4095) (local.get $binary)) (i32.const 4096))))) (i32.const 1)))
    (if (i32.ge_s (local.get $k) (i32.const 0))
      (then
        (drop (block (result i32) (call $_bigMultiplyByPowerOf10 (local.get $s) (local.get $k)) (i32.const 0)))
      )
      (else
        (drop (block (result i32) (call $_bigMultiplyByPowerOf10 (local.get $r) (i32.sub (i32.const 0) (local.get $k))) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiplyByPowerOf10 (local.get $mPlus) (i32.sub (i32.const 0) (local.get $k))) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiplyByPowerOf10 (local.get $mMinus) (i32.sub (i32.const 0) (local.get $k))) (i32.const 0)))
      ))
    (local.set $scratch (call $_bigOf (i64.const 0)))
    (local.set $__defer_4 (i32.add (local.get $__defer_4) (i32.const 1)))
    (block $brk_1
      (loop $loop_1
        (br_if $brk_1 (i32.eqz (i32.const 1)))
        (drop (block (result i32) (call $_bigSum (local.get $scratch) (local.get $r) (local.get $mPlus)) (i32.const 0)))
        (local.set $reach (call $_bigCompare (local.get $scratch) (local.get $s)))
        (if (if (result i32) (i32.lt_s (local.get $reach) (i32.const 0)) (then (i32.const 1)) (else (if (result i32) (i32.eqz (local.get $even)) (then (i32.eq (local.get $reach) (i32.const 0))) (else (i32.const 0)))))
          (then
            (br $brk_1)
          ))
        (drop (block (result i32) (call $_bigMultiply (local.get $s) (i64.const 10)) (i32.const 0)))
        (local.set $k (i32.add (local.get $k) (i32.const 1)))
        (br $loop_1)
      )
    )
    (block $brk_2
      (loop $loop_2
        (br_if $brk_2 (i32.eqz (i32.const 1)))
        (drop (block (result i32) (call $_bigSum (local.get $scratch) (local.get $r) (local.get $mPlus)) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiply (local.get $scratch) (i64.const 10)) (i32.const 0)))
        (local.set $reach (call $_bigCompare (local.get $scratch) (local.get $s)))
        (if (if (result i32) (i32.gt_s (local.get $reach) (i32.const 0)) (then (i32.const 1)) (else (if (result i32) (local.get $even) (then (i32.eq (local.get $reach) (i32.const 0))) (else (i32.const 0)))))
          (then
            (br $brk_2)
          ))
        (drop (block (result i32) (call $_bigMultiply (local.get $r) (i64.const 10)) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiply (local.get $mPlus) (i64.const 10)) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiply (local.get $mMinus) (i64.const 10)) (i32.const 0)))
        (local.set $k (i32.sub (local.get $k) (i32.const 1)))
        (br $loop_2)
      )
    )
    (local.set $digits (block (result i32)
  (local.set $__t1 (call $__alloc (i32.add (i32.const 4) (i32.mul (i32.const 20) (i32.const 4)))))
  (i32.store (local.get $__t1) (i32.const 20))
  (local.get $__t1)))
    (local.set $__defer_5 (i32.add (local.get $__defer_5) (i32.const 1)))
    (local.set $count (i32.const 0))
    (local.set $digit (i32.const 0))
    (block $brk_3
      (loop $loop_3
        (br_if $brk_3 (i32.eqz (i32.const 1)))
        (drop (block (result i32) (call $_bigMultiply (local.get $r) (i64.const 10)) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiply (local.get $mPlus) (i64.const 10)) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiply (local.get $mMinus) (i64.const 10)) (i32.const 0)))
        (local.set $digit (i32.const 0))
        (block $brk_4
          (loop $loop_4
            (br_if $brk_4 (i32.eqz (i32.ge_s (call $_bigCompare (local.get $r) (local.get $s)) (i32.const 0))))
            (drop (block (result i32) (call $_bigSubtract (local.get $r) (local.get $s)) (i32.const 0)))
            (local.set $digit (i32.add (local.get $digit) (i32.const 1)))
            (br $loop_4)
          )
        )
        (local.set $low (call $_bigCompare (local.get $r) (local.get $mMinus)))
        (local.set $below (if (result i32) (i32.lt_s (local.get $low) (i32.const 0)) (then (i32.const 1)) (else (if (result i32) (local.get $even) (then (i32.eq (local.get $low) (i32.const 0))) (else (i32.const 0))))))
        (drop (block (result i32) (call $_bigSum (local.get $scratch) (local.get $r) (local.get $mPlus)) (i32.const 0)))
        (local.set $high (call $_bigCompare (local.get $scratch) (local.get $s)))
        (local.set $above (if (result i32) (i32.gt_s (local.get $high) (i32.const 0)) (then (i32.const 1)) (else (if (result i32) (local.get $even) (then (i32.eq (local.get $high) (i32.const 0))) (else (i32.const 0))))))
        (if (if (result i32) (i32.eqz (local.get $below)) (then (i32.eqz (local.get $above))) (else (i32.const 0)))
          (then
            (i32.store (block (result i32) (local.set $__t2 (local.get $digits)) (local.set $__t3 (local.get $count)) (if (i32.ge_u (local.get $__t3) (i32.load (local.get $__t2))) (then unreachable)) (i32.add (i32.add (local.get $__t2) (i32.const 4)) (i32.mul (local.get $__t3) (i32.const 4)))) (local.get $digit))
            (local.set $count (i32.add (local.get $count) (i32.const 1)))
            (br $loop_3)
          ))
        (local.set $last (local.get $digit))
        (if (if (result i32) (local.get $above) (then (i32.eqz (local.get $below))) (else (i32.const 0)))
          (then
            (local.set $last (i32.add (local.get $digit) (i32.const 1)))
          ))
        (if (if (result i32) (local.get $above) (then (local.get $below)) (else (i32.const 0)))
          (then
            (drop (block (result i32) (call $_bigSet (local.get $scratch) (local.get $r)) (i32.const 0)))
            (drop (block (result i32) (call $_bigMultiply (local.get $scratch) (i64.const 2)) (i32.const 0)))
            (local.set $half (call $_bigCompare (local.get $scratch) (local.get $s)))
            (if (if (result i32) (i32.gt_s (local.get $half) (i32.const 0)) (then (i32.const 1)) (else (if (result i32) (i32.eq (local.get $half) (i32.const 0)) (then (i32.eq (i32.rem_s (local.get $digit) (i32.const 2)) (i32.const 1))) (else (i32.const 0)))))
              (then
                (local.set $last (i32.add (local.get $digit) (i32.const 1)))
              ))
          ))
        (i32.store (block (result i32) (local.set $__t4 (local.get $digits)) (local.set $__t5 (local.get $count)) (if (i32.ge_u (local.get $__t5) (i32.load (local.get $__t4))) (then unreachable)) (i32.add (i32.add (local.get $__t4) (i32.const 4)) (i32.mul (local.get $__t5) (i32.const 4)))) (local.get $last))
        (local.set $count (i32.add (local.get $count) (i32.const 1)))
        (br $brk_3)
        (br $loop_3)
      )
    )
    (local.set $point (i32.sub (local.get $k) (i32.const 1)))
    (if (i32.eq (local.get $count) (i32.const 1))
      (then
        (local.set $tenR (call $_bigOf (i64.const 0)))
        (local.set $__defer_6 (i32.add (local.get $__defer_6) (i32.const 1)))
        (drop (block (result i32) (call $_bigSet (local.get $tenR) (local.get $r)) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiply (local.get $tenR) (i64.const 10)) (i32.const 0)))
        (local.set $remainder (call $_bigOf (i64.const 0)))
        (local.set $__defer_7 (i32.add (local.get $__defer_7) (i32.const 1)))
        (drop (block (result i32) (call $_bigSet (local.get $remainder) (local.get $tenR)) (i32.const 0)))
        (local.set $t (i32.const 0))
        (block $brk_5
          (loop $loop_5
            (br_if $brk_5 (i32.eqz (i32.ge_s (call $_bigCompare (local.get $remainder) (local.get $s)) (i32.const 0))))
            (drop (block (result i32) (call $_bigSubtract (local.get $remainder) (local.get $s)) (i32.const 0)))
            (local.set $t (i32.add (local.get $t) (i32.const 1)))
            (br $loop_5)
          )
        )
        (drop (block (result i32) (call $_bigMultiply (local.get $remainder) (i64.const 2)) (i32.const 0)))
        (local.set $half (call $_bigCompare (local.get $remainder) (local.get $s)))
        (if (if (result i32) (i32.gt_s (local.get $half) (i32.const 0)) (then (i32.const 1)) (else (if (result i32) (i32.eq (local.get $half) (i32.const 0)) (then (i32.eq (i32.rem_s (local.get $t) (i32.const 2)) (i32.const 1))) (else (i32.const 0)))))
          (then
            (local.set $t (i32.add (local.get $t) (i32.const 1)))
          ))
        (local.set $ts (call $_bigOf (i64.const 0)))
        (local.set $__defer_8 (i32.add (local.get $__defer_8) (i32.const 1)))
        (drop (block (result i32) (call $_bigSet (local.get $ts) (local.get $s)) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiply (local.get $ts) (i64.extend_i32_s (local.get $t))) (i32.const 0)))
        (local.set $tenMinus (call $_bigOf (i64.const 0)))
        (local.set $__defer_9 (i32.add (local.get $__defer_9) (i32.const 1)))
        (drop (block (result i32) (call $_bigSet (local.get $tenMinus) (local.get $mMinus)) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiply (local.get $tenMinus) (i64.const 10)) (i32.const 0)))
        (drop (block (result i32) (call $_bigSum (local.get $scratch) (local.get $ts) (local.get $tenMinus)) (i32.const 0)))
        (local.set $lowReach (call $_bigCompare (local.get $tenR) (local.get $scratch)))
        (drop (block (result i32) (call $_bigSum (local.get $scratch) (local.get $r) (local.get $mPlus)) (i32.const 0)))
        (drop (block (result i32) (call $_bigMultiply (local.get $scratch) (i64.const 10)) (i32.const 0)))
        (local.set $highReach (call $_bigCompare (local.get $ts) (local.get $scratch)))
        (if (if (result i32) (if (result i32) (i32.lt_s (local.get $lowReach) (i32.const 0)) (then (i32.const 1)) (else (if (result i32) (local.get $even) (then (i32.eq (local.get $lowReach) (i32.const 0))) (else (i32.const 0))))) (then (if (result i32) (i32.lt_s (local.get $highReach) (i32.const 0)) (then (i32.const 1)) (else (if (result i32) (local.get $even) (then (i32.eq (local.get $highReach) (i32.const 0))) (else (i32.const 0)))))) (else (i32.const 0)))
          (then
            (local.set $two (i32.add (i32.mul (local.get $digit) (i32.const 10)) (local.get $t)))
            (if (i32.eq (local.get $two) (i32.const 100))
              (then
                (i32.store (block (result i32) (local.set $__t6 (local.get $digits)) (local.set $__t7 (i32.const 0)) (if (i32.ge_u (local.get $__t7) (i32.load (local.get $__t6))) (then unreachable)) (i32.add (i32.add (local.get $__t6) (i32.const 4)) (i32.mul (local.get $__t7) (i32.const 4)))) (i32.const 1))
                (local.set $point (i32.add (local.get $point) (i32.const 1)))
              )
              (else
                (if (i32.eq (i32.rem_s (local.get $two) (i32.const 10)) (i32.const 0))
                  (then
                    (i32.store (block (result i32) (local.set $__t8 (local.get $digits)) (local.set $__t9 (i32.const 0)) (if (i32.ge_u (local.get $__t9) (i32.load (local.get $__t8))) (then unreachable)) (i32.add (i32.add (local.get $__t8) (i32.const 4)) (i32.mul (local.get $__t9) (i32.const 4)))) (i32.div_s (local.get $two) (i32.const 10)))
                  )
                  (else
                    (i32.store (block (result i32) (local.set $__t10 (local.get $digits)) (local.set $__t11 (i32.const 0)) (if (i32.ge_u (local.get $__t11) (i32.load (local.get $__t10))) (then unreachable)) (i32.add (i32.add (local.get $__t10) (i32.const 4)) (i32.mul (local.get $__t11) (i32.const 4)))) (i32.div_s (local.get $two) (i32.const 10)))
                    (i32.store (block (result i32) (local.set $__t12 (local.get $digits)) (local.set $__t13 (i32.const 1)) (if (i32.ge_u (local.get $__t13) (i32.load (local.get $__t12))) (then unreachable)) (i32.add (i32.add (local.get $__t12) (i32.const 4)) (i32.mul (local.get $__t13) (i32.const 4)))) (i32.rem_s (local.get $two) (i32.const 10)))
                    (local.set $count (i32.const 2))
                  ))
              ))
          ))
        (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t15 (local.get $tenMinus)) (local.set $tenMinus (i32.const 0)) (local.get $__t15))) (i32.const 0)))
        (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t17 (local.get $ts)) (local.set $ts (i32.const 0)) (local.get $__t17))) (i32.const 0)))
        (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t19 (local.get $remainder)) (local.set $remainder (i32.const 0)) (local.get $__t19))) (i32.const 0)))
        (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t21 (local.get $tenR)) (local.set $tenR (i32.const 0)) (local.get $__t21))) (i32.const 0)))
      ))
    (local.set $__t42 (call $_decimalLayout (local.get $negative) (local.get $digits) (local.get $count) (local.get $point)))
    (block $defer_done_6 (loop $defer_next_6
    (br_if $defer_done_6 (i32.eqz (local.get $__defer_9)))
    (local.set $__defer_9 (i32.sub (local.get $__defer_9) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t23 (local.get $tenMinus)) (local.set $tenMinus (i32.const 0)) (local.get $__t23))) (i32.const 0)))
    (br $defer_next_6)))
    (block $defer_done_7 (loop $defer_next_7
    (br_if $defer_done_7 (i32.eqz (local.get $__defer_8)))
    (local.set $__defer_8 (i32.sub (local.get $__defer_8) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t25 (local.get $ts)) (local.set $ts (i32.const 0)) (local.get $__t25))) (i32.const 0)))
    (br $defer_next_7)))
    (block $defer_done_8 (loop $defer_next_8
    (br_if $defer_done_8 (i32.eqz (local.get $__defer_7)))
    (local.set $__defer_7 (i32.sub (local.get $__defer_7) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t27 (local.get $remainder)) (local.set $remainder (i32.const 0)) (local.get $__t27))) (i32.const 0)))
    (br $defer_next_8)))
    (block $defer_done_9 (loop $defer_next_9
    (br_if $defer_done_9 (i32.eqz (local.get $__defer_6)))
    (local.set $__defer_6 (i32.sub (local.get $__defer_6) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t29 (local.get $tenR)) (local.set $tenR (i32.const 0)) (local.get $__t29))) (i32.const 0)))
    (br $defer_next_9)))
    (block $defer_done_10 (loop $defer_next_10
    (br_if $defer_done_10 (i32.eqz (local.get $__defer_5)))
    (local.set $__defer_5 (i32.sub (local.get $__defer_5) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_2 (block (result i32) (local.set $__t31 (local.get $digits)) (local.set $digits (i32.const 0)) (local.get $__t31))) (i32.const 0)))
    (br $defer_next_10)))
    (block $defer_done_11 (loop $defer_next_11
    (br_if $defer_done_11 (i32.eqz (local.get $__defer_4)))
    (local.set $__defer_4 (i32.sub (local.get $__defer_4) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t33 (local.get $scratch)) (local.set $scratch (i32.const 0)) (local.get $__t33))) (i32.const 0)))
    (br $defer_next_11)))
    (block $defer_done_12 (loop $defer_next_12
    (br_if $defer_done_12 (i32.eqz (local.get $__defer_3)))
    (local.set $__defer_3 (i32.sub (local.get $__defer_3) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t35 (local.get $mMinus)) (local.set $mMinus (i32.const 0)) (local.get $__t35))) (i32.const 0)))
    (br $defer_next_12)))
    (block $defer_done_13 (loop $defer_next_13
    (br_if $defer_done_13 (i32.eqz (local.get $__defer_2)))
    (local.set $__defer_2 (i32.sub (local.get $__defer_2) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t37 (local.get $mPlus)) (local.set $mPlus (i32.const 0)) (local.get $__t37))) (i32.const 0)))
    (br $defer_next_13)))
    (block $defer_done_14 (loop $defer_next_14
    (br_if $defer_done_14 (i32.eqz (local.get $__defer_1)))
    (local.set $__defer_1 (i32.sub (local.get $__defer_1) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t39 (local.get $s)) (local.set $s (i32.const 0)) (local.get $__t39))) (i32.const 0)))
    (br $defer_next_14)))
    (block $defer_done_15 (loop $defer_next_15
    (br_if $defer_done_15 (i32.eqz (local.get $__defer_0)))
    (local.set $__defer_0 (i32.sub (local.get $__defer_0) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t41 (local.get $r)) (local.set $r (i32.const 0)) (local.get $__t41))) (i32.const 0)))
    (br $defer_next_15)))
    (return (local.get $__t42))
  )
  (func $_charsText (param $chars i32) (param $start i32) (param $end i32) (result i32)
    (local $__defer_0 i32)
    (local $part i32)
    (local $__t0 i32)
    (local $k i32)
    (local $__range_cursor_0 i64)
    (local $__range_bound_0 i64)
    (local $__range_step_0 i64)
    (local $__t1 i32)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local $__t6 i32)
    (local $__t7 i32)
    (local.set $part (block (result i32)
  (local.set $__t0 (call $__alloc (i32.add (i32.const 4) (i32.mul (i32.sub (local.get $end) (local.get $start)) (i32.const 4)))))
  (i32.store (local.get $__t0) (i32.sub (local.get $end) (local.get $start)))
  (local.get $__t0)))
    (local.set $__defer_0 (i32.add (local.get $__defer_0) (i32.const 1)))
    (local.set $__range_cursor_0 (i64.extend_i32_s (local.get $start)))
    (local.set $__range_bound_0 (i64.extend_i32_s (local.get $end)))
    (local.set $__range_step_0 (i64.extend_i32_s (i32.const 1)))
    (if (i64.le_s (local.get $__range_step_0) (i64.const 0)) (then unreachable))
    (block $brk_1
      (loop $loop_1
        (br_if $brk_1 (i32.eqz (block (result i32) (local.set $k (i32.wrap_i64 (local.get $__range_cursor_0))) (i64.lt_s (local.get $__range_cursor_0) (local.get $__range_bound_0)))))
        (block $cont_1
          (i32.store (block (result i32) (local.set $__t1 (local.get $part)) (local.set $__t2 (i32.sub (local.get $k) (local.get $start))) (if (i32.ge_u (local.get $__t2) (i32.load (local.get $__t1))) (then unreachable)) (i32.add (i32.add (local.get $__t1) (i32.const 4)) (i32.mul (local.get $__t2) (i32.const 4)))) (i32.load (block (result i32) (local.set $__t3 (local.get $chars)) (local.set $__t4 (local.get $k)) (if (i32.ge_u (local.get $__t4) (i32.load (local.get $__t3))) (then unreachable)) (i32.add (i32.add (local.get $__t3) (i32.const 4)) (i32.mul (local.get $__t4) (i32.const 4))))))
        )
        (local.set $__range_cursor_0 (i64.add (local.get $__range_cursor_0) (local.get $__range_step_0)))
        (br $loop_1)
      )
    )
    (local.set $__t7 (call $fromChars (local.get $part)))
    (block $defer_done_2 (loop $defer_next_2
    (br_if $defer_done_2 (i32.eqz (local.get $__defer_0)))
    (local.set $__defer_0 (i32.sub (local.get $__defer_0) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_0 (block (result i32) (local.set $__t6 (local.get $part)) (local.set $part (i32.const 0)) (local.get $__t6))) (i32.const 0)))
    (br $defer_next_2)))
    (return (local.get $__t7))
  )
  (func $_bigOf (param $value i64) (result i32)
    (local $__defer_0 i32)
    (local $big i32)
    (local $__t0 i32)
    (local $__t1 i32)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local $__t6 i32)
    (local $__t7 i32)
    (local $__t8 i32)
    (local $__t9 i32)
    (local $__t10 i32)
    (local $__owner_return_0 i32)
    (local $__t11 i32)
    (local $__t12 i32)
    (local $__t13 i32)
    (local $__t14 i32)
    (local.set $big (block (result i32)
  (local.set $__t0 (call $__alloc (i32.add (i32.const 4) (i32.mul (i32.const 41) (i32.const 8)))))
  (i32.store (local.get $__t0) (i32.const 41))
  (local.get $__t0)))
    (local.set $__defer_0 (i32.add (local.get $__defer_0) (i32.const 1)))
    (i64.store (block (result i32) (local.set $__t1 (local.get $big)) (local.set $__t2 (i32.const 1)) (if (i32.ge_u (local.get $__t2) (i32.load (local.get $__t1))) (then unreachable)) (i32.add (i32.add (local.get $__t1) (i32.const 4)) (i32.mul (local.get $__t2) (i32.const 8)))) (i64.and (local.get $value) (i64.const 4294967295)))
    (i64.store (block (result i32) (local.set $__t3 (local.get $big)) (local.set $__t4 (i32.const 2)) (if (i32.ge_u (local.get $__t4) (i32.load (local.get $__t3))) (then unreachable)) (i32.add (i32.add (local.get $__t3) (i32.const 4)) (i32.mul (local.get $__t4) (i32.const 8)))) (i64.shr_u (local.get $value) (i64.const 32)))
    (i64.store (block (result i32) (local.set $__t5 (local.get $big)) (local.set $__t6 (i32.const 0)) (if (i32.ge_u (local.get $__t6) (i32.load (local.get $__t5))) (then unreachable)) (i32.add (i32.add (local.get $__t5) (i32.const 4)) (i32.mul (local.get $__t6) (i32.const 8)))) (i64.extend_i32_s (if (result i32) (i64.ne (i64.load (block (result i32) (local.set $__t7 (local.get $big)) (local.set $__t8 (i32.const 2)) (if (i32.ge_u (local.get $__t8) (i32.load (local.get $__t7))) (then unreachable)) (i32.add (i32.add (local.get $__t7) (i32.const 4)) (i32.mul (local.get $__t8) (i32.const 8))))) (i64.const 0)) (then (i32.const 2)) (else (if (result i32) (i64.ne (i64.load (block (result i32) (local.set $__t9 (local.get $big)) (local.set $__t10 (i32.const 1)) (if (i32.ge_u (local.get $__t10) (i32.load (local.get $__t9))) (then unreachable)) (i32.add (i32.add (local.get $__t9) (i32.const 4)) (i32.mul (local.get $__t10) (i32.const 8))))) (i64.const 0)) (then (i32.const 1)) (else (i32.const 0)))))))
    (local.set $__owner_return_0 (block (result i32) (local.set $__t11 (local.get $big)) (local.set $big (i32.const 0)) (local.get $__t11)))
    (local.set $__t14 (local.get $__owner_return_0))
    (block $defer_done_0 (loop $defer_next_0
    (br_if $defer_done_0 (i32.eqz (local.get $__defer_0)))
    (local.set $__defer_0 (i32.sub (local.get $__defer_0) (i32.const 1)))
    (drop (block (result i32) (call $__azora_drop_pack_1 (block (result i32) (local.set $__t13 (local.get $big)) (local.set $big (i32.const 0)) (local.get $__t13))) (i32.const 0)))
    (br $defer_next_0)))
    (return (local.get $__t14))
  )
  (func $_bigShift (param $big i32) (param $power i32)
    (local $used i32)
    (local $__t0 i32)
    (local $__t1 i32)
    (local $words i32)
    (local $i i32)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local $j i32)
    (local $__range_cursor_1 i64)
    (local $__range_bound_1 i64)
    (local $__range_step_1 i64)
    (local $__t6 i32)
    (local $__t7 i32)
    (local $__t8 i32)
    (local $__t9 i32)
    (local $__t10 i64)
    (local.set $used (i32.wrap_i64 (i64.load (block (result i32) (local.set $__t0 (local.get $big)) (local.set $__t1 (i32.const 0)) (if (i32.ge_u (local.get $__t1) (i32.load (local.get $__t0))) (then unreachable)) (i32.add (i32.add (local.get $__t0) (i32.const 4)) (i32.mul (local.get $__t1) (i32.const 8)))))))
    (if (i32.eq (local.get $used) (i32.const 0))
      (then
        (return)
      ))
    (local.set $words (i32.div_s (local.get $power) (i32.const 32)))
    (if (i32.gt_s (local.get $words) (i32.const 0))
      (then
        (local.set $i (local.get $used))
        (block $brk_0
          (loop $loop_0
            (br_if $brk_0 (i32.eqz (i32.ge_s (local.get $i) (i32.const 1))))
            (i64.store (block (result i32) (local.set $__t2 (local.get $big)) (local.set $__t3 (i32.add (local.get $i) (local.get $words))) (if (i32.ge_u (local.get $__t3) (i32.load (local.get $__t2))) (then unreachable)) (i32.add (i32.add (local.get $__t2) (i32.const 4)) (i32.mul (local.get $__t3) (i32.const 8)))) (i64.load (block (result i32) (local.set $__t4 (local.get $big)) (local.set $__t5 (local.get $i)) (if (i32.ge_u (local.get $__t5) (i32.load (local.get $__t4))) (then unreachable)) (i32.add (i32.add (local.get $__t4) (i32.const 4)) (i32.mul (local.get $__t5) (i32.const 8))))))
            (local.set $i (i32.sub (local.get $i) (i32.const 1)))
            (br $loop_0)
          )
        )
        (local.set $__range_cursor_1 (i64.extend_i32_s (i32.const 1)))
        (local.set $__range_bound_1 (i64.extend_i32_s (i32.add (local.get $words) (i32.const 1))))
        (local.set $__range_step_1 (i64.extend_i32_s (i32.const 1)))
        (if (i64.le_s (local.get $__range_step_1) (i64.const 0)) (then unreachable))
        (block $brk_2
          (loop $loop_2
            (br_if $brk_2 (i32.eqz (block (result i32) (local.set $j (i32.wrap_i64 (local.get $__range_cursor_1))) (i64.lt_s (local.get $__range_cursor_1) (local.get $__range_bound_1)))))
            (block $cont_2
              (i64.store (block (result i32) (local.set $__t6 (local.get $big)) (local.set $__t7 (local.get $j)) (if (i32.ge_u (local.get $__t7) (i32.load (local.get $__t6))) (then unreachable)) (i32.add (i32.add (local.get $__t6) (i32.const 4)) (i32.mul (local.get $__t7) (i32.const 8)))) (i64.const 0))
            )
            (local.set $__range_cursor_1 (i64.add (local.get $__range_cursor_1) (local.get $__range_step_1)))
            (br $loop_2)
          )
        )
        (i64.store (block (result i32) (local.set $__t8 (local.get $big)) (local.set $__t9 (i32.const 0)) (if (i32.ge_u (local.get $__t9) (i32.load (local.get $__t8))) (then unreachable)) (i32.add (i32.add (local.get $__t8) (i32.const 4)) (i32.mul (local.get $__t9) (i32.const 8)))) (i64.extend_i32_s (i32.add (local.get $used) (local.get $words))))
      ))
    (drop (block (result i32) (call $_bigMultiply (local.get $big) (i64.shl (i64.const 1) (block (result i64) (local.set $__t10 (i64.extend_i32_s (i32.rem_s (local.get $power) (i32.const 32)))) (if (i64.ge_u (local.get $__t10) (i64.const 64)) (then unreachable)) (local.get $__t10)))) (i32.const 0)))
  )
  (func $_bigMultiplyByPowerOf10 (param $big i32) (param $power i32)
    (local $left i32)
    (local $factor i64)
    (local $i i32)
    (local $__range_cursor_1 i64)
    (local $__range_bound_1 i64)
    (local $__range_step_1 i64)
    (local.set $left (local.get $power))
    (block $brk_0
      (loop $loop_0
        (br_if $brk_0 (i32.eqz (i32.ge_s (local.get $left) (i32.const 9))))
        (drop (block (result i32) (call $_bigMultiply (local.get $big) (i64.const 1000000000)) (i32.const 0)))
        (local.set $left (i32.sub (local.get $left) (i32.const 9)))
        (br $loop_0)
      )
    )
    (local.set $factor (i64.const 1))
    (local.set $__range_cursor_1 (i64.extend_i32_s (i32.const 0)))
    (local.set $__range_bound_1 (i64.extend_i32_s (local.get $left)))
    (local.set $__range_step_1 (i64.extend_i32_s (i32.const 1)))
    (if (i64.le_s (local.get $__range_step_1) (i64.const 0)) (then unreachable))
    (block $brk_2
      (loop $loop_2
        (br_if $brk_2 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_1))) (i64.lt_s (local.get $__range_cursor_1) (local.get $__range_bound_1)))))
        (block $cont_2
          (local.set $factor (i64.mul (local.get $factor) (i64.const 10)))
        )
        (local.set $__range_cursor_1 (i64.add (local.get $__range_cursor_1) (local.get $__range_step_1)))
        (br $loop_2)
      )
    )
    (if (i64.ne (local.get $factor) (i64.const 1))
      (then
        (drop (block (result i32) (call $_bigMultiply (local.get $big) (local.get $factor)) (i32.const 0)))
      ))
  )
  (func $_bigSum (param $target i32) (param $a i32) (param $b i32)
    (local $used i32)
    (local $__t0 i32)
    (local $__t1 i32)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local $__t6 i32)
    (local $__t7 i32)
    (local $carry i64)
    (local $i i32)
    (local $__range_cursor_0 i64)
    (local $__range_bound_0 i64)
    (local $__range_step_0 i64)
    (local $sum i64)
    (local $__t8 i32)
    (local $__t9 i32)
    (local $__t10 i32)
    (local $__t11 i32)
    (local $__t12 i32)
    (local $__t13 i32)
    (local $__t14 i32)
    (local $__t15 i32)
    (local $__t16 i32)
    (local $__t17 i32)
    (local.set $used (if (result i32) (i64.gt_u (i64.load (block (result i32) (local.set $__t0 (local.get $a)) (local.set $__t1 (i32.const 0)) (if (i32.ge_u (local.get $__t1) (i32.load (local.get $__t0))) (then unreachable)) (i32.add (i32.add (local.get $__t0) (i32.const 4)) (i32.mul (local.get $__t1) (i32.const 8))))) (i64.load (block (result i32) (local.set $__t2 (local.get $b)) (local.set $__t3 (i32.const 0)) (if (i32.ge_u (local.get $__t3) (i32.load (local.get $__t2))) (then unreachable)) (i32.add (i32.add (local.get $__t2) (i32.const 4)) (i32.mul (local.get $__t3) (i32.const 8)))))) (then (i32.wrap_i64 (i64.load (block (result i32) (local.set $__t4 (local.get $a)) (local.set $__t5 (i32.const 0)) (if (i32.ge_u (local.get $__t5) (i32.load (local.get $__t4))) (then unreachable)) (i32.add (i32.add (local.get $__t4) (i32.const 4)) (i32.mul (local.get $__t5) (i32.const 8))))))) (else (i32.wrap_i64 (i64.load (block (result i32) (local.set $__t6 (local.get $b)) (local.set $__t7 (i32.const 0)) (if (i32.ge_u (local.get $__t7) (i32.load (local.get $__t6))) (then unreachable)) (i32.add (i32.add (local.get $__t6) (i32.const 4)) (i32.mul (local.get $__t7) (i32.const 8)))))))))
    (drop (block (result i32) (call $_bigUse (local.get $target) (local.get $used)) (i32.const 0)))
    (local.set $carry (i64.const 0))
    (local.set $__range_cursor_0 (i64.extend_i32_s (i32.const 1)))
    (local.set $__range_bound_0 (i64.extend_i32_s (i32.add (local.get $used) (i32.const 1))))
    (local.set $__range_step_0 (i64.extend_i32_s (i32.const 1)))
    (if (i64.le_s (local.get $__range_step_0) (i64.const 0)) (then unreachable))
    (block $brk_1
      (loop $loop_1
        (br_if $brk_1 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_0))) (i64.lt_s (local.get $__range_cursor_0) (local.get $__range_bound_0)))))
        (block $cont_1
          (local.set $sum (i64.add (i64.add (i64.load (block (result i32) (local.set $__t8 (local.get $a)) (local.set $__t9 (local.get $i)) (if (i32.ge_u (local.get $__t9) (i32.load (local.get $__t8))) (then unreachable)) (i32.add (i32.add (local.get $__t8) (i32.const 4)) (i32.mul (local.get $__t9) (i32.const 8))))) (i64.load (block (result i32) (local.set $__t10 (local.get $b)) (local.set $__t11 (local.get $i)) (if (i32.ge_u (local.get $__t11) (i32.load (local.get $__t10))) (then unreachable)) (i32.add (i32.add (local.get $__t10) (i32.const 4)) (i32.mul (local.get $__t11) (i32.const 8)))))) (local.get $carry)))
          (i64.store (block (result i32) (local.set $__t12 (local.get $target)) (local.set $__t13 (local.get $i)) (if (i32.ge_u (local.get $__t13) (i32.load (local.get $__t12))) (then unreachable)) (i32.add (i32.add (local.get $__t12) (i32.const 4)) (i32.mul (local.get $__t13) (i32.const 8)))) (i64.and (local.get $sum) (i64.const 4294967295)))
          (local.set $carry (i64.shr_u (local.get $sum) (i64.const 32)))
        )
        (local.set $__range_cursor_0 (i64.add (local.get $__range_cursor_0) (local.get $__range_step_0)))
        (br $loop_1)
      )
    )
    (if (i64.ne (local.get $carry) (i64.const 0))
      (then
        (i64.store (block (result i32) (local.set $__t14 (local.get $target)) (local.set $__t15 (i32.add (local.get $used) (i32.const 1))) (if (i32.ge_u (local.get $__t15) (i32.load (local.get $__t14))) (then unreachable)) (i32.add (i32.add (local.get $__t14) (i32.const 4)) (i32.mul (local.get $__t15) (i32.const 8)))) (local.get $carry))
        (i64.store (block (result i32) (local.set $__t16 (local.get $target)) (local.set $__t17 (i32.const 0)) (if (i32.ge_u (local.get $__t17) (i32.load (local.get $__t16))) (then unreachable)) (i32.add (i32.add (local.get $__t16) (i32.const 4)) (i32.mul (local.get $__t17) (i32.const 8)))) (i64.extend_i32_s (i32.add (local.get $used) (i32.const 1))))
      ))
  )
  (func $_bigCompare (param $a i32) (param $b i32) (result i32)
    (local $__t0 i32)
    (local $__t1 i32)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local $__t6 i32)
    (local $__t7 i32)
    (local $i i32)
    (local $__t8 i32)
    (local $__t9 i32)
    (local $__t10 i32)
    (local $__t11 i32)
    (local $__t12 i32)
    (local $__t13 i32)
    (local $__t14 i32)
    (local $__t15 i32)
    (local $__t16 i32)
    (local $__t17 i32)
    (if (i64.ne (i64.load (block (result i32) (local.set $__t0 (local.get $a)) (local.set $__t1 (i32.const 0)) (if (i32.ge_u (local.get $__t1) (i32.load (local.get $__t0))) (then unreachable)) (i32.add (i32.add (local.get $__t0) (i32.const 4)) (i32.mul (local.get $__t1) (i32.const 8))))) (i64.load (block (result i32) (local.set $__t2 (local.get $b)) (local.set $__t3 (i32.const 0)) (if (i32.ge_u (local.get $__t3) (i32.load (local.get $__t2))) (then unreachable)) (i32.add (i32.add (local.get $__t2) (i32.const 4)) (i32.mul (local.get $__t3) (i32.const 8))))))
      (then
        (if (i64.lt_u (i64.load (block (result i32) (local.set $__t4 (local.get $a)) (local.set $__t5 (i32.const 0)) (if (i32.ge_u (local.get $__t5) (i32.load (local.get $__t4))) (then unreachable)) (i32.add (i32.add (local.get $__t4) (i32.const 4)) (i32.mul (local.get $__t5) (i32.const 8))))) (i64.load (block (result i32) (local.set $__t6 (local.get $b)) (local.set $__t7 (i32.const 0)) (if (i32.ge_u (local.get $__t7) (i32.load (local.get $__t6))) (then unreachable)) (i32.add (i32.add (local.get $__t6) (i32.const 4)) (i32.mul (local.get $__t7) (i32.const 8))))))
          (then
            (return (i32.const -1))
          )
          (else
            (return (i32.const 1))
          ))
      ))
    (local.set $i (i32.wrap_i64 (i64.load (block (result i32) (local.set $__t8 (local.get $a)) (local.set $__t9 (i32.const 0)) (if (i32.ge_u (local.get $__t9) (i32.load (local.get $__t8))) (then unreachable)) (i32.add (i32.add (local.get $__t8) (i32.const 4)) (i32.mul (local.get $__t9) (i32.const 8)))))))
    (block $brk_0
      (loop $loop_0
        (br_if $brk_0 (i32.eqz (i32.ge_s (local.get $i) (i32.const 1))))
        (if (i64.ne (i64.load (block (result i32) (local.set $__t10 (local.get $a)) (local.set $__t11 (local.get $i)) (if (i32.ge_u (local.get $__t11) (i32.load (local.get $__t10))) (then unreachable)) (i32.add (i32.add (local.get $__t10) (i32.const 4)) (i32.mul (local.get $__t11) (i32.const 8))))) (i64.load (block (result i32) (local.set $__t12 (local.get $b)) (local.set $__t13 (local.get $i)) (if (i32.ge_u (local.get $__t13) (i32.load (local.get $__t12))) (then unreachable)) (i32.add (i32.add (local.get $__t12) (i32.const 4)) (i32.mul (local.get $__t13) (i32.const 8))))))
          (then
            (if (i64.lt_u (i64.load (block (result i32) (local.set $__t14 (local.get $a)) (local.set $__t15 (local.get $i)) (if (i32.ge_u (local.get $__t15) (i32.load (local.get $__t14))) (then unreachable)) (i32.add (i32.add (local.get $__t14) (i32.const 4)) (i32.mul (local.get $__t15) (i32.const 8))))) (i64.load (block (result i32) (local.set $__t16 (local.get $b)) (local.set $__t17 (local.get $i)) (if (i32.ge_u (local.get $__t17) (i32.load (local.get $__t16))) (then unreachable)) (i32.add (i32.add (local.get $__t16) (i32.const 4)) (i32.mul (local.get $__t17) (i32.const 8))))))
              (then
                (return (i32.const -1))
              )
              (else
                (return (i32.const 1))
              ))
          ))
        (local.set $i (i32.sub (local.get $i) (i32.const 1)))
        (br $loop_0)
      )
    )
    (return (i32.const 0))
  )
  (func $_bigMultiply (param $big i32) (param $factor i64)
    (local $used i32)
    (local $__t0 i32)
    (local $__t1 i32)
    (local $carry i64)
    (local $i i32)
    (local $__range_cursor_0 i64)
    (local $__range_bound_0 i64)
    (local $__range_step_0 i64)
    (local $product i64)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local $__t6 i32)
    (local $__t7 i32)
    (local $__t8 i32)
    (local $__t9 i32)
    (local.set $used (i32.wrap_i64 (i64.load (block (result i32) (local.set $__t0 (local.get $big)) (local.set $__t1 (i32.const 0)) (if (i32.ge_u (local.get $__t1) (i32.load (local.get $__t0))) (then unreachable)) (i32.add (i32.add (local.get $__t0) (i32.const 4)) (i32.mul (local.get $__t1) (i32.const 8)))))))
    (local.set $carry (i64.const 0))
    (local.set $__range_cursor_0 (i64.extend_i32_s (i32.const 1)))
    (local.set $__range_bound_0 (i64.extend_i32_s (i32.add (local.get $used) (i32.const 1))))
    (local.set $__range_step_0 (i64.extend_i32_s (i32.const 1)))
    (if (i64.le_s (local.get $__range_step_0) (i64.const 0)) (then unreachable))
    (block $brk_1
      (loop $loop_1
        (br_if $brk_1 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_0))) (i64.lt_s (local.get $__range_cursor_0) (local.get $__range_bound_0)))))
        (block $cont_1
          (local.set $product (i64.add (i64.mul (i64.load (block (result i32) (local.set $__t2 (local.get $big)) (local.set $__t3 (local.get $i)) (if (i32.ge_u (local.get $__t3) (i32.load (local.get $__t2))) (then unreachable)) (i32.add (i32.add (local.get $__t2) (i32.const 4)) (i32.mul (local.get $__t3) (i32.const 8))))) (local.get $factor)) (local.get $carry)))
          (i64.store (block (result i32) (local.set $__t4 (local.get $big)) (local.set $__t5 (local.get $i)) (if (i32.ge_u (local.get $__t5) (i32.load (local.get $__t4))) (then unreachable)) (i32.add (i32.add (local.get $__t4) (i32.const 4)) (i32.mul (local.get $__t5) (i32.const 8)))) (i64.and (local.get $product) (i64.const 4294967295)))
          (local.set $carry (i64.shr_u (local.get $product) (i64.const 32)))
        )
        (local.set $__range_cursor_0 (i64.add (local.get $__range_cursor_0) (local.get $__range_step_0)))
        (br $loop_1)
      )
    )
    (if (i64.ne (local.get $carry) (i64.const 0))
      (then
        (i64.store (block (result i32) (local.set $__t6 (local.get $big)) (local.set $__t7 (i32.add (local.get $used) (i32.const 1))) (if (i32.ge_u (local.get $__t7) (i32.load (local.get $__t6))) (then unreachable)) (i32.add (i32.add (local.get $__t6) (i32.const 4)) (i32.mul (local.get $__t7) (i32.const 8)))) (local.get $carry))
        (i64.store (block (result i32) (local.set $__t8 (local.get $big)) (local.set $__t9 (i32.const 0)) (if (i32.ge_u (local.get $__t9) (i32.load (local.get $__t8))) (then unreachable)) (i32.add (i32.add (local.get $__t8) (i32.const 4)) (i32.mul (local.get $__t9) (i32.const 8)))) (i64.extend_i32_s (i32.add (local.get $used) (i32.const 1))))
      ))
  )
  (func $_bigSubtract (param $big i32) (param $other i32)
    (local $used i32)
    (local $__t0 i32)
    (local $__t1 i32)
    (local $borrow i64)
    (local $i i32)
    (local $__range_cursor_0 i64)
    (local $__range_bound_0 i64)
    (local $__range_step_0 i64)
    (local $owed i64)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local $__t6 i32)
    (local $__t7 i32)
    (local $__t8 i32)
    (local $__t9 i32)
    (local $__t10 i32)
    (local $__t11 i32)
    (local $__t12 i32)
    (local $__t13 i32)
    (local $__t14 i32)
    (local $__t15 i32)
    (local $__t16 i32)
    (local $__t17 i32)
    (local.set $used (i32.wrap_i64 (i64.load (block (result i32) (local.set $__t0 (local.get $big)) (local.set $__t1 (i32.const 0)) (if (i32.ge_u (local.get $__t1) (i32.load (local.get $__t0))) (then unreachable)) (i32.add (i32.add (local.get $__t0) (i32.const 4)) (i32.mul (local.get $__t1) (i32.const 8)))))))
    (local.set $borrow (i64.const 0))
    (local.set $__range_cursor_0 (i64.extend_i32_s (i32.const 1)))
    (local.set $__range_bound_0 (i64.extend_i32_s (i32.add (local.get $used) (i32.const 1))))
    (local.set $__range_step_0 (i64.extend_i32_s (i32.const 1)))
    (if (i64.le_s (local.get $__range_step_0) (i64.const 0)) (then unreachable))
    (block $brk_1
      (loop $loop_1
        (br_if $brk_1 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_0))) (i64.lt_s (local.get $__range_cursor_0) (local.get $__range_bound_0)))))
        (block $cont_1
          (local.set $owed (i64.add (i64.load (block (result i32) (local.set $__t2 (local.get $other)) (local.set $__t3 (local.get $i)) (if (i32.ge_u (local.get $__t3) (i32.load (local.get $__t2))) (then unreachable)) (i32.add (i32.add (local.get $__t2) (i32.const 4)) (i32.mul (local.get $__t3) (i32.const 8))))) (local.get $borrow)))
          (if (i64.ge_u (i64.load (block (result i32) (local.set $__t4 (local.get $big)) (local.set $__t5 (local.get $i)) (if (i32.ge_u (local.get $__t5) (i32.load (local.get $__t4))) (then unreachable)) (i32.add (i32.add (local.get $__t4) (i32.const 4)) (i32.mul (local.get $__t5) (i32.const 8))))) (local.get $owed))
            (then
              (i64.store (block (result i32) (local.set $__t6 (local.get $big)) (local.set $__t7 (local.get $i)) (if (i32.ge_u (local.get $__t7) (i32.load (local.get $__t6))) (then unreachable)) (i32.add (i32.add (local.get $__t6) (i32.const 4)) (i32.mul (local.get $__t7) (i32.const 8)))) (i64.sub (i64.load (block (result i32) (local.set $__t8 (local.get $big)) (local.set $__t9 (local.get $i)) (if (i32.ge_u (local.get $__t9) (i32.load (local.get $__t8))) (then unreachable)) (i32.add (i32.add (local.get $__t8) (i32.const 4)) (i32.mul (local.get $__t9) (i32.const 8))))) (local.get $owed)))
              (local.set $borrow (i64.const 0))
            )
            (else
              (i64.store (block (result i32) (local.set $__t10 (local.get $big)) (local.set $__t11 (local.get $i)) (if (i32.ge_u (local.get $__t11) (i32.load (local.get $__t10))) (then unreachable)) (i32.add (i32.add (local.get $__t10) (i32.const 4)) (i32.mul (local.get $__t11) (i32.const 8)))) (i64.add (i64.load (block (result i32) (local.set $__t12 (local.get $big)) (local.set $__t13 (local.get $i)) (if (i32.ge_u (local.get $__t13) (i32.load (local.get $__t12))) (then unreachable)) (i32.add (i32.add (local.get $__t12) (i32.const 4)) (i32.mul (local.get $__t13) (i32.const 8))))) (i64.sub (i64.const 4294967296) (local.get $owed))))
              (local.set $borrow (i64.const 1))
            ))
        )
        (local.set $__range_cursor_0 (i64.add (local.get $__range_cursor_0) (local.get $__range_step_0)))
        (br $loop_1)
      )
    )
    (block $brk_2
      (loop $loop_2
        (br_if $brk_2 (i32.eqz (if (result i32) (i32.gt_s (local.get $used) (i32.const 0)) (then (i64.eq (i64.load (block (result i32) (local.set $__t14 (local.get $big)) (local.set $__t15 (local.get $used)) (if (i32.ge_u (local.get $__t15) (i32.load (local.get $__t14))) (then unreachable)) (i32.add (i32.add (local.get $__t14) (i32.const 4)) (i32.mul (local.get $__t15) (i32.const 8))))) (i64.const 0))) (else (i32.const 0)))))
        (local.set $used (i32.sub (local.get $used) (i32.const 1)))
        (br $loop_2)
      )
    )
    (i64.store (block (result i32) (local.set $__t16 (local.get $big)) (local.set $__t17 (i32.const 0)) (if (i32.ge_u (local.get $__t17) (i32.load (local.get $__t16))) (then unreachable)) (i32.add (i32.add (local.get $__t16) (i32.const 4)) (i32.mul (local.get $__t17) (i32.const 8)))) (i64.extend_i32_s (local.get $used)))
  )
  (func $_bigSet (param $target i32) (param $source i32)
    (local $used i32)
    (local $__t0 i32)
    (local $__t1 i32)
    (local $i i32)
    (local $__range_cursor_0 i64)
    (local $__range_bound_0 i64)
    (local $__range_step_0 i64)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local.set $used (i32.wrap_i64 (i64.load (block (result i32) (local.set $__t0 (local.get $source)) (local.set $__t1 (i32.const 0)) (if (i32.ge_u (local.get $__t1) (i32.load (local.get $__t0))) (then unreachable)) (i32.add (i32.add (local.get $__t0) (i32.const 4)) (i32.mul (local.get $__t1) (i32.const 8)))))))
    (drop (block (result i32) (call $_bigUse (local.get $target) (local.get $used)) (i32.const 0)))
    (local.set $__range_cursor_0 (i64.extend_i32_s (i32.const 1)))
    (local.set $__range_bound_0 (i64.extend_i32_s (i32.add (local.get $used) (i32.const 1))))
    (local.set $__range_step_0 (i64.extend_i32_s (i32.const 1)))
    (if (i64.le_s (local.get $__range_step_0) (i64.const 0)) (then unreachable))
    (block $brk_1
      (loop $loop_1
        (br_if $brk_1 (i32.eqz (block (result i32) (local.set $i (i32.wrap_i64 (local.get $__range_cursor_0))) (i64.lt_s (local.get $__range_cursor_0) (local.get $__range_bound_0)))))
        (block $cont_1
          (i64.store (block (result i32) (local.set $__t2 (local.get $target)) (local.set $__t3 (local.get $i)) (if (i32.ge_u (local.get $__t3) (i32.load (local.get $__t2))) (then unreachable)) (i32.add (i32.add (local.get $__t2) (i32.const 4)) (i32.mul (local.get $__t3) (i32.const 8)))) (i64.load (block (result i32) (local.set $__t4 (local.get $source)) (local.set $__t5 (local.get $i)) (if (i32.ge_u (local.get $__t5) (i32.load (local.get $__t4))) (then unreachable)) (i32.add (i32.add (local.get $__t4) (i32.const 4)) (i32.mul (local.get $__t5) (i32.const 8))))))
        )
        (local.set $__range_cursor_0 (i64.add (local.get $__range_cursor_0) (local.get $__range_step_0)))
        (br $loop_1)
      )
    )
  )
  (func $_bigUse (param $big i32) (param $used i32)
    (local $i i32)
    (local $__t0 i32)
    (local $__t1 i32)
    (local $__t2 i32)
    (local $__t3 i32)
    (local $__t4 i32)
    (local $__t5 i32)
    (local.set $i (i32.wrap_i64 (i64.load (block (result i32) (local.set $__t0 (local.get $big)) (local.set $__t1 (i32.const 0)) (if (i32.ge_u (local.get $__t1) (i32.load (local.get $__t0))) (then unreachable)) (i32.add (i32.add (local.get $__t0) (i32.const 4)) (i32.mul (local.get $__t1) (i32.const 8)))))))
    (block $brk_0
      (loop $loop_0
        (br_if $brk_0 (i32.eqz (i32.gt_s (local.get $i) (local.get $used))))
        (i64.store (block (result i32) (local.set $__t2 (local.get $big)) (local.set $__t3 (local.get $i)) (if (i32.ge_u (local.get $__t3) (i32.load (local.get $__t2))) (then unreachable)) (i32.add (i32.add (local.get $__t2) (i32.const 4)) (i32.mul (local.get $__t3) (i32.const 8)))) (i64.const 0))
        (local.set $i (i32.sub (local.get $i) (i32.const 1)))
        (br $loop_0)
      )
    )
    (i64.store (block (result i32) (local.set $__t4 (local.get $big)) (local.set $__t5 (i32.const 0)) (if (i32.ge_u (local.get $__t5) (i32.load (local.get $__t4))) (then unreachable)) (i32.add (i32.add (local.get $__t4) (i32.const 4)) (i32.mul (local.get $__t5) (i32.const 8)))) (i64.extend_i32_s (local.get $used)))
  )
  (func $__azora_drop_pack_0 (param $self i32) (local $i i32)
    (if (local.get $self) (then
      (call $__free (local.get $self))))
  )
  (func $__azora_drop_pack_1 (param $self i32) (local $i i32)
    (if (local.get $self) (then
      (call $__free (local.get $self))))
  )
  (func $__azora_drop_pack_2 (param $self i32) (local $i i32)
    (if (local.get $self) (then
      (call $__free (local.get $self))))
  )
  (data (i32.const 1024) "\03\00\00\00NaN")
  (data (i32.const 1032) "\09\00\00\00-Infinity")
  (data (i32.const 1048) "\08\00\00\00Infinity")
  (data (i32.const 1060) "\01\00\00\00E")
  (data (i32.const 1072) "\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\6e\83\f9\a2\00\00\00\00\29\15\44\4e\00\00\00\00\d1\57\27\fc\00\00\00\00\c0\dd\34\f5\00\00\00\00\99\95\62\db\00\00\00\00\41\90\43\3c\00\00\00\00\ab\63\51\fe\00\00\00\00\61\c5\bb\de\00\00\00\00\3a\6e\24\b7\00\00\00\00\e0\d2\4d\42\00\00\00\00\ea\2e\49\06\00\00\00\00\1c\92\d1\09\00\00\00\00\1c\eb\1d\fe\00\00\00\00\3e\a7\29\b1\00\00\00\00\f5\35\82\e8\00\00\00\00\84\44\bb\2e\00\00\00\00\26\70\9c\e9\00\00\00\00\41\7e\5f\b4\00\00\00\00\39\d6\91\39\00\00\00\00\f4\39\53\83\00\00\00\00\8b\5f\84\9c\00\00\00\00\3b\28\f9\bd\00\00\00\00\ff\97\f8\1f\00\00\00\00\0f\98\05\de\00\00\00\00\8b\11\2f\ef\00\00\00\00\1f\6d\0a\5a\00\00\00\00\cf\7e\36\6d\00\00\00\00\b7\09\cb\27\00\00\00\00\66\3f\46\4f\00\00\00\00\2d\ea\5f\9e\00\00\00\00\c7\ba\27\75\00\00\00\00\7b\f1\e5\eb\00\00\00\00\f7\39\07\3d\00\00\00\00\ea\92\52\8a\00\00\00\00\b1\5f\fb\6b\00\00\00\00\08\5d\8d\1f\00\00\00\00\46\30\03\56\00\00\00\00\ab\6b\7b\fc\00\00\00\00\20\bc\cf\f0\00\00\00\00\1d\36\f4\9a\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\f0\3f\00\00\00\00\00\00\00\00\ef\ee\ae\aa\ea\ff\7f\3f\7c\b7\67\ec\e2\45\1e\bc\52\55\15\00\c0\ff\ef\3f\ae\6d\19\a0\01\4a\8f\3c\d5\ee\ee\aa\aa\ff\8f\3f\76\07\9f\9a\63\ab\02\bc\9f\54\55\01\00\ff\ef\3f\f3\5e\3a\a0\28\8a\82\3c\55\32\03\01\70\ff\97\3f\36\73\52\51\2b\fe\fe\3b\e6\f7\bf\06\c0\fd\ef\3f\bd\77\69\e8\da\e6\8a\3c\6f\e8\ee\ae\aa\fe\9f\3f\e2\4a\22\fb\06\d4\3c\bc\d3\27\55\15\00\fc\ef\3f\5b\9b\d8\92\44\b5\83\bc\d5\45\2d\b1\b2\fe\a3\3f\11\1c\3d\20\54\ec\34\3c\ba\a7\14\34\c0\f9\ef\3f\bf\59\6c\be\f4\91\69\3c\a9\fb\32\10\c0\fd\a7\3f\7a\99\6e\f4\bd\99\45\bc\9f\f9\fd\6b\00\f7\ef\3f\5f\8d\64\60\b5\b3\78\bc\ac\6d\58\78\6d\fc\ab\3f\36\f2\db\03\fd\e4\18\3c\31\3a\10\c8\c0\f3\ef\3f\66\0e\dc\bd\6d\85\74\3c\db\4e\ed\ee\aa\fa\af\3f\69\4b\68\32\6d\d1\42\bc\d3\f4\49\55\01\f0\ef\3f\6f\42\99\7b\38\28\83\3c\ef\8b\80\3d\34\fc\b1\3f\4f\be\f3\e6\32\3d\5f\bc\9f\ef\a8\22\c2\eb\ef\3f\77\4c\f5\34\49\93\57\3c\5b\75\d1\12\cb\fa\b3\3f\8b\46\99\52\91\21\59\bc\6f\ef\29\41\03\e7\ef\3f\97\6f\c9\37\43\bf\6c\bc\37\b7\10\fd\11\f9\b5\3f\02\91\be\02\4f\18\50\bc\eb\73\c8\c3\c4\e1\ef\3f\02\4a\7c\05\c9\a9\35\bc\e4\50\25\03\01\f7\b7\3f\1a\50\00\18\2d\fc\3a\3c\9b\6b\7e\bf\06\dc\ef\3f\db\f8\35\b5\02\19\83\3c\f9\d1\55\2d\90\f4\b9\3f\c1\1d\ac\7e\6d\69\52\3c\00\e0\43\4b\c9\d5\ef\3f\f9\92\4f\cb\68\e7\62\bc\1d\39\68\85\b7\f1\bb\3f\c8\4c\ea\1d\84\91\5e\3c\b1\99\0e\80\0c\cf\ef\3f\ac\86\d1\86\d7\a3\6e\3c\e6\cc\c1\16\6f\ee\bd\3f\73\16\b7\2f\8e\0f\45\bc\88\bc\d1\78\d0\c7\ef\3f\85\b6\7d\44\d2\75\80\3c\36\ee\86\ee\ae\ea\bf\3f\3b\f0\c6\bc\b2\fc\4a\bc\d3\5b\7d\52\15\c0\ef\3f\b8\ef\94\50\f3\68\8b\3c\d1\71\dd\8d\37\f3\c0\3f\9e\0f\4f\72\68\84\6d\3c\95\06\fe\2b\db\b7\ef\3f\b1\5a\f6\f4\ad\1d\82\3c\af\ce\af\d7\d3\f0\c1\3f\a5\69\97\09\95\ef\66\bc\d3\4b\3c\26\22\af\ef\3f\69\27\3a\13\ce\2a\55\bc\8f\b8\4a\5e\28\ee\c2\3f\58\e0\de\05\0f\4d\6e\bc\f2\36\1c\64\ea\a5\ef\3f\7c\cc\17\ed\a6\4d\40\3c\cb\66\5d\2c\31\eb\c3\3f\91\cb\66\6b\66\7d\64\3c\28\c4\7c\0a\34\9c\ef\3f\62\74\3b\06\6b\5b\8c\3c\7b\f2\c5\4d\ea\e7\c4\3f\fc\72\c0\2a\db\49\59\3c\01\4d\37\40\ff\91\ef\3f\4c\9e\3a\4d\3f\d0\67\bc\f3\26\a1\cf\4f\e4\c5\3f\b6\89\3f\06\43\f4\66\bc\f6\ec\1e\2e\4c\87\ef\3f\16\2b\33\e1\14\65\8c\bc\4c\4d\5a\c0\5d\e0\c6\3f\19\c9\81\8b\5c\2c\d3\bb\24\de\ff\fe\1a\7c\ef\3f\b1\40\75\c4\5b\f5\78\bc\b5\f2\ba\2f\10\dc\c7\3f\c3\97\3c\e2\50\ab\45\3c\1c\ce\9e\df\6b\70\ef\3f\b4\dc\36\0c\c8\98\86\bc\44\a9\fa\2e\63\d7\c8\3f\53\b9\cb\62\a2\0f\62\bc\cd\2a\b8\fe\3e\64\ef\3f\ac\28\fe\c1\0a\b0\76\3c\12\c3\ce\d0\52\d2\c9\3f\7d\13\b1\80\3d\c4\59\3c\97\67\ff\8c\94\57\ef\3f\d4\b1\03\3e\0d\3a\6e\3c\65\07\7a\29\db\cc\ca\3f\ea\cd\d6\57\3b\88\59\bc\79\3a\1e\bd\6c\4a\ef\3f\57\bb\ae\ed\f0\3d\81\3c\99\61\dc\4e\f8\c6\cb\3f\ab\0c\7b\6a\a5\c1\69\3c\6e\d1\b3\c3\c7\3c\ef\3f\94\34\8a\d2\3a\1a\62\bc\a3\89\82\58\a6\c0\cc\3f\6b\7c\c8\9b\d0\68\68\bc\ed\ff\53\d7\a5\2e\ef\3f\83\d5\56\5f\21\c4\8c\3c\d0\a5\b5\5f\e1\b9\cd\3f\c2\6f\cc\d6\20\2e\63\bc\9f\64\86\30\07\20\ef\3f\4b\98\c1\16\04\94\7b\3c\a3\e5\8a\7f\a5\b2\ce\3f\eb\2c\57\af\06\be\60\bc\3b\87\c5\09\ec\10\ef\3f\83\12\2c\76\72\90\8d\3c\77\15\f3\d4\ee\aa\cf\3f\b8\32\8e\50\88\5d\61\bc\a1\ee\7d\9f\54\01\ef\3f\fd\ca\e5\99\1e\3c\8d\3c\5c\15\65\bf\5c\51\d0\3f\c7\8e\fd\9d\c2\b8\79\bc\26\2f\0d\30\41\f1\ee\3f\72\d3\de\08\1b\aa\82\bc\36\64\f3\ce\00\cd\d0\3f\b4\e2\93\0c\0a\fb\79\bc\1c\f1\c0\fb\b1\e0\ee\3f\b1\c3\bb\80\23\fd\4b\bc\eb\dd\94\aa\61\48\d1\3f\a4\15\b6\b5\81\e8\6b\bc\a1\ef\d5\44\a7\cf\ee\3f\d0\41\f5\4a\0a\6d\55\bc\76\b8\c6\64\7d\c3\d1\3f\f4\cf\0d\fe\76\60\74\3c\a8\ef\76\4f\21\be\ee\3f\3e\54\ba\12\9f\2f\80\bc\36\af\1a\11\52\3e\d2\3f\18\ff\4e\33\80\f0\74\bc\4f\af\bb\61\20\ac\ee\3f\8d\65\94\3e\d5\c1\62\3c\9f\b4\3e\c4\dd\b8\d2\3f\07\d8\f2\99\38\55\61\3c\83\cd\a7\c3\a4\99\ee\3f\e8\3c\c5\1b\4b\26\82\bc\87\9f\04\94\1e\33\d3\3f\2c\30\0c\b4\b6\0c\7e\3c\ed\a9\29\bf\ae\86\ee\3f\a7\58\bb\fd\7a\39\89\3c\d8\d3\69\97\12\ad\d3\3f\9a\83\87\04\55\3d\00\3c\40\3d\19\a0\3e\73\ee\3f\13\ce\46\35\8b\42\86\bc\97\e6\9e\e6\b7\26\d4\3f\9f\c5\05\57\c7\09\7f\bc\d0\e9\36\b4\54\5f\ee\3f\bc\c8\2f\d0\0f\eb\87\3c\20\3d\0f\9b\0c\a0\d4\3f\ad\8e\b0\6b\ba\23\78\3c\9c\44\2a\4b\f1\4a\ee\3f\33\68\8a\2e\a0\8c\86\bc\7a\a7\68\cf\0e\19\d5\3f\f3\f0\ee\55\71\35\7b\3c\a5\d6\80\b6\14\36\ee\3f\37\52\01\aa\93\77\72\bc\97\f5\a2\9f\bc\91\d5\3f\cb\e0\3f\ac\4b\c7\67\3c\c1\d6\ac\49\bf\20\ee\3f\6b\63\ef\c7\ae\60\56\bc\75\87\07\29\14\0a\d6\3f\33\91\a8\0b\d8\1f\5b\3c\ce\db\03\5a\f1\0a\ee\3f\e6\1a\77\02\e7\e8\5f\3c\f7\d7\38\8a\13\82\d6\3f\ad\4a\44\02\92\88\7d\bc\5e\87\bd\3e\ab\f4\ed\3f\c4\36\67\7e\8a\2d\8e\bc\55\02\3a\e3\b8\f9\d6\3f\0d\da\e9\4e\c1\2b\74\3c\d6\28\f2\50\ed\dd\ed\3f\bf\a2\2b\d4\c8\80\6e\bc\14\42\76\55\02\71\d7\3f\ce\b6\4b\31\d7\ea\66\bc\12\59\99\eb\b7\c6\ed\3f\35\cd\6d\77\64\b3\54\3c\4e\6d\c8\03\ee\e7\d7\3f\f2\5a\bf\da\bc\63\7b\bc\83\8e\88\6b\0b\af\ed\3f\ea\5c\5e\2b\9e\24\8a\3c\49\69\82\12\7a\5e\d8\3f\e0\ac\5f\9b\0e\a4\78\3c\dc\a9\71\2f\e8\96\ed\3f\9d\03\d2\d5\1b\f6\8f\3c\2f\99\74\a7\a4\d4\d8\3f\26\63\76\ea\02\4a\74\3c\4a\7b\e1\97\4e\7e\ed\3f\94\ed\2b\35\70\b7\63\bc\c5\46\f5\e9\6b\4a\d9\3f\58\3f\68\3e\e1\9c\76\bc\40\40\3e\07\3f\65\ed\3f\37\ec\4b\43\36\62\87\bc\10\05\e8\02\ce\bf\d9\3f\a4\b0\20\a3\39\9e\70\3c\e0\19\c6\e1\b9\4b\ed\3f\61\8f\85\77\bb\34\8f\3c\ca\0c\c5\1c\c9\34\da\3f\cd\ce\50\3b\0e\31\5a\bc\06\7c\8d\8d\bf\31\ed\3f\dd\cb\89\30\dd\60\7e\3c\77\92\a0\63\5b\a9\da\3f\81\03\3c\b1\3e\29\66\bc\f0\94\7d\72\50\17\ed\3f\8e\a4\c1\1e\2b\d5\80\3c\17\16\32\05\83\1d\db\3f\19\f5\99\cb\42\e2\7a\bc\9f\ad\52\fa\6c\fc\ec\3f\0d\2a\8f\50\b5\b5\88\3c\43\ac\db\30\3e\91\db\3f\f1\3f\6c\2f\ad\38\7e\bc\e5\82\9a\90\15\e1\ec\3f\9a\10\31\bb\39\f1\81\3c\a3\40\b1\17\8b\04\dc\3f\a7\9f\7e\75\e6\9f\61\3c\2e\97\b2\a2\4a\c5\ec\3f\98\3a\a8\2b\16\ee\64\3c\9e\d1\7f\ec\67\77\dc\3f\26\58\3d\1a\4d\b1\5e\bc\0b\7d\c6\9f\0c\a9\ec\3f\62\34\5e\48\81\6a\64\bc\1f\a5\d4\e3\d2\e9\dc\3f\98\e2\da\12\8a\fc\62\bc\84\1a\ce\f8\5b\8c\ec\3f\23\01\59\a1\d1\b3\7a\3c\61\76\04\34\ca\5b\dd\3f\9c\c2\5f\a7\44\8a\72\3c\3b\e5\8b\20\39\6f\ec\3f\42\db\aa\fb\db\41\87\bc\9a\9c\32\15\4c\cd\dd\3f\9a\fd\71\e1\c6\d4\70\3c\5e\17\8b\8b\a4\51\ec\3f\80\a8\9a\3b\b4\bb\61\bc\69\2a\58\c1\56\3e\de\3f\8f\f8\99\10\82\a4\50\bc\81\dd\1d\b0\9e\33\ec\3f\c0\c5\82\ee\f5\aa\8c\bc\f0\05\4b\74\e8\ae\de\3f\7d\02\9b\3c\b4\89\57\bc\50\7d\5b\06\28\15\ec\3f\28\e8\12\13\11\92\88\bc\7b\f9\c4\6b\ff\1e\df\3f\5c\52\a7\f8\12\72\71\3c\36\75\1e\08\41\f6\eb\3f\a1\a9\28\16\d7\7b\8b\3c\97\bc\6a\e7\99\8e\df\3f\a3\00\2d\af\50\d9\59\3c\f5\94\02\31\ea\d6\eb\3f\9d\10\8c\c8\bc\1b\73\3c\7a\f5\d2\28\b6\fd\df\3f\6a\5b\90\2e\99\4a\6f\3c\32\0f\63\fe\23\b7\eb\3f\39\0a\2d\45\d2\2b\77\3c\55\99\c6\39\29\36\e0\3f\01\7b\39\78\cd\d8\82\bc\0e\84\58\ef\ee\96\eb\3f\e0\ad\8f\c7\3c\5a\54\3c\5b\6e\94\86\36\6d\e0\3f\1b\ff\38\45\ae\f5\83\3c\c2\04\b7\84\4b\76\eb\3f\9b\38\1b\c2\48\58\8f\bc\01\10\9e\1e\02\a4\e0\3f\f6\14\39\a1\43\f6\86\bc\4e\10\0c\41\3a\55\eb\3f\15\7a\02\47\79\ff\58\3c\2e\67\b5\26\8b\da\e0\3f\09\e9\be\f0\de\58\8a\bc\48\89\9c\a8\bb\33\eb\3f\a9\6c\1f\1d\a5\a6\8e\3c\3b\9c\b6\c4\d0\10\e1\3f\81\99\80\98\89\91\8d\3c\c6\a4\62\41\d0\11\eb\3f\c2\c0\fb\1e\56\dd\71\3c\82\7f\8b\1f\d2\46\e1\3f\a8\39\27\5e\53\f9\7b\3c\75\d2\0b\93\78\ef\ea\3f\94\6f\74\79\62\83\7f\bc\b0\ed\2e\5f\8e\7c\e1\3f\88\24\2e\10\57\5e\63\3c\e5\9d\f6\26\b5\cc\ea\3f\cc\b6\d6\8d\6a\fb\88\3c\dd\2f\b0\ac\04\b2\e1\3f\fe\b5\cb\70\0c\19\5f\bc\13\89\30\88\86\a9\ea\3f\72\50\cd\07\d6\83\0b\bc\4c\57\36\32\34\e7\e1\3f\5a\1d\f4\a4\3f\2a\72\3c\2d\e0\73\43\ed\85\ea\3f\92\c7\5e\38\06\be\69\3c\cf\94\03\1b\1c\1c\e2\3f\31\aa\23\4b\32\5b\5e\3c\af\86\25\e7\e9\61\ea\3f\3f\45\fd\e2\30\83\85\3c\bb\8b\78\93\bb\50\e2\3f\ce\bc\57\24\d0\a3\7e\3c\cf\bd\52\03\7d\3d\ea\3f\69\96\a1\ec\ba\8d\86\bc\67\a0\17\c9\11\85\e2\3f\70\6b\a1\d9\f1\1d\80\bc\45\e4\ae\29\a7\18\ea\3f\57\03\6c\73\25\5e\39\3c\1e\42\88\ea\1d\b9\e2\3f\b0\6a\21\db\71\a3\8f\bc\85\2f\91\ed\68\f3\e9\3f\06\16\79\c5\00\d2\81\bc\82\30\9a\27\df\ec\e2\3f\7e\e3\e7\e0\57\35\8d\3c\5c\5e\f2\e3\c2\cd\e9\3f\62\3f\99\12\91\f9\83\3c\4f\bc\48\b1\54\20\e3\3f\5b\13\5a\09\42\6b\8f\3c\14\65\6a\a3\b5\a7\e9\3f\a9\a7\9f\cc\cf\22\87\3c\67\03\be\b9\7d\53\e3\3f\f0\40\f0\7a\7e\32\6b\3c\10\13\2e\c4\41\81\e9\3f\8d\f0\88\04\f8\1f\8d\3c\2b\28\56\74\59\86\e3\3f\a8\07\3b\a9\ad\0f\71\bc\fd\b1\0c\e0\67\5a\e9\3f\2d\86\1f\a2\fd\be\80\bc\0a\84\a2\15\e7\b8\e3\3f\7a\f0\d2\a7\53\76\79\bc\92\9e\6d\92\28\33\e9\3f\da\0c\60\03\70\b7\8b\bc\3a\d5\6c\d3\25\eb\e3\3f\c0\0f\57\e1\70\e5\5b\bc\f7\da\4d\78\84\0b\e9\3f\87\3b\b9\0a\b1\fe\70\bc\90\67\ba\e4\14\1d\e4\3f\f5\ec\87\d2\8f\60\84\3c\d1\9a\3d\30\7c\e3\e8\3f\f8\4b\3d\b5\a4\63\64\bc\6b\38\cf\81\b3\4e\e4\3f\05\55\6a\1e\6c\ed\83\bc\00\c9\5d\5a\10\bb\e8\3f\c1\74\94\3e\e0\63\88\3c\9f\15\31\e4\00\80\e4\3f\10\ed\63\74\4a\19\8b\bc\1f\87\5d\98\41\92\e8\3f\84\ed\13\c4\d9\48\8c\3c\61\b7\aa\46\fc\b0\e4\3f\9c\c5\8c\73\05\da\20\3c\c6\a6\77\8d\10\69\e8\3f\dd\e9\bf\e2\ff\38\73\3c\1b\d5\4e\e5\a4\e1\e4\3f\6a\c7\b7\89\2f\49\8a\bc\a0\1c\70\de\7d\3f\e8\3f\e8\c6\9b\60\cf\52\41\bc\1c\35\7b\fd\f9\11\e5\3f\31\88\c4\61\e8\c0\85\bc\5d\6d\91\31\8a\15\e8\3f\de\28\82\0b\b9\e8\6d\bc\24\b7\db\cd\fa\41\e5\3f\91\d3\20\85\c2\32\72\3c\88\14\aa\2e\36\eb\e7\3f\9f\95\a5\a4\65\1d\5a\3c\b3\59\6d\96\a6\71\e5\3f\97\b1\0f\4d\3b\84\5c\3c\4f\e5\09\7f\82\c0\e7\3f\68\ee\2a\d7\d6\73\6c\bc\12\3a\81\98\fc\a0\e5\3f\7b\22\d4\b7\e2\82\8d\bc\43\65\7f\cd\6f\95\e7\3f\e4\5a\d4\e9\76\b2\8a\bc\0d\8f\bf\16\fc\cf\e5\3f\8a\57\eb\70\b3\6c\89\3c\1f\21\55\c6\fe\69\e7\3f\c5\68\8c\cf\d5\27\68\bc\57\9e\2a\55\a4\fe\e5\3f\b7\20\ee\f7\ce\b6\80\3c\a1\fb\4e\17\30\3e\e7\3f\5f\ad\94\3d\ae\d3\65\bc\79\ac\21\99\f4\2c\e6\3f\1a\24\b6\55\98\dd\8e\bc\78\76\a7\6f\04\12\e7\3f\81\9c\02\a5\b0\25\84\3c\55\e7\63\29\ec\5a\e6\3f\3c\05\71\6b\f9\26\81\3c\5e\f5\0c\80\7c\e5\e6\3f\a6\d0\db\de\86\02\86\3c\2f\4b\13\4e\8a\88\e6\3f\e6\d5\44\76\d3\b7\86\bc\5d\fb\9e\fa\98\b8\e6\3f\b2\f4\cc\86\c7\5a\71\3c\1a\82\b7\50\ce\b5\e6\3f\0f\2e\70\8f\15\d5\65\bc\53\62\eb\92\5a\8b\e6\3f\9c\f8\85\d9\1a\a9\89\bc")
  (export "waveSin" (func $waveSin))
  (export "tileFloor" (func $tileFloor))
  (export "main" (func $main))
  (export "_doubleText" (func $_doubleText))
  (export "_floatText" (func $_floatText))
  (export "_specialText" (func $_specialText))
  (export "_decimalLayout" (func $_decimalLayout))
  (export "_realText" (func $_realText))
  (export "_charsText" (func $_charsText))
  (export "_bigOf" (func $_bigOf))
  (export "_bigShift" (func $_bigShift))
  (export "_bigMultiplyByPowerOf10" (func $_bigMultiplyByPowerOf10))
  (export "_bigSum" (func $_bigSum))
  (export "_bigCompare" (func $_bigCompare))
  (export "_bigMultiply" (func $_bigMultiply))
  (export "_bigSubtract" (func $_bigSubtract))
  (export "_bigSet" (func $_bigSet))
  (export "_bigUse" (func $_bigUse))
)