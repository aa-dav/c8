# C8

**C8** is a compiled language for 8-bit processors, primarily the Z80
(ZX Spectrum 48K). The goal is predictable, compact code without C's “tax” on
`int promotion`, without reentrant frames, and without expensive abstraction.

The `c8c` compiler is written in C++17 and emits assembler for **sjasmplus**.

## Status

The project is under development. The tree currently contains:

- `docs/LANGUAGE_en.md` — the language specification.
- `docs/CODEGEN_en.md` — the memory model, calling conventions, and code generation.
- `src/` — the compiler.
- `include/` — the `zxio.inc` library for text output and keyboard input.
- `examples/` — examples: `hello.c8`, `snake.c8`, the text editor `mword.c8`,
  and the sprite-game prototype `game.c8`.
- `tests/` — tests.

## Building

A C++17 compiler and `make` are required; on Windows, use `mingw`/MSYS2 or
`w64devkit`. The repository has a `Makefile` that on Windows uses
`g++`/`gcc` from `.tools/w64devkit` if they are there, and otherwise looks for them in
`PATH`:

```sh
make              # build/c8c
make harness      # also build/runz80 (the Z80 test emulator)
make test         # build everything and run the test suite
make examples     # examples in build/: <name>.*, <name>-O.*, <name>-O2.*
make -C examples  # the same via examples/Makefile
make clean        # clean build/
```

On Linux it is enough to install `g++`, `make`, and `sjasmplus`; on Windows,
run `make` from an environment with `sh` (for example, w64devkit or MSYS2).
The path to sjasmplus can be specified explicitly:

```sh
make SJASMPLUS=/path/to/sjasmplus        # file or directory
```

## Usage

```sh
# default: only .asm, load address 0x5E20 (under the BASIC loader)
./build/c8c examples/hello.c8 -o build/hello.asm

# optimization (+ removal of unused functions and global variables)
./build/c8c -O -s examples/hello.c8 -o build/hello.asm

# -O2 additionally allows IX, but only if the ordinary pairs are not enough
./build/c8c -O2 examples/hello.c8 -o build/hello.asm

# define a macro: #define DEBUG 1 (without =VALUE the value is 1)
./build/c8c -D DEBUG=1 -O examples/hello.c8 -o build/hello.asm

# custom load address (hexadecimal)
./build/c8c -R 8000 -O examples/hello.c8 -o build/hello.asm

# generate .asm and immediately assemble it with sjasmplus: you get .bin and .tap
# (SJASMPLUS — path to the sjasmplus directory/file; on Linux it can be omitted
#  if sjasmplus is in PATH)
SJASMPLUS="$PWD/.tools/sjasmplus/sjasmplus-1.24.1.win" \
    ./build/c8c -O -s -C examples/hello.c8 -o build/hello.asm
```

On Windows, executables have the `.exe` suffix; when using `make`, it is
appended automatically.

`-O` controls optimization only: with no argument it enables optimization, `-O0` disables it,
`-O1` is the same as `-O`; `-O2` additionally allows `IX`, but only
when `BC`/`DE`/`HL` are not enough. Without `-O` and with plain `-O`, `IX` is not used. The load
address is specified separately: `-R XXXX` (or `-RXXXX`, `0xXXXX`, `$XXXX`).
By default `org = 5E20`; the minimum allowed address is `5E1B`, otherwise
the BASIC loader will not fit.

`-s` removes unused functions and global data (this option used to be
called `-D`). `-D NAME[=VALUE]` or `-DNAME[=VALUE]` defines an object-like
macro before parsing begins; without `=VALUE` its value is 1.

A ready-made build example is `make hello`: it builds `hello.c8` in three
variants, always with `-s`: `build/hello.*` (without optimization),
`build/hello-O.*` (`-O -s`), and `build/hello-O2.*` (`-O2 -s`). `make snake` and
`make mword` and `make game` work the same way, and `make examples` builds all the examples. A
separate Makefile for the examples is in `examples/Makefile`.

`examples/snake.c8` is a Snake game: a 32×22 field in rows 0…21,
W/A/S/D controls, a score, random food, `halt` in every frame, and a game step once
every 4 frames. It is built like a regular example:

```sh
./build/c8c -O -s -C examples/snake.c8 -o build/snake.asm
```

`examples/game.c8` is a ZX Spectrum 48K game prototype: three rooms of
16×10 metatiles, actor sprites flying diagonally and bouncing off walls, a
pre-shifted sprite cache, and redraw of only the changed character cells.
Its source tables are included from `examples/resources.inc`; Space switches
the room. It is built in the same way:

```sh
./build/c8c -O -s -C examples/game.c8 -o build/game.asm
```

The compiler writes `.asm`; at the end of the file are `savebin` (for
`.bin`) and `EMPTYTAP`/`SAVETAP` (for `.tap`) directives. Therefore, when
assembling, sjasmplus always creates both files. With the `-C` option, that
assembly is performed by the compiler itself. Without `-C`, only `.asm` is created.

## Loading on the Spectrum: `.tap`

The `.tap` is produced by sjasmplus itself from the directives in `.asm`:
`EMPTYTAP` creates the file, `SAVETAP ... ,BASIC, ...` writes the tokenized
loader, and `SAVETAP ... ,CODE, ...` writes the program at address `org`.
With the `-C` option the compiler runs sjasmplus from the `SJASMPLUS`
directory/file (or finds `sjasmplus` in `PATH`); if it cannot be found, an error
is printed and nothing is compiled.

TAP consists of two files:

1. A BASIC loader with autostart:
   ```basic
   10 CLEAR <org-1>: LOAD "" CODE: RANDOMIZE USR <org>
   ```
2. A CODE block with the program at address `<org>`.

The compiler substitutes the specified `org` into the loader. With `org = 5E20` that is
`CLEAR 24095: ... USR 24096`; between the end of the loader and the code there remain
305 bytes (minimum 300) for variables and the BASIC stack during `LOAD`.
Load the `.tap` into an emulator as usual (`File → Open`) — the program
will start by itself.

The C8 startup code saves the system variable `DF_SZ` (`$5C6B`,
23659) and temporarily sets it to 0 so that `RST $10` can print in rows
22–23; before returning to BASIC the original value is restored.

## `#include` and `zxio.inc`

The `#include` directive is handled by the compiler right during lexical
analysis — there is no separate preprocessor. The following forms are allowed:

```c8
#include "zxio.inc"
#include <zxio.inc>
#include zxio.inc
```

The file is searched for first in the directory of the including file, then in the current directory,
then in the `..\include` directory relative to the folder containing `c8c.exe` (that is,
`build\..\include` = `include\`). Nested includes are supported;
the depth is limited to 32, and a cyclic include is an error.

`include/zxio.inc` provides text output through the ZX Spectrum 48K ROM:

| Function | Purpose |
|---------|------------|
| `void clrscr()` | clear the screen, white paper, black ink, cursor at (0,0) |
| `void gotoxy(u8 x, u8 y)` | set the text cursor (x 0..31, y 0..23) |
| `void ink(u8 color)` | ink color (0..7) |
| `void paper(u8 color)` | background color (0..7) |
| `void print_c(char ch)` | print a character |
| `void print_s(const char *str)` | print a string |
| `void print_u(u16 num)` | unsigned decimal |
| `void print_i(i16 num)` | signed decimal |
| `void print_h(u16 num)` | 16-bit hex, 4 digits `A`–`F` |
| `bool is_key_down(i8 scancode)` | whether the key with that scancode is pressed |
| `i8 first_key_down()` | scancode of the first pressed key or `-1` |
| `void wait_frame()` | `halt` until the next frame (50 Hz) |

`print_u` does not use 16-bit division: it successively subtracts powers
of ten `10000, 1000, 100, 10, 1`, and the number of subtractions gives the next
digit. Therefore, decimal output no longer depends on `__c8_divu16`.

Scancodes are 40 values `0..39`, `KEY_*` in `enum Key`. A code is laid out as
`(column << 3) | row`: `row = code & 7`, `column = code >> 3`.
`first_key_down` scans the matrix by columns, then by rows.

```c8
#include "zxio.inc"

void main() {
    clrscr();
    print_s("Hello, world!");
    print_i(-1234);
    print_h(0xBEEF);
}
```

Output goes through `PRINT-A` (`RST $10`). Position and colors are set by standard
control codes that `PRINT-A` understands just as BASIC does: `22`
(`AT row,column`), `16` (`INK n`), `17` (`PAPER n`). They update all of the
ROM's internal print state, so they work on a real Spectrum 48K
and in emulators with ROM (unlike writing directly to `S_POSN`).
The program startup code zeroes `DF_SZ`, so `RST $10` can
use all 24 screen rows, and on return to BASIC the value of
`DF_SZ` is restored.

## `#define`, `#undef`, `#ifdef`, and `-D`

Macros without parameters are defined with the directive `#define NAME replacement`;
`replacement` is a sequence of tokens (it may be empty). When
used, the identifier is expanded; macros inside the replacement
are expanded recursively. The macro table is shared by the main file and
all `#include`s: a macro defined before an include is visible in the included
file, and one defined in the included file is visible afterwards in the main file.

```c8
#define BYTE u8
#define SIZE (4 + 4)
#define TRACE 1
#define MULTI (1 + \
               2 + \
               3)

#ifdef TRACE
#define EXTRA 2
#else
#define EXTRA 0
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE 16
#endif

BYTE buf[ARRAY_SIZE];
```

`#undef NAME` removes the macro definition. A directive can be continued on
the next line with a backslash at the end of the line; the backslash
itself and the newline are removed in the process.

Conditional directives: `#ifdef NAME`, `#ifndef NAME`, `#else`, `#endif`.
The condition checks only whether the macro is defined (including via
`-D`); code in an inactive branch is skipped, and `#define` and `#include` in
it are not executed. Conditional directives must be balanced within
each file.

On the command line, macros are defined as `-D NAME[=VALUE]` or
`-DNAME[=VALUE]`; without `=VALUE` the value is 1:

```sh
./build/c8c -DTRACE=1 -D ARRAY_SIZE=32 test.c8 -o build/test.asm
```

Parameterized macros (`#define F(x) ...`) are not supported and produce an
error; `#if` and `#elif` are not implemented yet. There is no separate preprocessor —
all of this is handled by the lexer, just like `#include`.

## mword

`examples/mword.c8` is a small text editor for the ZX Spectrum 48K.
The top two rows are occupied by a menu: the name, the current line and the number of lines
in the document, the cursor position, and a hotkey hint. Text
is output by the `bool screen_put(char)` procedure, written in C8, using the
standard ROM character generator (`$3D00`) directly into the bitmap and attributes,
without `RST $10` (the previous asm version is left in the source
commented out). This is streaming output “like a typewriter”: two
pointers hold the addresses of the last output character in pixels and in
attributes, and the next call advances them without a full recalculation of the address.
The attribute is taken from the global variable `scr_attr`; when crossing the
bottom edge of row 23, the text area 2–23 scrolls, and the menu
rows 0–1 remain untouched. For an explicit move to another position,
`void cursor(u8 x, u8 y)` is used; the output function returns `1` if
scrolling occurred, and `0` otherwise.

A line contains at most 32 characters. A long paragraph wraps onto the
next line, but the wrap is not a newline character: pressing
Enter records an actual newline and splits the paragraph at the
cursor position. After a deletion/insertion, only the affected paragraph is recalculated.
Only changed screen lines are redrawn, and in the menu
only the line/lines/column counters are updated — the static part of the
menu is not redrawn.

Normal input, the arrow keys, and `DELETE` use the standard ROM keyboard
auto-repeat; for non-modal hotkeys, a custom repeat timer has been added.
The help screen on `CS+SS+0` is shown until the next key is pressed and does not
disappear because of a key combination that has not yet been released.

Hotkeys use the `CAPS SHIFT + SYMBOL SHIFT` pair:

| Combination | Action |
|------------|----------|
| `CS+SS+H` | brief help on all keys |
| `CS+SS+S` | prompt for a name and save the document to tape |
| `CS+SS+L` | load: an empty name means the next file, a name means wait for that file |
| `CS+SS+C` | start a selection; pressing again fixes it |
| `CS+SS+V` | copy the fixed selection to the cursor position |
| `CS+SS+X` | move the fixed selection to the cursor position |
| `CS+SS+D` | delete the fixed selection |
| `CS+SS+B` | go to the beginning of the document |
| `CS+SS+E` | go to the end of the document |
| `CS+SS+G` | go to a line by number |
| `CS+SS+F` | search forward |
| `CS+SS+R` | search backward |
| `CS+SS+N` | new document (clear the current one) |
| `CS+SS+Q` / `CS+SS+SPACE` | exit to BASIC |

`CS+SS+N` clears the current document and resets the cursor, selection, and
view position; the menu and the status line remain in place.

The regular arrow keys are the standard `CS+5/6/7/8`, and `CS+0` deletes the character before
the cursor. Text is entered with the normal keys: `CAPS SHIFT` gives uppercase,
`SYMBOL SHIFT` gives symbols. On startup the editor puts the
ROM keyboard decoder into L/C mode, and on exit it restores
`FLAGS`, `MODE`, `FLAGS2`, and `KSTATE`.

When moving to a shorter line, the cursor is clamped to its end.
The selection is shown in inverse video; after it is fixed, the cursor can be moved
elsewhere and the fragment then copied, moved, or deleted.

Search `F`/`R` prompts for a string (up to 26 characters), compares case-insensitively,
searches forward or backward from the cursor, and selects the found fragment.
A repeated call with the same string searches for the next/previous occurrence;
the search does not wrap around and shows `NOT FOUND` if no match is found.

Saving and loading use the ROM routines `SA-BYTES`/`LD-BYTES`
(`$04C2`/`$0556`), a header with the entered name, and the document data.
The name is up to 10 characters; it is required when saving; when loading,
an empty string means “the next file on tape”.
Build:

```sh
make mword
```

## Structs

After a struct has been defined, its name can be used as an ordinary type name,
without the `struct` keyword:

```c8
struct S {
    u8 x, y;
};

S my;
S *p = &my;
struct S other;   // the form with struct works too
```

The tag name is entered into the type-name scope immediately when `struct S` is parsed, so
inside the struct body you can write `S *next;`. Both `sizeof(S)` and
`sizeof(struct S)` are available.

## Function pointers

Only functions without parameters or with a single 8/16-bit parameter are allowed —
for them it is known in advance that the argument is passed in `A`,
`HL`, or not at all:

```c8
u8 (*fp)(u8) = inc;   // global/local pointer
fp = &inc;            // explicit address
fp = inc;             // implicit function-to-pointer conversion
fp(41);               // indirect call, argument in A

u16 (*q)(u16) = add16;
q(100);               // argument in HL
```

Pointers can be passed as parameters and stored in variables. The compiler
does not allow taking the address of a function with two parameters. An indirect call
uses `__c8_call_hl` or `__c8_call_bc`.

## Local variables and `static`

The first parameter of a function is always passed in `A` (8 bits) or `HL`
(16 bits); the rest are passed through `__c8_p_*` slots. Arguments are evaluated
from right to left, so the first argument ends up in the register last,
immediately before `call`. The function preserves `A` if it does not return
its result in `A`, and `HL` if it does not return its result in `HL`; it is not
required to preserve the flags. For `void`, both `A` and `HL` are preserved.

With optimization enabled, the first 16-bit parameter can stay in `HL` for the whole
body if it is used only in HL-safe forms: a sign/zero test,
self-negation, calls where it is passed as the first argument,
loops with a 16-bit counter in the pair, and so on. In this case no `DE` cache and no slot
for the parameter are created — this is exactly how `print_i` now keeps `num` in `HL`,
and `memcpy` keeps `dst`.

The caller rewrites a function's parameters before every call,
so their values are not preserved between calls. Ordinary local
variables are **automatic**: the initializer is executed every time the
declaration is reached (including on every loop iteration), and the value
between calls is not guaranteed; the compiler may not preserve the last
value if it is not used later.

To make a value persist between calls, the local variable must be declared
`static` — then its initializer must be constant and
is executed once at load time:

```c8
void f() {
    u8 counter = 0;        // auto: initialized on every call
    static u16 calls = 0;  // static: initialized at load time
}
```

## Optimization (`-O`, `-O2`)

Without the option, the compiler uses the IR backend without IR folds and special
counted kernels: the code is larger, but it is the same IR path. `-O` enables
IR optimizations (constant and static-address folding, in-place
increments, special counted kernels). `-O0` disables the optimizer explicitly,
`-O1` is the same as `-O`; `-O2` additionally allows `IX` as a
reserve pair. The allocator always tries to get by with `BC`/`DE`/`HL` first;
`IX` is only used when they are not enough. Without `-O` and with plain `-O`, `IX` is not
used.

`-O` applies to optimization only; the load address is set independently
with the `-R XXXX` option (default `5E20`).

All functions, including `main`, go through IR at all levels, including builds
without `-O`. The direct legacy backend has been removed: if IR cannot lower a function,
the compiler aborts the build with an error. The description of the legacy cache and heuristics below
is left as a historical reference to the previously removed legacy path; the IR path
has its own register-selection and spill rules.

Dead runtime — unused `__c8_*` routines — is removed
**always**, regardless of `-O`: only those that the program
actually calls remain in the image.

## Removing unused code (`-s`)

This option used to be called `-D`; now `-D` defines macros.

`-s` finds everything reachable from `main` and does not emit the rest:

- functions that nobody calls (including via `{name}` in `asm`);
- global variables that nobody reads or writes;
- strings, initializer templates, and static data with no
  remaining references;
- `static` local variables and slots of functions that have been discarded.

Data reachability is computed by references: if a used global
variable contains a pointer to a string, the string is kept even if
its name does not appear in the code. Without `-s`, the compiler emits all declared functions and
global variables.

```sh
./build/c8c -O -s examples/hello.c8 -o build/hello.asm
```

Current stage of migration: all functions in the test suite and examples, including
`main`, go through the IR backend at all optimization levels, including builds
without `-O`. The direct legacy backend has been removed: if IR cannot lower a function,
the compiler aborts the build with an error. `src/ir.*` contains virtual registers,
liveness over the CFG, an interference graph, and a graph-coloring allocator.

The IR backend supports:

- 8- and 16-bit arithmetic/bitwise operations, signed and unsigned
  comparisons, multiplication/division/remainder, shifts, and compound operators;
- control flow: `if`/`while`/`do`/`for`, early `return`, `break`,
  `continue`, `switch`, `goto`/labels, `goto`/`case`/`default` targets inside
  statically unreachable nested code, and infinite loops;
- direct and indirect calls, `void` functions, parameters, local,
  global, and `static` values;
- pointers, arrays, structs, fields, and aggregate indexing, arrays
  of structs, nested structs and multidimensional arrays, copying structs
  by value, pointer difference,
  pointer arithmetic and compound assignments for elements of arbitrary
  size, dynamic addressing `&p[i]`/`&p->field`;
- inline `asm`: a regular `asm { ... }` is a barrier — values live across it
  are saved and restored, `asm ()` is a “touches nothing” hint, and
  `asm (in/inout/out/clobber/nomem)` gives an explicit register/memory
  contract; `u8 f(u8 x) asm { ... }` is a naked asm function without a
  prologue/epilogue;
  `c8_memcpy(src, dst, size)` is a built-in that expands to inline `LDIR`
  (`HL=src`, `DE=dst`, `BC=size`) without a function call;
  `c8_in8(port)`/`c8_out8(port, value)` are inline `in a,(c)`/`out (c),a`
  with a full 16-bit port; `c8_di()`, `c8_ei()`, `c8_halt()` are direct
  interrupt-control/stop instructions;
- `main`, including `asm` blocks and `for (;;)`.

The allocator reuses the registers of dying operands, and under high pressure
spills to BSS slots; for functions with roughly more than 28 vregs it switches
to greedy coloring after limited backtracking. In the general backend only
`H` and `L` are reserved; byte vregs get `A`/`B`/`C`/`D`/`E`, and 16-bit ones get
the pairs `BC`/`DE`/`HL`; `IX` is available only in `-O2`, and only if
those pairs are not enough (an explicit `in/inout/out/clobber` of `IX` in an
`asm` contract enables it at every level). Right operands of all 16-bit `Add16`/`Sub16`/`And16`/
`Or16`/`Xor16`/`Mul16`/`Div*`/`Mod*`/`CmpBranch16`, including constants, are not
assigned to `IX`: otherwise every such use would have to save `DE`, move `IX` to
`DE`, and restore `DE`, whereas loading a constant into an ordinary pair is
cheaper. `IX` remains available for the other values when the ordinary pairs are
not enough. The byte backend
does not reserve `A`/`H`/`L` and can use them as individual bytes.
When choosing, byte vregs prefer `A`, while vregs defined by an input from
`HL`, a direct load from memory, or `Load16Ptr` get `HL`/`DE` hints;
a 16-bit parameter incremented in place prefers `DE`
so as not to occupy `HL`. Return values and values passed as the first
call argument have a priority hint of `HL` (16 bits) or `A` (8 bits).
Therefore an address or pointer that is needed only up to the call
goes straight into `HL`, without a transfer through `DE`.
If a value survives a call, `HL` is forbidden for it by the clobber mask,
and it can still remain in a callee-saved pair.
The left operand and the result of arithmetic/bitwise operations
get `A`/`HL` hints; the right operand gets `B` (for `Mul8`, `E`) for byte
operations, `DE` for `Add16`/`Sub16` in optimized mode (in plain mode they
keep `BC`), and `DE` for `And16`/`Or16`/`Xor16`/`Mul16`.
`A` and `HL` are assigned only where the instruction does not clobber them: for
operations that use them as accumulator/scratch, clobber masks are maintained,
and values live across such instructions are excluded. For right operands of byte
templates (`Add8`/…/`CmpBranch8`, the counter `Shl8`, the right `Mul8` operand) `A` is forbidden;
for right operands of 16-bit templates that first load the left one into `HL`,
`HL` is forbidden. Calls mark `clobbersA`/`clobbersHL` according to the return width,
so `A`/`HL` can survive calls that do not change them per the ABI.
`IY` is deliberately not used. A separate spill pass colors functions
with high pressure (`copy2`, `ixabi.work`, `loopreg.counted_loop`, etc.).

Zero extension of a byte to 16 bits is written directly into the destination pair
(`ld high,0; ld low,src` for `BC`/`DE`/`HL`) and does not use `HL` as
scratch. The result of such an extension is not assigned to `IX` (for `IX` there is
a fallback path via a temporary pair with `push`/`pop`). Sign extension
still uses `A`/`HL`.

If a byte is read through a pointer and immediately extended to a 16-bit pair,
the load goes directly into the low byte of that pair (`ld c,(hl)` etc.) if the byte
itself is not needed anywhere else; for the `HL` pair addressing through `(hl)`, the order changes
to `ld l,(hl); ld h,0`. Zero constants in `A` (including `return 0` and
call arguments) are written as `xor a`; `ld a,0` remains in the generated code in
hand-written fragments where the flags are read before they are overwritten.

With `-O`, before coloring, IR performs simple optimizations:

- byte constants are folded into `*Imm` forms (`add a, N`, `cp N`) with
  dead `Init8Const` instructions removed;
- constant `Move`s/call arguments/`return`s/memory writes get
  immediate forms without an extra register load;
- static addresses of the form `array[const].field`/`struct.field` are folded
  into `label+offset` without an extra `Add16`;
- operations `x + 1`/`x - 1`/`1 + x` (8 and 16 bits) fold into
  `Inc8`/`Dec8`/`Inc16`/`Dec16`, including with a separate result, while
  in-place `x = x + 1`/`x = x - 1` become a single `inc`/`dec` instruction.
  A simple byte variable that is read from direct memory and written back without
  saving its old value is left for the assembler peephole `inc/dec (hl)`. For example,
  `return p - 1` yields `dec hl` instead of `ld bc,1; or a; sbc hl,bc`;
  the constant does not occupy a pair and does not drag a `BC` save
  into the callee-save wrapper;
- for commutative `+`, `&`, `|`, `^`, `*` (8 and 16 bits), the operands are swapped
  if the right operand was defined by the latest preceding operation that
  clobbers the accumulator. The last definition in the block is taken into account, so
  repeatedly assigned variables also commute. Then the left operand
  and the result can stay in `A`/`HL`; chains such as
  `ld de, const; ld (tmp), de; ...; ld hl,(tmp); add hl,de` and transfers of
  the result `HL` → `DE` disappear;
- a local copy `v = s` (`Move8`/`Move16`) replaces uses of `v` with `s`
  until the end of the block, if `v` is not used in other blocks; this works also
  for variables with earlier assignments. The copy is then removed, and
  the allocator sees the true live range of the value;
- single-use loads of parameters from incoming slots are moved
  to the point of use so as not to occupy a register across the call setup;
  the move is allowed across calls too: private parameter slots are not changed by
  callees (recursion/reentrancy is outside the supported
  model); inline asm and indirect writes remain barriers;

Additionally, with `-O`:

- unused `__c8_L_*` labels are removed before the peephole pass, and
  the remaining block-entry labels are removed after all peephole transformations;
  in the end only real branch targets remain;
- the continuations of short-circuit conditions `&&`/`||` are placed immediately after the testing
  block, so that the peephole can invert the branch and remove an extra jump;
- repeated pure computations (including `Inc8`/`Dec8`/`Inc16`/`Dec16` with a separate
  result) and `Load8Ptr`/`Load16Ptr` loads are reused
  if the value is available along the path (CSE); a block with multiple predecessors
  starts with an empty set, so this is safe for both loops and
  merges; a load is not moved across a conditional block that does not
  use it: rereading memory there is better than occupying a register;
- if after a conditional jump the same 16-bit
  sequence `ld rr,const; ld hl,(__c8_t_...); or a; sbc hl,rr` is immediately repeated
  (for example, the comparison `num >= C` and the body `num -= C`), the repetition is removed:
  `HL` holds the result, the constant pair and the flags from the first subtraction are not yet
  clobbered, and the temporary slot has not changed in between;
- if a 16-bit memory write is preceded by a copy of a pair from another pair
  (`ld d,h; ld e,l`), and the destination pair is already dead after the write, the value
  is stored directly from the source pair: `ld d,h; ld e,l; ld (slot),de` →
  `ld (slot),hl`. Liveness is computed over the full CFG, so the copy is removed
  only when the pair is truly no longer used anywhere else;
- the pointer copy for post-increment (`t = p; p++; ... t ...`) is eliminated:
  the access goes through `p`, and `inc`/`dec` is moved after the use.
  Therefore `*dst++ = *src++` and `memcpy` fit into `HL`/`DE`/`BC`/`A`
  without temporary pairs, spills, or `IX`;
- if a temporary slot with no other mentions is used only as
  `ld (slot),rr` + `ld rr2,(slot)`, it is replaced with a direct byte transfer
  (`ld h,d`/`ld l,e`, etc.); `push`/`pop` are used only if one
  of the pairs is `IX`. The slot and its BSS label are removed;
- if a `BC`/`DE`/`HL` pair is saved to another pair and then restored
  from it on a straight-line section, the copies are replaced with `push`/`pop` of the source
  pair. The storage pair must not be used within the section and must be
  dead after the restore; its other uses in the function are allowed.
  For `BC`/`DE`, calls to `__c8_f_*` are considered to preserve and not read the pair;
  `RST` and other calls are a barrier. If the storage pair is no longer used
  anywhere, it is removed from the callee-save wrapper;
- saving a pair to `__c8_t_*` and the subsequent load into the same or another pair,
  when the slot is mentioned in exactly those two instructions and the section between them
  is straight-line, are replaced with a `push` of the source pair and a `pop` of the destination pair;
  the slot becomes unused and is removed during BSS cleanup;
- temporarily saving `A` into `B`/`C`/`D`/`E` (`ld r,a` … `ld a,r`) on
  a straight-line section is replaced with `push af`/`pop af` if the whole pair
  `BC`/`DE` is no longer used anywhere, and the flags after the restore are
  dead. This removes the pair from the callee-save wrapper; calls to `__c8_f_*`
  preserve `BC`/`DE` per the ABI, while `RST` and other calls are considered
  a use of the pair;
- an access through a register pair to a constant address (a global or an offset),
  if that address is used by exactly one `Load8`/`Store8`/`Load8Ptr`/
  `Store8Ptr`/`Load16Ptr`/`Store16Ptr`, is replaced with absolute addressing:
  `ld a, (variable)`, `ld (variable), a`, `ld rr, (variable)`, or
  `ld (variable), rr`. The load of the address into the pair disappears — for example,
  `snake_x[0] = 10` no longer uses `DE`;
- unconditional `push bc`/`push de` around calls to `__c8_mul16`/`__c8_divu16`/
  `__c8_divs16`/`__c8_modu16`/`__c8_mods16` are removed individually if
  the corresponding pair is dead after its `pop`; the function wrapper
  still saves the required pairs for the ABI;
- chains of byte copies are collapsed with liveness in mind: if an intermediate
  register is dead after the read, the source of the copy is replaced with the original register;
  for example, `ld l,h; ld e,l; ld a,e` reduces to `ld a,h`, and the extra `ld`s
  are removed. Before propagating copies, dead writes are removed so that
  a dead `ld h,0` does not get in the way;
- `ld r,imm; ld (hl),r` (and likewise `(ix+d)`/`(iy+d)`) is replaced with
  the direct store `ld (hl),imm` if `r` is dead afterwards;
  `xor a`/`sub a` before `ld (hl),a` becomes `ld (hl),0` if `A` and the flags are dead;
- a repeated load from `__c8_t_*` is removed even when the slot is read
  in other branches as well: if the saved register (or the pair from which it was
  copied before the store) has not changed on the straight-line section, that particular load
  into the register is redundant. Any intermediate instructions are allowed that do not
  clobber the register and are not a call/control transfer/asm;
  if the load was the last one, the store is removed too;
- `ld (slot),r` + inline-asm `ld r,(slot)` for an automatic
  parameter/local is collapsed, and the now-dead store and BSS slot are
  removed: `print_c` in the body reduces to `rst $10` (the ABI wrapper for a regular
  `asm` remains);
- remaining hand-written `ld a,0` instructions are replaced with `xor a` if a later
  instruction completely overwrites the flags before they are first read; IR zeros in `A`
  already arrive as `xor a`; 16-bit pair `inc`/`dec` do not change the flags;
- `ld a,(m); inc/dec a; ld (m),a` turns into `ld hl,m; inc/dec (hl)`;
  if A/HL are dead after the sequence (including after unconditional
  jumps), the A load and the HL save are removed. If the old A
  is copied to another register, the read moves to `(hl)`:
  `ld hl,m; ld r,(hl); inc (hl)` instead of `ld a,(m); ld r,a; ld hl,m; inc (hl)`;
- dead writes to `__c8_t_*` are removed even if the slot has several writes
  without reads; store/reload pairs are collapsed if the value is still in
  the same register or in the source register (pair) from which it was
  copied immediately before the write; dead copies are then removed;
- after the assembler peephole, temporary `__c8_t_*` slots of one function and
  one size are colored by liveness: slots with non-overlapping
  live ranges get one BSS address. Slots of different functions/sizes and
  with non-standard accesses remain separate; the BSS cleanup loop
  gets shorter by the freed bytes;
- `print_s` keeps the pointer in `HL`, reads the character once, and calls
  `print_c` without `ld b,a` or extra `push de`/`push bc`;
- when a pair has already been loaded from a private `__c8_t_*` slot, later
  `ld rr,(slot)` instructions for the same slot are removed while the pair and
  the slot remain unchanged;
- `ld d,h; ld e,l` (and the reverse `ld h,d; ld l,e`) become `ex de,hl` when
  the source pair is dead after the copy; in addition chains this removes a
  two-byte accumulator copy;
- `push rr; ...; pop rr` on a straight-line section is removed when `rr` is
  dead after the `pop`; ABI prologue saves are left intact;
- a run of 4–7 `srl a` instructions becomes `8-n` `rlca` rotations followed by
  the mask `(1 << (8-n)) - 1` when the flags are dead after the shift: for
  example, `b >> 5` uses three `rlca` and `and 7` instead of five `srl a`;
- `(u8)(x >> 8)` with a constant shift count folds to `HighByte16To8`: a
  high-byte read from the pair (`ld a,h`) instead of the full 16-bit shift and
  a chain of byte copies.

Zero tests and 16-bit pairs:

- `x == 0`/`x != 0` for 8- and 16-bit values is lowered to
  `TruthBranch8`/`TruthBranch16`; the 16-bit test uses `ld a,h; or l`
  (or `or h` if `A` already equals the low byte), does not clobber `HL`, and does not
  select `IX`, with no `ld bc,0` or `sbc hl,bc`;
- `CmpBranch8`/`CmpBranch8Imm`/`TruthBranch8` do not clobber `A` if
  the tested/left byte is already in `A`: `cp`, `or a`, and `bit` change only the flags;
  the value can survive the branch in `A` and does not have to be moved to `B`/`C`;
- `Load16Ptr`/`Store16Ptr` read and write bytes directly into/from the destination/source
  pair `BC`/`DE`/`HL`; for an `HL` destination, `A` is used, with no temporary `DE` or
  `push`/`pop`;
- returning a 16-bit value from `DE` uses `ex de,hl`, while a return
  value prefers `HL` by default (8-bit: `A`); therefore `add16`
  no longer copies the result to `DE` and back;
- `ex de,hl` is removed by the peephole if `D == H` and `E == L`, that is, the pairs are already
  equal.

Sign checks and negation:

- `x < 0` and `x >= 0` for a 16-bit value in `BC`/`DE`/`HL` are tested
  via `bit 7` of the high byte, without 16-bit subtraction; `IX` is not
  selected for this;
- `x = -x`, `x = 0 - x`, and unary `-x` for a 16-bit pair are negated in
  place via `cpl`/`inc`; 8-bit signed conditions under `-O` are also
  tested via `bit 7`.

The tests `tests/irmath.c8` (multiplication/division/remainder), `tests/irswitch.c8`
(`switch` and pointer difference), `tests/irptrstruct.c8` (scaling of
pointers to structs and pointer compound), `tests/iraddrof.c8` (dynamic
addressing of elements), `tests/irdeadflow.c8` (jump targets in unreachable
nested code), `tests/irnested.c8` (nested structs and multidimensional
arrays), `tests/irsign16.c8` (sign checks against zero and negation),
`tests/cse.c8` (reuse of a load in a loop),
`tests/macros.c8` (object-like macros, `#ifdef`/`#ifndef`, and `#include`),
`tests/irlocal.c8` (local aggregates), as well as
`asmcache`/`asmclobber`/`asmpure`/`printu` (inline asm) now go through IR.
`tests/video_ops.c8` covers character-cell filling, a shifted sprite blit, and
ZX Spectrum screen address calculation.
`tests/member_array.c8` covers array fields of structs reached through a pointer
and their decay to pointers in different contexts.
`tests/strength_opt.c8` covers multiplication by constants and local fill/copy
loops with a 16-bit counter.
`tests/ptr_postinc.c8` covers fused byte pointer loads/stores with `p++`/`p--`
and 16-bit pointer loads/stores with `p++`.
`tests/countdown.c8` covers constant-count loops: countdown, `DJNZ`, nested
loops, `break`, restoring a counter used after the loop, and 256/512/1024
high-byte additions.

Builds without `-O` now also go through IR, but without the `-O` passes
(CSE, IR folds, and the aggressive peephole) and without `IX`: on the set of 63 tests
it occupies 38489 bytes, with `-O` (without `IX`) 25222 bytes, with `-O2` (`IX` only
when `BC`/`DE`/`HL` are not enough) 25042 bytes. `examples/hello.c8` weighs 1110
bytes without `-O`, 813 with `-O`, 813 with `-O2` (without `-s`), 447/447 bytes with `-O -s`/
`-O2 -s`; the TAP with `-O -s` is 533 bytes, with `-O2 -s` 533 bytes.
The allocator uses `A`, `B`, `C`, `D`, `E` and the pairs `BC`/`DE`/`HL`, taking
clobber constraints into account; `IX` is available only as a reserve pair in `-O2`, while `IY`
is deliberately reserved for the platform and the wrapper. The direct AST emitter has been removed,
code generation goes entirely through IR.

## Tests

Each `tests/*.c8` file is compiled, assembled, and executed under the built-in Z80
emulator. The program copies its result buffer to `$E000` and executes `HALT`;
the first 64 bytes of the window are compared against the reference
`tests/expected/<name>.hex`. The generated test `.asm`/`.bin`/`.tap`
files live in `build/test`, the optimized ones in `build/test/opt` and
`build/test/opt2`; the tests are not mixed with the examples in `examples/`.
There are currently 59 test programs in the suite.

```sh
make test                  # build + tests for code, .tap, -s, IX, CSE, macros, optimization forms, and -O2
sh tests/run_tests.sh      # regular build against the references
sh tests/run_tests.sh -Optimize    # -O against the same references
sh tests/run_tests.sh -Optimize -O2 # -O2 against the same references
sh tests/run_tests.sh -Compare     # both builds, comparison, and code size
sh tests/run_tests.sh -Update      # regenerate references after
                                   # a deliberate semantic change
sh tests/check_tap.sh              # .tap: blocks, checksums,
                                   # BASIC loader, addresses, reserve, and
                                   # compactness of print_*, add16, and memcpy
sh tests/check_drop.sh             # -s: what was dropped, what remained,
                                   # and whether the runtime is always cleaned up
sh tests/check_ix.sh               # IX only in -O2; plain/-O without IX; preserved when used
sh tests/check_cache.sh            # copy_32: parameters straight in HL/DE, B+DJNZ, no junk
sh tests/check_ir.sh               # IR: arithmetic, switch, asm, spills, aggregates, pointers, main, -O and plain
sh tests/check_sign.sh             # signed i16 test: BIT 7,H or S/V in IR
sh tests/check_compare.sh          # comparisons with a constant: C+1, without Z and the impossible po branch
sh tests/check_args.sh             # first 16-bit argument straight in HL, no DE transfer
sh tests/check_opt.sh              # inc/dec in registers and (hl), ±1 -> inc/dec, zero -> xor a, load+zero-extend without A, screen_put/draw_str, put_char on the stack
sh tests/check_cse.sh              # CSE of field loads and zero-test via OR
sh tests/check_macros.sh           # #define/#ifdef/#ifndef, #include, and CLI -D
```

`-Update` captures the reference outputs from the regular build; after that,
`-Optimize` and `-Compare` (including with `-O2`) verify that the optimized code gives
the same result.

You can check the result manually with the emulator:

```sh
./build/runz80 build/test/arith.bin 5000000 0xE000          # dump the window
./build/runz80 build/test/arith.bin 5000000 0xE000 --hex    # 64 bytes hex
```

## License

Not chosen yet.
