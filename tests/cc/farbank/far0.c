/* a far function that lives in bank 0, and the same function plain, to compare their stack-argument offsets */
#include "far.h"

int far_in_bank0(int a)
{
	return a + 1;
}

long plain_lmul(long a, long b)
{
	return (a * b) >> 4;
}
