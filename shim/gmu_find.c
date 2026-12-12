/*
 * Read the GPT the way the GPT describes itself.
 *
 * The earlier parser assumed the partition entries start at block 2, which produced a
 * table with 41 names and no `boot` even though `fastboot flash boot` works. The GPT
 * header carries the truth: partition_entry_lba at offset 0x48, entry count at 0x50 and
 * entry size at 0x54. Using those removes every assumption.
 *
 * It then finds `boot`, and uses its first bytes - "ANDROID!" - as a landmark to settle
 * whether ufs_read addresses 4 KB blocks or 512-byte sectors.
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

	{
		register uint64_t x0 __asm__("x0") = 0x84000009ull;

		__asm__ volatile("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
	}
	for (;;) {
		__asm__ volatile("wfi");
	}
}

static uint64_t
rd64(const uint8_t *p)
{
	uint64_t v = 0;
	unsigned k;

	for (k = 0; k < 8; k++) {
		v |= (uint64_t)p[k] << (8 * k);
	}
	return v;
}

void
test_touch(void)
{
	uint64_t ent_lba;
	uint32_t ent_count, ent_size;
	uint32_t boot_lba = 0, super_lba = 0;

	con_clear(0x00aa0000u);
	con_str("GPU", "gpt self-described");

	if (ufs_read(1u, 1u, blk) != 0) {
		report("hdr read failed", 0, 0, 0);
	}
	if (rd64(blk) != 0x5452415020494645ull) {	/* "EFI PART" */
		report("bad gpt magic", (uint32_t)rd64(blk), 0, 0);
	}

	ent_lba = rd64(blk + 0x48);
	ent_count = *(uint32_t *)(blk + 0x50);
	ent_size = *(uint32_t *)(blk + 0x54);
	con_hex2("gpt", "ent_lba", (uint32_t)ent_lba, "count", ent_count);
	con_hex2("gpt", "ent_size", ent_size, "rd", (uint32_t)rd64(blk));

	if (!ent_lba || !ent_count || ent_size < 128 || ent_size > 512) {
		report("gpt fields bad", (uint32_t)ent_lba, ent_count, ent_size);
	}

	/* Walk the entries wherever the header says they are. */
	{
		uint32_t per_block = 4096u / ent_size;
		uint32_t done = 0;

		while (done < ent_count && (!boot_lba || !super_lba)) {
			uint32_t in_block = ent_count - done;
			uint32_t i;
			const uint8_t *e;

			if (in_block > per_block) {
				in_block = per_block;
			}
			if (ufs_read((uint32_t)ent_lba + (done / per_block), 1u,
			    blk) != 0) {
				break;
			}
			e = blk;
			for (i = 0; i < in_block; i++, e += ent_size) {
				const char *name = (const char *)e + 56;
				unsigned j;
				int match_boot = 1, match_super = 1;

				if (e[0] == 0 && e[1] == 0) {
					continue;
				}
				for (j = 0; j < 4; j++) {
					if (name[j * 2] != "boot"[j] ||
					    name[j * 2 + 1] != 0) {
						match_boot = 0;
					}
					if (j < 5 && (name[j * 2] != "super"[j] ||
					    name[j * 2 + 1] != 0)) {
						match_super = 0;
					}
				}
				if (match_boot && name[8] == 0 &&
				    name[9] == 0 && !boot_lba) {
					boot_lba = (uint32_t)rd64(e + 32);
				}
				if (match_super && name[10] == 0 &&
				    name[11] == 0 && !super_lba) {
					super_lba = (uint32_t)rd64(e + 32);
				}
			}
			done += in_block;
		}
	}

	con_hex2("found", "boot", boot_lba, "super", super_lba);
	if (!boot_lba) {
		/* Dump every name from the authoritative location, then reset. */
		static char names[1200];
		uint32_t per_block = 4096u / ent_size;
		uint32_t done = 0;
		unsigned n = 0;

		while (done < ent_count && n < 1120) {
			uint32_t in_block = ent_count - done;
			uint32_t i;
			const uint8_t *e;

			if (in_block > per_block) {
				in_block = per_block;
			}
			if (ufs_read((uint32_t)ent_lba + (done / per_block), 1u,
			    blk) != 0) {
				break;
			}
			e = blk;
			for (i = 0; i < in_block && n < 1120; i++, e += ent_size) {
				unsigned j;

				if (e[0] == 0 && e[1] == 0) {
					continue;
				}
				for (j = 0; j < 20 && e[56 + j * 2]; j++) {
					names[n++] = (char)e[56 + j * 2];
				}
				names[n++] = ' ';
			}
			done += in_block;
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

	/* Landmark: the boot partition begins with "ANDROID!". */
	{
		uint32_t v4k = 0, v512 = 0;

		if (ufs_read(boot_lba, 1u, blk) == 0) {
			v4k = *(uint32_t *)blk;
		}
		if (ufs_read(boot_lba / 8u, 1u, blk) == 0) {
			v512 = *(uint32_t *)blk;
		}
		report("boot w0 4k/512", v4k, v512, 0x52444e41u);
	}
}
