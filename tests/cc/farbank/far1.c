/* bank 1 (by attribute): a leaf, and one that calls near code and the 32-bit runtime */
#include "far.h"

int far_add(int a, int b)
{
	return a + b;
}

int far_call_near(int a)
{
	long w;
	w = (long)a * 100000L;
	return near_inc(a) + (int)(w >> 16);
}
