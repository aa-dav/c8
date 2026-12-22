#!/bin/sh
# Verify object-like macros, conditional directives, #include macro sharing,
# command-line -D definitions and the rejection of unsupported forms.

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

src="tests/macros.c8"

run_case() {
    name=$1
    expected=$2
    shift 2
    asm="$TEST_DIR/macro_$name.asm"
    bin="${asm%.asm}.bin"
    rm -f "$asm" "$bin"
    if ! "$C8C" "$src" -o "$asm" -R 8000 "$@" >/dev/null 2>&1; then
        check 0 "$name build failed"
        return
    fi
    if ! "$SJASM" "$asm" >/dev/null 2>&1; then
        check 0 "$name assembly failed"
        return
    fi
    hex=$("$RUNZ80" "$bin" 5000000 0xE000 --hex 2>/dev/null |
        sed -n '1p' | tr -d '\r\n')
    prefix=$(printf '%s' "$hex" | cut -c1-32)
    check "$([ "$prefix" = "$expected" ] && echo 1 || echo 0)" \
        "$name returned $prefix"
}

run_case default 2A545A0B1133668899060005007E0206
run_case attached 2A545A0B1133668899060009017E0206 \
    -DCLI_MODE=9 -DCLI_FLAG
run_case separate 2A545A0B1133668899060009017E0206 \
    -D CLI_MODE=9 -D CLI_FLAG
run_case flag 2A545A0B1133668899060005017E0206 -DCLI_FLAG
run_case mode 2A545A0B1133668899060001007E0206 -D CLI_MODE

expect_error() {
    name=$1
    pattern=$2
    shift 2
    err="$TEST_DIR/macro_$name.err"
    if "$C8C" "$@" >/dev/null 2>"$err"; then
        check 0 "$name unexpectedly succeeded"
        return
    fi
    check "$(grep -q "$pattern" "$err" && echo 1 || echo 0)" \
        "$name did not report '$pattern'"
}

bad="$TEST_DIR/macro_bad_fn.c8"
cat > "$bad" <<'EOF'
#define F(x) x
void main() { }
EOF
expect_error bad_fn "function-like macros are not supported" "$bad"

bad="$TEST_DIR/macro_bad_unterm.c8"
cat > "$bad" <<'EOF'
#ifdef MISSING
void main() { }
EOF
expect_error bad_unterm "unterminated #ifdef/#ifndef" "$bad"

bad="$TEST_DIR/macro_bad_endif.c8"
cat > "$bad" <<'EOF'
#endif
void main() { }
EOF
expect_error bad_endif "#endif without matching #ifdef/#ifndef" "$bad"

expect_error bad_define "expects NAME" -D1BAD=2 "$src"

rm -f "$TEST_DIR"/macro_*.asm "$TEST_DIR"/macro_*.bin \
    "$TEST_DIR"/macro_*.err "$TEST_DIR"/macro_bad_*.c8

echo ""
if [ "$fail" -ne 0 ]; then
    echo "macro checks failed: $fail"
    exit 1
fi
echo "macro checks passed"
