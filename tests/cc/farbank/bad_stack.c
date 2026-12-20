/* a far function calling a near one that takes its second long on the stack: refused, not silently miscompiled */
long plain_lmul(long a, long b);
__attribute__((section(".bank1"))) long far_user(long a)
{
	return plain_lmul(a, 3L);
}
