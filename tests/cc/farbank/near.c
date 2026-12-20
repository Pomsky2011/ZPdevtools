/* bank 0: calls far functions (CALL + NOP) and a near one (JSR) */
#include "far.h"

int near_inc(int a)
{
	return a + 1;
}

int caller(int a)
{
	int r;
	r = far_add(a, 2);
	r = r + far_in_bank0(r);
	r = r + (int)far_lmul(50L, 48L);
	return near_inc(r);
}
