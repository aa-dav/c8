#!/bin/sh
# Verify -s: unused functions/globals are dropped, reachable data stays,
# and runtime routines are stripped even without -O.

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

src="$TEST_DIR/drop_test.c8"
cat > "$src" <<'EOF'
u8 out[4];
u8 unused_global;
u16 unused_global2 = 0x1234;
u8 used_global;
u8 unused_array[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
char *kept_msg = "kept";
char *unused_msg = "dropped";

void unused_fn() {
    unused_global = 1;
    out[1] = unused_array[0];
}

void used_fn() {
    used_global = 7;
}

void main() {
    used_fn();
    out[0] = kept_msg[0];
    out[2] = 9;
    asm {
        ld hl, {out}
        ld de, $E000
        ld bc, 4
        ldir
        halt
    }
    for (;;) {
    }
}
EOF

build_and_run() {
    asm=$1
    shift
    bin="${asm%.asm}.bin"
    rm -f "$asm" "$bin"
    if ! "$C8C" "$src" -o "$asm" -R 8000 "$@" >/dev/null 2>&1; then
        RES_HEX=""
        return 1
    fi
    if ! "$SJASM" "$asm" >/dev/null 2>&1; then
        RES_HEX=""
        return 1
    fi
    if [ ! -f "$bin" ]; then
        RES_HEX=""
        return 1
    fi
    RES_HEX=$("$RUNZ80" "$bin" 5000000 0xE000 --hex 2>/dev/null | sed -n '1p' | tr -d '\r\n')
    [ -n "$RES_HEX" ]
}

label_count() {
    grep -c "^$2:" "$1" 2>/dev/null || true
}

echo "building without -s ..."
plain_asm="$TEST_DIR/drop_plain.asm"
if build_and_run "$plain_asm"; then
    plain_hex=$RES_HEX
    plain_prefix=$(printf '%s' "$plain_hex" | cut -c1-8)
    if [ "$plain_prefix" = 6B000900 ]; then
        check 1 ""
    else
        check 0 "plain result is $plain_prefix"
    fi
else
    plain_hex=""
    check 0 "plain build failed"
fi
for label in __c8_f_unused_fn __c8_g_unused_global __c8_g_unused_global2 __c8_g_unused_array; do
    check "$(label_count "$plain_asm" "$label")" "plain build lost $label"
done
strings=$(label_count "$plain_asm" '__c8_s_0')
strings2=$(label_count "$plain_asm" '__c8_s_1')
if [ "$strings" -eq 1 ] && [ "$strings2" -eq 1 ]; then
    check 1 ""
else
    check 0 "plain build should keep both strings"
fi
check "$([ "$(label_count "$plain_asm" '__c8_mul8')" -eq 0 ] && echo 1 || echo 0)" "plain build kept unused mul8"
check "$([ "$(label_count "$plain_asm" '__c8_divu16')" -eq 0 ] && echo 1 || echo 0)" "plain build kept unused divu16"

echo "building with -s ..."
drop_asm="$TEST_DIR/drop_d.asm"
if build_and_run "$drop_asm" -s; then
    drop_hex=$RES_HEX
    drop_prefix=$(printf '%s' "$drop_hex" | cut -c1-8)
    if [ "$drop_prefix" = 6B000900 ]; then
        check 1 ""
    else
        check 0 "-s result is $drop_prefix"
    fi
else
    drop_hex=""
    check 0 "-s build failed"
fi
for label in __c8_f_main __c8_f_used_fn __c8_g_out __c8_g_used_global; do
    check "$(label_count "$drop_asm" "$label")" "-s lost used $label"
done
for label in __c8_f_unused_fn __c8_g_unused_global __c8_g_unused_global2 __c8_g_unused_array; do
    check "$([ "$(label_count "$drop_asm" "$label")" -eq 0 ] && echo 1 || echo 0)" "-s kept unused $label"
done
string_labels=$(grep -c '^__c8_s_[0-9][0-9]*:' "$drop_asm" 2>/dev/null || true)
check "$([ "$string_labels" -eq 1 ] && echo 1 || echo 0)" "-s kept $string_labels string(s), expected 1"
check "$([ "$(label_count "$drop_asm" '__c8_mul8')" -eq 0 ] && echo 1 || echo 0)" "-s kept unused mul8"
check "$([ "$(label_count "$drop_asm" '__c8_divu16')" -eq 0 ] && echo 1 || echo 0)" "-s kept unused divu16"

rm -f "$src" "$plain_asm" "$drop_asm" \
    "$TEST_DIR/drop_plain.bin" "$TEST_DIR/drop_d.bin"

echo ""
if [ "$fail" -ne 0 ]; then
    echo "-s checks failed: $fail"
    exit 1
fi
echo "-s checks passed"
