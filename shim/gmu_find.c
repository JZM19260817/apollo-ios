/*
 * Find the device's own GPU firmware - final version.
 *
 * The pieces that took the longest to establish:
 *   - ufs_read uses the same 4 KB block units as the GPT (the log writer puts cache at
 *     0x2e000 and Android reads it from by-name/cache, and the GPT says the same).
 *   - the lp_md geometry is at super + 1 block, not super + 0 (super's first block is
 *     zero); its magic 0x616c4467 and struct_size 0x34 were read back from the phone.
 *
 * From the geometry the metadata header sits one block later, and from the header come
 * the partition table and the extents. `vendor` is where firmware_mnt lives, so scanning
 * its extent for the firmware's block-table signature is a small read, not a 8 GB one.
 */
#include <stdint.h>
#include "console.h"
#include "ufs.h"

int ufs_write_log(const void *buf, unsigned len);
int ufs_read(uint32_t lba, uint32_t count, void *buf);

static uint8_t blk[4096] __attribute__((aligned(4096)));

/* Write a note to the cache without halting, so a scan can leave breadcrumbs. */
static void
note(const char *why, uint32_t a, uint32_t b, uint32_t c)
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
}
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

static int
entry_is(const uint8_t *e, const char *name)
{
	unsigned i;

	if (e[0] == 0 && e[1] == 0) {
		return 0;
	}
	for (i = 0; name[i]; i++) {
		if (e[56 + i * 2] != (uint8_t)name[i] || e[57 + i * 2] != 0) {
			return 0;
		}
	}
	return e[56 + i * 2] == 0 && e[57 + i * 2] == 0;
}

void
test_touch(void)
{
	uint64_t ent_lba;
	uint32_t ent_count, ent_size;
	uint32_t super_lba = 0;
	uint32_t meta_max = 0;
	const uint8_t *hdr;
	const uint8_t *parts;
	const uint8_t *exts;
	uint32_t p_off, p_num, p_size, e_off, e_num, e_size;
	uint32_t vend_lba = 0, vend_blocks = 0;

	con_clear(0x00aa0000u);
	con_str("GPU", "gmufw: lp from super+1");

	/* GPT header describes its own table. */
	if (ufs_read(1u, 1u, blk) != 0) {
		report("hdr read fail", 0, 0, 0);
	}
	if (rd64(blk) != 0x5452415020494645ull) {
		report("bad gpt magic", (uint32_t)rd64(blk), 0, 0);
	}
	ent_lba = rd64(blk + 0x48);
	ent_count = *(uint32_t *)(blk + 0x50);
	ent_size = *(uint32_t *)(blk + 0x54);
	if (!ent_lba || !ent_count || ent_size < 128 || ent_size > 512) {
		report("gpt fields bad", (uint32_t)ent_lba, ent_count, ent_size);
	}

	{
		uint32_t per_block = 4096u / ent_size;
		uint32_t done = 0;

		while (done < ent_count && !super_lba) {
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
				if (entry_is(e, "super")) {
					super_lba = (uint32_t)rd64(e + 32);
				}
			}
			done += in_block;
		}
	}

	con_hex("super lba", super_lba);
	if (!super_lba) {
		report("no super", 0, 0, 0);
	}

	/* Geometry at super + 1; its metadata_max_size says how big a slot is. */
	if (ufs_read(super_lba + 1u, 1u, blk) != 0) {
		report("geom read fail", super_lba, 0, 0);
	}
	if (*(uint32_t *)blk != 0x616c4467u) {
		report("bad geom magic", *(uint32_t *)blk, 0, 0);
	}
	meta_max = *(uint32_t *)(blk + 0x2c);	/* metadata_max_size */
	con_hex2("geom", "magic", *(uint32_t *)blk, "max", meta_max);

	/* Find the metadata header: scan the blocks after the geometry for its magic. */
	{
		uint32_t off = 0;

		for (off = 2; off < 18; off++) {
			if (ufs_read(super_lba + off, 1u, blk) != 0) {
				report("meta read fail", super_lba, off, 0);
			}
			if (*(const uint32_t *)blk == 0x414C5030u) {
				break;
			}
		}
		if (off >= 18) {
			report("no meta hdr", super_lba, 0, 0);
		}
		con_hex("hdr at super+", off);
		if (ufs_read(super_lba + off, 4u, blk) != 0) {
			report("meta read2 fail", super_lba, off, 0);
		}
	}
	hdr = blk;

	p_off = *(const uint32_t *)(hdr + 0x50);
	p_num = *(const uint32_t *)(hdr + 0x54);
	p_size = *(const uint32_t *)(hdr + 0x58);
	e_off = *(const uint32_t *)(hdr + 0x5c);
	e_num = *(const uint32_t *)(hdr + 0x60);
	e_size = *(const uint32_t *)(hdr + 0x64);
	con_hex2("parts", "off", p_off, "num", p_num);
	con_hex2("exts", "off", e_off, "num", e_num);

	if (!p_num || !e_num || p_size < 36 || e_size < 24) {
		report("table desc bad", p_off, p_num, e_off);
	}

	parts = hdr + *(const uint32_t *)(hdr + 0x08) + p_off;
	exts = hdr + *(const uint32_t *)(hdr + 0x08) + e_off;

	{
		uint32_t i;

		for (i = 0; i < p_num && i < 32; i++) {
			const uint8_t *p = parts + i * p_size;
			const char *nm = (const char *)p;

			if (nm[0] == 'v' && nm[1] == 'e' && nm[2] == 'n' &&
			    nm[3] == 'd' && nm[4] == 'o' && nm[5] == 'r' &&
			    nm[6] == 0) {
				uint32_t first = *(const uint32_t *)(p + 40);
				const uint8_t *ex = exts + first * e_size;

				vend_blocks = (uint32_t)(rd64(ex) / 8u);
				vend_lba = (uint32_t)(rd64(ex + 12) / 8u);
				break;
			}
		}
	}

	con_hex2("vendor", "lba", vend_lba, "blocks", vend_blocks);
	note("vendor ext", vend_lba, vend_blocks, 0);
	if (vend_lba && vend_blocks) {
		static const uint8_t sig[16] = {
			0x01, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00,
			0x00, 0x40, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,
		};
		uint32_t b;

		/* Probe the first chunk on its own, so a failure names the address. */
		note("first read", vend_lba, 0, 0);
		if (ufs_read(vend_lba, 16u, blk) != 0) {
			report("first read fail", vend_lba, 0, 0);
		}
		note("first ok", *(uint32_t *)blk, *(uint32_t *)(blk + 4), 0);

		for (b = 16u; b + 16u <= vend_blocks; b += 16u) {
			uint32_t k;

			if ((b & 0x3fffu) == 0) {
				note("scan MB", b * 4u / 1024u, 0, 0);
			}
			if (ufs_read(vend_lba + b, 16u, blk) != 0) {
				note("read fail at", b, 0, 0);
				break;
			}
			for (k = 0; k + sizeof(sig) <= sizeof(blk); k += 4) {
				unsigned q;
				int ok = 1;

				for (q = 0; q < sizeof(sig); q++) {
					if (blk[k + q] != sig[q]) {
						ok = 0;
					}
				}
				if (ok) {
					if (k >= 0x38u) {
						(void)ufs_write_log(&blk[k - 0x38u],
						    0x10000u);
					}
					report("FOUND fw", vend_lba + b, k, 0);
				}
			}
		}
		report("scanned all", vend_lba, vend_blocks, 0);
	}
	if (!vend_lba || !vend_blocks) {
		static char names[512];
		unsigned n = 0, i;

		for (i = 0; i < p_num && i < 24 && n < 460; i++) {
			const char *nm = (const char *)(parts + i * p_size);
			unsigned j;

			for (j = 0; j < 24 && nm[j] && n < 460; j++) {
				names[n++] = nm[j];
			}
			names[n++] = ' ';
		}
		names[n++] = '\n';
		(void)ufs_write_log(names, n);
		con_str("GPU", "names out");
		{
			register uint64_t x0 __asm__("x0") = 0x84000009ull;

			__asm__ volatile("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
		}
		for (;;) {
			__asm__ volatile("wfi");
		}
	}

	report("ready to scan", vend_lba, vend_blocks, 0);
}
