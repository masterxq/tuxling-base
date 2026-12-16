// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-pmic - sets the MT6359 RTC bit "fastboot" (RTC_PDN1 bit 13) directly through the PMIC wrapper,
 * without the RTC driver of the kernel. Fallback for kernels without rtc-mt6397/reboot-mode. No libc
 * (system calls only).
 *
 *   lisbon-pmic status              reads chip ID, RTC_BBPU/PDN1/PDN2, TOP_RST_MISC (long-press reset)
 *                                   and the watchdog registers (read only)
 *   lisbon-pmic fastboot            unlock the RTC, set PDN1 bit 13, write trigger, read back
 *   lisbon-pmic clear               clear PDN1 bit 13
 *   lisbon-pmic reboot-bootloader   as "fastboot", then sync + reboot(RESTART) (normal watchdog restart)
 *
 * Registers:
 *  - RTC_PDN1: RTC_FAST_BOOT = bit 13 (vendor kernel drivers/mfd/mt6358-misc.c, rtc_mark_fast(), called
 *    for "bootloader" in drivers/watchdog/mediatek/wdk/wd_api.c); lk reads and clears the bit
 *  - MT6359 (vendor kernel include/linux/mfd/mt6359/registers.h): BBPU 0x588, PDN1 0x5b4, PROT 0x5bc,
 *    WRTGR 0x5c2, TOP_RST_MISC 0x14a
 *  - unlock sequence: RTC_PROT 0x586a, 0x9136, each followed by WRTGR and a wait for BBPU.CBUSY (bit 6)
 *  - pwrap MT6785: base 0x1000d000, WACS2_CMD 0xc20, WACS2_RDATA 0xc24, WACS2_VLDCLR 0xc28,
 *    command = bit 31 (write) | (adr >> 1) << 16 | data, FSM = RDATA[18:16] (0 idle, 6 wait vldclr);
 *    vendor kernel drivers/misc/mediatek/pmic_wrap/mt6785/pwrap_hal.[ch], mainline
 *    drivers/soc/mediatek/mtk-pmic-wrap.c (pwrap_read16/pwrap_write16)
 *
 * The pwrap driver of the kernel uses the same interface at the same time. Every write command is one
 * 32 bit access (address + data) and cannot mix with an access of the kernel; in the worst case one
 * side reads a wrong value. No key presses and no cable changes during the call (PMIC interrupts).
 */
#include <stdint.h>

#define PWRAP_BASE	0x1000d000UL
#define TOPRGU_BASE	0x10007000UL
#define WACS2_EN	0x09c
#define WACS2_CMD	0xc20
#define WACS2_RDATA	0xc24
#define WACS2_VLDCLR	0xc28

#define MT6359_SWCID	0x00a
#define TOP_RST_MISC	0x14a
#define RTC_BBPU	0x588
#define RTC_PDN1	0x5b4
#define RTC_PDN2	0x5b6
#define RTC_SPAR0	0x5b8
#define RTC_PROT	0x5bc
#define RTC_WRTGR	0x5c2
#define BBPU_CBUSY	(1u << 6)
#define PDN1_FASTBOOT	(1u << 13)

static long sc6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e;
	register long x5 __asm__("x5") = f;
	__asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
			 : "memory");
	return x0;
}
#define sc(n, a, b, c) sc6(n, a, b, c, 0, 0, 0)

static void out(const char *s)
{
	long n = 0;
	while (s[n])
		n++;
	sc(64, 1, (long)s, n);
}

static void hex(uint32_t v, int digits)
{
	char b[12];
	int i;
	b[0] = '0';
	b[1] = 'x';
	for (i = 0; i < digits; i++) {
		int d = (v >> ((digits - 1 - i) * 4)) & 0xf;
		b[2 + i] = d < 10 ? '0' + d : 'a' + d - 10;
	}
	b[2 + digits] = 0;
	out(b);
}

static void dec(uint32_t v)
{
	char b[12];
	int i = 11;
	b[i] = 0;
	do {
		b[--i] = '0' + v % 10;
		v /= 10;
	} while (v);
	out(b + i);
}

static __attribute__((noreturn)) void die(const char *s, int rc)
{
	out("lisbon-pmic: FEHLER ");
	out(s);
	out("\n");
	sc(93, rc, 0, 0);
	for (;;)
		;
}

static void delay_us(long us)
{
	long ts[2] = { 0, us * 1000 };
	sc(101, (long)ts, 0, 0);
}

static volatile uint32_t *pw, *rgu;

static volatile uint32_t *map(unsigned long phys)
{
	long fd = sc(56, -100, (long)"/dev/mem", 0x101002 /* O_RDWR|O_SYNC */);
	long p;
	if (fd < 0)
		die("/dev/mem nicht zu oeffnen", 2);
	/* PROT_READ|PROT_WRITE, MAP_SHARED */
	p = sc6(222, 0, 0x1000, 3, 1, fd, phys);
	sc(57, fd, 0, 0);
	if (p < 0 && p > -4096)
		die("mmap auf /dev/mem verweigert", 2);
	return (volatile uint32_t *)p;
}

static uint32_t rd(volatile uint32_t *b, unsigned off)
{
	return b[off / 4];
}

static void wr(volatile uint32_t *b, unsigned off, uint32_t v)
{
	__asm__ volatile("dsb sy" ::: "memory");
	b[off / 4] = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

static int wait_fsm(uint32_t want)
{
	int i;
	for (i = 0; i < 20000; i++) {	/* ca. 200 ms */
		if (((rd(pw, WACS2_RDATA) >> 16) & 7) == want)
			return 0;
		delay_us(10);
	}
	return -1;
}

static uint32_t pmic_read(uint32_t adr)
{
	uint32_t v;
	if (wait_fsm(0))
		die("pwrap nicht bereit (lesen)", 3);
	wr(pw, WACS2_CMD, (adr >> 1) << 16);
	if (wait_fsm(6))
		die("pwrap liefert keine Daten", 3);
	v = rd(pw, WACS2_RDATA) & 0xffff;
	wr(pw, WACS2_VLDCLR, 1);
	return v;
}

static void pmic_write(uint32_t adr, uint32_t val)
{
	if (wait_fsm(0))
		die("pwrap nicht bereit (schreiben)", 3);
	wr(pw, WACS2_CMD, (1u << 31) | ((adr >> 1) << 16) | (val & 0xffff));
	if (wait_fsm(0))
		die("pwrap Schreibbefehl haengt", 3);
}

static void rtc_trigger(void)
{
	int i;
	pmic_write(RTC_WRTGR, 1);
	for (i = 0; i < 5000; i++) {	/* up to 500 ms */
		if (!(pmic_read(RTC_BBPU) & BBPU_CBUSY))
			return;
		delay_us(100);
	}
	die("RTC CBUSY bleibt gesetzt", 4);
}

static void line(const char *name, uint32_t adr)
{
	out(name);
	out(" [");
	hex(adr, 3);
	out("] = ");
	hex(pmic_read(adr), 4);
	out("\n");
}

static int streq(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static void status(void)
{
	uint32_t m = pmic_read(TOP_RST_MISC), p = pmic_read(RTC_PDN1);
	line("SWCID        ", MT6359_SWCID);
	line("RTC_BBPU     ", RTC_BBPU);
	line("RTC_PDN1     ", RTC_PDN1);
	line("RTC_PDN2     ", RTC_PDN2);
	line("RTC_SPAR0    ", RTC_SPAR0);
	line("TOP_RST_MISC ", TOP_RST_MISC);
	out("  fastboot-bit(PDN1.13)=");
	dec((p >> 13) & 1);
	out(" recovery(PDN1[5:4])=");
	dec((p >> 4) & 3);
	out("\n  langdruck-reset: PWRKEY_RST_EN(9)=");
	dec((m >> 9) & 1);
	out(" RST_TD[13:12]=");
	dec((m >> 12) & 3);
	out(" KEY_MODE(8)=");
	dec((m >> 8) & 1);
	out(" PWRRST_TMR_DIS(10)=");
	dec((m >> 10) & 1);
	out("\nWDT_MODE      = ");
	hex(rd(rgu, 0x00), 8);
	out("\nWDT_STATUS    = ");
	hex(rd(rgu, 0x0c), 8);
	out("\nWDT_NONRST    = ");
	hex(rd(rgu, 0x20), 8);
	out("\nWDT_NONRST2   = ");
	hex(rd(rgu, 0x24), 8);
	out(" (Bit13 BYPASS_PWR_KEY=");
	dec((rd(rgu, 0x24) >> 13) & 1);
	out(")\n");
}

static int set_fastboot(int on)
{
	uint32_t p;
	pmic_write(RTC_PROT, 0x586a);
	rtc_trigger();
	pmic_write(RTC_PROT, 0x9136);
	rtc_trigger();
	p = pmic_read(RTC_PDN1);
	out("PDN1 vorher  ");
	hex(p, 4);
	out("\n");
	p = on ? (p | PDN1_FASTBOOT) : (p & ~PDN1_FASTBOOT);
	pmic_write(RTC_PDN1, p);
	rtc_trigger();
	p = pmic_read(RTC_PDN1);
	out("PDN1 nachher ");
	hex(p, 4);
	out("\n");
	if (!!(p & PDN1_FASTBOOT) != on) {
		out("lisbon-pmic: Bit 13 hat NICHT den gewuenschten Wert (Schreibzugriff gesperrt?)\n");
		return 5;
	}
	out(on ? "fastboot-Bit gesetzt\n" : "fastboot-Bit geloescht\n");
	return 0;
}

static int run(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "status";
	uint32_t id;
	int rc = 0;

	if (!streq(cmd, "status") && !streq(cmd, "fastboot") && !streq(cmd, "clear") &&
	    !streq(cmd, "reboot-bootloader")) {
		out("Aufruf: lisbon-pmic status|fastboot|clear|reboot-bootloader\n");
		return 2;
	}
	pw = map(PWRAP_BASE);
	rgu = map(TOPRGU_BASE);
	if (!(rd(pw, WACS2_EN) & 1))
		die("pwrap WACS2 nicht freigeschaltet", 3);
	id = pmic_read(MT6359_SWCID);
	if ((id >> 8) != 0x59) {
		out("SWCID ");
		hex(id, 4);
		out("\n");
		die("kein MT6359 hinter pwrap - Abbruch ohne Schreibzugriff", 3);
	}
	if (streq(cmd, "status")) {
		status();
	} else if (streq(cmd, "fastboot")) {
		rc = set_fastboot(1);
	} else if (streq(cmd, "clear")) {
		rc = set_fastboot(0);
	} else if (streq(cmd, "reboot-bootloader")) {
		rc = set_fastboot(1);
		if (rc == 0) {
			out("Neustart in 1 s (normaler Watchdog-Neustart, lk soll fastboot zeigen)\n");
			sc(81, 0, 0, 0);
			delay_us(1000000);
			sc6(142, 0xfee1dead, 672274793, 0x01234567 /* RESTART */, 0, 0, 0);
			die("reboot-Syscall zurueckgekehrt", 6);
		}
	} else {
		out("Aufruf: lisbon-pmic status|fastboot|clear|reboot-bootloader\n");
		rc = 2;
	}
	return rc;
}

/* entry: the stack holds argc, argv[] (arm64 Linux ABI) */
__attribute__((used, noreturn)) void cstart(long *sp)
{
	sc(93, run((int)sp[0], (char **)(sp + 1)), 0, 0);
	for (;;)
		;
}

__asm__(".global _start\n_start:\n\tmov x0, sp\n\tb cstart\n");
