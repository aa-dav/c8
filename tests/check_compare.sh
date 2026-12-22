#!/bin/sh
# Constant comparisons:
#   - run an exhaustive differential test against the generic comparison path;
#   - check that x <= C becomes x < C+1 and does not test Z;
#   - check that a positive signed constant drops the impossible P/V sign branch.

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT" || exit 1

BUILD=${BUILD:-build}
EXE=${EXE:-}
C8C=${C8C:-$BUILD/c8c$EXE}
RUNZ80=${RUNZ80:-$BUILD/runz80$EXE}
TEST_DIR="$BUILD/test"
mkdir -p "$TEST_DIR"

[ -x "$C8C" ] || { echo "missing $C8C; run make all first" >&2; exit 1; }
[ -x "$RUNZ80" ] || { echo "missing $RUNZ80; run make harness first" >&2; exit 1; }

if [ -z "${SJASM:-}" ]; then
    if [ -x ".tools/sjasmplus/sjasmplus-1.24.1.win/sjasmplus$EXE" ]; then
        SJASM=".tools/sjasmplus/sjasmplus-1.24.1.win/sjasmplus$EXE"
    else
        SJASM=$(command -v sjasmplus 2>/dev/null || true)
    fi
fi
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

count_matches() {
    printf '%s\n' "$1" | grep -c -F "$2" 2>/dev/null || true
}

branch_count() {
    printf '%s\n' "$1" | grep -c -E "(jp|jr) $2," 2>/dev/null || true
}

section_of() {
    awk -v name="__c8_f_$2:" '$0 == name { f = 1; next } /^__c8_f_/ { f = 0 } f' "$1" 2>/dev/null
}

expected=""
i=0
while [ "$i" -lt 63 ]; do
    expected="${expected}00"
    i=$((i + 1))
done
expected="${expected}A5"

run_program() {
    tag=$1
    shift
    asm="$TEST_DIR/cmp_const_$tag.asm"
    bin="${asm%.asm}.bin"
    rm -f "$asm" "$bin"
    if ! "$C8C" "$@" tests/compare/const_cmp.c8 -o "$asm" -R 8000 \
        >/dev/null 2>&1; then
        check 0 "constant comparison test ($tag) failed to compile"
        return
    fi
    if ! "$SJASM" "$asm" >/dev/null 2>&1; then
        check 0 "constant comparison test ($tag) failed to assemble"
        return
    fi
    if [ ! -f "$bin" ]; then
        check 0 "constant comparison test ($tag) produced no binary"
        return
    fi
    hex=$("$RUNZ80" "$bin" 5000000 0xE000 --hex 2>/dev/null |
        sed -n '1p' | tr -d '\r\n')
    check "$([ "$hex" = "$expected" ] && echo 1 || echo 0)" \
        "constant comparison test ($tag) output mismatch: $hex"
}

run_program plain
run_program O2 -O2

check_shapes() {
    tag=$1
    shift
    asm="$TEST_DIR/cmp_shape_$tag.asm"
    rm -f "$asm"
    if ! "$C8C" "$@" tests/compare/cmp_shape.c8 -o "$asm" -R 8000 \
        >/dev/null 2>&1; then
        check 0 "comparison shape fixture ($tag) failed to compile"
        return
    fi

    s8le=$(section_of "$asm" s8le)
    u8le=$(section_of "$asm" u8le)
    s8ge=$(section_of "$asm" s8ge)
    s16le=$(section_of "$asm" s16le)
    u16le=$(section_of "$asm" u16le)

    check "$([ "$(count_matches "$s8le" 'cp 11')" -ge 1 ] &&
             [ "$(count_matches "$s8le" 'cp 10')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "s8le ($tag) does not compare with C+1"
    check "$([ "$(branch_count "$s8le" m)" -ge 1 ] &&
             [ "$(branch_count "$s8le" pe)" -ge 1 ] &&
             [ "$(branch_count "$s8le" z)" -eq 0 ] &&
             [ "$(branch_count "$s8le" nz)" -eq 0 ] &&
             [ "$(branch_count "$s8le" po)" -eq 0 ] &&
             [ "$(count_matches "$s8le" 'sgn_')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "s8le ($tag) still tests Z or the impossible sign branch"

    check "$([ "$(count_matches "$u8le" 'cp 11')" -ge 1 ] &&
             [ "$(count_matches "$u8le" 'cp 10')" -eq 0 ] &&
             [ "$(( $(branch_count "$u8le" c) +
                    $(branch_count "$u8le" nc) ))" -ge 1 ] &&
             [ "$(branch_count "$u8le" z)" -eq 0 ] &&
             [ "$(branch_count "$u8le" nz)" -eq 0 ] &&
             echo 1 || echo 0)" \
        "u8le ($tag) does not use C+1 with only the carry test"

    check "$([ "$(count_matches "$s8ge" 'cp 10')" -ge 1 ] &&
             [ "$(branch_count "$s8ge" m)" -ge 1 ] &&
             [ "$(branch_count "$s8ge" pe)" -ge 1 ] &&
             [ "$(branch_count "$s8ge" z)" -eq 0 ] &&
             [ "$(branch_count "$s8ge" nz)" -eq 0 ] &&
             [ "$(branch_count "$s8ge" po)" -eq 0 ] &&
             [ "$(count_matches "$s8ge" 'sgn_')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "constant-left s8ge ($tag) changed shape unexpectedly"

    check "$([ "$(( $(count_matches "$s16le" 'ld bc, 11') +
                    $(count_matches "$s16le" 'ld de, 11') ))" -ge 1 ] &&
             [ "$(( $(count_matches "$s16le" 'ld bc, 10') +
                    $(count_matches "$s16le" 'ld de, 10') ))" -eq 0 ] &&
             [ "$(branch_count "$s16le" m)" -ge 1 ] &&
             [ "$(branch_count "$s16le" pe)" -ge 1 ] &&
             [ "$(branch_count "$s16le" z)" -eq 0 ] &&
             [ "$(branch_count "$s16le" nz)" -eq 0 ] &&
             [ "$(branch_count "$s16le" po)" -eq 0 ] &&
             [ "$(count_matches "$s16le" 'sgn_')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "s16le ($tag) did not use C+1 and the positive-constant flags"

    check "$([ "$(( $(count_matches "$u16le" 'ld bc, 11') +
                    $(count_matches "$u16le" 'ld de, 11') ))" -ge 1 ] &&
             [ "$(( $(count_matches "$u16le" 'ld bc, 10') +
                    $(count_matches "$u16le" 'ld de, 10') ))" -eq 0 ] &&
             [ "$(( $(branch_count "$u16le" c) +
                    $(branch_count "$u16le" nc) ))" -ge 1 ] &&
             [ "$(branch_count "$u16le" z)" -eq 0 ] &&
             [ "$(branch_count "$u16le" nz)" -eq 0 ] &&
             echo 1 || echo 0)" \
        "u16le ($tag) does not use C+1 with only the carry test"
}

check_shapes plain
check_shapes O -O

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "Comparison checks passed"
