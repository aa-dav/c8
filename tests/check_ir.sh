#!/bin/sh
# Verify that the IR backends lower fill kernels, byte and 16-bit functions,
# control flow (including switch/goto and infinite loops), arithmetic
# (including multiplication/division/modulo), direct and indirect calls,
# globals/locals/params, arrays and structures (including scalar copies,
# arrays of structures, nested structures and multidimensional arrays),
# arbitrary pointer scaling and pointer compound assignments, dynamic
# address-of, goto/case targets inside unreachable code,
# shifts, inline asm (ordinary and pure), high-pressure spills, main functions
# and aggregate/asm-heavy code through the graph allocator.  It also checks
# that -O folds constants/static addresses and that plain (no -O) builds use the
# IR backends for supported code.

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

check_functions() {
    src=$1
    label=$2
    shift 2
    base=$(basename "$src" .c8)
    asm="$TEST_DIR/${base}_extra_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 "$src" -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt $base build failed"
        return
    fi
    for name in "$@"; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through $label IR backend" ;;
        esac
    done
}

check_opt() {
    opt=$1
    tag=$2
    asm="$TEST_DIR/irfill_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irfill.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt build failed"
        return
    fi

    for name in fill_const fill_param fill_ptr; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the IR allocator" ;;
        esac
    done

    asm="$TEST_DIR/irbyte_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irbyte.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt byte build failed"
        return
    fi
    for name in add8 mix8 neg8 not8 locals8 multi3 sum5 sum6 incdec preinc post \
                compound; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the byte IR backend" ;;
        esac
    done
    sum6=$(awk '
        /^__c8_f_sum6:/ { f = 1 }
        /^__c8_f_/ && $0 !~ /^__c8_f_sum6:/ { f = 0 }
        f
    ' "$asm" 2>/dev/null)
    check "$([ "$(count_matches "$sum6" 'add a,')" -eq 5 ] &&
             [ "$(count_matches "$sum6" '__c8_t_')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "$opt sum6 spills or does not accumulate through A"

    asm="$TEST_DIR/irflow_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irflow.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt flow build failed"
        return
    fi
    for name in choose countdown sumto do_sum logic eqne early_min early_choose \
                maybe_ret loop_break loop_continue for_continue; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the byte IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irdeadflow_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irdeadflow.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt dead-flow build failed"
        return
    fi
    for name in jump_in choose_dead main; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*) check 1 "" ;;
            *)
                check 0 "$opt $name did not go through a dead-flow IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irnested_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irnested.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt nested build failed"
        return
    fi
    for name in f main; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*) check 1 "" ;;
            *)
                check 0 "$opt $name did not go through a nested/array IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irglobal_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irglobal.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt global build failed"
        return
    fi
    for name in setg addg postg preg loopg readg drain; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the byte IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irbool_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irbool.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt bool build failed"
        return
    fi
    for name in cmpv logicv notv deep paren; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the byte IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irsign_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irsign.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt sign build failed"
        return
    fi
    for name in slt sle sgt sge min_s; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the byte IR backend" ;;
        esac
    done

    asm="$TEST_DIR/ircond_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/ircond.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt cond build failed"
        return
    fi
    for name in choose max2 abs_s nested sidepick; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the byte IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irword_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irword.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt word build failed"
        return
    fi
    for name in addw subw sum3w mixw notw negw incw postw compoundw localsw; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the word IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irwordflow_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irwordflow.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt wordflow build failed"
        return
    fi
    for name in minw maxw whilew forw dow logicw signw condw breakw contw \
                forcontw; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the word IR backend" ;;
        esac
    done

    asm="$TEST_DIR/ircall_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/ircall.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt ircall build failed"
        return
    fi
    for name in badd binc bsub bmulti bcall bcall0 bcallmulti bchain \
                bside bexpr bchoose bvoidcall bvoidcall2 bgcall \
                wadd winc wsub wmulti wcall wcall0 wcallmulti wchain \
                wexpr wchoose wvoidcall wvoidcall2 wgcall; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through an IR call backend" ;;
        esac
    done

    asm="$TEST_DIR/irmem_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irmem.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irmem build failed"
        return
    fi
    for name in bumpb bumpw bumpz addgw setgw readgw postgw pregw; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through an IR memory backend" ;;
        esac
    done

    asm="$TEST_DIR/irmix_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irmix.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irmix build failed"
        return
    fi
    for name in blend byteop lowWant mixadd mixesub mixnarrow mixpromote \
                widenU widenS lowWiden truncPlain truncAssign widenAssign \
                castRound callBlend callNarrow callByteExpr callWideArg \
                callWordArg cmpMix cmpSignedMix cmpUnsignedSignMix boolVal \
                logicVal condVal localMix memMix statMix incMix notVal; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the mixed IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irmix2_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irmix2.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irmix2 build failed"
        return
    fi
    for name in blend byteop mixsigned mixsigned2 mixadd2 mix3 mixloop \
                callSink callSink8 callNested callMix3; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through the mixed IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irvoid_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irvoid.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irvoid build failed"
        return
    fi
    for name in setgb setgw addgw setmix addgb loopb loopw early bothret \
                callvoid callchain statvoid; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through a void IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irarray_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irarray.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irarray build failed"
        return
    fi
    for name in put getat setat next fill3 sum3 incidx setconst getconst \
                setwide; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through an IR array backend" ;;
        esac
    done

    asm="$TEST_DIR/irptr_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irptr.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irptr build failed"
        return
    fi
    for name in first byteval derefset preinc skip ptrcmp ptrnull ptrcast \
                addptr copy ptrlit arrdecay; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through a pointer IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irfuncptr_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irfuncptr.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irfuncptr build failed"
        return
    fi
    for name in add1 get0 deref add2 callg calllocal callstar callptr \
                callwide callnone; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through an indirect-call IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irshift_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irshift.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irshift build failed"
        return
    fi
    for name in shl8 shr8 sar8 shl16 shr16 sar16 shl8c shr8c sar8c \
                shr16c shl16c sar16c shiftcount16 shl8cbig shl8assign \
                shg shgw shgsw; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through a shift IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irlocal_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irlocal.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irlocal build failed"
        return
    fi
    for name in takep takep2 addrlocal arrinit strinit structops getw setw \
                localw derefpp lastv; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through a local/aggregate IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irmath_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irmath.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irmath build failed"
        return
    fi
    for name in mul8 mul16 divu8 divs8 modu8 mods8 divu16 divs16 modu16 \
                mods16 cmul8 cdiv8 cmod8 cmul16 cdiv16 cmod16 cmulg cdivg \
                cmodg; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through an arithmetic IR backend" ;;
        esac
    done

    asm="$TEST_DIR/irswitch_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irswitch.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irswitch build failed"
        return
    fi
    for name in sw swfall sw16 sws pdiff pdiff16 pdiffS; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through a switch/pointer IR backend" ;;
        esac
    done
    case "$(cat "$asm")" in
        *"cp 1"*) check 1 "" ;;
        *) check 0 "$opt byte comparison immediates were not folded" ;;
    esac

    asm="$TEST_DIR/irptrstruct_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/irptrstruct.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt irptrstruct build failed"
        return
    fi
    for name in adv adjust step main; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*) check 1 "" ;;
            *)
                check 0 "$opt $name did not go through a pointer-scaling IR backend" ;;
        esac
    done

    asm="$TEST_DIR/iraddrof_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/iraddrof.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt iraddrof build failed"
        return
    fi
    for name in at at16 pat field main; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*) check 1 "" ;;
            *)
                check 0 "$opt $name did not go through an address-of IR backend" ;;
        esac
    done

    asm="$TEST_DIR/cache_stress_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/cache.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt cache stress build failed"
        return
    fi
    for name in copy2 gt; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*)
                check 1 "" ;;
            *)
                check 0 "$opt $name did not go through a stress IR backend" ;;
        esac
    done

    asm="$TEST_DIR/ixabi_ir_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/ixabi.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt ixabi build failed"
        return
    fi
    case "$(cat "$asm")" in
        *"__c8_f_work:"*) check 1 "" ;;
        *) check 0 "$opt work did not go through a spill IR backend" ;;
    esac

    asm="$TEST_DIR/loopreg_ir_$tag.asm"
    if ! "$C8C" "$opt" -R 8000 tests/loopreg.c8 -o "$asm" >/dev/null 2>&1; then
        check 0 "$opt loopreg build failed"
        return
    fi
    case "$(cat "$asm")" in
        *"__c8_f_counted_loop:"*) check 1 "" ;;
        *) check 0 "$opt counted_loop did not go through a spill IR backend" ;;
    esac

    check_functions tests/args.c8 "main/asm" main
    case "$(cat "$TEST_DIR/args_extra_$tag.asm")" in
        *"__c8_g_out+1"*) check 1 "" ;;
        *) check 0 "$opt constant-index addresses were not folded" ;;
    esac
    check_functions tests/edge.c8 "aggregate/array" main
    check_functions tests/misc.c8 "switch/struct-array" main
    check_functions tests/ptrs.c8 "struct-copy/pointer" main
    check_functions tests/asmcache.c8 "asm-barrier" calc main
    check_functions tests/asmclobber.c8 "asm-barrier" calc main
    check_functions tests/asmpure.c8 "pure-asm" calc main
    check_functions tests/printu.c8 "asm" clrscr first_key_down gotoxy ink \
        is_key_down paper print_c print_s wait_frame main
}

check_opt -O O
check_opt -O2 O2

# Plain builds must also use the IR backends for supported code.
asm="$TEST_DIR/plain_ir_byte.asm"
if ! "$C8C" -R 8000 tests/irbyte.c8 -o "$asm" >/dev/null 2>&1; then
    check 0 "plain byte build failed"
else
    for name in add8 mix8 locals8 multi3 sum6; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*) check 1 "" ;;
            *) check 0 "plain $name did not go through the byte IR backend" ;;
        esac
    done
fi

asm="$TEST_DIR/plain_ir_args.asm"
if ! "$C8C" -R 8000 tests/args.c8 -o "$asm" >/dev/null 2>&1; then
    check 0 "plain word/asm build failed"
else
case "$(cat "$asm")" in
        *"__c8_f_main:"*) check 1 "" ;;
        *) check 0 "plain main did not go through the word IR backend" ;;
    esac
fi

asm="$TEST_DIR/plain_ir_ptrstruct.asm"
if ! "$C8C" -R 8000 tests/irptrstruct.c8 -o "$asm" >/dev/null 2>&1; then
    check 0 "plain pointer-scaling build failed"
else
    for name in adv adjust step main; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*) check 1 "" ;;
            *) check 0 "plain $name did not go through the pointer-scaling IR backend" ;;
        esac
    done
fi

asm="$TEST_DIR/plain_ir_addrof.asm"
if ! "$C8C" -R 8000 tests/iraddrof.c8 -o "$asm" >/dev/null 2>&1; then
    check 0 "plain address-of build failed"
else
    for name in at at16 pat field main; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*) check 1 "" ;;
            *) check 0 "plain $name did not go through the address-of IR backend" ;;
        esac
    done
fi

asm="$TEST_DIR/plain_ir_deadflow.asm"
if ! "$C8C" -R 8000 tests/irdeadflow.c8 -o "$asm" >/dev/null 2>&1; then
    check 0 "plain dead-flow build failed"
else
    for name in jump_in choose_dead main; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*) check 1 "" ;;
            *) check 0 "plain $name did not go through a dead-flow IR backend" ;;
        esac
    done
fi

asm="$TEST_DIR/plain_ir_nested.asm"
if ! "$C8C" -R 8000 tests/irnested.c8 -o "$asm" >/dev/null 2>&1; then
    check 0 "plain nested build failed"
else
    for name in f main; do
        case "$(cat "$asm")" in
            *"__c8_f_${name}:"*) check 1 "" ;;
            *) check 0 "plain $name did not go through a nested/array IR backend" ;;
        esac
    done
fi

echo ""
if [ "$fail" -ne 0 ]; then
    echo "IR checks failed: $fail"
    exit 1
fi
echo "IR checks passed"
