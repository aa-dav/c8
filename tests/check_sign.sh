#!/bin/sh
# A signed 16-bit sign test must be sign-aware: either the legacy BIT 7,H
# optimization or the IR signed-compare branch sequence (S/V flags).

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT" || exit 1

BUILD=${BUILD:-build}
EXE=${EXE:-}
C8C=${C8C:-$BUILD/c8c$EXE}
TEST_DIR="$BUILD/test"
mkdir -p "$TEST_DIR"

[ -x "$C8C" ] || { echo "missing $C8C; run make all first" >&2; exit 1; }

asm="$TEST_DIR/printu_sign.asm"
if ! "$C8C" -O -R 8000 tests/printu.c8 -o "$asm" >/dev/null 2>&1; then
    echo "FAIL -O build failed"
    exit 1
fi

section=$(awk '/^__c8_f_print_i:/ { f = 1; next } /^__c8_f_/ { f = 0 } f' "$asm" 2>/dev/null)
fail=0
case "$section" in
    *"bit 7,"*) ;;
    *)
        case "$section" in
            *"jp m, "*)
                case "$section" in
                    *"jp pe, "*|*"jp po, "*) ;;
                    *) echo "FAIL print_i sign test does not use S/V flags"; fail=1 ;;
                esac
                ;;
            *) echo "FAIL print_i sign test is not sign-aware"; fail=1 ;;
        esac
        ;;
esac
if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "Sign checks passed"
