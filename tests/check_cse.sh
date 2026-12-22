#!/bin/sh
# The condition and the following assignment in a pointer-walk loop must
# share the field load, and a 16-bit zero test must use OR rather than
# subtracting a zero pair.

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT" || exit 1

BUILD=${BUILD:-build}
EXE=${EXE:-}
C8C=${C8C:-$BUILD/c8c$EXE}
TEST_DIR="$BUILD/test"
mkdir -p "$TEST_DIR"

[ -x "$C8C" ] || { echo "missing $C8C; run make all first" >&2; exit 1; }

asm="$TEST_DIR/cse_shape.asm"
if ! "$C8C" -O -R 8000 tests/cse.c8 -o "$asm" >/dev/null 2>&1; then
    echo "FAIL -O build failed"
    exit 1
fi

section=$(awk '/^__c8_f_last:/ { f = 1; next } /^__c8_f_/ { f = 0 } f' "$asm" 2>/dev/null)
count() { printf '%s\n' "$section" | grep -c -F "$1"; }
fail=0

[ "$(count 'ld a, (hl)')" -eq 1 ] || {
    echo "FAIL last reads the field more than once"
    fail=1
}
address_ops=$(($(count 'add hl, bc') + $(count 'inc hl')))
[ "$address_ops" -eq 2 ] || {
    echo "FAIL last recomputes the field address"
    fail=1
}
[ "$(count 'sbc hl')" -eq 0 ] || {
    echo "FAIL 16-bit zero test still subtracts"
    fail=1
}
[ "$(count 'ld bc, 0')" -eq 0 ] || {
    echo "FAIL 16-bit zero test still materializes zero"
    fail=1
}
if [ "$(count 'or h')" -eq 0 ] && [ "$(count 'or l')" -eq 0 ]; then
    echo "FAIL 16-bit zero test does not use OR"
    fail=1
fi

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "CSE checks passed"
