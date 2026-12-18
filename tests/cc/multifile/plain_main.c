/* Main half of the pair: calls into plain_lib.c, and has loops and branches of its own. */
#ifndef ZP_CC_DOS
extern void rec(int v);
#endif
int sum_to(int n);
int maxof(int a, int b);

int main()
{
    int i;
    rec(sum_to(6));              /* -1 + 2 - 1 + 4 - 1 + 6 = 9 */
    rec(maxof(3, 8));            /* 8 */
    for (i = 0; i < 3; i = i + 1) {
        if (i == 2) rec(i * 100);    /* 200 */
    }
    return 0;
}
