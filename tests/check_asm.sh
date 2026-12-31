#!/bin/sh
# Explicit asm operand contracts must reject invalid specifications with a
# diagnostic, and a naked asm function must contain only its label and body.

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT" || exit 1

BUILD=${BUILD:-build}
EXE=${EXE:-}
C8C=${C8C:-$BUILD/c8c$EXE}
RUNZ80=${RUNZ80:-$BUILD/runz80$EXE}
SJASM=${SJASM:-}
if [ -z "$SJASM" ]; then
    if [ -x ".tools/sjasmplus/sjasmplus-1.24.1.win/sjasmplus$EXE" ]; then
        SJASM=".tools/sjasmplus/sjasmplus-1.24.1.win/sjasmplus$EXE"
    else
        SJASM=$(command -v sjasmplus 2>/dev/null || true)
    fi
fi
TEST_DIR="$BUILD/test"
mkdir -p "$TEST_DIR"

[ -x "$C8C" ] || { echo "missing $C8C; run make all first" >&2; exit 1; }
[ -x "$RUNZ80" ] || { echo "missing $RUNZ80; run make harness first" >&2; exit 1; }
[ -n "$SJASM" ] || { echo "cannot find sjasmplus" >&2; exit 1; }

fail=0
check() {
    condition=$1
    message=$2
    if [ "$condition" != 1 ]; then
        echo "FAIL $message"
        fail=$((fail + 1))
    fi
}

run_bad() {
    tag=$1
    needle=$2
    source_text=$3
    src="$TEST_DIR/asm_bad_$tag.c8"
    out="$TEST_DIR/asm_bad_$tag.asm"
    err="$TEST_DIR/asm_bad_$tag.err"
    printf '%s\n' "$source_text" > "$src"
    rm -f "$out" "$err"
    if "$C8C" "$src" -o "$out" >"$err" 2>&1; then
        check 0 "invalid asm contract '$tag' was accepted"
        return
    fi
    if grep -qF "$needle" "$err"; then
        check 1 ""
    else
        check 0 "invalid asm contract '$tag' did not report '$needle'"
    fi
}

run_bad overlap \
    "overlaps a register already listed" \
    'u8 f(u16 x){ asm(in x:BC, clobber B){} } void main(){ f(1); for(;;){} }'
run_bad badreg \
    "invalid asm register 'IY'" \
    'void f(){ asm(clobber IY){} } void main(){ f(); for(;;){} }'
run_bad width \
    "does not match register 'HL'" \
    'void f(u8 x){ asm(in x:HL){} } void main(){ f(1); for(;;){} }'
run_bad nonlv \
    "requires an lvalue" \
    'void f(){ asm(out 1:A){} } void main(){ f(); for(;;){} }'
run_bad duplicate \
    "same variable cannot appear in two asm operands" \
    'u8 x; void f(){ asm(inout x:A, out x:B){} } void main(){ f(); for(;;){} }'
run_bad nomem \
    "nomem asm block cannot reference memory object 'x'" \
    'u8 x; void f(){ asm(nomem){ ld a, {x} } } void main(){ f(); for(;;){} }'
run_bad naked_paren \
    "asm function body must be asm { ... } without operands" \
    'u8 f(u8 x) asm () { ret } void main(){ return; }'

src="$TEST_DIR/asm_naked_shape.c8"
out="$TEST_DIR/asm_naked_shape.asm"
printf '%s\n' \
    'u8 out[4];' \
    'u8 twice(u8 x) asm {' \
    '     add a, a' \
    '     ret' \
    '}' \
    'void main(){ out[0] = twice(2); for(;;){} }' > "$src"
if ! "$C8C" "$src" -o "$out" >/dev/null 2>&1; then
    check 0 "naked shape fixture did not compile"
else
    section=$(awk '$0 == "__c8_f_twice:" { f = 1; next } /^__c8_f_/ { f = 0 } f' "$out")
    check "$([ "$(printf '%s\n' "$section" | grep -c 'add a, a' )" -eq 1 ] &&
             [ "$(printf '%s\n' "$section" | grep -c '^ *push ')" -eq 0 ] &&
             [ "$(printf '%s\n' "$section" | grep -c '^ *pop ')" -eq 0 ] &&
             [ "$(printf '%s\n' "$section" | grep -c '^ *ret$')" -eq 1 ] &&
             echo 1 || echo 0)" \
        "naked function has unexpected prologue/epilogue lines"
fi

io_asm="$TEST_DIR/asm_io_shape.asm"
if ! "$C8C" -O -s -R 8000 tests/io.c8 -o "$io_asm" >/dev/null 2>&1; then
    check 0 "I/O intrinsic fixture did not compile"
else
    check "$([ "$(grep -c 'in a, (c)' "$io_asm")" -ge 2 ] &&
             [ "$(grep -c 'out (c), a' "$io_asm")" -ge 3 ] &&
             [ "$(grep -c '^ *di$' "$io_asm")" -ge 1 ] &&
             [ "$(grep -c '^ *ei$' "$io_asm")" -ge 1 ] &&
             [ "$(grep -c '^ *halt$' "$io_asm")" -ge 1 ] &&
             [ "$(grep -c 'c8_in8\|c8_out8\|c8_di\|c8_ei\|c8_halt' "$io_asm")" -eq 0 ] &&
             echo 1 || echo 0)" \
        "I/O intrinsics did not expand to their direct Z80 instructions"
    if "$SJASM" "$io_asm" >/dev/null 2>&1; then
        io_border=$("$RUNZ80" "${io_asm%.asm}.bin" 5000000 0xE000 2>/dev/null |
                    grep '^border:' | tr -d '\r')
        check "$([ "$io_border" = "border: 05 03 07" ] && echo 1 || echo 0)" \
            "c8_out8 did not write the expected border port values"
    else
        check 0 "I/O intrinsic fixture did not assemble"
    fi
fi

ovl_asm="$TEST_DIR/asm_overlay_shape.asm"
if ! "$C8C" -O -s -R 8000 tests/overlay.c8 -o "$ovl_asm" >/dev/null 2>&1; then
    check 0 "overlay-loop fixture did not compile"
else
    check "$([ "$(grep -c 'or (hl)' "$ovl_asm")" -ge 1 ] &&
             [ "$(grep -c 'xor (hl)' "$ovl_asm")" -ge 1 ] &&
             [ "$(grep -c 'djnz __c8_L_overlay_ir_' "$ovl_asm")" -ge 1 ] &&
             echo 1 || echo 0)" \
        "overlay loop was not specialized to memory ALU ops + DJNZ"
fi

field_asm="$TEST_DIR/asm_fieldcursor_shape.asm"
if ! "$C8C" -O -s -R 8000 tests/fieldcursor.c8 -o "$field_asm" >/dev/null 2>&1; then
    check 0 "sequential-field fixture did not compile"
else
    check "$( { [ "$(grep -c 'inc de' "$field_asm")" -ge 4 ] ||
                [ "$(grep -c 'inc hl' "$field_asm")" -ge 4 ]; } &&
              echo 1 || echo 0)" \
        "sequential struct fields did not use a walking pointer"
fi

mem_asm="$TEST_DIR/asm_memcpy_shape.asm"
if ! "$C8C" -O -R 8000 tests/memcpy.c8 -o "$mem_asm" >/dev/null 2>&1; then
    check 0 "c8_memcpy shape fixture did not compile"
else
    check "$([ "$(grep -c '^ *ldir$' "$mem_asm")" -ge 6 ] &&
             [ "$(grep -c 'c8_memcpy' "$mem_asm")" -eq 0 ] &&
             echo 1 || echo 0)" \
        "c8_memcpy did not expand to the expected inline LDIR instructions"
fi

rm -f "$TEST_DIR"/asm_bad_* "$TEST_DIR/asm_naked_shape."*
rm -f "$mem_asm"
rm -f "$io_asm" "${io_asm%.asm}.bin" "${io_asm%.asm}.tap"
rm -f "$ovl_asm"
rm -f "$field_asm" "${field_asm%.asm}.bin" "${field_asm%.asm}.tap"

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "ASM checks passed"
