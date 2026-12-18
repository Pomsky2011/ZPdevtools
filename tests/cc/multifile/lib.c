/* The library half of tests/cc/multifile_check.sh: compiled WITHOUT --no-icall-slot, so this module defines icall_target. */
extern void rec(int v);

int twice(int x)
{
    return x + x;
}

int apply(int (*f)(int), int v)
{
    return f(v);                 /* an indirect call: goes through icall_target */
}
