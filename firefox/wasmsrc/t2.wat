(module
 (memory (export "mem") 16 4096)
 (func (export "run") (param $n i32) (result i32)
  (local $i i32) (local $s i32)
  (loop $l
   (local.set $s (i32.add (i32.mul (local.get $s) (i32.const 1103515245)) (i32.add (local.get $i) (i32.const 12345))))
   (local.set $i (i32.add (local.get $i) (i32.const 1)))
   (br_if $l (i32.lt_u (local.get $i) (local.get $n))))
  (local.get $s))
 (func (export "grow") (param $p i32) (result i32) (memory.grow (local.get $p))))
