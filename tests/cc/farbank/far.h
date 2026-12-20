#ifndef FAR_H
#define FAR_H
/* Functions in other cartridge banks: the section attribute marks the declaration for every caller. */
#define ZP_BANK(n) __attribute__((section(".bank" #n)))

ZP_BANK(1) int far_add(int a, int b);
ZP_BANK(1) int far_call_near(int a);
ZP_BANK(2) long far_lmul(long a, long b);
ZP_BANK(0) int far_in_bank0(int a);

int near_inc(int a);
#endif
