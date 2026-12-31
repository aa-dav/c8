# C8 — code generation model

> **Current path.** The direct legacy backend has been removed; all functions
> are compiled by the IR backend (see §9, “IR backend”). Sections 3–8 and
> the legacy part of §9 are retained as historical reference on the previously removed
> legacy path.

## 1. Memory map (ZX Spectrum 48K)

```
$4000 … $57FF   screen (do not touch)
$5800 … $5AFF   attributes (do not touch)
$5C00 … $5CB5   ROM system variables
$5CCB … $5CEE   BASIC loader in memory when loading a .tap (36 bytes)
$5CEF … $5E1F   BASIC reserve during LOAD (305 bytes with org = $5E20)
$5E20 …         code, strings, and initialized data
                (up to the label __c8_image_end; default org, -R XXXX changes it)
                BSS: __c8_bss_start … __c8_bss_end
                (not part of the file, cleared by the startup code)
$FF00           stack top (grows downward)
$FF58 … $FFFF   UDG (do not touch)
```

The program image is saved with the sjasmplus directive:

```asm
    savebin "program.bin", <origin>, __image_end - <origin>
```

`origin` defaults to `$5E20`; the `-R XXXX` option sets a different value.
The minimum is `$5E1B`: at a lower address, the BASIC loader with its 300-byte reserve does not fit.

Loading a `.bin` without TAP:

```basic
CLEAR <origin-1>: LOAD "" CODE: RANDOMIZE USR <origin>
```

## 2. Startup code

```asm
        org <origin>
__c8_start:
        ; clear BSS (if present)
        ld hl, __c8_bss_start
        ld de, __c8_bss_start + 1
        ld bc, __c8_bss_size - 1
        ld (hl), 0
        ldir

        ld (__c8_exit_sp), sp
        ld sp, $FF00
        ld a, ($5C6B)       ; DF_SZ (number of lines in the BASIC lower screen)
        push af
        xor a
        ld ($5C6B), a
        call __c8_main
        pop af
        ld ($5C6B), a
        ld sp, (__c8_exit_sp)
        ret
```

`__c8_exit_sp` lives in BSS, but BSS is cleared **before** `SP` is saved,
so everything is correct.

Before calling `main`, the startup code saves `DF_SZ` (`$5C6B`, 23659)
and sets it to 0: BASIC normally reserves the bottom two lines for its
input, whereas a C8 program needs output via `RST $10` on all 24 rows.
After returning from `main`, the original value of `DF_SZ` is restored.

`IY` is not used by the compiler and is left unchanged. `IX` is available only in
`-O2`, and only when the ordinary pairs `BC`/`DE`/`HL` are insufficient; allocation
without `IX` is always tried first (an explicit operand or `clobber IX` in an
`asm` contract enables it at every level). When it is used, `IX` is saved as a
callee-saved register.

### Storage for local variables

Every local variable has a static slot, but its lifetime is **automatic** by
default:

- an automatic local variable with an initializer gets initialization code at
  the point of declaration; inside a loop, this runs on every iteration;
- an aggregate (array/struct) with an initializer is copied into its slot from
  the constant template `__c8_init_<n>` in `.data` by the `LDIR` directive;
- a `static` local is initialized at load time and retains its value
  between calls.

The first parameter of any function receives its value in `A`/`HL`; for the remaining
parameters (two or more), the caller overwrites their slots before every
call. A single parameter is a special case with no slots (see §4).

For the cache, a live set is built over statements. If an unsafe
statement (a call, `asm`, or an aggregate initializer) does not affect live
cached values, the cache is preserved across it; if it does affect them,
the function is compiled without a cache—targeted spill/reload in those cases
costs more than working through slots.

Since `BC`/`DE` are now callee-saved, the cache survives an ordinary call:
the callee itself saves the pairs if it writes them. Spilling around a
call is needed only for values in `A`/`HL` and for runtime routines
that are not part of the ABI. `print_s` holds the pointer in `DE` and calls
`print_c` without saving the pair to a slot.

An ordinary `asm { ... }` is a full barrier: before it, all cached pairs
are written to slots and after it they are reloaded (the asm could have changed any
variable and any register), and the function gets callee-saved `BC`/`DE`.
The empty `asm () { ... }` hint disables this barrier: the code is assumed not
to clobber registers or memory.

### Explicit contract `asm (specification) { ... }`

The specification is a comma-separated list of `in expression : REG`,
`inout variable : REG`, `out variable : REG`, `clobber REG [, REG …]`, and
`nomem`. Allowed registers are `A B C D E H L` and `BC DE HL IX`; overlapping
forms (`BC` and `B`, `HL` and `L`), duplicate registers and the same variable
in two operands are diagnosed. The scalar expression/lvalue width must match
the register. `nomem` also rejects `{name}` substitutions for variables and
arrays because those are memory accesses.

IR lowering first evaluates operands strictly left-to-right into unconstrained
snapshot temporaries (including lvalue addresses for `inout`/`out`), and only
then moves them left-to-right into forced physical registers. The two phases
let a later operand evaluation use `A`/`B`/… as scratch without destroying an
earlier input register. An `in` operand gets a fresh copy, so changing its
register does not change the C8 variable. For `inout`/`out`, the lvalue address
is computed before the block and the variable is written after it in operand
declaration order.

The `AsmBlock` records operand `uses`/`defs`, `forced` registers and
`asmClobbers` (the union of all operand and `clobber` registers). The allocator
keeps other live values out of those registers (spilling them when needed), but
values in unlisted registers survive the block without the whole-register
spill/reload wrapper. Explicit-contract blocks are excluded from
`liveVRegsAtAsm`/`spillLiveAroundAsm`, which remain for legacy `asm { ... }`.
The function wrapper derives its callee-save mask from the contract instead of
the conservative asm-text scanner: `BC`/`DE`/`IX` are saved when present among
operands or `clobber`; `A`/`HL` follow the normal return rules (`void` — both,
8-bit result — `HL`, 16-bit result — `A`). `nomem` sets `asmNoMem`; unlike a
default memory-clobbering block, memory around it is considered unchanged
(current IR passes may remain conservative).

### Naked asm functions

`u8 twice(u8 x) asm { ... }` is a function whose body is exactly one plain
`asm { ... }` statement without parentheses or operands. `Sema` marks it naked
and gives only the remaining parameters static slots. `CodeGen::emitFunction`
emits only the function label and the asm lines verbatim: no prologue or
epilogue, no callee-save wrapper, no compiler-added `ret`, no temporary slots.
The calling convention is unchanged: first parameter in `A`/`HL`, remaining
parameters in `__c8_p_<function>_<name>` (available as `{name}`), result in
`A`/`HL`. Saving registers and managing the stack is entirely the asm author's
responsibility. Calls from C8 and through function pointers, reachability and
`-s` work like ordinary functions.

### c8_memcpy intrinsic

`c8_memcpy(src, dst, size)` is declared by the compiler as
`void c8_memcpy(void *src, void *dst, u16 size)` (unless the user defines a
function with that name). A call emits no `call`: the three arguments are
evaluated left-to-right into snapshot temporaries, loaded into
`HL = src`, `DE = dst`, `BC = size`, and an inline `ldir` is emitted.
`BC`, `DE`, `HL` and flags are considered modified; `A` is untouched. The
block remains a memory barrier and works at every optimization level. Overlap
behavior and `size == 0` follow the hardware `LDIR` (with `BC == 0` it repeats
65536 times).

### c8_in8, c8_out8 and control intrinsics

The compiler also declares `u8 c8_in8(u16 port)`,
`void c8_out8(u16 port, u8 value)`, `void c8_di()`, `void c8_ei()` and
`void c8_halt()` (unless the user defines a function with that name). These
are not `AsmBlock`s: they have dedicated IR operations `In8`, `Out8`, `Di`,
`Ei`, `Halt`.

- `c8_in8(port)` evaluates the 16-bit port left-to-right, copies it into `BC`
  (forced constraint), and receives the result in `A`; the emitter outputs
  exactly `in a, (c)`. The IR operation declares only `A` (and flags) as
  modified; `BC` is a read-only input register.
- `c8_out8(port, value)` evaluates and snapshots both arguments left-to-right,
  places the port in `BC` and the value in `A`, and outputs exactly
  `out (c), a`. The Z80 instruction itself changes neither `A`/`BC` nor flags;
  compiler-generated temporary copies are covered by normal clobber analysis
  and the function wrapper.
- `c8_di()`, `c8_ei()`, `c8_halt()` have no arguments/result and no register
  clobbers; the emitter outputs `di`, `ei`, `halt`. `c8_halt()` emits no
  `ret`: execution continues with the following instruction after wake-up.

All five operations are side-effect barriers for optimisation passes: memory
loads/stores and other values are not moved across them, even though
`in8`/`out8` do not access memory. This preserves port banking and device
ordering. Register information is precise: `Out8` adds no false clobbers,
`In8` does not mark `BC` modified, and `Di`/`Ei`/`Halt` do not trigger spills.
They work at every optimisation level and never create function calls.

## 3. Register model for expressions

- An 8-bit value is in `A`.
- A 16-bit value is in `HL`.
- Temporary values that live only within an expression are preserved via the
  stack: `push hl`/`pop hl` for 16 bits, `push af`/`pop af` (or a free
  pair) for 8 bits. This is 2 bytes instead of the 6 bytes of `ld (slot),hl` +
  `ld hl,(slot)`.
- Static slots `__c8_t_<func>_<n>` remain for values that
  must survive a statement boundary, be addressable, or pass through a
  barrier of ordinary `asm { ... }`. The `asm () { ... }` hint is not a
  barrier, so values on the stack can survive it too.
- Slots are unique to each function. Therefore, a call to another function
  does not clobber the caller's temporary values (as long as there is no recursion).
- With `-O`, a function with no calls and no ordinary `asm { ... }` can keep
  up to two 16-bit parameters/locals in `DE` and `BC` for its entire body
  (see §9); temporary slots are not needed in such functions. If there are no 16-bit
  candidates, up to two 8-bit parameters/locals live in `B` and `C`.
  A mixed variant is also allowed: one 16-bit scalar in `DE` and up to two
  8-bit ones in `B`/`C`. With `-O2`, one more 16-bit slot is added in `IX`
  (for variables with arithmetic in a loop).
- `DE`, `BC`, and `IX` are registers for 16-bit operations, the runtime, and the cache;
  `IY` is not used.

Convention: after an expression is evaluated, the result is always in `A` (8 bits)
or `HL` (16 bits). Everything else is a detail of the particular sequence.

## 4. Calling convention

- **No parameters** — just `call`.
- **First parameter of size 1 byte** — in `A`, **first parameter
  of size 2 bytes** — in `HL`, regardless of the total number of parameters.
  The remaining parameters (if any) are in static slots
  `__c8_p_<func>_<name>`.
- The caller evaluates arguments **from right to left**: the last one first,
  writing it to its slot, then the others, and the first parameter last,
  so its value is already in `A`/`HL` by the time of `call`.
- A single parameter is a special case: there are no slots at all. If the body needs
  to preserve the first parameter, the prologue places it in a private temporary
  `__c8_t_...`; there is effectively no separate `__c8_p_...` slot for the first parameter
  (in functions with 2+ parameters, only the remaining parameters have slots). If the first parameter goes into the
  register cache, the prologue initializes `DE`/`BC` directly from `A`/`HL`.
  If the body only returns the first parameter, neither a slot nor a move is
  needed. If the first parameter is used only as the first argument of a
  call, it is temporarily pushed onto the stack (`push af`/`push hl`) and popped
  before that call—without a static temporary variable.

```asm
; call f(x, y) for u16 f(u8 a, u16 b):
    <y -> HL>                 ; right argument first
    ld (__c8_p_f_b), hl
    <x -> A>                  ; first argument last
    call __c8_f

; call g(p) for u8 g(u8 *p):
    <p -> HL>
    call __c8_g           ; no slot needed

; return:
;   8 bits  -> A
;   16 bits -> HL
;   void    -> nothing
```

If the body of a single-parameter function cannot keep the value in a
register, the prologue places it in a private `__c8_t_...`. With `-O`, when
the parameter goes into the register cache, no slot is created: the prologue does
`ld d,h` / `ld e,l` (16 bits) or `ld b,a` / `ld c,a` (8 bits). If the body
only returns the parameter of a suitable size, there is neither a slot nor a
move—only `ret`.

After a call, the result is always in `A` (8 bits) or `HL` (16 bits); for
`void` functions, `A`/`HL` are undefined. Flags after a call are not
guaranteed.

### Preserved registers

- `BC`, `DE`, and `IX` are **callee-saved**. Each generated function
  saves only the registers it actually writes: `B`/`C`/`BC` →
  `push bc` / `pop bc`, `D`/`E`/`DE` → `push de` / `pop de`,
  `IX` → `push ix` / `pop ix`; if several are affected, all of them are saved. `pop`
  instructions are inserted before every `ret`. If the function does not write
  these registers, no `push/pop` is generated. This is already the ABI, not an optimization for a particular
  call. For example, `add16` (only `BC`) saves just `BC`, and a function with
  an IX cache gets `push ix`/`pop ix`.
- The compiler always wraps functions with ordinary `asm`; if the `asm`
  contains `ret`, `pop` instructions are inserted before every textual `ret`. The
  `asm ()` hint does not make the function clobbering—it does not add callee-save
  code just because such a block is present. An `asm` that leaves the function via a
  computed jump or its own `jp` must preserve `BC`/`DE`
  itself—the compiler cannot see this. Under the ABI, `asm { ... }` preserves `IX` itself;
  the compiler considers `IX` unchanged inside `asm` and does not add saving
  around it.
- `main` is the entry point: the startup code does not require pairs to be
  preserved, so `main` is not wrapped for `BC`/`DE`. If `main` uses the IX cache,
  it saves `IX` like an ordinary function. Functions called from `main` obey the
  ABI.
- Runtime routines (`__c8_mul16`, `__c8_divu16`, `__c8_memcpy`, …)
  have an internal ABI and are not covered by this promise; `__c8_divu16`,
  for example, returns the remainder in `BC`. A function that calls them
  is considered to write `BC`/`DE` and gets a prologue/epilogue. The runtime
  does not use `IX`, so the IX cache survives such calls.
- `A` and `HL` are **callee-saved according to the return type**. If a function does not
  return an 8-bit result in `A`, it saves **only `A`**;
  it is not required to preserve flags. If it does not return a 16-bit result in
  `HL`, it preserves `HL`. For `void`, both are saved; for an 8-bit
  return, only `HL`; for a 16-bit return, only `A`. In practice, `A`
  is preserved via `push af`/`pop af` (the shortest way), but flags are not
  an ABI guarantee. If a function does not write `A`/`HL` at all, the
  corresponding `push/pop` is not generated. Calls are accounted for by return type:
  calling a `void`/8-bit function is not considered a write to `HL`, and
  calling a 16-bit function is not considered a write to `A`.
  Preserving the first parameter received in `A`/`HL` means returning
  its input value; inside the function, these registers can be used freely.
- For functions where the first 16-bit parameter is used as a simple
  pointer (`strcpy`, `print_s`, `p++`, `return p +/- const`), the parameter
  stays in `HL` and is not moved to `DE`/`BC`; only the other pointers are cached in
  `DE`/`BC`, if needed. This lets `strcpy`
  emit `ld (hl),a`/`inc hl`, and `print_s` emit `ld a,(hl)`/`inc hl`.
  Under the optimization, HL-safe sign/zero checks, self-negation, calls
  where the parameter is passed as the first argument, and loops with a 16-bit counter
  in a pair also preserve the parameter in `HL`; thus `print_i` does without a
  `DE` cache, while `memcpy` holds `dst` in `HL`, `src` in `DE`, and `count` in
  `BC`.
- `IX` is used only with `-O2`, and only when `BC`/`DE`/`HL` are
  insufficient: the allocator first tries coloring without it. In plain mode and with `-O`, `IX`
  is not used. `IY` is unchanged; `AF'`, `BC'`, `DE'`, and `HL'` are not used.
- `SP` is balanced: arguments are not passed through the stack, and the callee
  restores `SP` to its original state. There are no stack frames.

Parameter slots (for functions with 2+ parameters) and private temporary
slots are ordinary static objects. Therefore, a recursive or
reentrant call overwrites them; this is a deliberate limitation
(the compiler warns about call cycles with static locals;
the warning is enabled by default and disabled by `-Wno-recursion`).
When calls affect live values, the register cache either saves
pairs to slots or disables the cache for the function.

`main` is called like an ordinary function with zero parameters.

### Function pointers

A function pointer is a 2-byte address; the language allows only
functions with 0 parameters or one 8/16-bit parameter. An indirect
call uses one of the two runtime routines:

- `__c8_call_hl` — `jp (hl)`, when there is no argument or the argument is in `A`;
- `__c8_call_bc` — `push bc; ret`, when the 16-bit argument is already in `HL`
  and the function address is in `BC`.

Before the call, the function address is evaluated into `HL` and, if there is an
argument, saved in a static slot; then the argument is placed in `A`/`HL`.
An indirect call is considered cache-unsafe: before it the cache is flushed
and after it is not restored in registers, but the values are read from
slots. To take the address `&f`/`f`, the function must have a permitted
signature; the address enters the data via relocation and is accounted for in
`-s`.

## 5. Mapping of operations

### 8-bit

| C8 | Z80 |
|----|-----|
| `a + b` | `ld a,(a)` + `add a,(b)` |
| `a + 5` | `ld a,(a)` + `add a,5` |
| `a - b` | `ld a,(a)` + `sub (b)` |
| `a & b` | `ld a,(a)` + `and (b)` |
| `a \| b` | `ld a,(a)` + `or (b)` |
| `a ^ b` | `ld a,(a)` + `xor (b)` |
| `-a` | `ld a,(a)` + `neg` |
| `~a` | `ld a,(a)` + `cpl` |
| `a << 1` | `ld a,(a)` + `add a,a` |
| `a >> 1` (u8) | `ld a,(a)` + `srl a` |
| `a >> 1` (i8) | `ld a,(a)` + `sra a` |
| `a * b` | `call __c8_mul8` |
| `a / b` | `call __c8_divu8` / `__c8_divs8` |
| `a % b` | `call __c8_modu8` / `__c8_mods8` |
| `a == b` | `cp` + materialization of 0/1 |
| `a < b` (u8) | `cp` + `sbc a,a` + `and 1` |

### 16-bit

| C8 | Z80 |
|----|-----|
| `a + b` | `ld hl,(a)` + `ld de,(b)` + `add hl,de` |
| `a - b` | `ld hl,(a)` + `ld de,(b)` + `or a` + `sbc hl,de` |
| `a & b` | byte by byte via `A` |
| `a * b` | `call __c8_mul16` |
| `a / b` | `call __c8_divu16` / `__c8_divs16` |
| `a << n` | loop/unrolling of `add hl,hl` |
| `a >> n` | loop/unrolling of `srl`/`sra` |

### Extension 8 → 16

- zero extension: `ld high,0` + `ld low,src` directly into the chosen pair
  `BC`/`DE`/`HL`; if `src` coincides with the high or low byte of that same
  pair, the order preserves the original byte. `HL` is not used as scratch,
  so `ZeroExtend8` no longer marks `HL` as clobbered. The result of
  such an extension is not assigned to `IX` (for `IX`, the fallback path
  through a temporary pair with `push`/`pop` remains);
- sign extension: `ld l,a` + `add a,a` + `sbc a,a` + `ld h,a` (still
  uses `A` and `HL` as scratch).

If a byte is read through a pointer in `HL`/`IX` and its only consumer is
an extension into a pair, the load goes directly into the low byte of the pair (`ld c,(hl)`,
`ld e,(ix+0)`), without an intermediate `A`; for the `HL` pair with address `(hl)`,
the order changes to `ld l,(hl)` + `ld h,0`.

Extension is performed only where semantics require it
(mixed arithmetic, conversion to a 16-bit type). It does not occur within
8-bit expressions.

## 6. Assignment

### Simple variable

```asm
    <rhs in A>
    ld (__c8_v_x), a
```

### Through a pointer

```asm
    <address in HL>
    ld (__c8_tmp), hl
    <rhs in A>
    ld hl, (__c8_tmp)
    ld (hl), a
```

### 16-bit through a pointer

```asm
    <address in HL>
    ld (__c8_tmp), hl
    <rhs in HL>
    ex de, hl
    ld hl, (__c8_tmp)
    ld (hl), e
    inc hl
    ld (hl), d
```

### Structure

Copy via `LDIR`: destination address in `HL`, source in `DE`,
length in `BC`.

## 7. Conditions and branching

For `if`/`while`/`for`, the code generator can build **direct branches**
on a comparison without materializing 0/1:

```c8
if (x < 10) { ... }
```

```asm
    ld a, (__c8_v_x)
    cp 10
    jr nc, __c8_L_else
    ...
__c8_L_else:
```

For `&&`, `||`, and `!`, short-circuit evaluation and separate labels are used.
For other expressions, the value is tested via `or a` (8 bits) or
`ld a,h` + `or l` (16 bits).

If a comparison is used as a value (`x = a < b`), both branches
materialize the result: the false branch with `xor a`, the true branch with `ld a, 1`.

## 8. Runtime

The runtime is a set of small assembler routines appended to the end of
the `.asm` file:

| Name | Input | Output |
|------|-------|--------|
| `__c8_mul8` | `A`, `E` | `A` = low 8 bits of `A*E` |
| `__c8_mul16` | `HL`, `DE` | `HL` = low 16 bits |
| `__c8_divu8` | `A`, `E` | `A` = quotient, `D` = remainder |
| `__c8_modu8` | `A`, `E` | `A` = remainder |
| `__c8_divs8` | `A`, `E` | `A` = quotient |
| `__c8_mods8` | `A`, `E` | `A` = remainder |
| `__c8_divu16` | `HL`, `DE` | `HL` = quotient, `BC` = remainder |
| `__c8_modu16` | `HL`, `DE` | `HL` = remainder |
| `__c8_divs16` | `HL`, `DE` | `HL` = quotient |
| `__c8_mods16` | `HL`, `DE` | `HL` = remainder |
| `__c8_memcpy` | `HL`, `DE`, `BC` | copy |
| `__c8_memset` | `HL`, `A`, `BC` | fill |
| `__c8_call_hl` | `HL` = address | jump to the function |
| `__c8_call_bc` | `BC` = address, `HL` = argument | jump to the function |

The image always includes only the `__c8_*` routines that the program actually calls,
plus their dependencies (`mod*` → `div*`). This does not
depend on `-O`. Unused routines are removed from the generated code based on
their labels.

Text output has been moved out of the runtime into the library `include/zxio.inc`,
written in C8 (see §13).

## 9. Optimizations

### Always enabled

- Constant expression folding (in `sema`).
- Elimination of `x + 0`, `x * 1`, `x & 0`, and shifts by 0.
- `x * 2^n` → shifts.
- Direct branches on comparisons.
- Comparisons with a constant: `x <= C` / `x > C` are rewritten to
  `x < C+1` / `x >= C+1` (except for the maximum of the type), so the
  `Z` (zero/equality) flag is not tested. For signed comparisons with a positive constant,
  `S`/`V` (`m`/`pe`) suffice: the unreachable combination `S=1,V=1` (`po`) is
  not generated; for unsigned `<=`/`>`, only the carry remains. For
  16-bit comparisons, the constant is still materialized in a pair, but its
  value is retained in `CmpBranch16` (`cmpConst`/`imm`) to select the same
  branch.
- Materialization of 0/1 for a comparison used as a value on both branches.
- Zero constants in `A` (`Init8Const`, argument/return in `A`, a store to memory)
  are emitted as `xor a`; `ld a,0` remains only in hand-written sequences
  where the flags are read before they are overwritten.
- Dead runtime code: only the called `__c8_*` routines and their dependencies
  (`mod*` → `div*`) enter the image; see §8.

### Under the `-O` flag

Optimization works at two levels: the code generator directly chooses shorter
sequences, and a separate peephole pass (`src/opt.cpp`) rewrites the
already-generated assembly.

Functions supported by the IR go through the IR at all levels, including a build
without `-O`; the `-O`/`-O2` flags enable IR folding and specialized counted
kernels. `-O2` additionally permits `IX` as a fallback pair when the ordinary
pairs are insufficient.
The cache heuristics described in this section apply to the removed
legacy path and are retained as historical reference.

Code generation:

- a right-hand variable operand is read via `ld hl, X` + `add a, (hl)`
  (likewise for `sub`/`and`/`or`/`xor`, `cp`, `mul`/`div`, and shifts)—
  without a temporary slot;
- `i++`, `i--`, `x += 1`, and `x = x + 1` for a byte variable use
  `inc (hl)` / `dec (hl)`; the trailing `ld a,(hl)` is not emitted if
  the value of `A` is not used afterwards;
- `x == 0` → `or a` (for signed `i8` without `xor $80`), `w == 0` (16 bits) →
  `ld a, h` + `or l`;
- `x > C` / `x <= C` with a known `C` → `cp C+1` and one branch
  (`C < 255`), instead of two comparisons;
- shifting an unsigned 16-bit value by 8 or more bits rearranges the bytes
  (`ld l,h`/`ld h,0`, `ld h,l`/`ld l,0`) and shifts only by the remaining amount;
- `(u8)(x >> 8)` → `ld a,h` directly, without shifting `HL`;
- `x % C` for a power of two → `and (C-1)` (for 16 bits, masking
  `H`/`L`), without calling `__c8_modu16`;
- `while (expr) { lhs = expr; ... }` — `expr` is evaluated once:
  after the test for zero, its value is immediately used for the first
  assignment;
- `while (x >= C) { x = x - C; ... }` for an unsigned 16-bit `x`:
  one subtraction of the constant via `sub`/`sbc a` simultaneously tests
  the condition and updates `x`, without disturbing cached `DE`/`BC`;
- a repeated load of the same value into `A` (`xor a`/`ld a,N`)
  is removed if neither `A` nor the flags changed in between;
- repeated pure expressions (`p->field`, indexing, dereference,
  expensive arithmetic/bit operations) are cached in a temporary slot
  `__c8_t_*` for the duration of a basic block; a memory store, a call, `asm`, and
  control constructs flush this cache;
- accessing a 16-bit field through a cached pointer keeps the
  pointer in `DE`/`BC` and reads the field via `A`/`H`/`L`, so the second pair of
  registers is not clobbered (for example, `BC` disappeared from `find_last_node`);
- if a 16-bit value is tested for zero after `ld l,a`, `ld a,h; or l`
  reduces to `or h`—`A` is already equal to `L`;
- a CFG-based byte-register equality analysis removes redundant copies:
  for example, `ld h,d; ld l,e` at loop entry is unnecessary if both paths
  (the prologue and the back edge) already make `DE == HL`;
- comparing 16-bit values with a variable does not use an intermediate slot;
- indexing `arr[i]` / `p[i]` without saving the base to a static slot;
- `*p = const` → `ld (hl), const` directly;
- if a cached 16-bit variable from `DE` is returned and used once in a
  `return`, it is loaded into `HL` via `ex de,hl` (1 byte) rather than
  `ld h,d`/`ld l,e`; if `HL` already equals `DE` after the last store,
  no load is needed at all;
- `if (x & (1 << n))` → `bit n,(hl)`/`bit n,b` without loading and masking
  the whole byte;
- signed `x < 0`/`x >= 0` for `i16` → `bit 7,h` (or `bit 7,d`/`bit 7,b`
  for a cached pair) and one conditional branch; the value `(x < 0)` is
  produced via `rlca` + `sbc a,a`;
- unary `-x` and `x = -x`/`x = 0 - x` for 16 bits use `cpl` on
  both bytes and `inc` (`negateHL`/`negateCachedPair`), without subtracting
  from zero and without clobbering the second register pair;
- `x |= (1 << n)` / `x &= ~(1 << n)` for a direct variable use
  `set n,(hl)` / `res n,(hl)`;
- `>`/`<=` use two branches instead of three.

Register caching of parameters and locals. If a function does not take the addresses
of its parameters/locals and its operations are expressible through cache-safe
forms, the code generator keeps up to three scalars: a 16-bit one in `DE` and two
8-bit ones in `B` and `C` (or two 16-bit ones in `DE`/`BC`; `volatile` locals
do not enter the cache). The prologue loads them, accesses go through registers,
and the epilogue writes back only the modified `static` locals. If the
single parameter goes into the cache, its slot is not created at all: the prologue
moves `HL` into `DE`/`BC` (`ld d,h` / `ld e,l`) or `A` into `B`/`C`.
If a local variable is guaranteed to be written before its first read,
its initial load in the prologue is omitted. This is possible because the
parameter/local slots are not visible outside the function: the caller overwrites
parameters anyway, automatic locals are reinitialized, whereas
`static` locals need their values preserved.

If the preferred candidate set fails the `structureCacheSafe` check, the
scheduler tries alternative sets
(two 16-bit, one 16-bit and one 8-bit, one 16-bit, etc.) and takes the
first safe one instead of disabling the whole `DE`/`BC` cache. When the frequencies
are equal, the second 16-bit pointer is preferred over an 8-bit counter:
otherwise the counter occupies the second pair, the pointer stays in its slot, and
the loop safety check fails again.

For a copy loop with a known iteration count,
`for (i = 0; i < N; i++) { *d = *s; d++; s++; }`, there is a separate
idiom: if the pointers are already cached in `DE`/`BC`, the pointer from `BC`
is moved into `HL` for the duration of the loop, and the counter runs in `B` via `DJNZ`.
The loop body is `ld a,(hl)`, `ld (de),a`, `inc de`, `inc hl`, `djnz`;
after the loop, `BC` is restored and the final counter value is written
to its slot (the dead store is then removed). If there is no
paired cache, the pointers are loaded from slots and stored back; a pointer in `IX`
is synchronized before and after the loop.

If a function consists entirely of initializing two pointers
(from parameters, global variables, addresses, or constants) and such a loop,
the function-level allocator is enabled. Local copies merge with their sources:
the pointer arriving as the first parameter is already in `HL` and stays
there; the second is loaded directly from its slot/variable/address into `DE`,
and the counter gets `B`. Since the function ends immediately after the loop,
`d`, `s`, and `i` are dead at exit and are not written either to register caches
or to slots. For example, `copy_32` from `mword` then looks like this:

```asm
        ld de, (__c8_p_copy_32_src)
        ld b, 32
loop:
        ld a, (de)
        ld (hl), a
        inc de
        inc hl
        djnz loop
```

The same path works for direct pointer parameters and for the reverse order
(`source` in `HL`, `destination` in `DE`).

This idiom is implemented as a separate IR function (initialization, loop, and exit
blocks; `HL`/`DE`/`B` are forced), and the direct AST emitter has been removed. If
IR coloring or emission fails, the function falls back to the general IR path; if
that fails too, the compiler reports an error.

In addition, a liveness analysis of the registers
`A`/`B`/`C`/`D`/`E`/`H`/`L` is run over the generated assembly. A pure `ld` into a register
is removed if the register is dead at the instruction's exit; memory sources and
instructions that modify flags are left alone. This removes dead cache restores
and constant loads both after loops and elsewhere in the code. For
ALU/bit operations and jumps, read/write masks are computed from the actual
operands; unknown instructions and inline `asm` conservatively read all registers.
The function body is optimized before choosing the callee-save wrapper, so dead
writes and freed pairs do not end up in the prologue/epilogue.

A byte-level equality dataflow analysis, besides removing exact copies, replaces the source
in `ld r,s` with a representative of the class of equal registers. This makes
old copies dead and, for example, reduces
`ld l,a; ld h,l; ld l,0` to `ld h,a; ld l,0`.

Cache-safe forms include comparisons, `+`/`-` with a constant or a
variable from memory, and indexing `base[i]`/`p[i]` with a simple index. The
code generator chooses a free register for the temporary pair: if `DE` is occupied
by the cache, it uses `BC` (`sbc hl,bc` / `add hl,bc`), and vice versa;
only when both are occupied does it use `push de` / `pop de`. In the general
path, when the right operand does not reduce to a memory operand or a constant (for example,
it is itself in the IX cache), `DE` is also saved via `push de`/`pop de` if it is occupied
by the cache; `pop de` does not change the result flags. Therefore, loop counters and
accumulators (`for (i = 0; i < n; i++) s = s + 3;`) stay in
registers instead of being spilled through slots on every iteration. During
indexing, the scaled index is built in a free pair
(`genIndexScratch`), and the base address is added through that same pair; if the index
is itself cached, then for an array with a constant address it is read directly from the
register. If there are no 16-bit candidates, up to two 8-bit
parameters/locals live in `B` and `C`: `genRaw8`, assignment,
`++`/`--`, `+`/`-`, and comparison with a constant work through these registers,
and a declaration initializer writes directly into `B`/`C`. Indexing and calls in
such a function disable the byte cache. A signed 8-bit comparison with
memory uses `B`/`C` as scratch, so the cache for such a function is disabled when `BC` is occupied.

With `-O2`, a fourth, lowest-priority slot is added: `IX`. It is
available only to 16-bit locals/parameters that use
arithmetic (`++`/`--`, `+=`/`-=`, `+`/`-`) or indirect addressing through a
pointer, and do not fit in `DE`/`BC`/byte slots. The best remaining candidate is
chosen (with priority given to pointers and variables with more
arithmetic operations). The `IX` slot does not displace `DE`/`BC` and does not
require writing an automatic local back to its static slot on exit.
`IX` is saved by the function as callee-saved (`push ix`/`pop ix`), and
`asm { ... }` must preserve it itself under the ABI.

Only documented instructions are used for `IX`: `ld ix,nn`,
`ld ix,(nn)`, `ld (nn),ix`, `inc ix`, `dec ix`, `add ix,bc`/`add ix,de`,
`ld a,(ix+d)`, `ld hl,(ix+d)`, `ld (ix+d),a`, and `ld (ix+d),hl`. For struct
fields and constant indices, `d` is the field/element offset (within
a signed 8-bit range). Moving values to/from `HL` goes through `push ix`/
`pop hl` and `push hl`/`pop ix`, that is, through the stack rather than
undocumented `IXH`/`IXL`. Arithmetic with a constant uses a free pair
(`BC`, or `DE` if it is occupied); if both are occupied, `BC`
is temporarily saved on the stack.

If the pointer is cached, `*p++` / `*p--` / `*++p` / `*--p` are
dereferenced directly through `DE`/`BC`: for the postfix form, the read or
write uses the old value and the increment is performed immediately after,
so the old pointer is not saved anywhere. For `*p++ = rhs`, the increment is
deferred until after the store only if `rhs` does not mention `p`
(otherwise the evaluation order is preserved literally). Thus
`while (*dst++ = *src++)` becomes `ld a,(bc)` / `inc bc` /
`ld (de),a` / `inc de`; the previous form
`while (*dst = *src) { dst++; src++; }` produces the same loop.

Peephole pass:

- `ld (M), r` + `ld r, (M)` → only the store remains;
- two consecutive loads into the same register → the first is removed;
- `ld d,h` + `ld e,l` + `ld h,d` + `ld l,e` → the copy back into `HL`
  is removed (likewise for `BC`);
- a store to a local/parameter slot whose value is not observable after the return
  (its address was not taken, it is not mentioned in `asm`, and it is not `static`)
  is removed immediately before `ret`;
- `ld (__c8_t_X),a` + inline-asm `ld a,(__c8_t_X)` → both lines are
  removed if `A` was not overwritten by anything else in between (the store itself does not change `A`);
  thus `print_c` becomes `rst $10; ret`;
- `ld a,(M)` + `or a` + a conditional branch + `ld a,(M)` → the second load is
  removed: the test changes neither `A` nor `M`;
- if immediately after a conditional branch the same 16-bit sequence is repeated,
  `ld rr,const; ld hl,(__c8_t_...); or a; sbc hl,rr`
  (the comparison and the body of `num -= C`), the repeat is removed: `HL`, the constant pair, and
  the flags from the first subtraction are still current, and the temp slot did not change in between;
- if a copy of a pair from another pair (`ld d,h; ld e,l`) precedes a 16-bit store to
  memory, and the target pair is already dead after the store, the value
  is stored directly from the source pair: `ld d,h; ld e,l; ld (slot),de` →
  `ld (slot),hl`. Liveness is computed over the full CFG, so the copy is removed
  only when the pair is genuinely no longer used anywhere else;
- a store to a private `__c8_t_*` is removed if, after optimization, the function
  contains no mention of that slot (a label in BSS does not count as a use);
- stores to an automatic local/parameter slot are removed if the slot is never read
  anywhere in the function (not just before `ret`);
- BSS slots `__c8_t_*`/`__c8_l_*` with no remaining references are
  removed from the `__c8_bss_start`…`__c8_bss_end` section;
- two consecutive `ret` instructions → one;
- a jump to the immediately following label is removed;
- code after an unconditional `jp`/`ret` up to the nearest label is removed;
- a label whose body consists only of an unconditional `jp`/`jr` is removed
  if there is no fallthrough into it and all references are direct jumps; the references
  are retargeted to the final destination;
- `call f` + `ret` → `jp f` (tail call);
- `jr cc, X` + `jr Y` + label `X:` → `jr !cc, Y` (one jump instead of
  two); `z`/`nz`/`c`/`nc` are supported;
- `jp` → `jr` if the target is within −128…+127 bytes. Addresses are computed from
  an instruction-size table (including prefixed forms with `IX`/`IY`); if an unknown
  instruction (for example, `asm { ... }`) occurs along the way, the transformation is
  not performed.

### IR backend (current state)

The low-level IR layer with virtual registers is in `src/ir.h`/`src/ir.cpp`.
Instructions have explicit `uses`/`defs` and hard constraints on
physical registers (`forced`); the operation set includes
`Init16FromHL`, `Init16Operand`, `Init16Const`, `Init8FromParamA`,
`Init8Operand`, `Init8Const`, `Load8`, `Store8`, `Load8Ptr`, `Store8Ptr`,
`Load16Ptr`, `Store16Ptr`, `CopyBlock`, `CopyBlockAddr`, `Store8Operand`,
`Store16Operand`, `Store8OperandImm`, `Store16OperandImm`, `Call`,
`CallIndirectBC`, `SetArgA`, `SetArgHL`, `SetArgAImm`, `SetArgHLImm`,
`Capture8Return`, `Capture16Return`, `Inc16`, `Dec16`, `Inc8`, `Dec8`,
`Djnz`, `Move8`, `Add8`, `Sub8`, `Mul8`, `DivU8`, `DivS8`, `ModU8`,
`ModS8`, `Shl8`, `Shr8`, `Sar8`, `And8`, `Or8`, `Xor8`, `Add8Imm`,
`Sub8Imm`, `And8Imm`, `Or8Imm`, `Xor8Imm`, `Neg8`, `Not8`,
`Return8`, `Return8Imm`, `ReturnVoid`, `ReturnParamA`, `ReturnParamHL`,
`ZeroExtend8`,
`SignExtend8`, `Truncate16To8`, `Move16`, `Add16`, `Sub16`, `Mul16`,
`DivU16`, `DivS16`, `ModU16`, `ModS16`, `Shl16`, `Shr16`, `Sar16`, `And16`,
`Or16`, `Xor16`, `Neg16`, `Not16`, `Return16`, `Return16Imm`, `Jump`,
`CmpBranch8`,
`TruthBranch8`, `CmpBranch8Imm`, `CmpBranch16`, `TruthBranch16`,
`SignBranch16`, and `AsmBlock`.

From the CFG, block live-in/live-out sets, an interference graph taking
partial register overlap into account (`BC` versus `B`/`C`, `HL` versus `H`/`L`),
and a coloring are built. For functions with up to 28 vregs, backtracking with MRV
and a step limit is used; for larger ones, greedy coloring is used. If
coloring fails, `CodeGen::allocateIRWithSpills` selects the vreg with the
largest number of uses/definitions, moves it to a BSS slot
(`Init*Operand`/`Store*Operand` around each instruction), and retries
coloring. For functions under high register pressure, this makes it possible to
generate code where a legacy fallback was previously required (`copy2`, `ixabi.work`,
`loopreg.counted_loop`, etc.).

In the general 16-bit backend, only `H` and `L` are reserved; byte
vregs get `A`/`B`/`C`/`D`/`E`, and 16-bit ones get the pairs `BC`/`DE`/`HL`;
`IX` is enabled only with `-O2`, and only if these pairs are insufficient
(an explicit operand or `clobber IX` in an `asm` contract enables it always).
Right operands of all 16-bit `Add16`/`Sub16`/`And16`/`Or16`/`Xor16`/`Mul16`/`Div*`/
`Mod*`/`CmpBranch16`, including constants, are not assigned to `IX`: otherwise, at
each such use, `DE` would have to be saved, `IX` moved to `DE`, and `DE` restored,
whereas loading a constant into an ordinary pair is cheaper. `IX` remains
available for other values when the ordinary pairs are insufficient.
The byte backend does not reserve `A`/`H`/`L` and can use all the bytes
`A`/`B`/`C`/`D`/`E`/`H`/`L`.
During selection, byte vregs prefer `A`, and vregs defined by input
from `HL`, a direct load from memory, or `Load16Ptr` get hints for
`HL`/`DE`; a 16-bit parameter incremented in place prefers `DE`,
so as not to occupy `HL`. Return values and values passed as the first
argument of a call have priority hints for `HL` (16 bits) or `A` (8 bits).
Therefore, an address or pointer needed only up to the call goes directly into
`HL`, without a move through `DE`. If a value survives a call, `HL` is
forbidden for it by the clobber mask, and it can still remain in a callee-saved
pair. The left operand and the result of arithmetic/bitwise operations
get hints for `A`/`HL`; the right operand gets `B` (for `Mul8`, `E`) for byte
operations, `DE` for `Add16`/`Sub16` in optimized mode (in plain mode they
keep `BC`), and `DE` for `And16`/`Or16`/`Xor16`/`Mul16`.

`A` and `HL` are assigned only where an instruction does not clobber them:
for operations that use them as accumulators/scratch, clobber masks are
defined, and values live across such an instruction are excluded from the
corresponding register. For right operands of byte templates (`Add8`/…/`CmpBranch8`,
the `Shl8` count, and the right operand of `Mul8`), `A` is forbidden; for right operands of
16-bit templates that first load the left operand into `HL`, `HL` is forbidden.
Writing `HL` also treats its `H`/`L` bytes as clobbered. Calls carry
`clobbersA`/`clobbersHL` according to return width, so `A`/`HL` can
survive calls that do not change them under the ABI. `IY` is deliberately not
used: the function wrapper does not preserve it, and on the ZX Spectrum it is occupied by
system variables.

When a 16-bit indirect call is spilled, reloading the function address
is hoisted above `SetArgHL` so that it does not clobber the argument in `HL`; after
hoisting, the constraint on `SetArgHL` keeps the address out of `HL`.

The IR emitter does not generate self-moves `ld x,x`. The assembly optimizer
does not treat such a self-move as a register overwrite when removing dead
loads; the liveness analysis for `A` conservatively accounts for additional
instructions that read or write `A`.

The peephole sequence `ld a,(m); add a,1; ld (m),a` preserves `HL` via `push`/`pop`:
`HL` can now hold a live 16-bit vreg.

Ordinary inline `asm` is modeled as an `AsmBlock` barrier: `liveVRegsAtAsm`
finds the vregs live across the instruction, and `spillLiveAroundAsm` inserts
save/restore to BSS slots before and after the `asm`. The code of the `asm`
itself is emitted as the original lines, so the assembly optimizer does not
attempt to analyze its internals. `asm () { ... }` is marked `asmPure` and gets no
barrier. Functions with ordinary `asm` are still wrapped for `BC`/`DE`, and
`A`/`HL` are preserved according to the return rules; `IX` is preserved if the IR
actually uses it.

At all optimization levels, including a build without `-O`, all functions in the test
suite and examples, including `main`, go through the IR. Supported are 8/16-bit
arithmetic, comparisons, multiplication/division/remainder, shifts, compound assignment operators,
`if`/`while`/`do`/`for` (including
infinite loops), `switch`, `goto`/labels, direct and indirect calls,
`void` functions, parameters/locals/globals/`static` values, pointers,
arrays, structs, fields, aggregate indexing, arrays of structs,
nested structs and multidimensional arrays, copying structs by value
(`CopyBlockAddr`), pointer difference,
pointer arithmetic and compound assignments for elements of arbitrary
size, dynamic addressing `&p[i]`/`&p->field`, `main`, and inline `asm`.
Aggregate indexing uses the shared helper
`lowerObjectAddress` for `Ident`, `Member`, `Index`, and `*p`; the element scale
can be arbitrary (`Mul16` is used for a variable index).

With `-O`, simple optimizations run before coloring (they are disabled without `-O`):

- `foldIRConstants` replaces byte `Add8`/`Sub8`/`And8`/`Or8`/`Xor8` and
  `CmpBranch8` with a constant operand by `*Imm` forms, folds constant values
  in `Move8`/`Move16`, call arguments, `return`, and memory stores, and then deletes
  the now-dead `Init8Const`/`Init16Const`;
- `lowerObjectAddress` folds static chains
  `array[const]`, `struct.field`, and `->field` into `label+offset` (one
  `Init16Operand` instead of `Add16`);
- operations `x + 1`/`x - 1`/`1 + x` (8 and 16 bits) fold into
  `Inc8`/`Dec8`/`Inc16`/`Dec16`, including with a separate result, while
  in-place `x = x + 1`/`x = x - 1` become a single `inc`/`dec` instruction.
  A simple byte variable read from direct memory and written back without
  saving its old value is left for the assembly peephole `inc/dec (hl)`. For
  example, `return p - 1` yields `dec hl` instead of `ld bc,1; or a; sbc hl,bc`;
  the constant does not occupy a pair and does not force saving `BC` in the callee-save wrapper;
- `foldIRCommutative` swaps the operands of commutative `Add`/`And`/`Or`/
  `Xor`/`Mul` (8 and 16 bits) if the right operand was defined by the most recent
  operation that clobbers the accumulator. The last definition in the
  block is considered, so repeatedly assigned variables also commute.
  Then the left operand and result can remain in `A`/`HL`; chains such as
  `ld de, const; ld (tmp), de; ...; ld hl,(tmp); add hl,de` and moves of the
  result from `HL` → `DE` disappear;
- `foldIRMoves` moves uses of a local copy `v = s`
  (`Move8`/`Move16`) to `s` until the end of the block, if `v` is not used in other
  blocks; the copy is removed, including for variables with earlier
  assignments. This frees a pair and lets the allocator avoid holding
  an extra register;
- single-use loads of parameters from incoming slots are moved
  to their point of use, so they do not occupy a register across call setup;
  the move is allowed across calls too: private parameter slots are not changed by
  called functions (recursion/reentrancy is outside the supported
  model); inline asm and indirect stores remain barriers.
- after register allocation, `promoteLoopCarriedSlots` lifts a loop-carried
  temp pair out of a natural loop: the load moves to the preheader, the store
  to every exit, and the value stays in a register pair across the backedge.
  For example, the eight-byte copy loop in `redraw_dirty_cells` no longer
  reloads and stores `__c8_t_redraw_dirty_cells_15` on every iteration;
- `foldCallArgStores` tracks not only constants but also the identity of
  non-constant vregs: a repeated store of the same value to `__c8_p_*` is
  removed until that vreg is defined again. In `move_actors` this removes
  repeated height/width stores before `box_blocked` and `mark_box`;
- `foldLoopMulInduction` recognizes the structured byte-loop pattern
  `sy = max(row*8 - top, 0); offset = sy * stride` with `row += 1` and
  invariant top/stride. It replaces the multiply with a loop-carried `prod`:
  the preheader computes `prod = -(top & 7) * stride`, and every row adds
  `stride << 3`; on the first row still below top, `sy` remains 0. Thus the
  expensive `Mul8` in `redraw_dirty_cells` runs once per actor view in the
  preheader instead of once per row;
- `foldByteMemoryAlus` is a general IR fusion: the chain
  `mask=*p++; data=*p; old=*d; (old op1 mask) op2 data; *d++=...` with
  `op1/op2` in `And8`/`Or8`/`Xor8` becomes `And/Or/Xor8PtrPostInc` and
  `And/Or/Xor8Ptr` IR operations (`and/or/xor (hl)`). The mask/data values
  disappear, freeing `B`/`C`; the pass is not loop-specific and applies to
  any basic block containing that sequence.
- `foldByteAddToPointer` folds `ZeroExtend8(step) + Add16(p,ext)` into
  `AddPairByReg8`. It works for any `BC`/`DE`/`HL` pair and any `B/C/D/E`
  byte delta, using `A` as the staging byte; no separate 16-bit pair is
  needed for the byte extension.
- `foldDecrementLoopsToDjnz` is a generic rotation of a single-block
  `while (k != 0) { ...; k--; }` loop into a one-time entry guard plus a
  `Djnz` self-loop. It does not inspect the loop body's pattern; it only has
  a general body-size limit (32 IR instructions) and checks that pinning the
  counter to `B` does not conflict with a used `B`/`BC` value.
- `hoistLoopInvariantSlotLoads` is post-allocation LICM for a self-loop: a
  load from a private temp slot that is not written in the loop moves to the
  preheader when the result register is free across the loop. This removes
  the last per-iteration `step` load from `__c8_t_*` in the hot loop.

- `foldSequentialFieldLoads` collapses a series of reads at increasing
  constant offsets from one base pointer (the typical case is consecutive
  struct fields). Independent `base + const -> Load8Ptr/Load16Ptr` sequences
  become a single cursor `Move16 base -> cursor`, then
  `Load8PtrPostInc`/`Load16PtrPostInc` (`ld r,(hl); inc hl`) reads the fields.
  Small gaps use repeated `Inc16` (`inc hl`), larger ones `Add16Imm`
  (`add hl,de`). Candidates require single-use address/constant vregs and no
  calls/asm inside the span; HL is not forced — the allocator selects it when
  profitable. In `redraw_dirty_cells` the `ActorView` fields at offsets 0..8
  are now read through one walking pointer.

Together these general passes give `HL=p`, `DE=d`, `B=k` via `Djnz`,
`C=step` (loaded once before the loop) and `A` as accumulator in
`redraw_dirty_cells`: the lower loop takes roughly 80 T-states per byte
instead of about 201. No function is specialized to that loop or its body;
each pass has its own reusable applicability condition.
- the `__c8_mul8` runtime helper is unrolled into eight steps and no longer
  clobbers `BC` (the caller saves only `DE`); the byte-multiplier fast path
  of `__c8_mul16` is unrolled too, with the general 16-step loop retained.
- `foldAssignedEdgeReloads` now computes available values as a greatest fixed
  point: the output of a not-yet-visited predecessor is unknown rather than
  empty, so state can flow around a loop backedge. Storing to a temp slot drops
  stale mirrors and records the source register as a mirror of the new value.
  If a slot is available in another register (for example a `BC`/`DE` pair
  preserved across a call), a load into `A`/`HL` becomes a register
  `Move8`/`Move16` without extending the source register live range into later
  uses.

Additionally, with `-O`, labels, block layout, and the assembly
peephole are active:

- unused `__c8_L_*` labels are removed (block start labels are handled at the
  very end, so they do not affect peephole decisions); only real branch targets
  remain;
- continuations of short-circuit conditions `&&`/`||` are placed immediately after the
  testing block, so the peephole can invert the branch and remove an extra jump;
- repeated pure computations (including `Inc8`/`Dec8`/`Inc16`/`Dec16` with a separate
  result) and `Load8Ptr`/`Load16Ptr` loads are eliminated
  if the value is available along the path (CSE); a block with multiple predecessors
  starts with an empty set of available expressions; a load is not moved
  across a conditional block that does not use it: rereading
  memory there is better than occupying a register;
- the pointer copy for post-increment (`t = p; p++; ... t ...`) is eliminated:
  access goes through `p`, and `inc`/`dec` is moved after the use.
  Therefore, `*dst++ = *src++` and `memcpy` fit in `HL`/`DE`/`BC`/`A` without
  temporary pairs, spills, or `IX`;
- if a temporary slot with no other mentions is used only as
  `ld (slot),rr` + `ld rr2,(slot)`, it is replaced by a direct byte move
  (`ld h,d`/`ld l,e`, etc.); `push`/`pop` is used only if one
  of the pairs is `IX`. The slot and its BSS label are removed;
- if a `BC`/`DE`/`HL` pair is saved to another pair and then restored
  from it on a straight-line section, the copies are replaced by `push`/`pop` of the
  original pair. The storage pair must not be used within the section and must be
  dead after the restore; its other uses in the function are allowed.
  For `BC`/`DE`, calls to `__c8_f_*` are considered to preserve the pair and not read it;
  `RST` and all other calls are barriers. If the storage pair is no
  longer used anywhere, it is removed from the callee-save wrapper. If before
  `pop hl; add hl,bc` there is `ld b,h; ld c,l`, and `BC` is immediately overwritten,
  the `pop` goes directly into `BC`, and the copy is removed;
- a store of a pair to `__c8_t_*` and a subsequent load into the same or another pair,
  when the slot is mentioned in exactly those two instructions and the section between them
  is straight-line, are replaced by a `push` of the source pair and a `pop` of the destination pair
  (`IX` is supported too); the slot becomes unused and is removed during
  BSS cleanup;
- temporarily saving `A` in `B`/`C`/`D`/`E` (`ld r,a` … `ld a,r`) on a
  straight-line section is replaced by `push af`/`pop af`, if the whole
  `BC`/`DE` pair is not used anywhere else and the flags after the restore are
  dead; this removes the pair from the callee-save wrapper. Calls to `__c8_f_*`
  preserve the pair under the ABI; `RST` and other calls are considered a use of it;
- an access through a register pair to a constant address (a global or an offset),
  if that address is used by exactly one `Load8`/`Store8`/`Load8Ptr`/
  `Store8Ptr`/`Load16Ptr`/`Store16Ptr`, is replaced by absolute addressing:
  `ld a, (variable)`, `ld (variable), a`, `ld rr, (variable)`, or
  `ld (variable), rr`. The load of the address into the pair disappears—for example,
  `snake_x[0] = 10` no longer uses `DE`;
- unconditional `push bc`/`push de` around calls to `__c8_mul16`/`__c8_divu16`/
  `__c8_divs16`/`__c8_modu16`/`__c8_mods16` are removed individually if
  the corresponding pair is dead after its `pop`; the function wrapper
  still saves the required pairs for the ABI;
- chains of byte copies are folded with liveness in mind: if an intermediate
  register is dead after the read, the copy's source is replaced by the original register;
  for example, `ld l,h; ld e,l; ld a,e` reduces to `ld a,h`, and the extra `ld`
  instructions are removed. Before propagating copies, dead writes are removed so that
  a dead `ld h,0` does not get in the way;
- `ld r,imm; ld (hl),r` (and likewise with `(ix+d)`/`(iy+d)`) is replaced by a
  direct store `ld (hl),imm`, if `r` is dead afterwards;
  `xor a`/`sub a` before `ld (hl),a` becomes `ld (hl),0`, if `A` and
  the flags are dead;
- a repeated load from `__c8_t_*` is removed even when the slot has other
  uses: a particular load is redundant if the saved register (or
  the pair from which it was copied before the store) has not changed on the straight-line section;
  any instructions are allowed that do not clobber that register and are not a
  call/control transfer/asm. If the load was the last one, the store is removed too;
- after the assembly peephole, temporary slots `__c8_t_*` of one function and
  one size are colored by liveness: slots with non-overlapping
  live ranges get the same BSS address. Slots of different functions/sizes and
  with nonstandard accesses remain separate; the length of the BSS cleanup loop
  is reduced by the freed bytes;
- `ld (slot),r` + inline-asm `ld r,(slot)` is folded for temporary slots
  and automatic local/parameter slots not declared
  `volatile`; afterwards the dead store and the BSS slot are removed, so
  the body of `print_c` reduces to `rst $10`;
- remaining manual `ld a,0` instructions are replaced by `xor a`, if a later instruction
  completely overwrites the flags before they are first read (16-bit
  `inc`/`dec` of pairs do not change flags); IR zeros in A are already emitted as `xor a`.
  In liveness analysis, `xor a`/`sub a` is considered a definition of A, not a use of the old value;
- `ld a,(m); inc/dec a; ld (m),a` is replaced by `ld hl,m; inc/dec (hl)`; A and
  `HL` are saved only when they are live after the sequence, and the liveness check
  follows unconditional jumps. The old A, if copied to another register, is read
  via `(hl)` after hoisting the address:
  `ld hl,m; ld r,(hl); inc (hl)`;
- when removing dead temp slots, other stores to the same slot are not considered
  reads, so if there are no reads, all stores are removed; `store/reload` pairs
  are removed entirely if the slot is no longer mentioned anywhere else
  and the value still resides in the same register or in the register (pair) from which
  it was copied immediately before the store; dead copies are
  then removed;
- `CmpBranch8Imm` with `==`/`!=` and zero is emitted as `or a`; `print_s` keeps the
  pointer in `HL`, reads the character once, and calls `print_c` without `ld b,a`
  and extra `push de`/`push bc` instructions;
- `ld rr,(__c8_t_*)` followed by another load of the same slot into the same pair
  keeps only the first load while the pair and the slot remain unchanged;
- `ld d,h; ld e,l` and `ld h,d; ld l,e` become `ex de,hl` when the source pair is
  dead after the copy;
- `push rr; ...; pop rr` on a straight-line section is removed when `rr` is dead
  after the `pop`; ABI-wrapper prologue saves are protected;
- 4–7 consecutive `srl a` instructions become `8-n` `rlca` instructions and the
  mask `(1 << (8-n)) - 1` when the resulting flags are not read;
- `Truncate16To8(Shr16(x,8))` with a single consumer folds to `HighByte16To8`,
  which is emitted as a read of the pair's high byte.

Zero checks and 16-bit pairs:

- `x == 0`/`x != 0` for 8- and 16-bit values are lowered to
  `TruthBranch8`/`TruthBranch16`; the 16-bit check uses `ld a,h; or l`
  (or `or h` if `A` already equals the low byte), does not clobber `HL`, and does not
  choose `IX`, with no `ld bc,0` or `sbc hl,bc`;
- `CmpBranch8`/`CmpBranch8Imm`/`TruthBranch8` do not clobber `A` if
  the tested/left byte is already in `A`: `cp`, `or a`, and `bit` change only the flags;
  the value can survive the branch in `A` and does not have to be moved to `B`/`C`;
- `Load16Ptr`/`Store16Ptr` read and write bytes directly to/from the destination/source
  pair `BC`/`DE`/`HL`; for an `HL` destination, `A` is used, with no temporary
  `DE` and no `push`/`pop`;
- returning a 16-bit value from `DE` uses `ex de,hl`, and a return value prefers
  `HL` by default (8-bit values prefer `A`); therefore, `add16` no longer copies
  the result to `DE` and back;
- `ex de,hl` is removed by the peephole if `D == H` and `E == L`, that is, the pairs
  are already equal.

Signed checks and inversion:

- 16-bit `x < 0`/`x >= 0` for `BC`/`DE`/`HL` are lowered to `SignBranch16`
  (`bit 7` of the high byte), without 16-bit subtraction; `IX` is not
  chosen for this;
- unary `-x`, `0 - x`, and self-assignment `x = -x`/`x = 0 - x` for a
  16-bit pair are inverted in place via `Neg16` (`cpl`/`inc`); for
  8-bit signed conditions with `-O`, `CmpBranch8Imm` also uses
  `bit 7`.

For `switch`, a chain of comparisons is built with blocks for `case`/`default` and a
common exit; fallthrough between `case` labels is preserved, and `break` exits to the
common exit. Jump tables are not built yet. For `for (;;)`, no condition is
generated, and the step closes the loop back to the body.

The targets of `goto` labels and of `case`/`default` inside statically unreachable
nested statements are also lowered to the IR: if there is a jump to one of them, the IR
descends into that statement to determine the target instead of skipping it.

The main backend (`tryEmitWordFunction`) handles 8- and 16-bit
values, and the byte backend (`tryEmitByteFunction`) handles only byte values. Both use
the shared IR validator/emitter; `emitIRFunction` checks that the selected
instructions are representable and expands them into Z80. The direct legacy backend has been
removed: if the IR cannot lower a function, the compiler aborts the build with an
error.

An implicit return from a non-void function (a reachable fallthrough without a `return`)
also remains in the IR: `ReturnParamA`/`ReturnParamHL` is emitted at the end of the block.
The value in this case is undefined.

On a set of 64 tests, a build without `-O` (IR without folding, `IX` prohibited)
takes 38833 bytes, with `-O` (without `IX`) — 25405, with `-O2` (`IX` only when the ordinary
pairs are insufficient) — 25225 bytes. `examples/hello.c8` is 1110 bytes without `-O`,
813 with `-O`, 813 with `-O2` (without `-s`), 447/447 bytes with `-O -s`/`-O2 -s`; the TAP with
`-O -s` is 533 bytes, and with `-O2 -s` — 533 bytes.

### Later

- IR code density: denser instruction/register selection, optimization of
  spills and asm barriers, 16-bit immediate forms, and specialized zero
  checks. `IY` remains reserved for the platform and the wrapper.
- `switch` with a jump table for large sets of `case` labels.
- Passing and returning structs by value.
- A clobber list for inline `asm` (a non-empty list is currently diagnosed).
## 10. Diagnostics

The compiler prints `file:line:col: error: ...`, the source line, and a
marker. The main warnings are:

- `-Wconversion` — implicit narrowing (enabled by default, disabled by
  `-Wno-conversion`);
- `-Wrecursion` — a call cycle with static locals (enabled by
  default, disabled by `-Wno-recursion`).

Warnings about unused variables and a possibly missing
`return` are not implemented yet.

## 11. Code generation limitations v1

- The peephole pass works on the generated assembly text and does not build a
  control-flow graph: optimizations are local, and calls are not inlined.
- The legacy cache and the direct AST backend have been removed; the IR path at all levels uses the
  IR allocator and spills.
- There is no tracking of address parity (the Z80 requires no alignment).
- There is no support for memory banks or the Spectrum 128K.

## 12. `.bin` and `.tap`

The compiler itself does not write TAP. It appends sjasmplus directives to the end of
the `.asm` file:

```asm
    savebin "program.bin", <origin>, __c8_image_end - <origin>
    EMPTYTAP "program.tap"
    SAVETAP "program.tap",BASIC,"C8",__c8_basic_loader,(__c8_basic_loader_end-__c8_basic_loader),10
    SAVETAP "program.tap",CODE,"C8CODE",<origin>,(__c8_image_end-<origin>),<origin>
```

`EMPTYTAP` creates/clears the file, the first `SAVETAP` writes the BASIC header and
the tokenized loader with autostart at line 10, and the second writes the CODE header and the program
bytes. Therefore, assembling the `.asm` file produces both `.bin` and `.tap`.
The `-C` option makes `c8c` itself launch
`sjasmplus` (from `SJASMPLUS` or `PATH`); without `-C`, only `.asm` is created.

The loader is one line:

```basic
10 CLEAR <origin-1>: LOAD ""CODE: RANDOMIZE USR <origin>
```

In tokenized form, `CLEAR`/`LOAD`/`CODE`/`RANDOMIZE`/`USR` are the bytes
`FD`/`EF`/`AF`/`F9`/`C0`, and numbers are ASCII digits + the `0E` marker + a 5-byte
integer. The loader bytes (`__c8_basic_loader`…`__c8_basic_loader_end`)
are emitted after `__c8_bss_end` and are not included in the `.bin`.

`origin` is set by the `-R XXXX` option (the default is `$5E20`). The minimum is
`$5E1B`: at least 300 bytes must remain between the end of the loader (`PROG + 36 = 23791`)
and the code for BASIC variables and stack during `LOAD`
(100 bytes were too few—the emulator reported `4 Out of memory`). A smaller `org`
is rejected with an error. The bytes of a TAP block are: `length LE16`, the flag (`00` for a header
/ `FF` for data), the data, and the XOR checksum, which includes the flag.

If `-C` is specified but `SJASMPLUS` is not set (and `sjasmplus` is not found in
`PATH`), the compiler reports an error and does not create `.asm`.

## 13. Removal of unused code (`-s`), `#include`, and macros

`#include` is expanded by the lexer: the included file is tokenized and its
tokens are inserted in place of the directive. The search order is the directory of the including file,
the current directory, then `<c8c.exe directory>/../include`; nesting is allowed up to 32 levels,
and cycles are forbidden. Diagnostics preserve the included file's name and line numbers.
There is no separate preprocessor pass.

Object-like macros `#define NAME replacement` (without parameters), as well as
`#ifdef`, `#ifndef`, `#else`, and `#endif`, are handled there too, in the lexer.
Macro bodies are stored as tokens; when used, they are expanded
recursively with cycle protection. The macro table is shared by the main file
and includes. In inactive branches, code is skipped, and `#define`/`#include`
are not executed. Conditions must be balanced in each file.
`#undef NAME` removes a definition; a directive line can be continued with a
backslash at the end of the line (the backslash and the newline are removed).
`-D NAME[=VALUE]` and `-DNAME[=VALUE]` define macros before parsing (without
`=VALUE`, the value is 1). Parameterized macros and `#if`/`#elif` are not
supported.

With `-s`, the code generator:

1. counts the functions reachable from `main` along the call graph, including calls
   via `{name}` in `asm` (an edge is added when analyzing the `asm`);
2. does not emit unreachable functions;
3. scans the generated code for mentions of object labels (`__c8_g_*`,
   `__c8_l_*`, `__c8_p_*`, `__c8_t_*`, `__c8_s_*`) and keeps only those
   that are mentioned;
4. closes the set over `DataReloc` of initialized data: if a
   used global variable contains the address of a string or another
   variable, those are retained too;
5. emits only the remaining `.data`/`.bss`; the BSS size for startup
   clearing is computed from the same set.

Without `-s`, steps 1–2 and 3–5 are not performed: the image contains all declared
functions and global objects. The runtime (`§8`) is always stripped.
