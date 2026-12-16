// SPDX-License-Identifier: GPL-3.0-or-later
/* Restarts the device and hands a target to the bootloader (e.g. "bootloader").
 * No libc, system calls only (arm64): sync=81, reboot=142. */
static long sc(long n, long a, long b, long c, long d)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	__asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
	return x0;
}
void _start(void)
{
	long *sp = __builtin_frame_address(0);
	const char *target = "bootloader";
	(void)sp;
	sc(81, 0, 0, 0, 0);
	sc(142, 0xfee1dead, 672274793, 0xA1B2C3D4, (long)target);
	for (;;) ;
}
