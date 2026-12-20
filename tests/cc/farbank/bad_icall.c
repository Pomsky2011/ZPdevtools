int (*fp)(int);
__attribute__((section(".bank1"))) int far_icall(int (*f)(int), int a)
{
	return f(a);
}
