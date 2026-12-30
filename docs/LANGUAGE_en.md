# C8 — Language Specification

Working name: **C8** (C-eight). File extension: `.c8`.
Target platform of the first version: **Z80, ZX Spectrum 48K**. By default,
the program is placed at `$5E20` (immediately after the BASIC loader); the
load address is set with the `-R XXXX` option.

## 1. Goals and Non-Goals

### Goals

1. **No `int promotion`.** If the operands are 8-bit, the result is 8-bit.
   If they are 16-bit, the result is 16-bit. Mixing widths requires an explicit
   extension, not an invisible promotion to `int`.
2. **Code without a mandatory frame.** Parameters and local variables
   are stored in static memory cells rather than on the stack, so no
   prologue/epilogue is needed — only `call`/`ret`. Local variables are
   **automatic** by default: their values need not be preserved across
   calls (use `static` for that).
3. **Predictable cost.** Every language construct maps to
   a short, readable sequence of Z80 instructions. There are no hidden
   runtime calls where a single instruction suffices.
4. **C-like syntax.** Declarations, expressions, statements, and functions
   look like C. Novelty for novelty's sake is not needed.
5. **Hardware access.** Pointers to absolute addresses, `asm { ... }`,
   byte-level access, and no mandatory memory protection.

### Non-Goals

- Reentrancy by default. There is none.
- Recursion as an ordinary technique. It is mechanically possible, but shared
  parameter/local slots will be overwritten.
- Automatic memory management, exceptions, RTTI, OOP.
- Floating-point numbers in the built-in type set.
- Compatibility with C at the ABI or source level.

## 2. Execution Model

- Global variables and `static` locals have **static storage
  duration** and a fixed address. Their initializers must be constant
  expressions and are included in the program image.
- The first function parameter is passed in `A`/`HL`; the remaining ones (if any)
  reside in static slots. The caller writes the slots for the remaining
  parameters before each call. A parameter's value is not
  preserved across calls, and the compiler is not obliged to write it back to the slot.
- An ordinary local variable (without `static`) has **automatic storage
  duration**: its slot still resides in global memory, but its value is not
  preserved across calls. The initializer runs every time
  control reaches the declaration (including on every loop iteration);
  without an initializer, the value is undefined. The compiler may choose not to preserve
  the last value of such a variable if it is not used afterward.
- For a local variable to retain its value across calls, it must be
  declared `static`; then its initializer must be constant and
  runs once at load time — like `static` in C.
- The hardware stack is used for return addresses, temporary values
  of the code generator, and runtime calls. There is no function frame
  on the stack.
- A function with no parameters and no local variables whose addresses are taken is
  fully reentrant. In general, functions are not: slots are shared.
- Recursion is syntactically permitted, but the parameter and local
  variable slots of recursive calls are shared. The compiler warns about call
  cycles (enabled by default; disabled with `-Wno-recursion`).

### Entry Point

The compiler requires a `main` function. The startup code:

1. clears BSS;
2. saves the original `SP`;
3. sets `SP = $FF00`;
4. saves `DF_SZ` (`$5C6B`) and temporarily sets it to 0 so that
   `RST $10` can print in the bottom two lines of the screen;
5. calls `main`;
6. restores `DF_SZ`, then `SP`, and does `ret` to BASIC.

`IY` is left untouched: the Spectrum ROM uses it for the interrupt handler.

## 3. Types

### Integer Types

| Type   | Size    | Value range              | Signedness |
|--------|---------|--------------------------|------------|
| `u8`   | 1 byte  | 0 … 255                  | unsigned   |
| `i8`   | 1 byte  | −128 … 127               | signed     |
| `u16`  | 2 bytes | 0 … 65535                | unsigned   |
| `i16`  | 2 bytes | −32768 … 32767           | signed     |
| `char` | 1 byte  | same as `u8`             | unsigned   |
| `bool` | 1 byte  | same as `u8`             | unsigned   |
| `void` | —       | —                        | — |

`char` and `bool` are **purely synonyms for readability**. They have no
separate semantics. `bool` is not automatically normalized to 0/1:
anything that is not zero is true.

### Composite Types

- `T*` — pointer, 2 bytes, little-endian.
- `T[N]` — fixed-size array, elements packed tightly.
- `struct S { ... }` — structure, fields packed tightly, alignment 1.
- `const T` — a "read-only" qualifier at the level of compiler checks.
- `volatile T` — a qualifier for hardware access. In v1 it has no special
  semantics (access ordering and the prohibition of caching are not
  guaranteed); the only exception is that `volatile` locals do not
  enter the `-O` register cache.

Pointers and arrays are 16-bit. Pointer arithmetic is scaled
by `sizeof(T)`. `void*` is compatible with any `T*`; arithmetic on `void*`
is forbidden.

### Function Pointers

Only functions with **zero parameters**, **one 8-bit** parameter, or
**one 16-bit** parameter are allowed — for these it is known for certain that the argument
is passed in `A`/`HL` (or not passed at all). The return type is `void`, 8-bit, or 16-bit.

```c8
u8  inc(u8 x)  { return x + 1; }
u16 add16(u16 x) { return x + 16; }

u8 (*fp)(u8) = inc;      // global pointer, initialized
...
u8 (*p)(u8);
p = &inc;                // explicit address
p = inc;                 // the function itself decays to a pointer
p(41);                   // indirect call: argument in A

u16 (*q)(u16) = add16;
q(100);                  // argument in HL
```

A function pointer is a 2-byte address; it can be stored in a local or
global variable and passed as a parameter. An attempt to take the address
of a function with two parameters is diagnosed.

### Structures

```c8
struct Point {
    i16 x;
    i16 y;
};

struct Point p = { 10, -20 };
struct Point pts[8];

Point q = { 1, 2 };
Point *r = &q;
Point more[4];
```

After parsing `struct Point { ... };`, the name `Point` is available as a type without the
`struct` keyword: `Point q;`, `Point *r;`, `sizeof(Point)`.
The form `struct Point q;` also works. The tag name is introduced into the type-name
scope as soon as `struct Point` is parsed, so inside the body you can write
`Point *next;` (including for self-references).

Fields are laid out without alignment. `sizeof(struct Point) == 4`.
Struct assignment copies bytes. Passing and returning structs
by value is forbidden in v1 — use `struct Point*`.

### Enumerations

```c8
enum Color { RED, GREEN = 5, BLUE };
```

Enumeration constants are integer compile-time constants, not variables.
The type is contextual; by default they are placed in `u8` if the value fits.

### `typedef`

In v1, simple aliases are supported:

```c8
typedef u8 byte;
typedef struct Point Point;
```

Complex declarators (`typedef u8 (*fn)(u8);`) are for later.

## 4. Constants and Conversions

### Integer Literals

- decimal: `123`
- hexadecimal: `$FF`, `0xFF`
- binary: `%10101010`, `0b10101010`
- character: `'A'`, `'\n'`, `'\0'`
- string: `"hello"` (type `char[N+1]`, with a terminating zero)

An unsuffixed literal is an **untyped integer constant**. It
is evaluated exactly, without overflow, and takes its type from context:

```c8
u8  a = 200;          // ok
u16 b = 300;          // ok
u8  c = 200 + 100;    // error: 300 does not fit in u8
u8  d = (u8)(200+100);// ok, explicit truncation: 44
```

If an untyped constant has no context, it becomes `u8` (0…255) by default,
otherwise `u16` (256…65535).

### Rules for Typed Operands

For a binary arithmetic/bitwise operation:

1. If one operand is untyped, it is converted to the type of the other.
2. The resulting width is the maximum of the operand widths.
3. If at least one operand is unsigned, the result is unsigned
   ("`u` wins").
4. The resulting type is `u16`/`i16` for width 16, otherwise `u8`/`i8`.

Examples:

| Expression | Result type |
|------------|-------------|
| `u8 + u8` | `u8` |
| `i8 + i8` | `i8` |
| `u8 + i8` | `u8` |
| `u8 + u16`| `u16` |
| `i8 + i16`| `i16` |
| `i8 + u16`| `u16` |
| `u8 + 1`  | `u8` |
| `u8 + 300`| error (300 does not fit in u8) |

**Overflow at run time is ignored**: arithmetic wraps
modulo 2^8 or 2^16. Signed overflow is also wrapping,
not UB.

### Assignment and Conversion

- Assignment converts the value to the target type.
- Widening (`u8`→`u16`, `i8`→`i16`) is performed implicitly.
- Narrowing (`u16`→`u8`) is allowed, but the compiler warns
  (`-Wconversion`); an explicit cast `(u8)x` suppresses the warning.
- Changing signedness at the same width is allowed; the bits are preserved.
- An explicit cast to an integer type truncates/extends modulo 2^N.
- Pointer ↔ `u16` — only via an explicit cast.
- Untyped `0` and `null` convert to any pointer.

## 5. Expressions

### Operators (in Descending Precedence)

| Precedence | Operators |
|------------|-----------|
| 1 | `()` `[]` `.` `->` postfix `++` `--` |
| 2 | prefix `++` `--` `+` `-` `!` `~` `*` `&` `sizeof` |
| 3 | `*` `/` `%` |
| 4 | `+` `-` |
| 5 | `<<` `>>` |
| 6 | `<` `<=` `>` `>=` |
| 7 | `==` `!=` |
| 8 | `&` |
| 9 | `^` |
| 10 | `\|` |
| 11 | `&&` |
| 12 | `\|\|` |
| 13 | `?:` |
| 14 | `=` `+=` `-=` `*=` `/=` `%=` `&=` `\|=` `^=` `<<=` `>>=` |

Assignment is right-associative. Operands of binary operations are evaluated
**left to right**. Function arguments are evaluated **right to left**:
the last argument first, the first argument last. This is fixed by
the specification so that the first parameter is already in `A`/`HL` by the time
of the `call`.

For assignment, the lvalue address is evaluated first, then the value.

### Comparisons

The result of a comparison is `u8` with the value 0 or 1.
Comparisons are unsigned for unsigned types and signed for signed types.
Mixed operands are converted according to the general rules (see above).

### Logical Operations

`&&` and `||` are evaluated with short-circuiting and yield 0/1.
`!` yields 0/1.

### Shifts

- For unsigned types, `>>` is logical.
- For signed types, `>>` is arithmetic.
- If the count is greater than or equal to the width of the type, the result is:
  - `<<` → 0;
  - unsigned `>>` → 0;
  - signed `>>` → 0 or −1 (sign fill).
- The count is treated as an unsigned 8-bit value.

### Division and Remainder

- Signed division rounds **toward zero** (as in C99).
- The sign of the remainder matches the sign of the dividend.
- Division by zero is undefined behavior (the result
  is not checked at run time).
- `-32768 / -1` wraps to `-32768`.

### `sizeof`

`sizeof(T)` and `sizeof expr` yield `u16`. For an array, it is the size of the whole array;
for a pointer, it is 2. `sizeof` does not evaluate the expression.

## 6. Statements

```c8
if (cond) stmt
if (cond) stmt else stmt

while (cond) stmt
do stmt while (cond);
for (init; cond; step) stmt
for (u8 i = 0; i < 10; i = i + 1) { ... }

break;
continue;
return;
return expr;

switch (x) {
    case 0: ...; break;
    case 1: ...; break;
    default: ...
}

goto label;
label: stmt;

asm {
    ld a, 2
    out (254), a
}

asm () {          // hint: clobbers neither registers nor memory
    nop
}
```

Details:

- `for` allows a variable declaration in `init` (C99 style).
- `switch` in v1 is translated into a chain of comparisons; `break` exits
  the `switch`. Fallthrough is preserved as in C.
- `goto` and labels are ordinary C-like ones.
- `asm { ... }` inserts assembly lines verbatim. Substitution
  of `{name}` is supported: an object/constant name is replaced by its
  assembly operand (a label or a number).
- An ordinary `asm { ... }` is considered to **clobber everything**: the compiler saves
  cached variables to memory before it, reloads them afterward, and
  wraps the function containing it in callee-save `BC`/`DE`.
- `asm () { ... }` is a "clobbers nothing" hint: the cache and registers
  remain as they are, and no `push/pop` is needed for this insertion.
- `asm (in expression : REG, inout variable : REG, out variable : REG,
  clobber REG, nomem) { ... }` declares an explicit contract. Allowed
  registers are `A B C D E H L`, `BC DE HL IX`; widths and overlaps are
  checked, `inout`/`out` require an lvalue, and `nomem` forbids memory
  references through `{name}`. Operands and addresses are evaluated
  left-to-right before the block, and stores happen afterward in declaration
  order. Operand and `clobber` registers count as occupied; other live values
  survive without a global spill.
- `u8 twice(u8 x) asm { add a, a; ret }` is a naked asm function: the compiler
  emits only its label and body, with no prologue/epilogue or callee-save
  wrapper. The calling convention is normal (first parameter in `A`/`HL`,
  remaining parameters in `__c8_p_<function>_<name>`, available as `{name}`);
  preserving registers/stack and returning are the author's responsibility.

## 7. Functions and Memory

### Declaration

```c8
u8 add(u8 a, u8 b);          // prototype

u8 add(u8 a, u8 b) {         // definition
    return a + b;
}
```

- Return: `void`, an 8-bit type (result in `A`), or a 16-bit type (in `HL`).
- The first parameter is passed in `A` (8 bits) or `HL` (16 bits); the remaining ones —
  through the function's static slots. The caller evaluates arguments right
  to left, writes the remaining ones to the slots, and the first one last, so by
  the time of `call` it is already in `A`/`HL`.
- `BC`/`DE` are preserved by the callee if it writes to them.
- If the function does not return an 8-bit result in `A`, it preserves
  **`A`** (flags are not guaranteed); if it does not return a 16-bit result
  in `HL`, it preserves `HL`. For `void`, both are preserved. The first parameter,
  which arrived in `A`/`HL`, is also restored on exit.
- Functions can be declared in any order; all top-level names are
  collected before the bodies are analyzed.
- `main` is required.

### `#include`, `#define`, `#undef` Directives and Conditional Compilation

The compiler expands `#include` directly during lexical analysis — there is no
separate preprocessor. The following forms are allowed:

```c8
#include "zxio.inc"
#include <zxio.inc>
#include zxio.inc
```

The file is searched for first in the directory of the including file, then in the current directory,
then in the `..\include` directory relative to the folder containing `c8c.exe`. Nested
inclusions are supported (depth up to 32); cyclic inclusion is an error.

Object-like macros without parameters are defined as `#define NAME replacement`
(the replacement may be empty and consists of tokens). A macro
identifier is expanded when used; nested macros are expanded recursively,
and self-references do not loop. The macro table is shared between the main file and
`#include` files: a macro defined before an inclusion is visible in the included file, and
one defined in the included file is visible in the main file after the inclusion.

Conditional directives: `#ifdef NAME`, `#ifndef NAME`, `#else`, `#endif`.
Only whether a macro is defined is checked (including via `-D`).
In an inactive branch, code is skipped, and `#define` and `#include` are not
executed. Conditional directives must be balanced within each file.
`#undef NAME` removes a macro definition. A directive line can be
continued with a backslash at the end of the line; the backslash and
the newline are removed in that case.
On the command line, macros are specified as `-D NAME[=VALUE]` or
`-DNAME[=VALUE]`; without `=VALUE`, the value is 1.

Parameterized macros (`#define F(x) ...`) are not supported and produce
an error; `#if` and `#elif` are not implemented.

The standard library is `include/zxio.inc`: `clrscr()`, `gotoxy()`,
`ink()`, `paper()`, `print_c()`, `print_s()`, `print_u()`, `print_i()`,
`print_h()`, `is_key_down()`, `first_key_down()`, `wait_frame()`.
Key scan codes are `enum Key` (`KEY_A`…`KEY_B`, values `0..39`);
`first_key_down()` returns `-1` if nothing is pressed. These are ordinary
functions written in C8, not compiler built-ins; see the README for details.

### Compiler intrinsics

The following calls need no declaration and are not functions from
`include/zxio.inc`. If the user defines a function with the same name, that
definition wins.

| Call | Signature | Generated code |
|---|---|---|
| `c8_memcpy(src, dst, size)` | `void (void *src, void *dst, u16 size)` | inline `ldir`: `HL=src`, `DE=dst`, `BC=size` |
| `c8_in8(port)` | `u8 (u16 port)` | `in a, (c)`; full 16-bit port in `BC`, result in `A` |
| `c8_out8(port, value)` | `void (u16 port, u8 value)` | `out (c), a`; port in `BC`, value in `A` |
| `c8_di()` | `void (void)` | `di` |
| `c8_ei()` | `void (void)` | `ei` |
| `c8_halt()` | `void (void)` | `halt` |

- `c8_memcpy` loads the three arguments into `HL`, `DE`, `BC` and executes
  `ldir`. `BC`, `DE`, `HL` and flags are changed; `A` is untouched. Like
  hardware `LDIR`, with `BC == 0` it copies 65536 bytes; overlapping ranges
  follow `LDIR` behavior.
- `c8_in8`/`c8_out8` use the full 16-bit port and are side-effect barriers:
  the compiler does not move memory accesses or other operations across them.
  `in a,(c)` changes `A` and flags but not `BC`; `out (c),a` changes neither
  registers nor flags (temporary register copies used to evaluate arguments
  are covered by the ABI wrapper).
- `c8_di`, `c8_ei`, `c8_halt` take no arguments and return no result, and
  clobber no registers; `c8_halt()` adds no `ret`, and execution continues
  with the following instruction after wake-up.
- All intrinsics work at every optimization level, including `-O0`, and never
  create function calls. Port I/O ordering is preserved: memory-bank writes
  must stay between the surrounding memory accesses, so these operations are
  not reordered.

### Local Variables

```c8
void f() {
    u8 counter = 0;       // automatic: initialized on each call
    static u16 calls = 0; // static: initialized at load time
}
```

Each local variable receives a unique static address, but by
default its lifetime is **automatic**:

- the initializer is an arbitrary expression; it runs every time the
  declaration is passed and may read parameters and other variables. For
  arrays and structs with an initializer, it must be constant: such an
  aggregate is copied into the slot from a constant template in `.data`;
- without an initializer, the initial value is undefined (the slot is physically
  zeroed at program startup, but you must not rely on that);
- the value is not preserved across calls, and the compiler may choose not to preserve
  the last value if it is not used afterward.

A `static` local variable behaves as a static one: its initializer
must be constant, it runs once at load time, and its value
persists across calls.

### Global Variables

```c8
u8 border = 7;
u16 score;
u8 buffer[256];
```

Initialized objects go into `.data`, zero-initialized ones into `.bss`.
BSS is not part of the loadable binary and is cleared by the startup code.

`static` at the top level is accepted but changes nothing in v1: there is
always a single module, and all global names are visible within it.

### Pointers and Hardware

```c8
u8* border = (u8*)0x5C48;   // Spectrum system variable
*border = 7;

u8* screen = (u8*)0x4000;
screen[0] = 0xFF;           // pixel
```

`&x` yields the address of the object. For an array, `&arr` in C8 yields the address of the first
element (type `T*`), not a pointer to the array as in C.

## 8. Complete Example

```c8
// Flashing border on the ZX Spectrum 48K.
u8* const BORDER = (u8*)0x5C48;

u8 frame = 0;

void wait() {
    u16 i = 0;
    while (i < 1000) {
        i = i + 1;
    }
}

void main() {
    while (1) {
        frame = frame + 1;
        *BORDER = frame & 7;
        wait();
    }
}
```

## 9. v1 Limitations

- No structs by value in parameters/returns.
- Function pointers are limited to functions with 0 or one 8/16-bit
  parameter (see the section on pointers).
- No `switch` with a jump table (currently a chain of comparisons).
- No 32-bit integers or floating point.
- No separate interrupt model; for ISRs, use `asm`.
- No separate compilation of multiple files: `#include` is expanded
  by the lexer into one translation unit (see §7).
- No dead-code optimization across functions (interprocedural removal of
  unreachable functions exists only as the separate `-s` option).

## 10. Open Questions

1. Is `typedef` with complex declarators needed in v1?
2. Is overloading by name needed (probably not)?
3. Are `constexpr` functions needed for tables?
4. Is `switch` with a jump table by default for dense values needed?
5. Is a built-in library for output to the Spectrum screen needed?
