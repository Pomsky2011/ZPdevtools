#include "tcc.h"

/* Things that only an optimiser (-O1 and up) produces, plus one that -O0 needs too:
 *   min / max / abs / saturating-subtract patterns (llvm.smin, umin, abs, usub.sat),
 *   i8 arithmetic, signed i8 compares and sext of a boolean (narrow integers must stay canonical),
 *   PHI swaps in loops (parallel copies), a constant array initialiser (one i64 store at -O1),
 *   a function with far more temporaries than a 255-byte frame holds without slot sharing.
 * run.sh compares against the host gcc at whatever level ZPCC_FLAGS asks for: ZPCC_FLAGS=-O2 tests/cc/run.sh zpcc */

S16 mn(S16 a, S16 b) { return a < b ? a : b; }
S16 mx(S16 a, S16 b) { return a > b ? a : b; }
S16 ab(S16 a) { return a < 0 ? -a : a; }
U16 umn(U16 a, U16 b) { return a < b ? a : b; }
U16 umx(U16 a, U16 b) { return a > b ? a : b; }
U16 satsub(U16 a, U16 b) { return a > b ? a - b : 0; }
S16 clampi(S16 v, S16 lo, S16 hi) { return v < lo ? lo : (v > hi ? hi : v); }
S32 mn32(S32 a, S32 b) { return a < b ? a : b; }
U32 umx32(U32 a, U32 b) { return a > b ? a : b; }

S16 uc_wrap_cmp(S16 a, S16 b) { unsigned char x; unsigned char y; x = a; y = b; return (unsigned char)(x + y) < 4; }
S16 sc_lt(S16 a, S16 b) { signed char x; signed char y; x = a; y = b; return x < y; }
S16 sc_ge(S16 a, S16 b) { signed char x; signed char y; x = a; y = b; return x >= y; }
S16 negbool(S16 a, S16 b) { return -(a < b); }
S16 sc_neg(S16 a) { signed char x; x = a; x = -x; return x; }
S16 sc_div(S16 a, S16 b) { signed char x; signed char y; x = a; y = b; return x / y; }
S16 sc_mod(S16 a, S16 b) { signed char x; signed char y; x = a; y = b; return x % y; }
S16 uc_sub(S16 a, S16 b) { unsigned char x; unsigned char y; x = a; y = b; return (unsigned char)(x - y); }

S16 swap_loop(S16 n) { S16 a; S16 b; S16 t; a = 1; b = 2; while (n > 0) { t = a; a = b; b = t; n = n - 1; } return a * 10 + b; }
S16 fib(S16 n) { S16 a; S16 b; S16 t; a = 0; b = 1; while (n > 0) { t = a + b; a = b; b = t; n = n - 1; } return a; }
S16 rot3(S16 n) { S16 a; S16 b; S16 c; S16 t; a = 1; b = 2; c = 3; while (n > 0) { t = a; a = b; b = c; c = t; n = n - 1; } return a * 100 + b * 10 + c; }

S16 arr4(S16 i) { S16 a[4]; a[0] = 1; a[1] = 2; a[2] = 3; a[3] = 4; return a[i & 3]; }
S16 arr4c(S16 i) { S16 a[4] = { 11, 22, 33, 44 }; return a[i & 3]; }

U16 big(U16 x)
{
    return
        (U16)((x + 1) * 2) +
        (U16)((x + 2) * 3) +
        (U16)((x + 3) * 4) +
        (U16)((x + 4) * 5) +
        (U16)((x + 5) * 6) +
        (U16)((x + 6) * 7) +
        (U16)((x + 7) * 8) +
        (U16)((x + 8) * 9) +
        (U16)((x + 9) * 10) +
        (U16)((x + 10) * 11) +
        (U16)((x + 11) * 12) +
        (U16)((x + 12) * 13) +
        (U16)((x + 13) * 14) +
        (U16)((x + 14) * 15) +
        (U16)((x + 15) * 16) +
        (U16)((x + 16) * 17) +
        (U16)((x + 17) * 18) +
        (U16)((x + 18) * 19) +
        (U16)((x + 19) * 20) +
        (U16)((x + 20) * 21) +
        (U16)((x + 21) * 22) +
        (U16)((x + 22) * 23) +
        (U16)((x + 23) * 24) +
        (U16)((x + 24) * 25) +
        (U16)((x + 25) * 26) +
        (U16)((x + 26) * 27) +
        (U16)((x + 27) * 28) +
        (U16)((x + 28) * 29) +
        (U16)((x + 29) * 30) +
        (U16)((x + 30) * 31) +
        (U16)((x + 31) * 32) +
        (U16)((x + 32) * 33) +
        (U16)((x + 33) * 34) +
        (U16)((x + 34) * 35) +
        (U16)((x + 35) * 36) +
        (U16)((x + 36) * 37) +
        (U16)((x + 37) * 38) +
        (U16)((x + 38) * 39) +
        (U16)((x + 39) * 40) +
        (U16)((x + 40) * 41) +
        (U16)((x + 41) * 42) +
        (U16)((x + 42) * 43) +
        (U16)((x + 43) * 44) +
        (U16)((x + 44) * 45) +
        (U16)((x + 45) * 46) +
        (U16)((x + 46) * 47) +
        (U16)((x + 47) * 48) +
        (U16)((x + 48) * 49) +
        (U16)((x + 49) * 50) +
        (U16)((x + 50) * 51) +
        (U16)((x + 51) * 52) +
        (U16)((x + 52) * 53) +
        (U16)((x + 53) * 54) +
        (U16)((x + 54) * 55) +
        (U16)((x + 55) * 56) +
        (U16)((x + 56) * 57) +
        (U16)((x + 57) * 58) +
        (U16)((x + 58) * 59) +
        (U16)((x + 59) * 60) +
        (U16)((x + 60) * 61);
}

int main()
{
    rec(mn(3, 5)); rec(mn(-3, 5)); rec(mn(5, -3)); rec(mx(3, 5)); rec(mx(-3, -5)); rec(mx(-32768, 7));
    rec(ab(5)); rec(ab(-5)); rec(ab(0)); rec(ab(-32767));
    rec(umn(3, 40000)); rec(umn(40000, 3)); rec(umx(3, 40000)); rec(umx(65535, 1));
    rec(satsub(10, 3)); rec(satsub(3, 10)); rec(satsub(0, 0)); rec(satsub(65535, 1));
    rec(clampi(5, 0, 10)); rec(clampi(-5, 0, 10)); rec(clampi(50, 0, 10));
    rec32(mn32(100000L, 200000L)); rec32(mn32(-100000L, 5L)); rec32(umx32(70000UL, 5UL)); rec32(umx32(5UL, 4000000000UL));
    rec(uc_wrap_cmp(250, 10)); rec(uc_wrap_cmp(250, 3)); rec(uc_wrap_cmp(1, 2));
    rec(sc_lt(-1, 1)); rec(sc_lt(1, -1)); rec(sc_lt(-100, -99)); rec(sc_lt(127, -128));
    rec(sc_ge(-1, 1)); rec(sc_ge(5, 5)); rec(sc_ge(-128, 127));
    rec(negbool(1, 2)); rec(negbool(2, 1)); rec(negbool(-4, 7));
    rec(sc_neg(5)); rec(sc_neg(-128)); rec(sc_neg(0));
    rec(sc_div(-100, 7)); rec(sc_div(100, -7)); rec(sc_mod(-100, 7)); rec(sc_mod(100, -7));
    rec(uc_sub(3, 5)); rec(uc_sub(200, 100)); rec(uc_sub(0, 1));
    rec(swap_loop(0)); rec(swap_loop(1)); rec(swap_loop(2)); rec(swap_loop(7));
    rec(fib(0)); rec(fib(10)); rec(fib(20));
    rec(rot3(0)); rec(rot3(1)); rec(rot3(2)); rec(rot3(3)); rec(rot3(5));
    rec(arr4(0)); rec(arr4(3)); rec(arr4(6)); rec(arr4c(0)); rec(arr4c(2)); rec(arr4c(7));
    rec((S16)big(1)); rec((S16)big(0)); rec((S16)big(100));
    return 0;
}
