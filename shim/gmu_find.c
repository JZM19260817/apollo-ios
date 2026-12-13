/*
 * Find the device's own GPU firmware.
 *
 * What this build encodes, all of it established on the phone:
 *
 *   - ufs_read addresses the same 4 KB blocks as the GPT's first_lba values. Reading
 *     block 1 returns "EFI PART" and block 2 the GPT entries, and the log writer puts
 *     cache at block 0x2e000 which Android then reads from by-name/cache.
 *   - the lp_md geometry is at super + 1 block: super's first block reads as zeros but
 *     the next one starts with magic 0x616c4467 and struct_size 0x34.
 *   - the metadata header (0x414c5030) follows, and its partition table lists
 *     system, vendor, product, odm and system_ext.
 *   - the extent structure is packed: num_sectors at 0, target_type at 8,
 *     target_data at 12. Using 8 for target_data silently gives the wrong offset.
 *
 * The search reads one 4 KB block at a time - the fewest moving parts per SCSI
 * transfer - retries a failure three times, and leaves a note in the cache every 4 MB so
 * a run that dies still says how far it got. On a match it writes the 4 KB containing the
 * firmware header to the cache and stops.
 */
#include <stdint.h>
#include "console.h"
#include "ufs.h"

int ufs_write_log(const void *buf, unsigned len);
int ufs_read(uint32_t lba, uint32_t count, void *buf);

static uint8_t blk[4096] __attribute__((aligned(4096)));

/* The firmware's fourth block-table entry: {1, 0x8000, 0x10004000, 0}. */
static const uint8_t sig[16] = {
	0x01, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00,
	0x00, 0x40, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,
};

static void
mkhex(char *out, uint32_t v)
{
	unsigned i;

	for (i = 0; i < 8; i++) {
		uint32_t d = (v >> (28 - 4 * i)) & 0xfu;

		out[i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
	}
}

/* Leave a line in the cache without stopping. */
static void
note(const char *why, uint32_t a, uint32_t b, uint32_t c)
{
	char buf[64];
	unsigned i = 0;

	while (why[i] && i < 20) {
		buf[i] = why[i];
		i++;
	}
	buf[i++] = ' ';
	mkhex(&buf[i], a);
	i += 8;
	buf[i++] = ' ';
	mkhex(&buf[i], b);
	i += 8;
	buf[i++] = ' ';
	mkhex(&buf[i], c);
	i += 8;
	buf[i++] = '\n';
	(void)ufs_write_log(buf, i);
}

/* Leave a line and reset for another run. */
static void
report(const char *why, uint32_t a, uint32_t b, uint32_t c)
{
	note(why, a, b, c);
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

/* GPT entry names are UTF-16LE; compare against an ASCII name. */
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

/* One block read with retries. */
static int
read_block(uint32_t lba)
{
	int tries;

	for (tries = 0; tries < 3; tries++) {
		if (ufs_read(lba, 1u, blk) == 0) {
			return 0;
		}
	}
	return -1;
}

void
test_touch(void)
{
	uint64_t ent_lba;
	uint32_t ent_count, ent_size;
	uint32_t super_lba = 0;
	const uint8_t *hdr;
	uint32_t hdr_size, p_off, p_num, p_size, e_off, e_size;
	uint32_t vend_lba = 0, vend_blocks = 0;

	con_clear(0x00aa0000u);
	con_str("GPU", "gmufw: vendor scan");

	/* --- GPT: the header says where its own table is. --- */
	if (read_block(1u) != 0) {
		report("gpt hdr fail", 0, 0, 0);
	}
	if (rd64(blk) != 0x5452415020494645ull) {
		report("gpt magic bad", (uint32_t)rd64(blk), 0, 0);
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
			if (read_block((uint32_t)ent_lba + (done / per_block))
			    != 0) {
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
	note("super lba", super_lba, 0, 0);
	if (!super_lba) {
		report("no super entry", 0, 0, 0);
	}

	/* --- geometry one block into super --- */
	if (read_block(super_lba + 1u) != 0) {
		report("geom read fail", super_lba, 0, 0);
	}
	if (*(uint32_t *)blk != 0x616c4467u) {
		report("geom magic bad", *(uint32_t *)blk, 0, 0);
	}

	/* --- find the metadata header in the blocks after it --- */
	{
		uint32_t off;

		for (off = 2; off < 18; off++) {
			if (read_block(super_lba + off) != 0) {
				break;
			}
			if (*(uint32_t *)blk == 0x414C5030u) {
				break;
			}
		}
		if (off >= 18) {
			report("no meta hdr", super_lba, 0, 0);
		}
		hdr = blk;
		hdr_size = *(const uint32_t *)(hdr + 0x08);
		note("hdr at", off, *(const uint32_t *)hdr, hdr_size);
	}

	/* --- partition and extent tables --- */
	p_off = *(const uint32_t *)(hdr + 0x50);
	p_num = *(const uint32_t *)(hdr + 0x54);
	p_size = *(const uint32_t *)(hdr + 0x58);
	e_off = *(const uint32_t *)(hdr + 0x5c);
	e_size = *(const uint32_t *)(hdr + 0x60);
	note("tables", p_num, p_size, e_off);

	if (!p_num || p_size < 36 || e_size < 24) {
		report("tables bad", p_num, p_size, e_size);
	}

	{
		const uint8_t *parts = hdr + hdr_size + p_off;
		const uint8_t *exts = hdr + hdr_size + e_off;
		uint32_t i;

		for (i = 0; i < p_num && i < 32; i++) {
			const char *nm = (const char *)(parts + i * p_size);

			if (nm[0] == 'v' && nm[1] == 'e' && nm[2] == 'n' &&
			    nm[3] == 'd' && nm[4] == 'o' && nm[5] == 'r' &&
			    nm[6] == 0) {
				const uint8_t *ex;
				uint32_t first;

				first = *(const uint32_t *)(parts + i * p_size + 40);
				ex = exts + first * e_size;
				vend_blocks = (uint32_t)(rd64(ex) / 8u);
				vend_lba = (uint32_t)(rd64(ex + 12) / 8u);
				break;
			}
		}
	}

	note("vendor", vend_lba, vend_blocks, 0);
	if (!vend_lba || !vend_blocks) {
		report("no vendor", 0, 0, 0);
	}

	/* --- read the vendor image 4 KB at a time --- */
	{
		uint32_t b;

		for (b = 0; b < vend_blocks; b++) {
			uint32_t k;

			if ((b & 0x3ffu) == 0) {
				note("scan MB", b / 256u, vend_lba + b, 0);
			}
			if (read_block(vend_lba + b) != 0) {
				report("read fail at", b, vend_lba + b, 0);
			}
			for (k = 0; k + sizeof(sig) <= 4096u; k += 4) {
				unsigned q;
				int ok = 1;

				for (q = 0; q < sizeof(sig); q++) {
					if (blk[k + q] != sig[q]) {
						ok = 0;
						break;
					}
				}
				if (ok) {
					if (k >= 0x38u) {
						(void)ufs_write_log(&blk[k - 0x38u],
						    4096u);
					}
					report("FOUND fw", vend_lba + b, k, 0);
				}
			}
		}
	}

	report("scan done", vend_lba, vend_blocks, 0);
}
