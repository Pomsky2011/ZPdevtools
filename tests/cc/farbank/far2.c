/* bank 2: two long arguments, so the second is passed on the stack */
#include "far.h"

long far_lmul(long a, long b)
{
	return (a * b) >> 4;
}
