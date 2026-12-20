/* compiled with --bank 3: every function here is far, in bank 3, calls between them are CALL too */
int b3_second(int a)
{
	return a * 2;
}

int b3_first(int a)
{
	return b3_second(a) + 1;
}
