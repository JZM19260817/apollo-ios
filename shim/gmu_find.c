/*
 * Find the device's own GPU firmware.
 *
 * The GPT gives partition bounds in 512-byte sectors while ufs_read works in 4 KB
 * blocks, so everything from the GPT is divided by 8. That was the reason reading
 * "super first" returned zeros: 0x9e000 sectors is 0x13c00 blocks.
 *
 * With the right start, super's first block holds the lp_metadata geometry and the
 * partition table, which names `vendor` and its extent - so only that range needs to be
 * searched for the firmware's block-table signature.
 */
#include <stdint.h>
#include "console.h"
#include "ufs.h"

int ufs_write_log(const void *buf, unsigned len);
int ufs_read(uint32_t lba, uint32_t count, void *buf);

struct table_desc {
	uint32_t offset;
	uint32_t num_entries;
	uint32_t entry_size;
} __attribute__((packed));

struct metadata_header {
	uint32_t magic;
	uint16_t major_version;
	uint16_t minor_version;
	uint32_t header_size;
	uint8_t header_checksum[32];
	uint32_t tables_size;
	uint8_t tables_checksum[32];
	struct table_desc partitions;
	struct table_desc extents;
	struct table_desc groups;
	struct table_desc block_devices;
} __attribute__((packed));

struct partition {
	char name[36];
	uint32_t attributes;
	uint32_t first_extent_index;
	uint32_t num_extents;
	uint32_t group_index;
} __attribute__((packed));

struct extent {
	uint64_t num_sectors;
	uint32_t target_type;
	uint64_t target_data;
	uint32_t target_source;
} __attribute__((packed));

#define MAGIC_HEADER	0x414C5030u

static uint8_t blk[4096] __attribute__((aligned(4096)));

/* {1, 0x8000, 0x10004000, 0} as little-endian bytes. */
static const uint8_t sig[16] = {
	0x01, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00,
	0x00, 0x40, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,
};

static int
matches(const uint8_t *p)
{
	unsigned i;

	for (i = 0; i < sizeof(sig); i++) {
		if (p[i] != sig[i]) {
			return 0;
		}
	}
	return 1;
}

/* Report through the cache with two values in hex, so one read says everything. */
static void
halt_vals(const char *why, uint32_t a, uint32_t b)
{
	char buf[80];
	unsigned i = 0, k;

	while (why[i] && i < 40) {
		buf[i] = why[i];
		i++;
	}
	buf[i++] = ' ';

	for (k = 0; k < 8; k++) {
		uint32_t v = (a >> (28 - 4 * k)) & 0xfu;

		buf[i++] = (char)(v < 10 ? '0' + v : 'a' + v - 10);
	}
	buf[i++] = ' ';
	for (k = 0; k < 8; k++) {
		uint32_t v = (b >> (28 - 4 * k)) & 0xfu;

		buf[i++] = (char)(v < 10 ? '0' + v : 'a' + v - 10);
	}
	buf[i++] = '\n';
	(void)ufs_write_log(buf, i);
	con_str("GPU", why);
	for (;;) {
		__asm__ volatile("wfi");
	}
}

static void
halt_at(const char *why)
{
	(void)ufs_write_log(why, 40);
	con_str("GPU", why);
	for (;;) {
		__asm__ volatile("wfi");
	}
}

static void
halt(void)
{
	halt_at("halted without a reason");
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

void
test_touch(void)
{
	uint32_t super_lba = 0;
	const struct metadata_header *hdr;
	const struct partition *parts;
	const struct extent *exts;
	uint32_t vend_first = 0, vend_blocks = 0;

	con_clear(0x00aa0000u);
	con_str("GPU", "gmu fw: vendor extent");

	/* GPT entries live in block 2; bounds there are 512-byte sectors. */
	if (ufs_read(2u, 1u, blk) != 0) {
		halt_at("gpt read failed");
	}
	{
		unsigned i;
		const uint8_t *e = blk;

		for (i = 0; i < 32; i++, e += 128) {
			if (entry_is(e, "super")) {
				uint64_t f = 0;
				unsigned k;

				for (k = 0; k < 8; k++) {
					f |= (uint64_t)e[32 + k] << (8 * k);
				}
				super_lba = (uint32_t)(f / 8u);	/* sectors -> 4K */
				break;
			}
		}
	}
	con_hex("super lba", super_lba);
	if (!super_lba) {
		halt_at("super not in gpt");
	}

	/* What is actually at super's first block? */
	if (ufs_read(super_lba, 1u, blk) != 0) {
		halt_at("super head read failed");
	}
	con_hex2("geom", "magic", *(uint32_t *)blk,
	    "w1", *(uint32_t *)(blk + 4));
	con_hex2("geom2", "w2", *(uint32_t *)(blk + 8),
	    "w3", *(uint32_t *)(blk + 12));

	/* Also try the first sector of the partition, not the first block. */
	if (ufs_read(super_lba, 1u, blk) == 0) {
		con_hex("head0", *(uint32_t *)blk);
	}

	/* lp metadata: the header is in the first metadata slot, one block in. */
	if (ufs_read(super_lba + 1u, 4u, blk) != 0) {
		halt_at("metadata read failed");
	}
	hdr = (const struct metadata_header *)blk;
	con_hex2("hdr", "magic", hdr->magic, "size", hdr->header_size);
	if (hdr->magic != MAGIC_HEADER) {
		halt_vals("no lp hdr", *(const uint32_t *)blk,
		    hdr->magic);
	}

	parts = (const struct partition *)(blk + hdr->header_size +
	    hdr->partitions.offset);
	exts = (const struct extent *)(blk + hdr->header_size + hdr->extents.offset);

	{
		unsigned i;

		for (i = 0; i < hdr->partitions.num_entries && i < 24; i++) {
			con_str("part", parts[i].name);
			if (entry_is((const uint8_t *)parts[i].name - 56, "vendor")) {
				/* entry_is expects the GPT layout; compare directly here */
			}
			if (parts[i].name[0] == 'v' && parts[i].name[1] == 'e' &&
			    parts[i].name[2] == 'n' && parts[i].name[3] == 'd' &&
			    parts[i].name[4] == 'o' && parts[i].name[5] == 'r' &&
			    parts[i].name[6] == 0) {
				uint64_t start = exts[parts[i].first_extent_index]
				    .target_data;
				uint64_t len = exts[parts[i].first_extent_index]
				    .num_sectors;

				vend_first = (uint32_t)(start / 8u);
				vend_blocks = (uint32_t)(len / 8u);
				break;
			}
		}
	}

	con_hex2("vendor", "lba", vend_first, "blocks", vend_blocks);
	if (!vend_first || !vend_blocks) {
		halt_at("vendor not found");
	}

	{
		uint32_t b;

		for (b = 0; b < vend_blocks; b += 16u) {
			uint32_t k;

			if (ufs_read(vend_first + b, 16u, blk) != 0) {
				con_hex("read fail", b);
				break;
			}
			for (k = 0; k + sizeof(sig) <= sizeof(blk); k += 4) {
				if (matches(&blk[k])) {
					con_hex2("found", "lba", vend_first + b,
					    "off", k);
					if (k >= 0x38u) {
						(void)ufs_write_log(
						    &blk[k - 0x38u], 0x10000u);
					}
					halt();
				}
			}
			if ((b & 0x3FFFu) == 0) {
				con_hex("scanned KB", b * 4u);
			}
		}
	}

	halt_at("firmware not found in vendor");
}
