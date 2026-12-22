#!/bin/sh
# Check the TAP/BASIC loader produced by -C, the DF_SZ startup save/restore,
# the zxio include, -s dropping, an explicit origin, and the
# missing-SJASMPLUS error path.

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT" || exit 1

BUILD=${BUILD:-build}
EXE=${EXE:-}
C8C=${C8C:-$BUILD/c8c$EXE}
TAPCHECK=${TAPCHECK:-$BUILD/tapcheck$EXE}
TEST_DIR="$BUILD/test"
mkdir -p "$TEST_DIR"

[ -x "$C8C" ] || { echo "missing $C8C; run make all first" >&2; exit 1; }
[ -x "$TAPCHECK" ] || { echo "missing $TAPCHECK; run make harness first" >&2; exit 1; }

if [ -z "${SJASMPLUS:-}" ]; then
    if [ -x ".tools/sjasmplus/sjasmplus-1.24.1.win/sjasmplus$EXE" ]; then
        SJASMPLUS=".tools/sjasmplus/sjasmplus-1.24.1.win"
    else
        SJASMPLUS="sjasmplus"
    fi
fi
export SJASMPLUS

fail=0
check() {
    condition=$1
    message=$2
    if [ "$condition" != 1 ]; then
        echo "FAIL $message"
        fail=$((fail + 1))
    fi
}

label_count() {
    grep -c "^$2:" "$1" 2>/dev/null || true
}

pattern_count() {
    grep -c "$2" "$1" 2>/dev/null || true
}

count_matches() {
    printf '%s\n' "$1" | grep -c -F "$2" 2>/dev/null || true
}

check_functions() {
    asm=$1
    mode=$2
    shift 2
    for fn in "$@"; do
        if [ "$mode" = present ]; then
            check "$([ "$(label_count "$asm" "__c8_f_$fn")" -eq 1 ] && echo 1 || echo 0)" "function $fn missing"
        else
            check "$([ "$(label_count "$asm" "__c8_f_$fn")" -eq 0 ] && echo 1 || echo 0)" "zxio -s kept unused $fn"
        fi
    done
}

# ---------------------------------------------------------------------------
echo "building hello.c8 with -C ..."
asm="$TEST_DIR/tap_hello.asm"
tap="$TEST_DIR/tap_hello.tap"
bin="$TEST_DIR/tap_hello.bin"
rm -f "$asm" "$tap" "$bin"
if "$C8C" -O -C examples/hello.c8 -o "$asm" >/dev/null 2>&1; then
    check 1 ""
else
    check 0 "-C build failed"
fi
check "$([ -f "$tap" ] && echo 1 || echo 0)" "no .tap produced"
check "$([ -f "$bin" ] && echo 1 || echo 0)" "no .bin produced"
if [ -f "$asm" ]; then
    check "$([ "$(pattern_count "$asm" '^[[:space:]]*EMPTYTAP')" -eq 1 ] && echo 1 || echo 0)" "asm has no EMPTYTAP directive"
    check "$([ "$(pattern_count "$asm" '^[[:space:]]*SAVETAP')" -eq 2 ] && echo 1 || echo 0)" "asm does not have two SAVETAP directives"
    check "$([ "$(pattern_count "$asm" 'ld a, (\$5C6B)')" -eq 1 ] && echo 1 || echo 0)" "startup does not save DF_SZ"
    check "$([ "$(pattern_count "$asm" 'ld (\$5C6B), a')" -eq 2 ] && echo 1 || echo 0)" "startup does not restore DF_SZ"
fi

plain_asm="$TEST_DIR/tap_plain.asm"
plain_tap="$TEST_DIR/tap_plain.tap"
plain_bin="$TEST_DIR/tap_plain.bin"
rm -f "$plain_asm" "$plain_tap" "$plain_bin"
if "$C8C" -O examples/hello.c8 -o "$plain_asm" >/dev/null 2>&1; then
    check 1 ""
else
    check 0 "plain build failed"
fi
check "$([ -f "$plain_asm" ] && echo 1 || echo 0)" "plain build produced no .asm"
check "$([ ! -f "$plain_tap" ] && echo 1 || echo 0)" "plain build produced a .tap without -C"
check "$([ ! -f "$plain_bin" ] && echo 1 || echo 0)" "plain build produced a .bin without -C"

if [ -f "$tap" ] && [ -f "$bin" ]; then
    if ! "$TAPCHECK" hello "$tap" "$bin" "$asm"; then
        fail=$((fail + 1))
    fi

    org=$(sed -n 's/^[[:space:]]*org[[:space:]]*\([0-9][0-9]*\)[[:space:]]*$/\1/p' "$asm" | sed -n '1p')
    if [ -z "$org" ]; then
        check 0 "org in .asm not found"
    else
        "$TAPCHECK" origin "$tap" "$org" || fail=$((fail + 1))
    fi

    check_functions "$asm" present print_c clrscr gotoxy ink paper print_s print_u print_i print_h
    check "$([ "$(label_count "$asm" __c8_f_strcpy)" -eq 1 ] && echo 1 || echo 0)" "hello strcpy missing"
    check "$([ "$(pattern_count "$asm" 'ld (__c8_t_print_c')" -eq 0 ] && echo 1 || echo 0)" "print_c still spills its parameter"
    check "$([ "$(pattern_count "$asm" 'ld hl, (__c8_t_print_s')" -eq 0 ] && echo 1 || echo 0)" "print_s still reloads its pointer"
    check "$([ "$(pattern_count "$asm" 'ld (__c8_t_print_s')" -eq 0 ] && echo 1 || echo 0)" "print_s still materializes its pointer"
    check "$([ "$(pattern_count "$asm" '__c8_t_print_c_0')" -eq 0 ] && echo 1 || echo 0)" "stale print_c BSS slot"
    check "$([ "$(pattern_count "$asm" '__c8_l_print_s_count_0')" -eq 0 ] && echo 1 || echo 0)" "stale print_s counter BSS slot"
    check "$([ "$(pattern_count "$asm" '^__c8_writestr:')" -eq 0 ] && echo 1 || echo 0)" "removed writeStr runtime is still emitted"
    check "$([ "$(pattern_count "$asm" '^__c8_divu16:')" -eq 0 ] && echo 1 || echo 0)" "print_u still pulls in divu16"

    print_c_section=$(awk '/^__c8_f_print_c:/ { f = 1; next } f && /^__c8_f_/ { exit } f' "$asm" 2>/dev/null)
    print_s_section=$(awk '/^__c8_f_print_s:/ { f = 1; next } f && /^__c8_f_/ { exit } f' "$asm" 2>/dev/null)
    print_i_section=$(awk '/^__c8_f_print_i:/ { f = 1; next } f && /^__c8_f_/ { exit } f' "$asm" 2>/dev/null)
    add16_section=$(awk '/^__c8_f_add16:/ { f = 1; next } f && /^__c8_f_/ { exit } f' "$asm" 2>/dev/null)
    memcpy_section=$(awk '/^__c8_f_memcpy:/ { f = 1; next } f && /^__c8_f_/ { exit } f' "$asm" 2>/dev/null)
    check "$([ "$(count_matches "$print_c_section" 'rst $10')" -eq 1 ] && echo 1 || echo 0)" "print_c does not print through RST 10"
    check "$([ "$(count_matches "$print_c_section" 'ld (__c8_p_print_c_ch)')" -eq 0 ] && echo 1 || echo 0)" "print_c still stores its parameter slot"
    check "$([ "$(count_matches "$print_c_section" 'ld a, (__c8_p_print_c_ch)')" -eq 0 ] && echo 1 || echo 0)" "print_c still reloads its parameter slot"
    check "$([ "$(pattern_count "$asm" '__c8_p_print_c_ch')" -eq 0 ] && echo 1 || echo 0)" "stale print_c parameter BSS slot"
    check "$([ "$(count_matches "$print_s_section" 'ld a, (hl)')" -eq 1 ] && echo 1 || echo 0)" "print_s does not load its character exactly once"
    check "$([ "$(count_matches "$print_s_section" 'or a')" -eq 1 ] && echo 1 || echo 0)" "print_s does not test the character with OR A"
    check "$([ "$(count_matches "$print_s_section" 'call __c8_f_print_c')" -eq 1 ] && echo 1 || echo 0)" "print_s did not keep its print_c call"
    case "$print_s_section" in
        *"ld b, a"*|*"ld a, (de)"*|*"ld d, h"*|*"ld e, l"*|*"push de"*|*"push bc"*)
            check 0 "print_s still contains redundant moves or DE/BC saves" ;;
        *)
            check 1 "" ;;
    esac
    check "$([ "$(count_matches "$print_i_section" 'bit 7,')" -eq 1 ] && echo 1 || echo 0)" "print_i does not test the sign with BIT 7"
    check "$([ "$(count_matches "$print_i_section" 'cpl')" -ge 1 ] && echo 1 || echo 0)" "print_i does not negate with CPL"
    check "$([ "$(count_matches "$print_i_section" 'inc hl')" -eq 1 ] && echo 1 || echo 0)" "print_i does not finish negation with INC HL"
    check "$([ "$(count_matches "$print_i_section" 'sbc hl')" -eq 0 ] && echo 1 || echo 0)" "print_i still subtracts from zero"
    case "$print_i_section" in
        *"push de"*|*"push bc"*|*"ld d, h"*|*"ld e, l"*)
            check 0 "print_i still contains redundant register saves or moves" ;;
        *)
            check 1 "" ;;
    esac
    check "$([ "$(count_matches "$add16_section" 'ld d, h')" -eq 0 ] && echo 1 || echo 0)" "add16 still copies HL to DE"
    check "$([ "$(count_matches "$add16_section" 'ld e, l')" -eq 0 ] && echo 1 || echo 0)" "add16 still copies HL to DE"
    check "$([ "$(count_matches "$add16_section" 'ex de, hl')" -eq 0 ] && echo 1 || echo 0)" "add16 still swaps DE and HL"
    add16_adds=$(($(count_matches "$add16_section" 'add hl, bc') + $(count_matches "$add16_section" 'add hl, de')))
    check "$([ "$add16_adds" -eq 1 ] && echo 1 || echo 0)" "add16 no longer adds in HL"
    check "$([ "$(count_matches "$memcpy_section" '__c8_t_memcpy')" -eq 0 ] && echo 1 || echo 0)" "memcpy still spills to a temp slot"
    check "$([ "$(count_matches "$memcpy_section" 'ix')" -eq 0 ] && echo 1 || echo 0)" "memcpy still uses IX at -O"
    check "$([ "$(count_matches "$memcpy_section" 'ld a, (de)')" -eq 1 ] && echo 1 || echo 0)" "memcpy source load changed"
    check "$([ "$(count_matches "$memcpy_section" 'ld (hl), a')" -eq 1 ] && echo 1 || echo 0)" "memcpy destination store changed"
    check "$([ "$(count_matches "$memcpy_section" 'inc de')" -eq 1 ] && echo 1 || echo 0)" "memcpy source increment changed"
    check "$([ "$(count_matches "$memcpy_section" 'inc hl')" -eq 1 ] && echo 1 || echo 0)" "memcpy destination increment changed"
    check "$([ "$(count_matches "$memcpy_section" 'dec bc')" -eq 1 ] && echo 1 || echo 0)" "memcpy count decrement changed"
fi

# ---------------------------------------------------------------------------
echo "checking zxio.inc ..."
src="$TEST_DIR/tap_zxio.c8"
cat > "$src" <<'EOF'
#include "zxio.inc"
void main() {
    clrscr();
    print_s("abc");
    print_u(123);
    print_i(-5);
    print_h(0xBEEF);
    asm { halt }
    for (;;) {
    }
}
EOF
rasm="$TEST_DIR/tap_zxio.asm"
rtap="$TEST_DIR/tap_zxio.tap"
rbin="$TEST_DIR/tap_zxio.bin"
rm -f "$rasm" "$rtap" "$rbin"
if "$C8C" -O -C "$src" -o "$rasm" >/dev/null 2>&1; then
    check 1 ""
else
    check 0 "zxio test failed to build"
fi
check "$([ -f "$rtap" ] && echo 1 || echo 0)" "zxio test produced no .tap"
if [ -f "$rasm" ]; then
    check_functions "$rasm" present print_c clrscr gotoxy ink paper print_s print_u print_i print_h
    check "$([ "$(pattern_count "$rasm" '^__c8_divu16:')" -eq 0 ] && echo 1 || echo 0)" "zxio print_u still pulls in divu16"
    check "$([ "$(pattern_count "$rasm" '^__c8_writestr:')" -eq 0 ] && echo 1 || echo 0)" "removed writeStr runtime is still emitted"
fi
if [ -f "$rtap" ]; then
    "$TAPCHECK" blocks "$rtap" 4 || fail=$((fail + 1))
fi

src_drop="$TEST_DIR/tap_zxio_drop.c8"
cat > "$src_drop" <<'EOF'
#include "zxio.inc"
void main() {
    print_s("x");
    asm { halt }
    for (;;) {
    }
}
EOF
dasm="$TEST_DIR/tap_zxio_drop.asm"
dtap="$TEST_DIR/tap_zxio_drop.tap"
rm -f "$dasm" "$dtap" "$TEST_DIR/tap_zxio_drop.bin"
if "$C8C" -O -s -C "$src_drop" -o "$dasm" >/dev/null 2>&1; then
    check 1 ""
else
    check 0 "zxio -s test failed to build"
fi
if [ -f "$dasm" ]; then
    check_functions "$dasm" present print_s print_c
    check_functions "$dasm" unused clrscr gotoxy ink paper print_u print_i print_h
    check "$([ "$(pattern_count "$dasm" '^__c8_divu16:')" -eq 0 ] && echo 1 || echo 0)" "zxio -s kept unused divu16"
fi

# ---------------------------------------------------------------------------
echo "checking an explicit origin (-R 8000) ..."
easm="$TEST_DIR/tap_org.asm"
etap="$TEST_DIR/tap_org.tap"
ebin="$TEST_DIR/tap_org.bin"
rm -f "$easm" "$etap" "$ebin"
if "$C8C" -R 8000 -C examples/hello.c8 -o "$easm" >/dev/null 2>&1; then
    check 1 ""
else
    check 0 "explicit-org build failed"
fi
check "$([ -f "$etap" ] && echo 1 || echo 0)" "explicit-org build produced no .tap"
if [ -f "$etap" ]; then
    "$TAPCHECK" origin "$etap" 32768 || fail=$((fail + 1))
fi

# ---------------------------------------------------------------------------
echo "checking the missing-SJASMPLUS error ..."
bad_asm="$TEST_DIR/tap_bad.asm"
bad_tap="$TEST_DIR/tap_bad.tap"
rm -f "$bad_asm" "$bad_tap"
bad_out=$(SJASMPLUS="S:/does-not-exist" "$C8C" -C examples/hello.c8 -o "$bad_asm" 2>&1)
bad_code=$?
check "$([ "$bad_code" -ne 0 ] && echo 1 || echo 0)" "-C with a missing SJASMPLUS returned success"
check "$([ ! -f "$bad_asm" ] && echo 1 || echo 0)" "-C with a missing SJASMPLUS still produced .asm"
check "$([ ! -f "$bad_tap" ] && echo 1 || echo 0)" "-C with a missing SJASMPLUS still produced .tap"
case "$bad_out" in
    *SJASMPLUS*) check 1 "" ;;
    *) check 0 "error message does not mention SJASMPLUS" ;;
esac

rm -f "$asm" "$tap" "$bin" "$plain_asm" "$plain_tap" "$plain_bin" \
    "$easm" "$etap" "$ebin" "$src" "$rasm" "$rtap" "$rbin" \
    "$src_drop" "$dasm" "$dtap" "$TEST_DIR/tap_zxio_drop.bin" \
    "$bad_asm" "$bad_tap"

echo ""
if [ "$fail" -ne 0 ]; then
    echo "TAP checks failed: $fail"
    exit 1
fi
echo "TAP checks passed"
