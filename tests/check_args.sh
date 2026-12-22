#!/bin/sh
# The first 16-bit argument should stay in HL when it dies at the call:
# an address constant or a returned pointer must not round-trip through DE.

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT" || exit 1

BUILD=${BUILD:-build}
EXE=${EXE:-}
C8C=${C8C:-$BUILD/c8c$EXE}
TEST_DIR="$BUILD/test"
mkdir -p "$TEST_DIR"

[ -x "$C8C" ] || { echo "missing $C8C; run make all first" >&2; exit 1; }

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

section_of() {
    awk -v name="__c8_f_$2:" '$0 == name { f = 1; next } /^__c8_f_/ { f = 0 } f' "$1" 2>/dev/null
}

check_case() {
    tag=$1
    shift
    asm="$TEST_DIR/arg_shape_$tag.asm"
    rm -f "$asm"
    if ! "$C8C" "$@" tests/shapes/arg_shape.c8 -o "$asm" -R 8000 \
        >/dev/null 2>&1; then
        check 0 "argument shape fixture ($tag) failed to compile"
        return
    fi

    addr=$(section_of "$asm" caller_addr)
    ret=$(section_of "$asm" caller_ret)

    check "$([ "$(count_matches "$addr" 'ld hl, __c8_g_buf')" -ge 1 ] &&
             [ "$(count_matches "$addr" 'ld de, __c8_g_buf')" -eq 0 ] &&
             [ "$(count_matches "$addr" 'ld h, d')" -eq 0 ] &&
             [ "$(count_matches "$addr" 'ld l, e')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "caller_addr ($tag) still round-trips the address through DE"

    check "$([ "$(count_matches "$ret" 'call __c8_f_make')" -ge 1 ] &&
             [ "$(count_matches "$ret" 'call __c8_f_sink')" -ge 1 ] &&
             [ "$(count_matches "$ret" 'ld h, d')" -eq 0 ] &&
             [ "$(count_matches "$ret" 'ld l, e')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "caller_ret ($tag) does not pass the returned pointer directly in HL"
}

check_case plain
check_case O -O

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "Argument checks passed"
