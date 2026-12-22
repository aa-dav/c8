#!/bin/sh
# Compile, assemble and run every tests/*.c8 program under runz80, then
# compare the 64-byte result window at $E000 with tests/expected/<name>.hex.
#
# Usage: run_tests.sh [-Update] [-Optimize] [-Compare] [-O1|-O2]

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
EXPECTED="tests/expected"

MODE=plain
OPT_LEVEL=1
for arg in "$@"; do
    case "$arg" in
        -Update) MODE=update ;;
        -Optimize) MODE=optimize ;;
        -Compare) MODE=compare ;;
        -O1) OPT_LEVEL=1 ;;
        -O2) OPT_LEVEL=2 ;;
        *) echo "unknown option: $arg" >&2; exit 2 ;;
    esac
done
if [ "$MODE" = update ] && [ $# -gt 1 ]; then
    echo "-Update cannot be combined with other modes" >&2
    exit 2
fi
OPT_DIR="$TEST_DIR/opt"
if [ "$OPT_LEVEL" = 2 ]; then
    OPT_DIR="$TEST_DIR/opt2"
fi
OPT_NAME="-O$OPT_LEVEL"
OPT_FLAG="-O$OPT_LEVEL"

[ -x "$C8C" ] || { echo "missing $C8C; run make harness first" >&2; exit 1; }
[ -x "$RUNZ80" ] || { echo "missing $RUNZ80; run make harness first" >&2; exit 1; }
[ -n "$SJASM" ] || { echo "cannot find sjasmplus; set SJASM or SJASMPLUS" >&2; exit 1; }

mkdir -p "$TEST_DIR" "$EXPECTED"
if [ "$MODE" = optimize ] || [ "$MODE" = compare ]; then
    mkdir -p "$OPT_DIR"
fi

RES_OK=0
RES_STAGE=""
RES_HEX=""
RES_SIZE=0

run_one() {
    # run_one source outdir opt(0/1)
    src=$1
    outdir=$2
    opt=$3
    name=$(basename "$src" .c8)
    asm="$outdir/$name.asm"
    bin="$outdir/$name.bin"

    rm -f "$asm" "$bin"
    if [ "$opt" = 1 ]; then
        if ! "$C8C" "$src" -o "$asm" -R 8000 "$OPT_FLAG" >/dev/null 2>&1; then
            RES_OK=0
            RES_STAGE=compile
            return 1
        fi
    else
        if ! "$C8C" "$src" -o "$asm" -R 8000 >/dev/null 2>&1; then
            RES_OK=0
            RES_STAGE=compile
            return 1
        fi
    fi
    if ! "$SJASM" "$asm" >/dev/null 2>&1; then
        RES_OK=0
        RES_STAGE=assemble
        return 1
    fi
    if [ ! -f "$bin" ]; then
        RES_OK=0
        RES_STAGE=run
        return 1
    fi
    RES_HEX=$("$RUNZ80" "$bin" 5000000 0xE000 --hex 2>/dev/null | sed -n '1p' | tr -d '\r\n')
    if [ -z "$RES_HEX" ]; then
        RES_OK=0
        RES_STAGE=run
        return 1
    fi
    RES_SIZE=$(wc -c < "$bin" | tr -d ' ')
    RES_OK=1
    return 0
}

show_mismatch() {
    label=$1
    want=$2
    got=$3
    echo "  $label expected: $want"
    echo "  $label actual:   $got"
}

pass=0
fail=0
failed=""
plain_total=0
opt_total=0

for source in tests/*.c8; do
    [ -f "$source" ] || continue
    name=$(basename "$source" .c8)
    hex_file="$EXPECTED/$name.hex"
    ok=1
    extra=""

    if [ "$MODE" = compare ]; then
        run_one "$source" "$TEST_DIR" 0
        plain_ok=$RES_OK
        plain_stage=$RES_STAGE
        plain_hex=$RES_HEX
        plain_size=$RES_SIZE

        run_one "$source" "$OPT_DIR" 1
        opt_ok=$RES_OK
        opt_stage=$RES_STAGE
        opt_hex=$RES_HEX
        opt_size=$RES_SIZE

        if [ "$plain_ok" != 1 ]; then
            echo "FAIL $name (plain: $plain_stage)"
            ok=0
        fi
        if [ "$opt_ok" != 1 ]; then
            echo "FAIL $name ($OPT_NAME: $opt_stage)"
            ok=0
        fi
        if [ "$ok" = 1 ]; then
            if [ ! -f "$hex_file" ]; then
                echo "FAIL $name (no expected file; run without -Compare first)"
                ok=0
            else
                want=$(tr -d '\r\n ' < "$hex_file")
                if [ "$plain_hex" != "$want" ]; then
                    echo "FAIL $name (plain output mismatch)"
                    show_mismatch expected "$want" "$plain_hex"
                    ok=0
                fi
                if [ "$opt_hex" != "$want" ]; then
                    echo "FAIL $name ($OPT_NAME output mismatch)"
                    show_mismatch expected "$want" "$opt_hex"
                    ok=0
                fi
                if [ "$ok" = 1 ] && [ "$plain_hex" != "$opt_hex" ]; then
                    echo "FAIL $name (plain and $OPT_NAME disagree)"
                    show_mismatch plain "$plain_hex" "$opt_hex"
                    ok=0
                fi
                if [ "$ok" = 1 ]; then
                    plain_total=$((plain_total + plain_size))
                    opt_total=$((opt_total + opt_size))
                    saved=$((plain_size - opt_size))
                    pct=0
                    if [ "$plain_size" -gt 0 ]; then
                        pct=$(((saved * 100 + plain_size / 2) / plain_size))
                    fi
                    extra=" ($plain_size -> $opt_size bytes, -$pct%)"
                fi
            fi
        fi
    else
        if [ "$MODE" = optimize ]; then
            outdir=$OPT_DIR
            opt=1
        else
            outdir=$TEST_DIR
            opt=0
        fi
        run_one "$source" "$outdir" "$opt"
        if [ "$RES_OK" != 1 ]; then
            echo "FAIL $name ($RES_STAGE)"
            ok=0
        elif [ "$MODE" = update ]; then
            printf '%s\n' "$RES_HEX" > "$hex_file"
            echo "updated $name.hex"
        elif [ ! -f "$hex_file" ]; then
            echo "FAIL $name (no expected file; run with -Update)"
            ok=0
        else
            want=$(tr -d '\r\n ' < "$hex_file")
            if [ "$RES_HEX" != "$want" ]; then
                echo "FAIL $name (output mismatch)"
                show_mismatch expected "$want" "$RES_HEX"
                ok=0
            fi
        fi
    fi

    if [ "$ok" = 1 ]; then
        pass=$((pass + 1))
        echo "ok   $name$extra"
    else
        fail=$((fail + 1))
        failed="$failed $name"
    fi
done

echo ""
echo "passed: $pass  failed: $fail"
if [ "$MODE" = compare ]; then
    echo "code size: plain $plain_total bytes, $OPT_NAME $opt_total bytes"
fi
if [ "$fail" -ne 0 ]; then
    echo "failed:$failed"
    exit 1
fi
