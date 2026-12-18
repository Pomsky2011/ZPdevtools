/* The main half of tests/cc/multifile_check.sh: compiled WITH --no-icall-slot, so it shares lib.c's icall_target. */
extern void rec(int v);
int twice(int x);
int apply(int (*f)(int), int v);

int main()
{
    int (*g)(int);
    g = twice;
    rec(apply(twice, 21));       /* 42: a call into lib.c that calls back through a pointer */
    rec(twice(4));               /* 8: a plain cross-file call */
    rec(g(5));                   /* 10: an indirect call from this module */
    return 0;
}
