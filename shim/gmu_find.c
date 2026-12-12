/*
 * Settle the storage addressing before hunting the firmware again.
 *
 * `ufs_read` is used with 4 KB blocks elsewhere (the log writer uses block 0x2e000 for
 * cache and works), and the shim's own GPT dump finds entries at block 2, so the GPT is
 * 4 KB aligned on this device. But reading `super`'s first block returns zeros, which
 * should not happen.
 *
 * The way to settle it is a landmark: the `boot` partition starts with "ANDROID!".
 * Parse the GPT, read the boot entry at the computed LBA, and report the first word
 * both ways - as a 4 KB block number and as a 512-byte sector number. The one that
 * returns 0x52444e41 ("ANDR") is the right interpretation.
 */
#include <stdint.h>
#include "console.h"
#include "ufs.h"

int ufs_write_log(const void *buf, unsigned len);
int ufs_read(uint32_t lba, uint32_t count, void *buf);

static uint8_t blk[4096] __attribute__((aligned(4096)));

static void
report(const char *why, uint32_t a, uint32_t b, uint32_t c)
{
	char buf[96];
	unsigned i = 0, k;

	while (why[i] && i < 24) {
		buf[i] = why[i];
		i++;
	}
	buf[i++] = ' ';
	for (k = 0; k < 3; k++) {
		uint32_t v = k == 0 ? a : (k == 1 ? b : c);
		unsigned j;

		for (j = 0; j < 8; j++) {
			uint32_t d = (v >> (28 - 4 * j)) & 0xfu;

			buf[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		}
		buf[i++] = ' ';
	}
	buf[i++] = '\n';
	(void)ufs_write_log(buf, i);
	con_str("GPU", why);

	/* Reset rather than halt: a halted phone is a phone that cannot be reached. */
	{
		register uint64_t x0 __asm__("x0") = 0x84000009ull;	/* PSCI SYSTEM_RESET */

		__asm__ volatile("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
	}
	for (;;) {
		__asm__ volatile("wfi");
	}
}

static int
entry_is(const uint8_t *e, const char *name)
{
	unsigned i;

	if (e[0] == 0 && e[1] == 0 && e[2] == 0) {
		return 0;
	}
	for (i = 0; name[i]; i++) {
		if (e[56 + i * 2] != (uint8_t)name[i] || e[57 + i * 2] != 0) {
			return 0;
		}
	}
	return e[56 + i * 2] == 0 && e[57 + i * 2] == 0;
}

static uint64_t
first_lba(const uint8_t *e)
{
	uint64_t f = 0;
	unsigned k;

	for (k = 0; k < 8; k++) {
		f |= (uint64_t)e[32 + k] << (8 * k);
	}
	return f;
}

void
test_touch(void)
{
	uint32_t boot_lba = 0, super_lba = 0;
	uint32_t v4k = 0, v512 = 0;

	con_clear(0x00aa0000u);
	con_str("GPU", "storage addressing probe");

	if (ufs_read(2u, 1u, blk) != 0) {
		report("gpt read failed", 0, 0, 0);
	}

	{
		/* The table has 64 entries: blocks 2 and 3. */
		unsigned blk_no, i;

		for (blk_no = 0; blk_no < 8 && (!boot_lba || !super_lba);
		    blk_no++) {
			const uint8_t *e;

			if (ufs_read(2u + blk_no, 1u, blk) != 0) {
				break;
			}
			e = blk;
			for (i = 0; i < 32; i++, e += 128) {
				uint64_t lba = first_lba(e);

				if (!boot_lba && entry_is(e, "boot")) {
					boot_lba = (uint32_t)lba;
				} else if (!super_lba && entry_is(e, "super")) {
					super_lba = (uint32_t)lba;
				}
			}
		}
	}

	/* Dump every name found, so the real spelling is visible. */
	{
		static char names[512];
		unsigned n = 0, blk_no;

		for (blk_no = 0; blk_no < 4 && n < 480; blk_no++) {
			const uint8_t *e;
			unsigned i;

			if (ufs_read(2u + blk_no, 1u, blk) != 0) {
				break;
			}
			e = blk;
			for (i = 0; i < 32 && n < 480; i++, e += 128) {
				unsigned j;

				if (e[0] == 0 && e[1] == 0) {
					continue;
				}
				for (j = 0; j < 12 && e[56 + j * 2]; j++) {
					names[n++] = (char)e[56 + j * 2];
				}
				names[n++] = ' ';
			}
		}
		names[n++] = '\n';
		(void)ufs_write_log(names, n);
	}

	con_hex2("gpt", "boot", boot_lba, "super", super_lba);
	if (!boot_lba) {
			{
		static char names[1024];
		unsigned n = 0, blk_no;

		for (blk_no = 0; blk_no < 6 && n < 960; blk_no++) {
			const uint8_t *e;
			unsigned i;

			if (ufs_read(2u + blk_no, 1u, blk) != 0) {
				break;
			}
			e = blk;
			for (i = 0; i < 32 && n < 960; i++, e += 128) {
				unsigned j;

				if (e[0] == 0 && e[1] == 0) {
					continue;
				}
				for (j = 0; j < 16 && e[56 + j * 2]; j++) {
					names[n++] = (char)e[56 + j * 2];
				}
				names[n++] = ' ';
			}
		}
		names[n++] = '\n';
		(void)ufs_write_log(names, n);
		con_str("GPU", "names dumped");
		{
			register uint64_t x0 __asm__("x0") = 0x84000009ull;

			__asm__ volatile("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
		}
		for (;;) {
			__asm__ volatile("wfi");
		}
	}
	}

	/* As a 4 KB block number... */
	if (ufs_read(boot_lba, 1u, blk) != 0) {
		report("boot read failed", boot_lba, 0, 0);
	}
	v4k = *(uint32_t *)blk;

	/* ...and as a 512-byte sector number. */
	if (ufs_read(boot_lba / 8u, 1u, blk) == 0) {
		v512 = *(uint32_t *)blk;
	}

	/* 0x52444e41 is "ANDR" in little-endian. */
	report("boot w0 4k/512", v4k, v512, 0x52444e41u);
}
