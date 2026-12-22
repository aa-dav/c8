#!/bin/sh
# Verify that copy_32 is lowered through the IR allocator, coalesces the
# incoming parameter registers, uses DE/HL pointers with B/DJNZ, and has no
# dead register moves, slot accesses or IX uses.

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

check_opt() {
    opt=$1
    tag=$2
    asm="$TEST_DIR/mword_copy32_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 examples/mword.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt build failed"
        return
    fi

    section=$(awk '
        /^__c8_f_copy_32:/ { f = 1 }
        /^__c8_f_scroll_text_area:/ { f = 0 }
        f
    ' "$asm" 2>/dev/null)

    case "$section" in
        *"ld a, (hl)"*"ld (de), a"*"djnz "*|*"ld a, (de)"*"ld (hl), a"*"djnz "*)
            check 1 "" ;;
        *)
            check 0 "$opt copy_32 does not use the HL/DE/DJNZ copy loop" ;;
    esac

    case "$section" in
        *"ld b, 32"*)
            check 1 "" ;;
        *)
            check 0 "$opt copy_32 does not keep the counter in B" ;;
    esac

    case "$section" in
        *"ld de, (__c8_p_copy_32_src)"*)
            check 1 "" ;;
        *)
            check 0 "$opt copy_32 does not load the second parameter directly into DE" ;;
    esac

    case "$section" in
        *"__c8_f_copy_32:"*)
            check 1 "" ;;
        *)
            check 0 "$opt copy_32 did not go through the IR allocator" ;;
    esac

    case "$section" in
        *"ld (ix+0), a"*)
            check 0 "$opt copy_32 still writes through IX" ;;
        *)
            check 1 "" ;;
    esac

    case "$section" in
        *"ld d, h"*|*"ld e, l"*|*"ld h, b"*|*"ld l, c"*|*"ld a, 32"*)
            check 0 "$opt copy_32 still contains dead register moves" ;;
        *)
            check 1 "" ;;
    esac

    case "$section" in
        *"__c8_l_copy_32_"*)
            check 0 "$opt copy_32 still accesses a local slot" ;;
        *)
            check 1 "" ;;
    esac
}

check_opt -O O
check_opt -O2 O2

echo ""
if [ "$fail" -ne 0 ]; then
    echo "Cache checks failed: $fail"
    exit 1
fi
echo "Cache checks passed"
