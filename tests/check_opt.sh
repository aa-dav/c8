#!/bin/sh
# Byte/word zeroing and increment shapes, including the mword screen_put
# spill patterns that the optimizer must clean up.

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

regex_matches() {
    printf '%s\n' "$1" | grep -c -E "$2" 2>/dev/null || true
}

has_hl_zext_scratch() {
    printf '%s\n' "$1" | awk '
        /ld h, 0/ { prev = 1; next }
        prev && /ld d, h/ { bad = 1 }
        { prev = 0 }
        END { exit bad ? 0 : 1 }
    '
}

has_jump_trampoline() {
    printf '%s\n' "$1" | awk '
        { line[NR] = $0 }
        END {
            for (i = 1; i <= NR; ++i) {
                if (line[i] !~ /^__c8_L_[A-Za-z0-9_]+:$/) continue
                p = i - 1
                while (p >= 1 &&
                       (line[p] ~ /^[ \t]*$/ || line[p] ~ /^[ \t]*;/))
                    --p
                n = i + 1
                while (n <= NR &&
                       (line[n] ~ /^[ \t]*$/ || line[n] ~ /^[ \t]*;/))
                    ++n
                if (p >= 1 && n <= NR &&
                    line[p] ~ /^[ \t]*(ret|jr[ \t]+[A-Za-z0-9_.]+|jp[ \t]+[A-Za-z0-9_.]+)[ \t]*$/ &&
                    line[n] ~ /^[ \t]*(jr|jp)[ \t]+[A-Za-z0-9_.]+[ \t]*$/)
                    bad = 1
            }
            exit bad ? 0 : 1
        }
    '
}

has_load_a_zeroextend_file() {
    awk '
        { line[NR] = $0 }
        END {
            for (i = 1; i + 2 <= NR; ++i) {
                if (line[i] ~ /^[ \t]*ld a, [(](hl|ix[+]0|iy[+]0)[)][ \t]*$/ &&
                    line[i + 1] ~ /^[ \t]*ld (b|d|h), 0[ \t]*$/ &&
                    line[i + 2] ~ /^[ \t]*ld (c|e|l), a[ \t]*$/)
                    bad = 1
            }
            exit bad ? 0 : 1
        }
    ' "$1"
}

section_of() {
    awk -v name="__c8_f_$2:" '$0 == name { f = 1; next } /^__c8_f_/ { f = 0 } f' "$1" 2>/dev/null
}

asm="$TEST_DIR/inc_shape.asm"
if ! "$C8C" -O2 -R 8000 tests/shapes/inc_shape.c8 -o "$asm" \
    >/dev/null 2>&1; then
    check 0 "increment shape fixture failed to compile"
else
    inc8=$(section_of "$asm" inc8_dead)
    dec8=$(section_of "$asm" dec8_dead)
    inc8_value=$(section_of "$asm" inc8_value)
    old_inc8=$(section_of "$asm" old_inc8)
    inc16=$(section_of "$asm" inc16)
    zero_test=$(section_of "$asm" zero_then_test)
    zero_return=$(section_of "$asm" zero_return)

    check "$([ "$(count_matches "$inc8" 'inc (hl)')" -ge 1 ] &&
             [ "$(count_matches "$inc8" 'ld a, (__c8_g_g8)')" -eq 0 ] &&
             [ "$(count_matches "$inc8" 'ld a, (hl)')" -eq 0 ] &&
             [ "$(count_matches "$inc8" '__c8_t_')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "inc8_dead still reloads A or spills"

    check "$([ "$(count_matches "$dec8" 'dec (hl)')" -ge 1 ] &&
             [ "$(count_matches "$dec8" 'ld a, (__c8_g_g8)')" -eq 0 ] &&
             [ "$(count_matches "$dec8" 'ld a, (hl)')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "dec8_dead still reloads A"

    check "$([ "$(count_matches "$inc8_value" 'inc (hl)')" -ge 1 ] &&
             [ "$(count_matches "$inc8_value" 'ld a, (hl)')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "inc8_value did not preserve the new value in A"

    check "$([ "$(count_matches "$old_inc8" 'inc (hl)')" -ge 1 ] &&
             [ "$(count_matches "$old_inc8" 'ld hl, __c8_g_g8')" -ge 1 ] &&
             [ "$(count_matches "$old_inc8" 'ld a, (hl)')" -ge 1 ] &&
             [ "$(count_matches "$old_inc8" 'ld a, (__c8_g_g8)')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "old_inc8 overwrote the old value or missed the in-place increment"

    check "$([ "$(count_matches "$inc16" 'inc hl')" -ge 1 ] &&
             [ "$(count_matches "$inc16" '__c8_t_')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "inc16 still spills through a temp slot"

    check "$([ "$(count_matches "$zero_test" 'xor a')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "zero_then_test still uses ld a,0 for a dead-flag zeroing"

    check "$([ "$(count_matches "$zero_return" 'xor a')" -ge 1 ] &&
             [ "$(count_matches "$zero_return" 'ld a, 0')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "zero_return still uses ld a,0 instead of xor a"

    countup=$(section_of "$asm" count_up)
    countdown=$(section_of "$asm" count_down)
    addone=$(section_of "$asm" add_one)
    subone=$(section_of "$asm" sub_one)
    add1_count=$(count_matches "$asm" 'add a, 1')
    sub1_count=$(count_matches "$asm" 'sub 1')
    up_inc=$(regex_matches "$countup" 'inc ')
    down_dec=$(regex_matches "$countdown" 'dec ')
    one_inc=$(regex_matches "$addone" 'inc ')
    one_dec=$(regex_matches "$subone" 'dec ')
    check "$([ "$add1_count" -eq 0 ] && [ "$sub1_count" -eq 0 ] &&
             [ "$up_inc" -ge 1 ] && [ "$down_dec" -ge 1 ] &&
             [ "$one_inc" -ge 1 ] && [ "$one_dec" -ge 1 ] &&
             echo 1 || echo 0)" \
        "byte increments/decrements still use add/sub 1 instead of inc/dec"
fi

for opt in -O -O2; do
    tag=$(printf '%s' "$opt" | tr -d '-')
    asm="$TEST_DIR/mword_shape_$tag.asm"
    if ! "$C8C" "$opt" -s -R 8000 examples/mword.c8 -o "$asm" \
        >/dev/null 2>&1; then
        check 0 "mword shape ($opt) failed to compile"
        continue
    fi
    screen=$(section_of "$asm" screen_put)

    check "$([ "$(count_matches "$screen" 'ld a, 0')" -eq 0 ] &&
             [ "$(count_matches "$screen" 'inc a')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "mword screen_put ($opt) still uses ld a,0/inc a for byte increments"

    # The cycle-weighted allocator may keep the hot loop in inc (hl) while
    # spilling a cold parameter such as the original character value.  Do not
    # force the old byte-optimal colouring; require the hot update itself to
    # stay an indirection through HL.
    check "$([ "$(count_matches "$screen" 'inc (hl)')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "mword screen_put ($opt) misses inc (hl) for the hot increment"

    check "$([ "$(count_matches "$screen" '__c8_t_screen_put_14')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "mword screen_put ($opt) still spills the shifted value through temp14"

    if has_hl_zext_scratch "$screen"; then
        check 0 "mword screen_put ($opt) still uses HL as zero-extension scratch"
    else
        check 1 ""
    fi

    if has_load_a_zeroextend_file "$asm"; then
        check 0 "mword ($opt) still loads A before zero-extending it into a pair"
    else
        check 1 ""
    fi

    check "$([ "$(count_matches "$screen" 'ld hl, __c8_g_scr_y')" -ge 1 ] &&
             [ "$(count_matches "$screen" 'inc (hl)')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "mword screen_put ($opt) does not use inc (hl) for old_y"

    row=$(section_of "$asm" char_row_addr)
    check "$([ "$(count_matches "$row" 'push bc')" -eq 0 ] &&
             [ "$(count_matches "$row" 'ld b, h')" -eq 0 ] &&
             [ "$(count_matches "$row" 'ld h, d')" -eq 0 ] &&
             [ "$(count_matches "$row" 'ld l, e')" -eq 0 ] &&
             [ "$(count_matches "$row" 'add hl, de')" -ge 2 ] &&
             echo 1 || echo 0)" \
        "mword char_row_addr ($opt) still copies both pairs before adding"

    dirty=$(section_of "$asm" mark_dirty_line)
    reloads=$(regex_matches "$dirty" 'ld hl, \(__c8_t_mark_dirty_line_[0-9]+\)')
    check "$([ "$(count_matches "$dirty" 'ld (hl), 1')" -ge 1 ] &&
             [ "$(count_matches "$dirty" 'ld a, 1')" -eq 0 ] &&
             [ "$reloads" -le 2 ] &&
             echo 1 || echo 0)" \
        "mword mark_dirty_line ($opt) still stores through A or reloads a retained spill"

    dirty_from=$(section_of "$asm" mark_dirty_from)
    check "$([ "$(count_matches "$dirty_from" 'push de')" -eq 0 ] &&
             [ "$(count_matches "$dirty_from" 'ld d, h')" -eq 0 ] &&
             [ "$(count_matches "$dirty_from" 'ld e, l')" -eq 0 ] &&
             [ "$(count_matches "$dirty_from" 'ld h, d')" -eq 0 ] &&
             [ "$(count_matches "$dirty_from" 'ld l, e')" -eq 0 ] &&
             [ "$(count_matches "$dirty_from" 'push hl')" -ge 2 ] &&
             [ "$(count_matches "$dirty_from" 'pop hl')" -ge 2 ] &&
             echo 1 || echo 0)" \
        "mword mark_dirty_from ($opt) still spills HL through another pair"

    cur=$(section_of "$asm" cursor)
    check "$([ "$(count_matches "$cur" '__c8_t_cursor_')" -eq 0 ] &&
             [ "$(count_matches "$cur" 'push de')" -ge 2 ] &&
             [ "$(count_matches "$cur" 'pop de')" -ge 2 ] &&
             echo 1 || echo 0)" \
        "mword cursor ($opt) still saves DE through a memory slot"

    draw=$(section_of "$asm" draw_str)
    check "$([ "$(count_matches "$draw" 'push af')" -eq 1 ] &&
             [ "$(count_matches "$draw" 'push de')" -eq 1 ] &&
             [ "$(count_matches "$draw" 'push bc')" -eq 1 ] &&
             [ "$(count_matches "$draw" 'push hl')" -eq 0 ] &&
             [ "$(count_matches "$draw" 'ld b, a')" -eq 1 ] &&
             [ "$(count_matches "$draw" 'ld a, b')" -eq 1 ] &&
             [ "$(count_matches "$draw" 'ld a, (de)')" -eq 2 ] &&
             [ "$(count_matches "$draw" 'inc de')" -eq 1 ] &&
             [ "$(count_matches "$draw" 'dec c')" -eq 1 ] &&
             [ "$(count_matches "$draw" '__c8_t_')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "mword draw_str ($opt) regressed from the compact shape"

    # Uncoalesced mword uses 284 (-O) / 176 (-O2) temp slots.  Reusing slots
    # with disjoint live ranges brings both well below these guards.
    tempdefs=$(grep -c '^__c8_t_[A-Za-z0-9_]*:$' "$asm" 2>/dev/null || true)
    case "$opt" in
        -O) max_tempdefs=200 ;;
        -O2) max_tempdefs=140 ;;
        *) max_tempdefs=200 ;;
    esac
    check "$([ "$tempdefs" -ge 1 ] &&
             [ "$tempdefs" -le "$max_tempdefs" ] &&
             echo 1 || echo 0)" \
        "mword ($opt) compiler temp slots were not coalesced"
done

hello_asm="$TEST_DIR/hello_opt.asm"
if ! "$C8C" -O -s -R 8000 examples/hello.c8 -o "$hello_asm" \
    >/dev/null 2>&1; then
    check 0 "hello optimization fixture failed to compile"
else
    test1=$(section_of "$hello_asm" test1)
    if has_jump_trampoline "$test1"; then
        check 0 "optimized hello test1 still contains a removable jump trampoline"
    else
        check 1 ""
    fi

    strcpy=$(section_of "$hello_asm" strcpy)
    check "$([ "$(count_matches "$strcpy" 'dec hl')" -ge 1 ] &&
             [ "$(count_matches "$strcpy" 'ld bc, 1')" -eq 0 ] &&
             [ "$(count_matches "$strcpy" 'sbc hl, bc')" -eq 0 ] &&
             [ "$(count_matches "$strcpy" 'push bc')" -eq 0 ] &&
             [ "$(count_matches "$strcpy" 'pop bc')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "optimized hello strcpy still uses BC for the decrement"

    printu=$(section_of "$hello_asm" print_u)
    check "$([ "$(regex_matches "$printu" 'sbc hl,')" -eq 4 ] &&
             echo 1 || echo 0)" \
        "optimized hello print_u still recomputes the comparison subtraction"
    check "$([ "$(regex_matches "$printu" 'ld \(__c8_t_print_u_0\), hl')" -ge 4 ] &&
             [ "$(count_matches "$printu" 'ld d, h')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "optimized hello print_u still copies HL into DE just to store it"
fi

hello_o2_asm="$TEST_DIR/hello_o2.asm"
if ! "$C8C" -O2 -s -R 8000 examples/hello.c8 -o "$hello_o2_asm" \
    >/dev/null 2>&1; then
    check 0 "hello -O2 optimization fixture failed to compile"
else
    printu2=$(section_of "$hello_o2_asm" print_u)
    check "$([ "$(regex_matches "$printu2" 'sbc hl,')" -eq 4 ] &&
             [ "$(regex_matches "$printu2" 'ld \(__c8_t_print_u_0\), hl')" -ge 4 ] &&
             [ "$(count_matches "$printu2" 'ld d, h')" -eq 0 ] &&
             [ "$(count_matches "$printu2" 'ld ix')" -eq 0 ] &&
             [ "$(count_matches "$printu2" 'push ix')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "optimized hello -O2 print_u regressed (IX or repeated subtraction)"
fi

snake_asm="$TEST_DIR/snake_shape.asm"
if ! "$C8C" -O -R 8000 examples/snake.c8 -o "$snake_asm" \
    >/dev/null 2>&1; then
    check 0 "snake shape fixture failed to compile"
else
    border=$(section_of "$snake_asm" draw_border)
    check "$([ "$(count_matches "$border" 'inc b')" -ge 2 ] &&
             [ "$(count_matches "$border" 'add a, 1')" -eq 0 ] &&
             [ "$(count_matches "$border" 'ld b, a')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "snake draw_border still copies A back after adding 1"

    putchar=$(section_of "$snake_asm" put_char)
    check "$([ "$(count_matches "$putchar" 'push bc')" -eq 0 ] &&
             [ "$(count_matches "$putchar" 'push de')" -eq 0 ] &&
             [ "$(count_matches "$putchar" 'ld b, a')" -eq 0 ] &&
             [ "$(count_matches "$putchar" 'ld c, a')" -eq 0 ] &&
             [ "$(count_matches "$putchar" 'ld d, a')" -eq 0 ] &&
             [ "$(count_matches "$putchar" 'ld e, a')" -eq 0 ] &&
             [ "$(count_matches "$putchar" 'push af')" -ge 2 ] &&
             [ "$(count_matches "$putchar" 'pop af')" -ge 2 ] &&
             echo 1 || echo 0)" \
        "snake put_char still caches parameters in callee-saved registers"

    init=$(section_of "$snake_asm" init_game)
    check "$([ "$(count_matches "$init" 'ld de, __c8_g_snake_')" -eq 0 ] &&
             [ "$(count_matches "$init" 'push de')" -eq 0 ] &&
             [ "$(count_matches "$init" 'ld (__c8_g_snake_x')" -ge 3 ] &&
             [ "$(count_matches "$init" 'ld (__c8_g_snake_y')" -ge 3 ] &&
             echo 1 || echo 0)" \
        "snake init_game still materialises constant array addresses in DE"

    rnd=$(section_of "$snake_asm" rnd)
    check "$([ "$(count_matches "$rnd" 'push bc')" -eq 0 ] &&
             [ "$(count_matches "$rnd" 'call __c8_mul16')" -eq 0 ] &&
             [ "$(count_matches "$rnd" 'push de')" -eq 1 ] &&
             [ "$(count_matches "$rnd" 'pop bc')" -eq 0 ] &&
             [ "$(count_matches "$rnd" 'pop de')" -eq 1 ] &&
             [ "$(count_matches "$rnd" 'ld l, h')" -eq 0 ] &&
             [ "$(count_matches "$rnd" 'ld e, l')" -eq 0 ] &&
             [ "$(count_matches "$rnd" 'ld a, e')" -eq 0 ] &&
             [ "$(count_matches "$rnd" 'ld a, h')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "snake rnd still has redundant helper saves or a byte-copy chain"

    on=$(section_of "$snake_asm" on_snake)
    check "$([ "$(count_matches "$on" 'push de')" -ge 1 ] &&
             [ "$(regex_matches "$on" 'ld hl, \(__c8_t_on_snake_[0-9]+\)')" -eq 0 ] &&
             [ "$(count_matches "$on" 'ld de, (__c8_t_on_snake_0)')" -le 1 ] &&
             echo 1 || echo 0)" \
        "snake on_snake regressed its saved-pair handling"
fi

video_asm="$TEST_DIR/video_ops_shape.asm"
if ! "$C8C" -O -R 8000 tests/video_ops.c8 -o "$video_asm" \
    >/dev/null 2>&1; then
    check 0 "video_ops shape fixture failed to compile"
else
    blit=$(section_of "$video_asm" blit_shift3)
    check "$([ "$(count_matches "$blit" 'ld hl, (__c8_t_blit_shift3_0)')" -le 2 ] &&
             [ "$(count_matches "$blit" 'ld hl, (__c8_t_blit_shift3_1)')" -le 1 ] &&
             [ "$(count_matches "$blit" 'srl a')" -eq 0 ] &&
             [ "$(count_matches "$blit" 'rlca')" -ge 3 ] &&
             [ "$(count_matches "$blit" 'and 7')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "video_ops blit_shift3 still reloads temp pointers or repeats SRL A"

    addr=$(section_of "$video_asm" screen_addr)
    check "$([ "$(count_matches "$addr" 'ex de, hl')" -ge 2 ] &&
             [ "$(count_matches "$addr" 'ld d, h')" -eq 0 ] &&
             [ "$(count_matches "$addr" 'ld e, l')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "video_ops screen_addr still copies HL to DE instead of exchanging"

    main=$(awk '/^__c8_f_main:/ { f = 1 } f && /^; runtime/ { f = 0 } f' \
        "$video_asm" 2>/dev/null)
    check "$([ "$(count_matches "$main" 'ld a, h')" -ge 2 ] &&
             [ "$(count_matches "$main" 'ld l, h')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "video_ops still rebuilds a 16-bit shift to extract (u8)(a >> 8)"
fi

video_o2_asm="$TEST_DIR/video_ops_shape_O2.asm"
if ! "$C8C" -O2 -R 8000 tests/video_ops.c8 -o "$video_o2_asm" \
    >/dev/null 2>&1; then
    check 0 "video_ops -O2 shape fixture failed to compile"
else
    fill_o2=$(section_of "$video_o2_asm" fill_cells)
    check "$([ "$(count_matches "$fill_o2" 'push ix')" -ge 1 ] &&
             [ "$(count_matches "$fill_o2" 'pop ix')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "video_ops fill_cells -O2 lost its smaller IX-backed allocation"
fi

strength_asm="$TEST_DIR/strength_opt_shape.asm"
if ! "$C8C" -O -R 8000 tests/strength_opt.c8 -o "$strength_asm" \
    >/dev/null 2>&1; then
    check 0 "strength_opt shape fixture failed to compile"
else
    zero=$(section_of "$strength_asm" zero_buf)
    check "$([ "$(count_matches "$zero" 'ld bc, 276')" -eq 1 ] &&
             [ "$(count_matches "$zero" 'ldir')" -eq 1 ] &&
             [ "$(count_matches "$zero" 'call __c8_mul')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "strength_opt zero_buf did not lower the local 16-bit zero loop to LDIR"

    copy=$(section_of "$strength_asm" copy_part)
    check "$([ "$(count_matches "$copy" 'ld bc, 277')" -ge 1 ] &&
             [ "$(count_matches "$copy" 'ldir')" -eq 1 ] &&
             echo 1 || echo 0)" \
        "strength_opt copy_part did not lower the local counted copy loop to LDIR"

    mul=$(section_of "$strength_asm" mulmodes)
    mul8=$(section_of "$strength_asm" mulmodes8)
    check "$([ "$(count_matches "$mul" 'call')" -eq 0 ] &&
             [ "$(count_matches "$mul8" 'call')" -eq 0 ] &&
             [ "$(count_matches "$mul" 'add hl, hl')" -ge 1 ] &&
             [ "$(count_matches "$mul8" 'add a, a')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "strength_opt still calls a runtime multiply helper for a constant"
fi

ptrinc_asm="$TEST_DIR/ptr_postinc_shape.asm"
if ! "$C8C" -O -R 8000 tests/ptr_postinc.c8 -o "$ptrinc_asm" \
    >/dev/null 2>&1; then
    check 0 "ptr_postinc shape fixture failed to compile"
else
    fused=$(section_of "$ptrinc_asm" copy_fused)
    check "$([ "$(count_matches "$fused" 'ld de, (__c8_t_copy_fused_0)')" -eq 0 ] &&
             [ "$(count_matches "$fused" 'ld a, (hl)')" -ge 5 ] &&
             [ "$(count_matches "$fused" 'inc hl')" -ge 4 ] &&
             [ "$(count_matches "$fused" 'dec hl')" -ge 1 ] &&
             [ "$(count_matches "$fused" 'ld (de), a')" -ge 5 ] &&
             [ "$(count_matches "$fused" 'inc de')" -ge 5 ] &&
             echo 1 || echo 0)" \
        "ptr_postinc did not fuse byte load/store with pointer increment/decrement"

    fused16=$(section_of "$ptrinc_asm" copy16_fused)
    check "$([ "$(count_matches "$fused16" 'ld a, (bc)')" -ge 6 ] &&
             [ "$(count_matches "$fused16" 'ld (de), a')" -ge 6 ] &&
             [ "$(count_matches "$fused16" 'inc bc')" -ge 6 ] &&
             [ "$(count_matches "$fused16" 'inc de')" -ge 6 ] &&
             echo 1 || echo 0)" \
        "ptr_postinc did not fuse u16 load/store with pointer increment"
fi

countdown_asm="$TEST_DIR/countdown_shape.asm"
if ! "$C8C" -O -R 8000 tests/countdown.c8 -o "$countdown_asm" \
    >/dev/null 2>&1; then
    check 0 "countdown shape fixture failed to compile"
else
    c8=$(section_of "$countdown_asm" loop8_unused)
    check "$([ "$(count_matches "$c8" 'djnz')" -eq 1 ] &&
             [ "$(count_matches "$c8" 'cp 7')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "countdown did not turn a constant u8 loop with an unused counter into DJNZ"

    ca=$(section_of "$countdown_asm" loop8_after)
    check "$([ "$(count_matches "$ca" 'djnz')" -eq 1 ] &&
             [ "$(count_matches "$ca" 'add a, 5')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "countdown did not preserve the original counter value used after the loop"

    c16=$(section_of "$countdown_asm" loop16_big)
    check "$([ "$(count_matches "$c16" 'ld de, 300')" -eq 1 ] &&
             [ "$(count_matches "$c16" 'dec de')" -ge 1 ] &&
             [ "$(count_matches "$c16" 'djnz')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "countdown did not use a 16-bit zero test for a count above 255"

    cn=$(section_of "$countdown_asm" loop_nested)
    check "$([ "$(count_matches "$cn" 'djnz')" -eq 1 ] &&
             [ "$(count_matches "$cn" 'inc a')" -ge 1 ] &&
             [ "$(count_matches "$cn" 'dec c')" -ge 1 ] &&
             [ "$(count_matches "$cn" 'ld a, c')" -eq 0 ] &&
             [ "$(regex_matches "$cn" '^ *or a$')" -eq 0 ] &&
             echo 1 || echo 0)" \
        "nested constant loops did not keep the accumulator in A across the fused countdown branch"

    cb=$(section_of "$countdown_asm" loop_break)
    check "$([ "$(count_matches "$cb" 'djnz')" -eq 1 ] &&
             echo 1 || echo 0)" \
        "countdown broke a constant loop with a break statement"

    ch=$(section_of "$countdown_asm" add_high_bytes)
    check "$([ "$(count_matches "$ch" 'ld de, 256')" -eq 0 ] &&
             [ "$(count_matches "$ch" 'ld de, 512')" -eq 0 ] &&
             [ "$(count_matches "$ch" 'ld de, 1024')" -eq 0 ] &&
             [ "$(count_matches "$ch" 'inc h')" -ge 7 ] &&
             echo 1 || echo 0)" \
        "high-byte add did not fold 256/512/1024 into inc h"

    lp=$(section_of "$countdown_asm" loop_pointers)
    check "$([ "$(count_matches "$lp" '__c8_t_loop_pointers_')" -eq 0 ] &&
             [ "$(count_matches "$lp" 'djnz')" -eq 1 ] &&
             [ "$(count_matches "$lp" 'ld a, (de)')" -ge 1 ] &&
             [ "$(count_matches "$lp" 'ld (hl), a')" -ge 1 ] &&
             [ "$(count_matches "$lp" 'inc de')" -ge 1 ] &&
             [ "$(count_matches "$lp" 'inc h')" -ge 1 ] &&
             echo 1 || echo 0)" \
        "loop_pointers did not keep both loop-carried pointers in registers"
fi

pressure_asm="$TEST_DIR/pointers2_shape.asm"
if ! "$C8C" -O -R 8000 tests/pointers2.c8 -o "$pressure_asm" \
    >/dev/null 2>&1; then
    check 0 "pointers2 loop-pressure fixture failed to compile"
else
    pl=$(section_of "$pressure_asm" loop_pressure)
    check "$([ "$(count_matches "$pl" 'push bc')" -ge 2 ] &&
             [ "$(count_matches "$pl" 'pop bc')" -ge 2 ] &&
             [ "$(count_matches "$pl" 'inc bc')" -ge 3 ] &&
             [ "$(count_matches "$pl" 'djnz')" -eq 1 ] &&
             [ "$(count_matches "$pl" '__c8_t_loop_pressure_')" -le 3 ] &&
             echo 1 || echo 0)" \
        "loop_pressure did not save BC around the inner loop to keep the pointer in a register"
fi

if [ "$fail" -ne 0 ]; then
    echo "optimization checks failed: $fail"
    exit 1
fi
echo "Optimization checks passed"
