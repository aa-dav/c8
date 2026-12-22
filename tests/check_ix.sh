#!/bin/sh
# Verify that IX is only offered at -O2, and that the ABI-sensitive work()
# function saves/restores it when -O2 actually uses it.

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

for opt in -O1 -O2; do
    asm="$TEST_DIR/ixabi_ir.asm"
    if "$C8C" "$opt" -R 8000 tests/ixabi.c8 -o "$asm" >/dev/null 2>&1; then
        check 1 ""
    else
        check 0 "$opt build failed"
        continue
    fi
    work=$(awk '/^__c8_f_work:/ { f = 1 } /^__c8_f_main:/ { f = 0 } f' "$asm" 2>/dev/null)
    case "$work" in
        *"__c8_f_work:"*) check 1 "" ;;
        *) check 0 "$opt work() did not go through IR" ;;
    esac
    case "$work" in
        *"ix"*)
            case "$work" in
                *"push ix"*) check 1 "" ;;
                *) check 0 "$opt work() uses IX without saving it" ;;
            esac
            case "$work" in
                *"pop ix"*) check 1 "" ;;
                *) check 0 "$opt work() uses IX without restoring it" ;;
            esac
            ;;
    esac
    if [ "$opt" = "-O1" ]; then
        case "$work" in
            *"ix"*) check 0 "-O1 work() uses IX; IX is reserved for -O2" ;;
            *) check 1 "" ;;
        esac
    fi
done

for mode in plain O; do
    asm="$TEST_DIR/ix_hello_$mode.asm"
    opt=""
    if [ "$mode" = "O" ]; then
        opt="-O"
    fi
    if "$C8C" $opt -s -R 8000 examples/hello.c8 -o "$asm" >/dev/null 2>&1; then
        count=$(grep -E -c '(^|[^A-Za-z0-9_])ix([^A-Za-z0-9_]|$)' "$asm" 2>/dev/null || true)
        check "$([ "$count" -eq 0 ] && echo 1 || echo 0)" \
            "$mode hello uses IX; IX is reserved for -O2"
    else
        check 0 "$mode hello build failed"
    fi
done

# -O2 may use IX for high-pressure functions, but it must not fall back to IX
# when a normal allocation (memcpy) already works.
asm="$TEST_DIR/ix_hello_O2.asm"
if "$C8C" -O2 -s -R 8000 examples/hello.c8 -o "$asm" >/dev/null 2>&1; then
    memcpy=$(awk '/^__c8_f_memcpy:/ { f = 1; next } f && /^__c8_f_/ { exit } f' "$asm" 2>/dev/null)
    case "$memcpy" in
        *"ix"*) check 0 "-O2 memcpy uses IX although ordinary pairs suffice" ;;
        *) check 1 "" ;;
    esac
else
    check 0 "-O2 hello build failed"
fi

echo ""
if [ "$fail" -ne 0 ]; then
    echo "IX checks failed: $fail"
    exit 1
fi
echo "IX checks passed"
