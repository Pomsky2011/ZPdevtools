/* ONLY: zpcc */
#include "tcc.h"

/* __builtin_ctz / clz / popcount become llvm.cttz / ctlz / ctpop (any -O level); def88186cc has no builtins.  int is 16 bits
 * on the console and 32 on the host, so the 16-bit count is taken from the value's own width. */
#ifdef HOST
#define CLZ_ADJ 16
#else
#define CLZ_ADJ 0
#endif

S16 ctz16(U16 x) { return x ? __builtin_ctz(x) : 16; }
S16 clz16(U16 x) { return x ? __builtin_clz(x) - CLZ_ADJ : 16; }
S16 pop16(U16 x) { return __builtin_popcount(x); }

int main()
{
    rec(ctz16(1)); rec(ctz16(8)); rec(ctz16(0x8000)); rec(ctz16(0)); rec(ctz16(0x1230));
    rec(clz16(1)); rec(clz16(0x8000)); rec(clz16(0x00F0)); rec(clz16(0));
    rec(pop16(0)); rec(pop16(1)); rec(pop16(0xFFFF)); rec(pop16(0x1234)); rec(pop16(0x8001));
    return 0;
}
