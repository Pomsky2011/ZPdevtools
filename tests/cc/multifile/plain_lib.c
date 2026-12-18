/* Library half of the pair tests/cc/multifile_check.sh builds with BOTH compilers (no function pointers: def88186cc refuses them).
 * Loops and comparisons, so the module has branch labels and uses the compiler's scratch word. */
#ifndef ZP_CC_DOS
extern void rec(int v);
#endif

int sum_to(int n)
{
    int i, s;
    s = 0;
    for (i = 1; i <= n; i = i + 1) {
        if ((i & 1) == 0) s = s + i;
        else s = s - 1;
    }
    return s;
}

int maxof(int a, int b)
{
    if (a > b) return a;
    return b;
}
