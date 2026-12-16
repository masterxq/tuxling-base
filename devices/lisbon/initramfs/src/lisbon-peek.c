// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-peek - READS 32 bit registers through /dev/mem (replacement for busybox devmem without writing).
 *
 *   lisbon-peek <address> [count]     e.g. lisbon-peek 0x10006160 2  (PWR_STATUS, PWR_STATUS_2ND)
 *
 * Address aligned to 4 bytes, count 1..1024 words, all in the same 4 KiB page or the following ones.
 * Opens /dev/mem read-only and maps it read-only; never writes.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	unsigned long addr, n = 1, page, off, len, i;
	volatile uint32_t *p;
	void *map;
	int fd;

	if (argc < 2 || argc > 3) {
		fprintf(stderr, "Aufruf: %s <adresse> [anzahl]\n", argv[0]);
		return 2;
	}
	addr = strtoul(argv[1], NULL, 0);
	if (argc == 3)
		n = strtoul(argv[2], NULL, 0);
	if ((addr & 3) || n < 1 || n > 1024) {
		fprintf(stderr, "lisbon-peek: Adresse muss 4-Byte-ausgerichtet sein, anzahl 1..1024\n");
		return 2;
	}
	fd = open("/dev/mem", O_RDONLY | O_SYNC);
	if (fd < 0) {
		perror("lisbon-peek: /dev/mem");
		return 1;
	}
	page = addr & ~0xfffUL;
	off = addr - page;
	len = (off + n * 4 + 0xfff) & ~0xfffUL;
	map = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, page);
	if (map == MAP_FAILED) {
		perror("lisbon-peek: mmap");
		return 1;
	}
	p = (volatile uint32_t *)((char *)map + off);
	for (i = 0; i < n; i++)
		printf("0x%08lx: 0x%08x\n", addr + i * 4, p[i]);
	munmap(map, len);
	close(fd);
	return 0;
}
