// zxio.inc - text output helpers for the ZX Spectrum 48K.
//
// Usage:
//     #include "zxio.inc"
//
//     clrscr()          clear the screen, white paper, black ink,
//                       text cursor to (0, 0)
//     gotoxy(x, y)      set the text cursor position (x: 0..31, y: 0..23)
//     ink(color)        set the ink colour (0..7)
//     paper(color)      set the paper colour (0..7)
//     print_c(ch)       print one character
//     print_s(str)      print a zero-terminated string
//     print_u(num)      print an unsigned 16-bit decimal number
//     print_i(num)      print a signed 16-bit decimal number
//     print_h(num)      print a 16-bit number as four uppercase hex digits
//     is_key_down(code) true if the key with this scancode is down
//     first_key_down()  scancode of the first pressed key, or -1
//     wait_frame()      halt until the next display frame (50 Hz)
//
// Scancodes are enum Key values; the code is (column << 3) | row.
//
// Output goes through the ROM PRINT-A routine (RST $10).  Cursor placement
// and colours use the standard temporary print controls, which PRINT-A
// interprets in the same way as BASIC:
//   16 INK n, 17 PAPER n, 22 AT row,column
// These update all the ROM's internal print state (S_POSN, temporary
// attributes), so they work on real hardware, unlike poking S_POSN directly.
// A Spectrum 48K ROM (real machine or emulator) is required.

// Keyboard scancodes.  The ZX48 keyboard is an 8x5 matrix: eight half-rows
// selected by A8..A15 and five column bits D0..D4 (0 = pressed).  The code is
// (column << 3) | row, so is_key_down can split it with shifts and masks:
//     row = code & 7, column = code >> 3.
// The resulting 40 values are 0..39; -1 means "no key".
enum Key {
    KEY_CAPS_SHIFT = 0,   // col 0
    KEY_A = 1,
    KEY_Q = 2,
    KEY_1 = 3,
    KEY_0 = 4,
    KEY_P = 5,
    KEY_ENTER = 6,
    KEY_SPACE = 7,
    KEY_Z = 8,            // col 1
    KEY_S = 9,
    KEY_W = 10,
    KEY_2 = 11,
    KEY_9 = 12,
    KEY_O = 13,
    KEY_L = 14,
    KEY_SYMBOL_SHIFT = 15,
    KEY_X = 16,           // col 2
    KEY_D = 17,
    KEY_E = 18,
    KEY_3 = 19,
    KEY_8 = 20,
    KEY_I = 21,
    KEY_K = 22,
    KEY_M = 23,
    KEY_C = 24,           // col 3
    KEY_F = 25,
    KEY_R = 26,
    KEY_4 = 27,
    KEY_7 = 28,
    KEY_U = 29,
    KEY_J = 30,
    KEY_N = 31,
    KEY_V = 32,           // col 4
    KEY_G = 33,
    KEY_T = 34,
    KEY_5 = 35,
    KEY_6 = 36,
    KEY_Y = 37,
    KEY_H = 38,
    KEY_B = 39
};

bool is_key_down(i8 scancode) {
    // A = scancode on entry.  Split it into row/column, build the active-low
    // half-row address and the column bit, then read the ULA port.
    asm {
        ld c, a
        and 7
        ld b, a
        ld a, $FE
        ld e, b
        inc e
__zxio_ikd_row:
        dec e
        jr z, __zxio_ikd_row_done
        rlc a
        jr __zxio_ikd_row
__zxio_ikd_row_done:
        ld d, a
        ld a, c
        rrca
        rrca
        rrca
        and 7
        ld b, a
        ld a, 1
        ld e, b
        inc e
__zxio_ikd_col:
        dec e
        jr z, __zxio_ikd_col_done
        add a, a
        jr __zxio_ikd_col
__zxio_ikd_col_done:
        ld e, a
        ld a, d
        in a, ($FE)
        and e
        ld a, 0
        jr nz, __zxio_ikd_up
        inc a
__zxio_ikd_up:
    }
}

i8 first_key_down() {
    // Scan columns 0..4, rows 0..7.  "First" is therefore column-major:
    // CAPS SHIFT, A, Q, 1, 0, P, ENTER, SPACE, then Z, S, W, ...
    // Returns -1 when no key in the matrix is down.
    asm {
        ld c, 0
__zxio_fkd_col:
        ld b, 0
__zxio_fkd_row:
        ld a, $FE
        ld e, b
        inc e
__zxio_fkd_rowmask:
        dec e
        jr z, __zxio_fkd_rowdone
        rlc a
        jr __zxio_fkd_rowmask
__zxio_fkd_rowdone:
        ld d, a
        ld a, 1
        ld e, c
        inc e
__zxio_fkd_colmask:
        dec e
        jr z, __zxio_fkd_coldone
        add a, a
        jr __zxio_fkd_colmask
__zxio_fkd_coldone:
        ld e, a
        ld a, d
        in a, ($FE)
        and e
        jr z, __zxio_fkd_found
        inc b
        ld a, b
        cp 8
        jr nz, __zxio_fkd_row
        inc c
        ld a, c
        cp 5
        jr nz, __zxio_fkd_col
        ld a, $FF
        jr __zxio_fkd_done
__zxio_fkd_found:
        ld a, c
        add a, a
        add a, a
        add a, a
        add a, b
__zxio_fkd_done:
    }
}

// Halt until the next display interrupt (50 Hz), for predictable frame rate.
void wait_frame() {
    asm () {
        ei
        halt
    }
}

void print_c(char ch) {
    asm {
        ld a, ({ch})
        rst $10
    }
}

void clrscr() {
    asm {
        // clear the bitmap
        ld hl, $4000
        ld de, $4001
        ld bc, $17FF
        ld (hl), 0
        ldir
        // white paper, black ink
        ld hl, $5800
        ld de, $5801
        ld bc, $02FF
        ld (hl), $38
        ldir
        // permanent attributes too (used when BASIC resumes)
        ld a, $38
        ld ($5C8D), a
        // reset the temporary print state: INK 0, PAPER 7, AT 0,0
        ld a, 16
        rst $10
        xor a
        rst $10
        ld a, 17
        rst $10
        ld a, 7
        rst $10
        ld a, 22
        rst $10
        xor a
        rst $10
        xor a
        rst $10
    }
}

void gotoxy(u8 x, u8 y) {
    if (x > 31) x = 31;
    if (y > 23) y = 23;
    asm {
        ld a, 22                 // AT
        rst $10
        ld a, ({y})              // row first
        rst $10
        ld a, ({x})              // then column
        rst $10
    }
}

void ink(u8 color) {
    asm {
        ld a, 16                 // INK
        rst $10
        ld a, ({color})
        and $07
        rst $10
    }
}

void paper(u8 color) {
    asm {
        ld a, 17                 // PAPER
        rst $10
        ld a, ({color})
        and $07
        rst $10
    }
}

void print_s(const char *str) {
    while (*str != 0) {
        print_c(*str);
        str++;
    }
}

void print_u(u16 num) {
    u8 d;
    u8 started;

    started = 0;

    d = 0;
    while (num >= 10000) {
        num = num - 10000;
        d++;
    }
    if (d != 0) {
        print_c((char)('0' + d));
        started = 1;
    }

    d = 0;
    while (num >= 1000) {
        num = num - 1000;
        d++;
    }
    if (d != 0 || started) {
        print_c((char)('0' + d));
        started = 1;
    }

    d = 0;
    while (num >= 100) {
        num = num - 100;
        d++;
    }
    if (d != 0 || started) {
        print_c((char)('0' + d));
        started = 1;
    }

    d = 0;
    while (num >= 10) {
        num = num - 10;
        d++;
    }
    if (d != 0 || started) {
        print_c((char)('0' + d));
        started = 1;
    }

    print_c((char)('0' + num));
}

void print_i(i16 num) {
    if (num < 0) {
        print_c('-');
        num = (i16)(0 - num);
    }
    print_u((u16)num);
}

void __zxio_hexdigit(u8 d) {
    d = d & 15;
    if (d < 10) {
        print_c((char)('0' + d));
    } else {
        print_c((char)('A' + d - 10));
    }
}

void print_h(u16 num) {
    __zxio_hexdigit((u8)(num >> 12));
    __zxio_hexdigit((u8)((num >> 8) & 15));
    __zxio_hexdigit((u8)((num >> 4) & 15));
    __zxio_hexdigit((u8)(num & 15));
}
