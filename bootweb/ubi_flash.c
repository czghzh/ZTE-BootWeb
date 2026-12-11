/* SPDX-License-Identifier: GPL-2.0 */
#include "hw.h"

#define UBI_EC_MAGIC		0x55424923U /* "UBI#" */
#define UBI_VID_MAGIC		0x55424921U /* "UBI!" */
#define UBI_LAYOUT_VOL_ID	0x7fffefffU
#define UBI_LEB_SIZE		(NAND_BLOCK_SIZE - 2U * NAND_PAGE_SIZE) /* 126976 */
#define UBI_VTBL_RECS		128U
#define UBI_VTBL_REC_SZ		172U
#define UBI_VID_DYNAMIC		1U
#define UBI_VTBL_AUTORESIZE	0x01U

#define FDT_MAGIC		0xd00dfeedU
#define FDT_BEGIN_NODE		1U
#define FDT_END_NODE		2U
#define FDT_PROP		3U
#define FDT_NOP			4U
#define FDT_END			9U

#define UBI_PART_FRONT_BLKS	MTD8_K2_NR_BLKS /* 384 (legacy mtd8 range) */
#define UBI_PART_MIN_GOOD	1500U

static int find_state_block(uint32_t *blk_out)
{
	int b;
	/* Use the last good block of mtd6 (normally block 51 @ 0x660000) */
	for (b = (int)(MTD6_MW_START_BLK + MTD6_MW_NR_BLKS - 1);
	     b >= (int)MTD6_MW_START_BLK + 4; b--) {
		if (!nand_block_is_bad((uint32_t)b)) {
			*blk_out = (uint32_t)b;
			return 0;
		}
	}
	return -1;
}

int zxbw_load_state(struct zxbw_state *st)
{
	static uint8_t pg[NAND_PAGE_SIZE];
	uint32_t blk = 0;

	bw_memset(st, 0, sizeof(*st));
	st->magic = ZXBW_STATE_MAGIC;
	st->version = ZXBW_STATE_VERSION;
	st->mode = ZXBW_MODE_OWRT;

	if (find_state_block(&blk) != 0)
		return -1;
	if (nand_read_page(blk, 0, pg) != 0)
		return -1;

	{
		const struct zxbw_state *disk = (const struct zxbw_state *)pg;
		uint32_t calc;
		if (disk->magic != ZXBW_STATE_MAGIC || disk->version != ZXBW_STATE_VERSION)
			return -1;
		calc = crc32_ieee(disk, offsetof(struct zxbw_state, crc32));
		if (calc != disk->crc32)
			return -1;
		bw_memcpy(st, disk, sizeof(*st));
		if (st->mode > ZXBW_MODE_BOOTWEB)
			st->mode = ZXBW_MODE_OWRT;
	}
	return 0;
}

int zxbw_save_state(const struct zxbw_state *st_in)
{
	static uint8_t pg[NAND_PAGE_SIZE];
	struct zxbw_state st;
	uint32_t blk = 0;

	if (find_state_block(&blk) != 0)
		return -1;

	bw_memcpy(&st, st_in, sizeof(st));
	st.magic = ZXBW_STATE_MAGIC;
	st.version = ZXBW_STATE_VERSION;
	st.crc32 = crc32_ieee(&st, offsetof(struct zxbw_state, crc32));

	bw_memset(pg, 0xff, sizeof(pg));
	bw_memcpy(pg, &st, sizeof(st));

	if (nand_erase_block(blk) != 0)
		return -1;
	if (nand_write_page(blk, 0, pg) != 0)
		return -1;

	/* Read back verify */
	bw_memset(pg, 0, sizeof(pg));
	if (nand_read_page(blk, 0, pg) != 0)
		return -1;
	if (bw_memcmp(pg, &st, sizeof(st)) != 0)
		return -1;
	return 0;
}

static int parse_hex_byte(const char *s, uint8_t *out)
{
	int i;
	uint8_t v = 0;
	for (i = 0; i < 2; i++) {
		char c = s[i];
		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= (uint8_t)(c - '0');
		else if (c >= 'a' && c <= 'f')
			v |= (uint8_t)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F')
			v |= (uint8_t)(c - 'A' + 10);
		else
			return -1;
	}
	*out = v;
	return 0;
}

static int read_uboot_ethaddr(uint8_t mac[6])
{
	static uint8_t env_pg[NAND_PAGE_SIZE];
	uint32_t env_blk = MTD1_UBOOT_START_BLK + 5U; /* mtd1 + 0xA0000 */
	uint32_t pg;
	int i;

	/* Scan first 4 pages of U-Boot env block for "ethaddr=xx:xx:xx:xx:xx:xx" */
	for (pg = 0; pg < 4; pg++) {
		if (nand_read_page(env_blk, pg, env_pg) != 0)
			break;
		for (i = 0; i + 25 < (int)NAND_PAGE_SIZE; i++) {
			if ((i == 0 || env_pg[i - 1] == 0) &&
			    bw_memcmp(&env_pg[i], "ethaddr=", 8) == 0) {
				const char *m = (const char *)&env_pg[i + 8];
				int k, ok = 1;
				for (k = 0; k < 6; k++) {
					if (parse_hex_byte(m + k * 3, &mac[k]) != 0) {
						ok = 0;
						break;
					}
					if (k < 5 && m[k * 3 + 2] != ':') {
						ok = 0;
						break;
					}
				}
				if (ok && (mac[0] & 1U) == 0)
					return 0;
			}
		}
	}
	return -1;
}

void zxbw_get_identity(uint8_t mac[6], char sn[32])
{
	struct zxbw_state st;

	if (zxbw_load_state(&st) == 0 && st.mac_valid) {
		bw_memcpy(mac, st.mac, 6);
	} else if (read_uboot_ethaddr(mac) != 0) {
		mac[0] = 0x02; mac[1] = 0x76; mac[2] = 0x10;
		mac[3] = 0x00; mac[4] = 0x00; mac[5] = 0x01;
	}

	if (st.sn[0]) {
		bw_strlcpy(sn, st.sn, 32);
	} else {
		bw_strlcpy(sn, hw_is_f7610m0() ? "ZTE-F7610M0" : "ZTE-F7610U", 32);
	}
}

static int parse_ec_hdr(const uint8_t *ec, uint64_t *ec_out, uint32_t *seq_out)
{
	uint32_t magic = be32_r(ec + 0);
	uint8_t ver = ec[4];
	uint32_t vid_off = be32_r(ec + 16);
	uint32_t data_off = be32_r(ec + 20);
	uint32_t crc = be32_r(ec + 60);

	if (magic != UBI_EC_MAGIC || ver != 1)
		return -1;
	if (vid_off != NAND_PAGE_SIZE || data_off != 2U * NAND_PAGE_SIZE)
		return -1;
	if (crc32_ubi_raw(0xffffffffU, ec, 60) != crc)
		return -1;

	if (ec_out)
		*ec_out = ((uint64_t)be32_r(ec + 8) << 32) | be32_r(ec + 12);
	if (seq_out)
		*seq_out = be32_r(ec + 24);
	return 0;
}

static int parse_vid_hdr(const uint8_t *vid, uint32_t *vol_id, uint32_t *lnum,
			 uint8_t *vol_type, uint8_t *copy_flag,
			 uint32_t *data_size, uint32_t *data_crc, uint64_t *sqnum)
{
	uint32_t magic = be32_r(vid + 0);
	uint8_t ver = vid[4];
	uint32_t crc = be32_r(vid + 60);

	if (magic != UBI_VID_MAGIC || ver != 1)
		return -1;
	if (crc32_ubi_raw(0xffffffffU, vid, 60) != crc)
		return -1;

	*vol_type = vid[5];
	*copy_flag = vid[6];
	*vol_id = be32_r(vid + 8);
	*lnum = be32_r(vid + 12);
	*data_size = be32_r(vid + 20);
	*data_crc = be32_r(vid + 32);
	*sqnum = ((uint64_t)be32_r(vid + 40) << 32) | be32_r(vid + 44);
	return 0;
}

static int find_kernel_vol_from_vtbl(const uint8_t *vtbl, uint32_t *vol_id_out)
{
	uint32_t i;
	for (i = 0; i < UBI_VTBL_RECS; i++) {
		const uint8_t *rec = vtbl + i * UBI_VTBL_REC_SZ;
		uint32_t crc = be32_r(rec + 168);
		uint32_t res_pebs = be32_r(rec + 0);
		uint16_t nlen = be16_r(rec + 14);
		if (crc32_ubi_raw(0xffffffffU, rec, 168) != crc)
			continue;
		if (res_pebs == 0 || nlen == 0 || nlen > 127)
			continue;
		if (nlen == 6 && bw_memcmp(rec + 16, "kernel", 6) == 0) {
			*vol_id_out = i;
			return 0;
		}
	}
	return -1;
}

/* ---------- Bad-block cache & 1612-block UBI scanner ---------- */
static uint8_t s_bad_inited;
static uint8_t s_bad_blk[UBI_PART_NR_BLKS];

static uint16_t g_k_peb[UBI_PART_NR_BLKS];
static uint64_t g_k_sq[UBI_PART_NR_BLKS];

static uint32_t g_vid_vol[UBI_PART_NR_BLKS];
static uint32_t g_vid_lnum[UBI_PART_NR_BLKS];
static uint64_t g_vid_sq[UBI_PART_NR_BLKS];

struct ubi_status_cache {
	int valid;
	int ubi_ready;
	int fw_ok;
	uint32_t bad_cnt;
	uint32_t kernel_bytes;
	uint32_t avg_ec;
	uint32_t active_seq;
};
static struct ubi_status_cache s_ubi_cache;

static int is_part_block_bad(uint32_t idx)
{
	if (!s_bad_inited) {
		uint32_t i;
		for (i = 0; i < UBI_PART_NR_BLKS; i++)
			s_bad_blk[i] = nand_block_is_bad(UBI_PART_START_BLK + i) ? 1U : 0U;
		s_bad_inited = 1;
	}
	return s_bad_blk[idx] ? 1 : 0;
}

void ubi_invalidate_cache(void)
{
	s_ubi_cache.valid = 0;
}

static int scan_ubi_kernel_fast(uint32_t *k_vol_out, uint32_t *k_lebs_out)
{
	static uint8_t pg[NAND_PAGE_SIZE];
	uint32_t i;
	uint16_t vtbl_peb[2] = { 0xffff, 0xffff };
	uint64_t vtbl_sq[2] = { 0, 0 };
	uint32_t k_vol = 0;

	for (i = 0; i < UBI_PART_NR_BLKS; i++) {
		g_k_peb[i] = 0xffff;
		g_k_sq[i] = 0;
		g_vid_vol[i] = 0xffffffffU;
	}

	/* Single-pass scan: read VID header (page 1) across all good blocks */
	for (i = 0; i < UBI_PART_NR_BLKS; i++) {
		uint32_t blk = UBI_PART_START_BLK + i;
		uint32_t vid_vol = 0, lnum = 0, dsz = 0, dcrc = 0;
		uint8_t vtype = 0, cflag = 0;
		uint64_t sq = 0;

		if (is_part_block_bad(i))
			continue;
		{
			int rr;
			for (rr = 0; rr < 3; rr++) {
				if (nand_read_page(blk, 1, pg) == 0)
					break;
				udelay(1000);
			}
			if (rr == 3)
				continue;
		}
		if (parse_vid_hdr(pg, &vid_vol, &lnum, &vtype, &cflag,
				  &dsz, &dcrc, &sq) != 0)
			continue;

		g_vid_vol[i] = vid_vol;
		g_vid_lnum[i] = lnum;
		g_vid_sq[i] = sq;

		if (vid_vol == UBI_LAYOUT_VOL_ID && lnum < 2) {
			if (vtbl_peb[lnum] == 0xffff || sq > vtbl_sq[lnum]) {
				vtbl_peb[lnum] = (uint16_t)blk;
				vtbl_sq[lnum] = sq;
			}
		}
	}

	/* Read vtbl from LEB 0 or LEB 1 (fits in 11 pages: 128*172 = 22016 B) */
	{
		static uint8_t vtbl_buf[11 * NAND_PAGE_SIZE];
		int v_ok = 0;
		for (i = 0; i < 2; i++) {
			uint32_t p;
			if (vtbl_peb[i] == 0xffff)
				continue;
			v_ok = 1;
			for (p = 0; p < 11; p++) {
				if (nand_read_page(vtbl_peb[i], 2 + p,
						   vtbl_buf + p * NAND_PAGE_SIZE) != 0) {
					v_ok = 0;
					break;
				}
			}
			if (v_ok && find_kernel_vol_from_vtbl(vtbl_buf, &k_vol) == 0)
				break;
			v_ok = 0;
		}
		if (!v_ok) {
			/* Fallback: a stale or partial layout-VID PEB may have won
			 * the sqnum tie-break while holding an incomplete VTBL
			 * payload.  Try every block that advertises a layout VID. */
			for (i = 0; i < UBI_PART_NR_BLKS && !v_ok; i++) {
				uint32_t p;
				if (g_vid_vol[i] != UBI_LAYOUT_VOL_ID ||
				    g_vid_lnum[i] >= 2)
					continue;
				v_ok = 1;
				for (p = 0; p < 11; p++) {
					if (nand_read_page(UBI_PART_START_BLK + i,
							   2 + p,
							   vtbl_buf + p * NAND_PAGE_SIZE) != 0) {
						v_ok = 0;
						break;
					}
				}
				if (v_ok && find_kernel_vol_from_vtbl(vtbl_buf, &k_vol) != 0)
					v_ok = 0;
			}
		}
		if (!v_ok)
			return -1;
	}

	/* Resolve k_vol PEB map entirely in memory from single-pass cache */
	{
		uint32_t max_lnum = 0;
		int any = 0;
		for (i = 0; i < UBI_PART_NR_BLKS; i++) {
			uint32_t lnum;
			uint64_t sq;
			if (g_vid_vol[i] != k_vol)
				continue;
			lnum = g_vid_lnum[i];
			sq = g_vid_sq[i];
			if (lnum >= UBI_PART_NR_BLKS)
				continue;
			if (g_k_peb[lnum] == 0xffff || sq > g_k_sq[lnum]) {
				g_k_peb[lnum] = (uint16_t)(UBI_PART_START_BLK + i);
				g_k_sq[lnum] = sq;
				if (!any || lnum + 1 > max_lnum)
					max_lnum = lnum + 1;
				any = 1;
			}
		}
		if (!any)
			return -1;
		/* Stale PEBs from an older flash can win the sqnum tie-break
		 * while their data pages are shifted.  For the first kernel LEB
		 * prefer a copy whose payload really starts with a FIT header. */
		if (g_k_peb[0] != 0xffff) {
			static uint8_t chk[NAND_PAGE_SIZE];
			uint32_t best = 0xffff, j;
			uint64_t best_sq = 0;
			int fit_ok = 0;
			for (j = 0; j < UBI_PART_NR_BLKS; j++) {
				uint32_t blk2;
				if (g_vid_vol[j] != k_vol || g_vid_lnum[j] != 0)
					continue;
				blk2 = UBI_PART_START_BLK + j;
				if (nand_read_page(blk2, 2, chk) != 0 ||
				    be32_r(chk) != FDT_MAGIC)
					continue;
				if (!fit_ok || g_vid_sq[j] > best_sq) {
					best = (uint16_t)blk2;
					best_sq = g_vid_sq[j];
					fit_ok = 1;
				}
			}
			if (fit_ok)
				g_k_peb[0] = best;
		}
		if (k_vol_out)
			*k_vol_out = k_vol;
		if (k_lebs_out)
			*k_lebs_out = max_lnum;
	}
	return 0;
}

static int verify_kernel_fit_header(uint32_t *kernel_bytes_out)
{
	static uint8_t pg[NAND_PAGE_SIZE];
	uint32_t k_vol = 0, k_lebs = 0, total_sz;
	int attempt;

	if (kernel_bytes_out)
		*kernel_bytes_out = 0;
	/* A cold NAND may return one bad read right after power-up; retry a
	 * few times before declaring the kernel volume invalid. */
	for (attempt = 0; attempt < 3; attempt++) {
		if (scan_ubi_kernel_fast(&k_vol, &k_lebs) == 0 &&
		    g_k_peb[0] != 0xffff &&
		    nand_read_page(g_k_peb[0], 2, pg) == 0 &&
		    be32_r(pg) == FDT_MAGIC) {
			total_sz = be32_r(pg + 4);
			if (total_sz >= 64 && total_sz <= FIT_MAX_SIZE &&
			    (total_sz + UBI_LEB_SIZE - 1U) / UBI_LEB_SIZE <= k_lebs) {
				if (kernel_bytes_out)
					*kernel_bytes_out = total_sz;
				return 0;
			}
		}
		udelay(3000);
	}
	return -1;
}

void ubi_get_status(int *ubi_ready, int *fw_ok, uint32_t *bad_cnt,
		    uint32_t *kernel_bytes, uint32_t *avg_ec)
{
	if (!s_ubi_cache.valid) {
		static uint8_t pg[NAND_PAGE_SIZE];
		static uint32_t ec_seq[UBI_PART_NR_BLKS];
		static uint8_t ec_ok[UBI_PART_NR_BLKS];
		uint32_t i, bad = 0, good = 0, front_good = 0, rear_good = 0;
		uint32_t ec_valid = 0;
		uint64_t ec_sum = 0;
		uint32_t cands[8];
		uint32_t cand_cnt[8];
		uint32_t ncand = 0, best_seq = 0, best_hits = 0;
		uint32_t front_match = 0, rear_match = 0;
		int ready = 0, f_ok = 0;
		uint32_t kbytes = 0;

		bw_memset(ec_ok, 0, sizeof(ec_ok));
		bw_memset(cands, 0, sizeof(cands));
		bw_memset(cand_cnt, 0, sizeof(cand_cnt));

		for (i = 0; i < UBI_PART_NR_BLKS; i++) {
			uint32_t blk = UBI_PART_START_BLK + i;
			uint64_t ec_val = 0;
			uint32_t seq = 0;

			if (is_part_block_bad(i)) {
				bad++;
				continue;
			}
			good++;
			if (i < UBI_PART_FRONT_BLKS)
				front_good++;
			else
				rear_good++;

			if (nand_read_page(blk, 0, pg) != 0)
				continue;
			if (parse_ec_hdr(pg, &ec_val, &seq) != 0)
				continue;

			ec_ok[i] = 1U;
			ec_seq[i] = seq;
			ec_sum += ec_val;
			ec_valid++;

			{
				uint32_t c;
				int found = 0;
				for (c = 0; c < ncand; c++) {
					if (cands[c] == seq) {
						cand_cnt[c]++;
						found = 1;
						break;
					}
				}
				if (!found && ncand < 8U) {
					cands[ncand] = seq;
					cand_cnt[ncand] = 1U;
					ncand++;
				}
			}
		}

		for (i = 0; i < ncand; i++) {
			if (cand_cnt[i] > best_hits) {
				best_hits = cand_cnt[i];
				best_seq = cands[i];
			}
		}

		if (best_hits > 0 && best_seq != 0) {
			for (i = 0; i < UBI_PART_NR_BLKS; i++) {
				if (!ec_ok[i] || ec_seq[i] != best_seq)
					continue;
				if (i < UBI_PART_FRONT_BLKS)
					front_match++;
				else
					rear_match++;
			}
			if (good >= UBI_PART_MIN_GOOD &&
			    front_good > 0 && rear_good > 0 &&
			    front_match + 1U >= front_good &&
			    rear_match + 1U >= rear_good &&
			    front_match + rear_match + 2U >= good) {
				ready = 1;
			}
		}

		if (ready && verify_kernel_fit_header(&kbytes) == 0)
			f_ok = 1;

		s_ubi_cache.ubi_ready = ready;
		s_ubi_cache.fw_ok = f_ok;
		s_ubi_cache.bad_cnt = bad;
		s_ubi_cache.kernel_bytes = kbytes;
		s_ubi_cache.avg_ec = ec_valid ? (uint32_t)(ec_sum / ec_valid) : 1U;
		s_ubi_cache.active_seq = ready ? best_seq : 0U;
		s_ubi_cache.valid = 1;
	}

	if (ubi_ready)
		*ubi_ready = s_ubi_cache.ubi_ready;
	if (fw_ok)
		*fw_ok = s_ubi_cache.fw_ok;
	if (bad_cnt)
		*bad_cnt = s_ubi_cache.bad_cnt;
	if (kernel_bytes)
		*kernel_bytes = s_ubi_cache.kernel_bytes;
	if (avg_ec)
		*avg_ec = s_ubi_cache.avg_ec;
}

static int fdt_next_token(const uint8_t *dtb, uint32_t struct_end,
			  uint32_t strings_off, uint32_t strings_sz,
			  uint32_t *pos_io, uint32_t *tok_out,
			  const char **str_out, uint32_t *prop_len_out,
			  uint32_t *prop_val_off);

/* Walk the FIT, find the kernel image data and its crc32 hash value, and
 * compare them.  u-boot runs exactly this check in bootm; doing it here
 * tells us whether BootWeb loaded the kernel image intact. */
static int fit_kernel_crc_check(uintptr_t fit_addr, uint32_t fit_len,
				uint32_t *calc_out, uint32_t *stored_out,
				uint32_t *len_out)
{
	const uint8_t *fit = (const uint8_t *)fit_addr;
	uint32_t totalsize, struct_off, strings_off, strings_sz, struct_sz;
	uint32_t struct_end, pos, depth = 0;
	int in_images = 0, in_img = 0, in_hash = 0, have_crc = 0, have_val = 0;
	uint32_t data_off = 0, data_len = 0, stored = 0;

	if (fit_len < 40U || be32_r(fit) != FDT_MAGIC)
		return -1;
	totalsize = be32_r(fit + 4U);
	struct_off = be32_r(fit + 8U);
	strings_off = be32_r(fit + 12U);
	strings_sz = be32_r(fit + 32U);
	struct_sz = be32_r(fit + 36U);
	if (totalsize > fit_len || struct_off < 40U || struct_off > totalsize ||
	    struct_sz > totalsize - struct_off || strings_off > totalsize ||
	    strings_sz > totalsize - strings_off)
		return -1;
	struct_end = struct_off + struct_sz;
	pos = struct_off;
	while (pos < struct_end) {
		uint32_t tok = 0, plen = 0, pval_off = 0;
		const char *sname = NULL;

		if (fdt_next_token(fit, struct_end, strings_off, strings_sz,
				   &pos, &tok, &sname, &plen, &pval_off) != 0)
			break;
		if (tok == FDT_END)
			break;
		if (tok == FDT_BEGIN_NODE) {
			depth++;
			if (depth == 2 && bw_strcmp(sname, "images") == 0) {
				in_images = 1;
			} else if (in_images && depth == 3) {
				in_img = (bw_strncmp(sname, "kernel", 6) == 0);
				in_hash = 0;
			} else if (in_img && depth == 4 &&
				   bw_strncmp(sname, "hash", 4) == 0) {
				in_hash = 1;
				have_crc = 0;
			}
		} else if (tok == FDT_PROP) {
			if (in_img && depth == 3 && bw_strcmp(sname, "data") == 0) {
				data_off = pval_off;
				data_len = plen;
			} else if (in_hash && depth == 4) {
				if (bw_strcmp(sname, "algo") == 0 && plen >= 5U &&
				    bw_strcmp((const char *)(fit + pval_off), "crc32") == 0)
					have_crc = 1;
				else if (bw_strcmp(sname, "value") == 0 && plen == 4U &&
					 have_crc) {
					stored = be32_r(fit + pval_off);
					have_val = 1;
				}
			}
		} else if (tok == FDT_END_NODE) {
			if (depth == 4 && in_hash)
				in_hash = 0;
			else if (depth == 3 && in_img)
				in_img = 0;
			else if (depth == 2 && in_images)
				in_images = 0;
			if (depth > 0)
				depth--;
		}
	}
	if (!have_crc || !have_val || data_len == 0)
		return -1;
	*calc_out = crc32_ieee(fit + data_off, data_len);
	*stored_out = stored;
	*len_out = data_len;
	return 0;
}

int ubi_kernel_diag(char *buf, size_t sz)
{
	static uint8_t pg[NAND_PAGE_SIZE];
	uint32_t k_vol = 0, k_lebs = 0, i;
	int rc, ready = 0, fw = 0;
	uint32_t bad = 0, kb = 0, avg = 0;
	size_t n = 0;

	if (!buf || sz < 64)
		return -1;
	buf[0] = '\0';

#define DIAG_ADD(...) do { \
	if (n + 1U < sz) { \
		int _r = bsnprintf(buf + n, sz - n, __VA_ARGS__); \
		if (_r > 0) \
			n += (size_t)_r; \
		if (n >= sz) \
			n = sz - 1U; \
	} \
} while (0)

	rc = scan_ubi_kernel_fast(&k_vol, &k_lebs);
	DIAG_ADD("scan=%d kvol=%u klebs=%u\n", rc, k_vol, k_lebs);
	for (i = 0; i < 6U; i++)
		DIAG_ADD("peb%u=%u ", i, g_k_peb[i]);
	DIAG_ADD("\n");
	for (i = 0; i < 4U; i++) {
		uint32_t v = 0, l = 0, d = 0, dc = 0;
		uint8_t t = 0, c = 0;
		uint64_t s = 0;
		if (nand_read_page(UBI_PART_START_BLK + i, 1, pg) == 0) {
			DIAG_ADD("v%u=%02x%02x%02x%02x %02x%02x%02x%02x rc=%d\n",
				 i, pg[0], pg[1], pg[2], pg[3],
				 pg[4], pg[5], pg[6], pg[7],
				 parse_vid_hdr(pg, &v, &l, &t, &c, &d, &dc, &s));
		} else {
			DIAG_ADD("v%u read fail\n", i);
		}
	}
	for (i = 0; i < 3U; i++) {
		uint64_t e2 = 0;
		uint32_t s2 = 0;
		if (nand_read_page(UBI_PART_START_BLK + i, 0, pg) == 0 &&
		    parse_ec_hdr(pg, &e2, &s2) == 0)
			DIAG_ADD("iseq%u=%08x ", i, s2);
	}
	DIAG_ADD("\n");
	if (rc == 0 && g_k_peb[0] != 0xffff) {
		if (nand_read_page(g_k_peb[0], 2, pg) == 0) {
			DIAG_ADD("magic=%08x sz=%u\n", be32_r(pg), be32_r(pg + 4));
			DIAG_ADD("p2=%02x%02x%02x%02x %02x%02x%02x%02x\n",
				 pg[0], pg[1], pg[2], pg[3],
				 pg[4], pg[5], pg[6], pg[7]);
			{
				uint32_t v2 = 0, l2 = 0, d2 = 0, dc2 = 0;
				uint8_t t2 = 0, c2 = 0;
				uint64_t sq2 = 0;
				if (nand_read_page(g_k_peb[0], 1, pg) == 0 &&
				    parse_vid_hdr(pg, &v2, &l2, &t2, &c2,
						  &d2, &dc2, &sq2) == 0)
					DIAG_ADD("vsq=%llu\n",
						 (unsigned long long)sq2);
			}
			{
				uint64_t e3 = 0;
				uint32_t s3 = 0;
				if (nand_read_page(g_k_peb[0], 0, pg) == 0)
					DIAG_ADD("k0p0=%02x%02x%02x%02x ecrc=%d iseq=%08x\n",
						 pg[0], pg[1], pg[2], pg[3],
						 parse_ec_hdr(pg, &e3, &s3), s3);
			}
			{
				uint32_t m1 = 0, m3 = 0, m2b = 0;
				if (nand_read_page(g_k_peb[0], 1, pg) == 0)
					m1 = be32_r(pg);
				if (nand_read_page(g_k_peb[0], 3, pg) == 0)
					m3 = be32_r(pg);
				if (nand_read_page(g_k_peb[0], 2, pg) == 0)
					m2b = be32_r(pg);
				DIAG_ADD("p1=%08x p2b=%08x p3=%08x\n", m1, m2b, m3);
			}
		} else {
			DIAG_ADD("p2 read fail\n");
		}
	}
	ubi_get_status(&ready, &fw, &bad, &kb, &avg);
	DIAG_ADD("ready=%d fw=%d bad=%u kb=%u avg=%u seq=%08x\n",
		 ready, fw, bad, kb, avg, s_ubi_cache.active_seq);
	DIAG_ADD("kfit=%u\n", g_k_peb[0]);
	{
		uint32_t fsz = 0, cc = 0, ss = 0, ll = 0;
		int lr = mtd8_load_fit_to_ram(0x8c000000UL, &fsz);
		DIAG_ADD("fitload=%d", lr);
		if (lr == 0) {
			DIAG_ADD(" sz=%u", fsz);
			if (fit_kernel_crc_check(0x8c000000UL, fsz, &cc, &ss, &ll) == 0)
				DIAG_ADD(" fitcrc=%s calc=%08x stored=%08x len=%u",
					 cc == ss ? "OK" : "BAD", cc, ss, ll);
			else
				DIAG_ADD(" fitcrc=parsefail");
		}
		DIAG_ADD("\n");
	}
	{
		static uint8_t envb[NAND_BLOCK_SIZE];
		uint32_t eb = MTD1_ENV_START_BLK, ep;
		int envok = 0, envroot = 0, envold = 0;
		char bc[96];
		int bi = 0;

		if (nand_block_is_bad(eb) && !nand_block_is_bad(eb + 1U))
			eb++;
		for (ep = 0; ep < NAND_PAGES_PER_BLK; ep++) {
			if (nand_read_page(eb, ep, envb + ep * NAND_PAGE_SIZE) != 0)
				break;
		}
		if (ep == NAND_PAGES_PER_BLK &&
		    le32_r(envb) == crc32_ieee(envb + 4, NAND_BLOCK_SIZE - 4U)) {
			uint32_t q;
			const char *need = "root=/dev/ubiblock0_1";
			const char *oldc = "setenv bootargs;";
			envok = 1;
			for (q = 0; q + 21U <= NAND_BLOCK_SIZE; q++) {
				if (bw_memcmp(envb + q, need, 21U) == 0) {
					envroot = 1;
					break;
				}
			}
			for (q = 0; q + 16U <= NAND_BLOCK_SIZE; q++) {
				if (bw_memcmp(envb + q, oldc, 16U) == 0) {
					envold = 1;
					break;
				}
			}
			for (q = 4; q + 8U <= NAND_BLOCK_SIZE; q++) {
				if (bw_memcmp(envb + q, "bootcmd=", 8U) == 0) {
					q += 8U;
					while (q < NAND_BLOCK_SIZE && bi < 90 &&
					       envb[q] >= 0x20 && envb[q] < 0x7f)
						bc[bi++] = (char)envb[q++];
					break;
				}
			}
		}
		bc[bi] = '\0';
		DIAG_ADD("envblk=%u envcrc=%d envroot=%d envold=%d\n",
			 eb, envok, envroot, envold);
		if (bi)
			DIAG_ADD("bc=%s\n", bc);
	}
	{
		struct zxbw_state st;
		zxbw_load_state(&st);
		{
		uint32_t v = 0, l = 0, d = 0, dc = 0;
		uint8_t t = 0, c = 0;
		uint64_t sq = 0;
		int rr = nand_read_page(UBI_PART_START_BLK + 4, 1, pg);
		DIAG_ADD("k0rc=%d", rr);
		if (rr == 0)
			DIAG_ADD(" rc=%d", parse_vid_hdr(pg, &v, &l, &t, &c,
							 &d, &dc, &sq));
		DIAG_ADD("\n");
	}
	DIAG_ADD("mode=%u flags=%08x\n", st.mode, st.reserved0);
	}
#undef DIAG_ADD
	buf[n] = '\0';
	return (int)n;
}

int mtd8_check_ubi(uint32_t *bad_cnt, uint32_t *kernel_bytes, uint32_t *avg_ec)
{
	int ready = 0, f_ok = 0;
	ubi_get_status(&ready, &f_ok, bad_cnt, kernel_bytes, avg_ec);
	return (ready && f_ok) ? 0 : -1;
}

/* ---------- Runtime FIT & inner DTB patcher (for legacy 48M -> 201.5M) ---------- */
static inline uint32_t align4_u32(uint32_t v)
{
	return (v + 3U) & ~3U;
}

static int fdt_next_token(const uint8_t *dtb, uint32_t struct_end, uint32_t strings_off,
			  uint32_t strings_sz, uint32_t *pos_io, uint32_t *tok_out,
			  const char **str_out, uint32_t *prop_len_out, uint32_t *prop_val_off)
{
	uint32_t pos = *pos_io;
	uint32_t tok;

	if (pos + 4U > struct_end)
		return -1;
	tok = be32_r(dtb + pos);
	pos += 4U;
	*tok_out = tok;

	if (tok == FDT_BEGIN_NODE) {
		const char *name = (const char *)(dtb + pos);
		uint32_t max_len = struct_end - pos;
		uint32_t n = 0;
		while (n < max_len && name[n] != '\0')
			n++;
		if (n >= max_len)
			return -1;
		pos += align4_u32(n + 1U);
		if (pos > struct_end)
			return -1;
		*str_out = name;
	} else if (tok == FDT_PROP) {
		uint32_t plen, nameoff;
		if (pos + 8U > struct_end)
			return -1;
		plen = be32_r(dtb + pos);
		nameoff = be32_r(dtb + pos + 4U);
		pos += 8U;
		if (plen > struct_end - pos || align4_u32(plen) > struct_end - pos)
			return -1;
		if (nameoff >= strings_sz)
			return -1;
		*str_out = (const char *)(dtb + strings_off + nameoff);
		*prop_len_out = plen;
		*prop_val_off = pos;
		pos += align4_u32(plen);
	} else if (tok == FDT_END_NODE || tok == FDT_NOP || tok == FDT_END) {
		*str_out = NULL;
	} else {
		return -1;
	}

	*pos_io = pos;
	return 0;
}

static int is_legacy_merged_part(const char *name)
{
	return (bw_strcmp(name, "partition@6680000") == 0 ||
		bw_strcmp(name, "partition@7680000") == 0 ||
		bw_strcmp(name, "partition@8680000") == 0 ||
		bw_strcmp(name, "partition@9e80000") == 0);
}

static int patch_inner_dtb_large_ubi(uint8_t *dtb, uint32_t dtb_len)
{
	uint32_t totalsize, struct_off, strings_off, strings_sz, struct_sz, struct_end;
	uint32_t pos;
	int depth = 0, in_k2 = 0, k2_depth = -1;
	int in_del = 0, del_depth = -1;
	int in_chosen = 0, chosen_depth = -1;
	int modified = 0;

	if (dtb_len < 40U || be32_r(dtb) != FDT_MAGIC)
		return 0;
	totalsize = be32_r(dtb + 4U);
	struct_off = be32_r(dtb + 8U);
	strings_off = be32_r(dtb + 12U);
	strings_sz = be32_r(dtb + 32U);
	struct_sz = be32_r(dtb + 36U);

	if (totalsize > dtb_len || struct_off < 40U || struct_off > totalsize ||
	    struct_sz > totalsize - struct_off || strings_off > totalsize ||
	    strings_sz > totalsize - strings_off)
		return 0;

	struct_end = struct_off + struct_sz;
	pos = struct_off;

	while (pos < struct_end) {
		uint32_t tok_start = pos;
		uint32_t tok = 0, plen = 0, pval_off = 0;
		const char *sname = NULL;

		if (fdt_next_token(dtb, struct_end, strings_off, strings_sz,
				   &pos, &tok, &sname, &plen, &pval_off) != 0)
			break;
		if (tok == FDT_END)
			break;

		if (tok == FDT_BEGIN_NODE) {
			depth++;
			if (!in_del) {
				if (bw_strcmp(sname, "partition@3680000") == 0) {
					in_k2 = 1;
					k2_depth = depth;
				} else if (is_legacy_merged_part(sname)) {
					in_del = 1;
					del_depth = depth;
				} else if (bw_strcmp(sname, "chosen") == 0) {
					in_chosen = 1;
					chosen_depth = depth;
				}
			}
		} else if (tok == FDT_PROP) {
			if (!in_del && in_chosen && depth == chosen_depth &&
			    bw_strcmp(sname, "bootargs") == 0 && plen >= 60U) {
				/* BootWeb 由 u-boot 的 bootcmd 以 bootm 引导，bootcmd
				 * 里的 setenv bootargs 会清掉环境变量，内核只能看到
				 * FIT 内 DTB 的 /chosen/bootargs（原厂只给 console）。
				 * 这里补上根文件系统参数，否则内核无 root= 直接卡死。 */
				static const char want[] =
					"console=ttyAMA0 root=/dev/ubiblock0_1 rootfstype=squashfs";
				uint8_t *v = dtb + pval_off;
				uint32_t i;
				int has_root = 0;

				for (i = 0; i + 5U <= plen; i++) {
					if (bw_strncmp((const char *)(v + i), "root=", 5) == 0) {
						has_root = 1;
						break;
					}
				}
				if (!has_root) {
					bw_memcpy(v, want, sizeof(want));
					for (i = sizeof(want); i < plen; i++)
						v[i] = 0;
					modified = 1;
				}
			}
			if (!in_del && in_k2 && depth == k2_depth &&
			    bw_strcmp(sname, "reg") == 0 && plen == 8U) {
				uint32_t p_addr = be32_r(dtb + pval_off);
				uint32_t p_size = be32_r(dtb + pval_off + 4U);
				if (p_addr == 0x03680000U && p_size != 0x0c980000U) {
					be32_w(dtb + pval_off + 4U, 0x0c980000U);
					modified = 1;
				}
			}
		} else if (tok == FDT_END_NODE) {
			if (in_del && depth == del_depth) {
				uint32_t w;
				for (w = tok_start; w < pos; w += 4U)
					be32_w(dtb + w, FDT_NOP);
				in_del = 0;
				del_depth = -1;
				modified = 1;
				depth--;
				continue;
			}
			if (in_k2 && depth == k2_depth) {
				in_k2 = 0;
				k2_depth = -1;
			}
			if (in_chosen && depth == chosen_depth) {
				in_chosen = 0;
				chosen_depth = -1;
			}
			if (depth > 0)
				depth--;
		}

		if (in_del) {
			uint32_t w;
			for (w = tok_start; w < pos; w += 4U)
				be32_w(dtb + w, FDT_NOP);
			modified = 1;
		}
	}

	return modified;
}

int patch_fit_fdt_large_ubi(uint8_t *fit, uint32_t fit_len)
{
	uint32_t totalsize, struct_off, strings_off, strings_sz, struct_sz, struct_end;
	uint32_t pos;
	int depth = 0, in_images = 0, in_img = 0, is_fdt = 0, in_hash = 0;
	uint32_t fdt_data_off = 0, fdt_data_len = 0;
	uint32_t crc_val_off = 0, sha1_val_off = 0;
	uint32_t cur_hash_val_off = 0, cur_hash_val_len = 0;
	int cur_hash_algo = 0; /* 1=crc32, 2=sha1 */
	int any_patched = 0;

	if (fit_len < 40U || be32_r(fit) != FDT_MAGIC)
		return 0;
	totalsize = be32_r(fit + 4U);
	struct_off = be32_r(fit + 8U);
	strings_off = be32_r(fit + 12U);
	strings_sz = be32_r(fit + 32U);
	struct_sz = be32_r(fit + 36U);

	if (totalsize > fit_len || struct_off < 40U || struct_off > totalsize ||
	    struct_sz > totalsize - struct_off || strings_off > totalsize ||
	    strings_sz > totalsize - strings_off)
		return 0;

	struct_end = struct_off + struct_sz;
	pos = struct_off;

	while (pos < struct_end) {
		uint32_t tok = 0, plen = 0, pval_off = 0;
		const char *sname = NULL;

		if (fdt_next_token(fit, struct_end, strings_off, strings_sz,
				   &pos, &tok, &sname, &plen, &pval_off) != 0)
			break;
		if (tok == FDT_END)
			break;

		if (tok == FDT_BEGIN_NODE) {
			depth++;
			if (depth == 2 && bw_strcmp(sname, "images") == 0) {
				in_images = 1;
			} else if (in_images && depth == 3) {
				in_img = 1;
				is_fdt = (bw_strncmp(sname, "fdt", 3) == 0) ? 1 : 0;
				fdt_data_off = 0;
				fdt_data_len = 0;
				crc_val_off = 0;
				sha1_val_off = 0;
			} else if (in_img && depth == 4 && bw_strncmp(sname, "hash", 4) == 0) {
				in_hash = 1;
				cur_hash_algo = 0;
				cur_hash_val_off = 0;
				cur_hash_val_len = 0;
			}
		} else if (tok == FDT_PROP) {
			if (in_img && depth == 3) {
				if (bw_strcmp(sname, "type") == 0 &&
				    plen >= 7U && bw_strcmp((const char *)(fit + pval_off), "flat_dt") == 0) {
					is_fdt = 1;
				} else if (bw_strcmp(sname, "data") == 0 && plen >= 40U) {
					fdt_data_off = pval_off;
					fdt_data_len = plen;
				}
			} else if (in_hash && depth == 4) {
				if (bw_strcmp(sname, "algo") == 0) {
					const char *a = (const char *)(fit + pval_off);
					if (plen >= 5U && bw_strcmp(a, "crc32") == 0)
						cur_hash_algo = 1;
					else if (plen >= 4U && bw_strcmp(a, "sha1") == 0)
						cur_hash_algo = 2;
				} else if (bw_strcmp(sname, "value") == 0) {
					cur_hash_val_off = pval_off;
					cur_hash_val_len = plen;
				}
			}
		} else if (tok == FDT_END_NODE) {
			if (in_hash && depth == 4) {
				if (cur_hash_algo == 1 && cur_hash_val_len == 4U)
					crc_val_off = cur_hash_val_off;
				else if (cur_hash_algo == 2 && cur_hash_val_len == 20U)
					sha1_val_off = cur_hash_val_off;
				in_hash = 0;
			} else if (in_img && depth == 3) {
				if (is_fdt && fdt_data_off != 0U && fdt_data_len >= 40U) {
					uint8_t *inner = fit + fdt_data_off;
					if (patch_inner_dtb_large_ubi(inner, fdt_data_len)) {
						if (crc_val_off) {
							uint32_t c = crc32_ieee(inner, fdt_data_len);
							be32_w(fit + crc_val_off, c);
						}
						if (sha1_val_off) {
							uint8_t digest[20];
							sha1_sum(inner, fdt_data_len, digest);
							bw_memcpy(fit + sha1_val_off, digest, 20U);
						}
						any_patched = 1;
					}
				}
				in_img = 0;
				is_fdt = 0;
			} else if (in_images && depth == 2) {
				in_images = 0;
			}
			if (depth > 0)
				depth--;
		}
	}

	return any_patched;
}

/* Read one page with a per-byte majority vote over up to three reads.
 * The SPIFC/SPI-NAND path on F7610U occasionally returns a stale page
 * cache (partial or previous-page data) while still reporting success, which
 * silently corrupts the FIT image and makes U-Boot reject it as
 * "Bad FIT kernel image format". Voting plus the whole-image CRC gate in the
 * caller turns that into a detectable, retryable condition. */
static int nand_read_page_vote(uint32_t blk, uint32_t pg, uint8_t *out)
{
	static uint8_t b1[NAND_PAGE_SIZE];
	static uint8_t b2[NAND_PAGE_SIZE];
	int t, i;

	for (t = 0; t < 6; t++) {
		if (nand_read_page(blk, pg, out) != 0)
			continue;
		if (nand_read_page(blk, pg, b1) != 0)
			continue;
		if (bw_memcmp(out, b1, NAND_PAGE_SIZE) == 0)
			return 0;
		if (nand_read_page(blk, pg, b2) != 0)
			continue;
		for (i = 0; i < (int)NAND_PAGE_SIZE; i++) {
			uint8_t a = out[i], c = b1[i], d = b2[i];
			if (a == c || a == d)
				out[i] = a;
			else
				out[i] = c;	/* c == d, or fall back */
		}
		return 0;
	}
	bprintf("[BootWeb] warn: page read kept disagreeing blk=%u pg=%u\n",
		blk, pg);
	return -1;
}

int mtd8_load_fit_to_ram(uintptr_t dst_addr, uint32_t *out_size)
{
	uint8_t *dst = (uint8_t *)dst_addr;
	uint32_t k_vol = 0, k_lebs = 0, need_lebs, lnum;
	uint32_t total_sz = 0, copied = 0;
	int attempt;
	uint32_t cc = 0, ss = 0, ll = 0;

	for (attempt = 0; attempt < 3; attempt++) {
	if (scan_ubi_kernel_fast(&k_vol, &k_lebs) != 0) {
		bprintf("[BootWeb] No valid UBI kernel found\n");
		return -1;
	}
	if (g_k_peb[0] == 0xffff)
		return -1;

	/* Read first LEB page 2 to inspect FIT header */
	if (nand_read_page_vote(g_k_peb[0], 2, dst) != 0)
		return -1;
	if (be32_r(dst) != FDT_MAGIC) {
		bprintf("[BootWeb] Invalid FIT magic in kernel vol: 0x%08x\n",
			be32_r(dst));
		return -1;
	}
	total_sz = be32_r(dst + 4);
	if (total_sz < 64 || total_sz > FIT_MAX_SIZE) {
		bprintf("[BootWeb] Invalid FIT size: %u\n", total_sz);
		return -1;
	}
	need_lebs = (total_sz + UBI_LEB_SIZE - 1U) / UBI_LEB_SIZE;
	if (need_lebs > k_lebs) {
		bprintf("[BootWeb] Truncated kernel vol (%u < %u LEBs)\n",
			k_lebs, need_lebs);
		return -1;
	}

	copied = 0;
	for (lnum = 0; lnum < need_lebs; lnum++) {
		uint32_t blk = g_k_peb[lnum];
		uint32_t p;
		if (blk == 0xffff) {
			bprintf("[BootWeb] Missing LEB %u in kernel vol\n", lnum);
			return -1;
		}
		for (p = 2; p < NAND_PAGES_PER_BLK && copied < total_sz; p++) {
			if (nand_read_page_vote(blk, p, dst + copied) != 0)
				return -1;
			copied += NAND_PAGE_SIZE;
		}
	}

	if (patch_fit_fdt_large_ubi(dst, total_sz))
		bprintf("[BootWeb] Patched kernel FIT FDT (bootargs + unified 201.5 MiB UBI)\n");

	dcache_clean_range(dst, (total_sz + 4095U) & ~4095U);
	if (out_size)
		*out_size = total_sz;
	if (fit_kernel_crc_check(dst_addr, total_sz, &cc, &ss, &ll) == 0 &&
	    cc != ss) {
		bprintf("[BootWeb] warn: kernel FIT crc mismatch (calc 0x%08x != 0x%08x), retry %d\n",
			cc, ss, attempt + 1);
		udelay(3000);
		continue;
	}
	return 0;
	}
	bprintf("[BootWeb] error: kernel FIT keeps failing crc check\n");
	return -1;
}

/* ---------- Flashing engine (rebuild UBI, factory-ubi.bin & sysupgrade.bin) ---------- */
static void build_clean_ec_page(uint8_t *pg, uint64_t ec, uint32_t img_seq)
{
	uint32_t crc;
	bw_memset(pg, 0xff, NAND_PAGE_SIZE);
	bw_memset(pg, 0, 64);
	be32_w(pg + 0, UBI_EC_MAGIC);
	pg[4] = 1;
	be32_w(pg + 8, (uint32_t)(ec >> 32));
	be32_w(pg + 12, (uint32_t)ec);
	be32_w(pg + 16, NAND_PAGE_SIZE);
	be32_w(pg + 20, 2U * NAND_PAGE_SIZE);
	be32_w(pg + 24, img_seq);
	crc = crc32_ubi_raw(0xffffffffU, pg, 60);
	be32_w(pg + 60, crc);
}

/* Read back page 0 and compare the full 64-byte EC header (not just the
 * magic).  Retries a few times because a marginal block may need a moment
 * after program before it reads back correctly. */
static int verify_ec_header(uint32_t blk, const uint8_t *expected, uint8_t *st_out)
{
	static uint8_t tmp[NAND_PAGE_SIZE];
	uint8_t st = 0;
	int k;

	for (k = 0; k < 3; k++) {
		if (nand_read_page_ex(blk, 0, tmp, &st) == 0 &&
		    bw_memcmp(tmp, expected, 64) == 0)
			return 0;
		udelay(2000);
	}
	if (st_out)
		*st_out = st;
	return -1;
}

/* Program one page and read it back; a worn block can accept a program
 * command yet return different data, which silently corrupts the kernel
 * LEBs.  Every written page is verified so a bad block is skipped at
 * write time instead of producing an unbootable UBI. */
static int write_page_verified(uint32_t blk, uint32_t p, const uint8_t *src)
{
	static uint8_t rb[NAND_PAGE_SIZE];
	int t;

	if (nand_write_page(blk, p, src) != 0)
		return -1;
	/* The SPI-NAND cache read occasionally returns the previous page's
	 * content if it is drained too soon after the load command (the same
	 * stale-cache effect the boot scanner guards against).  Re-read a few
	 * times before declaring the program bad, so a healthy block is never
	 * dropped just because the first read-back was stale. */
	for (t = 0; t < 3; t++) {
		if (nand_read_page(blk, p, rb) == 0 &&
		    bw_memcmp(rb, src, NAND_PAGE_SIZE) == 0)
			return 0;
		udelay(200);
	}
	return -1;
}

static void build_vid_page(uint8_t *pg, uint32_t vol_id, uint32_t lnum)
{
	uint32_t crc;
	bw_memset(pg, 0xff, NAND_PAGE_SIZE);
	bw_memset(pg, 0, 64);
	be32_w(pg + 0, UBI_VID_MAGIC);
	pg[4] = 1;
	pg[5] = UBI_VID_DYNAMIC;
	pg[7] = (vol_id == UBI_LAYOUT_VOL_ID) ? 5U : 0U;
	be32_w(pg + 8, vol_id);
	be32_w(pg + 12, lnum);
	crc = crc32_ubi_raw(0xffffffffU, pg, 60);
	be32_w(pg + 60, crc);
}

static void build_vtbl_rec(uint8_t *rec, uint32_t res_pebs, const char *name, uint8_t flags)
{
	uint32_t nlen = name ? (uint32_t)bw_strlen(name) : 0;
	uint32_t crc;
	bw_memset(rec, 0, UBI_VTBL_REC_SZ);
	if (nlen > 0) {
		be32_w(rec + 0, res_pebs);
		be32_w(rec + 4, 1);
		rec[12] = UBI_VID_DYNAMIC;
		rec[14] = (uint8_t)(nlen >> 8);
		rec[15] = (uint8_t)nlen;
		bw_memcpy(rec + 16, name, nlen);
		rec[144] = flags;
	}
	crc = crc32_ubi_raw(0xffffffffU, rec, 168);
	be32_w(rec + 168, crc);
}

static int parse_octal(const uint8_t *p, size_t n, uint64_t *val_out)
{
	size_t i = 0;
	uint64_t v = 0;
	while (i < n && (p[i] == ' ' || p[i] == '\0'))
		i++;
	while (i < n && p[i] >= '0' && p[i] <= '7') {
		v = (v << 3) | (uint64_t)(p[i] - '0');
		i++;
	}
	*val_out = v;
	return 0;
}

static int tar_ends_with(const char *name, const char *suffix)
{
	size_t nl = bw_strlen(name);
	size_t sl = bw_strlen(suffix);
	if (nl < sl)
		return 0;
	return bw_strcmp(name + nl - sl, suffix) == 0;
}

static int build_ubi_from_sysupgrade(const uint8_t *tar, size_t tar_len,
				     uint8_t *out_ubi, size_t *out_len,
				     char *msg_buf, size_t msg_sz)
{
	const uint8_t *kern_ptr = NULL, *root_ptr = NULL;
	size_t kern_len = 0, root_len = 0;
	size_t pos = 0;
	uint32_t k_pebs, r_pebs, total_pebs, peb_idx = 0, i;
	uint32_t img_seq = UBI_DEFAULT_SEQ;

	while (pos + 512 <= tar_len) {
		const uint8_t *hdr = tar + pos;
		uint64_t fsz = 0;
		size_t adv;
		int all_zero = 1;

		for (i = 0; i < 512; i++) {
			if (hdr[i] != 0) {
				all_zero = 0;
				break;
			}
		}
		if (all_zero)
			break;
		if (bw_memcmp(hdr + 257, "ustar", 5) != 0) {
			bsnprintf(msg_buf, msg_sz, "sysupgrade 固件格式无效");
			return -1;
		}
		parse_octal(hdr + 124, 12, &fsz);
		pos += 512;
		if (fsz > tar_len - pos) {
			bsnprintf(msg_buf, msg_sz, "sysupgrade 固件包不完整");
			return -1;
		}
		if (hdr[156] == '0' || hdr[156] == '\0') {
			char name[104];
			bw_memcpy(name, hdr, 100);
			name[100] = '\0';
			if (tar_ends_with(name, "/kernel")) {
				kern_ptr = tar + pos;
				kern_len = (size_t)fsz;
			} else if (tar_ends_with(name, "/root")) {
				root_ptr = tar + pos;
				root_len = (size_t)fsz;
			}
		}
		adv = ((size_t)fsz + 511U) & ~511U;
		pos += adv;
	}

	if (!kern_ptr || !root_ptr || kern_len < 64 || root_len < 4096) {
		bsnprintf(msg_buf, msg_sz, "固件包缺少 kernel 或 root 内容");
		return -1;
	}
	if (be32_r(kern_ptr) != FDT_MAGIC || bw_memcmp(root_ptr, "hsqs", 4) != 0) {
		bsnprintf(msg_buf, msg_sz, "内核 FIT 或 SquashFS 校验头部无效");
		return -1;
	}

	k_pebs = (uint32_t)((kern_len + UBI_LEB_SIZE - 1U) / UBI_LEB_SIZE);
	r_pebs = (uint32_t)((root_len + UBI_LEB_SIZE - 1U) / UBI_LEB_SIZE);
	total_pebs = 2U + k_pebs + r_pebs;
	if ((size_t)total_pebs * NAND_BLOCK_SIZE > SYNTH_UBI_MAX_SIZE) {
		bsnprintf(msg_buf, msg_sz, "合成 UBI 体积超出内存缓存限制");
		return -1;
	}

	/* Build vtbl payload once */
	static uint8_t vtbl_data[UBI_VTBL_RECS * UBI_VTBL_REC_SZ];
	for (i = 0; i < UBI_VTBL_RECS; i++)
		build_vtbl_rec(vtbl_data + i * UBI_VTBL_REC_SZ, 0, NULL, 0);
	build_vtbl_rec(vtbl_data + 0 * UBI_VTBL_REC_SZ, k_pebs, "kernel", 0x00);
	build_vtbl_rec(vtbl_data + 1 * UBI_VTBL_REC_SZ, r_pebs, "rootfs", 0x00);
	build_vtbl_rec(vtbl_data + 2 * UBI_VTBL_REC_SZ, 9U, "rootfs_data", UBI_VTBL_AUTORESIZE);

	/* PEB 0..1: layout volume */
	for (i = 0; i < 2; i++) {
		uint8_t *peb = out_ubi + (size_t)peb_idx * NAND_BLOCK_SIZE;
		bw_memset(peb, 0xff, NAND_BLOCK_SIZE);
		build_clean_ec_page(peb, 0, img_seq);
		build_vid_page(peb + NAND_PAGE_SIZE, UBI_LAYOUT_VOL_ID, i);
		bw_memcpy(peb + 2U * NAND_PAGE_SIZE, vtbl_data, sizeof(vtbl_data));
		peb_idx++;
	}

	/* kernel LEBs */
	for (i = 0; i < k_pebs; i++) {
		uint8_t *peb = out_ubi + (size_t)peb_idx * NAND_BLOCK_SIZE;
		size_t off = (size_t)i * UBI_LEB_SIZE;
		size_t cp = kern_len - off;
		if (cp > UBI_LEB_SIZE)
			cp = UBI_LEB_SIZE;
		bw_memset(peb, 0xff, NAND_BLOCK_SIZE);
		build_clean_ec_page(peb, 0, img_seq);
		build_vid_page(peb + NAND_PAGE_SIZE, 0U, i);
		bw_memcpy(peb + 2U * NAND_PAGE_SIZE, kern_ptr + off, cp);
		peb_idx++;
	}

	/* rootfs LEBs */
	for (i = 0; i < r_pebs; i++) {
		uint8_t *peb = out_ubi + (size_t)peb_idx * NAND_BLOCK_SIZE;
		size_t off = (size_t)i * UBI_LEB_SIZE;
		size_t cp = root_len - off;
		if (cp > UBI_LEB_SIZE)
			cp = UBI_LEB_SIZE;
		bw_memset(peb, 0xff, NAND_BLOCK_SIZE);
		build_clean_ec_page(peb, 0, img_seq);
		build_vid_page(peb + NAND_PAGE_SIZE, 1U, i);
		bw_memcpy(peb + 2U * NAND_PAGE_SIZE, root_ptr + off, cp);
		peb_idx++;
	}

	*out_len = (size_t)total_pebs * NAND_BLOCK_SIZE;
	bprintf("[BootWeb] Synthesized UBI from sysupgrade: kernel=%uB(%u), rootfs=%uB(%u), total=%u PEBs\n",
		(unsigned)kern_len, k_pebs, (unsigned)root_len, r_pebs, total_pebs);
	return 0;
}

static int is_page_all_ff(const uint8_t *pg)
{
	uint32_t i;
	for (i = 0; i < NAND_PAGE_SIZE; i += 4) {
		if (le32_r(pg + i) != 0xffffffffU)
			return 0;
	}
	return 1;
}

int ubi_rebuild_partition(char *msg_buf, size_t msg_sz)
{
	static uint8_t pg[NAND_PAGE_SIZE];
	uint32_t i, good = 0, formatted = 0;

	bprintf("[BootWeb] Rebuilding unified UBI (%u blocks)...\n", UBI_PART_NR_BLKS);

	for (i = 0; i < UBI_PART_NR_BLKS; i++) {
		uint32_t blk = UBI_PART_START_BLK + i;
		uint64_t old_ec = 0, new_ec = 1ULL;

		if (is_part_block_bad(i))
			continue;
		good++;

		if (nand_read_page(blk, 0, pg) == 0 && parse_ec_hdr(pg, &old_ec, NULL) == 0)
			new_ec = old_ec + 1ULL;

		if (nand_erase_block(blk) != 0) {
			ubi_invalidate_cache();
			bsnprintf(msg_buf, msg_sz, "重建 UBI 失败：擦除物理块 %u 出错", blk);
			return -1;
		}
		build_clean_ec_page(pg, new_ec, UBI_DEFAULT_SEQ);
		if (nand_write_page(blk, 0, pg) != 0) {
			ubi_invalidate_cache();
			bsnprintf(msg_buf, msg_sz, "重建 UBI 失败：写入头部 %u 出错", blk);
			return -1;
		}
		if (verify_ec_header(blk, pg, NULL) != 0) {
			/* A worn block may program "successfully" but fail
			 * read-back.  Mark it bad for this session and move on
			 * instead of aborting the whole rebuild. */
			s_bad_blk[i] = 1;
			good--;
			bprintf("[BootWeb] rebuild: blk %u verify failed, skipped as bad\n", blk);
			ubi_invalidate_cache();
			continue;
		}
		formatted++;
		if ((formatted % 32U) == 0U)
			led_set(GPIO_LED_WAN, (formatted >> 5) & 1U);
		if ((formatted % 128U) == 0U || i + 1U == UBI_PART_NR_BLKS)
			bprintf("[BootWeb] UBI rebuild progress: %u / %u blocks\n",
				i + 1U, UBI_PART_NR_BLKS);
	}
	led_set(GPIO_LED_WAN, 1);

	if (good < UBI_PART_MIN_GOOD) {
		ubi_invalidate_cache();
		bsnprintf(msg_buf, msg_sz, "可用闪存好块不足 (%u < %u)", good, UBI_PART_MIN_GOOD);
		return -1;
	}

	{
		struct zxbw_state st;
		zxbw_load_state(&st);
		st.mode = ZXBW_MODE_OWRT;
		st.reserved0 |= ZXBW_FLAG_UBI_REBUILT;
		zxbw_save_state(&st);
	}

	ubi_invalidate_cache();
	bsnprintf(msg_buf, msg_sz, "重建 UBI 完成，请继续选择固件上传刷机");
	return 0;
}

static int flash_raw_ubi_to_part(const uint8_t *ubi, size_t ubi_len,
				 char *msg_buf, size_t msg_sz)
{
	static uint8_t pg[NAND_PAGE_SIZE];
	static uint8_t pg1[NAND_PAGE_SIZE];
	static uint64_t old_ec[UBI_PART_NR_BLKS];
	static uint32_t old_seq_arr[UBI_PART_NR_BLKS];
	static uint8_t ec_valid_arr[UBI_PART_NR_BLKS];
	uint32_t i, good_blks = 0, need_pebs;
	uint32_t target_seq, wrote_peb = 0, skipped = 0;

	if (ubi_len < 2U * NAND_BLOCK_SIZE || (ubi_len % NAND_BLOCK_SIZE) != 0) {
		bsnprintf(msg_buf, msg_sz, "无效的 UBI 镜像大小 (%u)", (unsigned)ubi_len);
		return -1;
	}
	if (be32_r(ubi) != UBI_EC_MAGIC) {
		bsnprintf(msg_buf, msg_sz, "缺少 UBI# 文件头标识");
		return -1;
	}

	/* Bump the sequence number on every flash: a block whose erase failed
	 * may still hold a stale VID page from an earlier attempt.  Stale
	 * pages carry the old sequence (and sqnum 0), so a fresh sequence on
	 * the new copies makes the boot scanner always prefer the new ones. */
	target_seq = s_ubi_cache.active_seq ? (s_ubi_cache.active_seq + 1U)
					    : UBI_DEFAULT_SEQ;
	need_pebs = (uint32_t)(ubi_len / NAND_BLOCK_SIZE);

	for (i = 0; i < UBI_PART_NR_BLKS; i++) {
		uint32_t blk = UBI_PART_START_BLK + i;
		uint64_t ec = 0;
		uint32_t seq = 0;

		old_ec[i] = 1;
		old_seq_arr[i] = 0;
		ec_valid_arr[i] = 0;
		if (is_part_block_bad(i))
			continue;
		good_blks++;
		if (nand_read_page(blk, 0, pg) == 0 && parse_ec_hdr(pg, &ec, &seq) == 0) {
			old_ec[i] = ec + 1ULL;
			old_seq_arr[i] = seq;
			ec_valid_arr[i] = 1;
		}
	}

	if (need_pebs + 16U > good_blks) {
		bsnprintf(msg_buf, msg_sz, "可用好块不足 (%u < %u)",
			  good_blks, need_pebs + 16U);
		return -1;
	}

	bprintf("[BootWeb] Flashing %u UBI PEBs (seq=0x%08x, %u good / %u bad blocks)...\n",
		need_pebs, target_seq, good_blks, UBI_PART_NR_BLKS - good_blks);

	for (i = 0; i < UBI_PART_NR_BLKS; i++) {
		uint32_t blk = UBI_PART_START_BLK + i;
		uint64_t ec = old_ec[i];

		if (is_part_block_bad(i))
			continue;

		if (wrote_peb < need_pebs) {
			const uint8_t *peb_src = ubi + (size_t)wrote_peb * NAND_BLOCK_SIZE;
			uint8_t ec_hdr[64];
			uint8_t vst = 0;
			int attempt, ok = 0;

			/* Three attempts per block: a single marginal block must not
			 * abort the whole flash. */
			for (attempt = 0; attempt < 3 && !ok; attempt++) {
				uint32_t p;
				int wfail = 0;

				if (attempt)
					udelay(2000);
				if (nand_erase_block(blk) != 0)
					break;
				build_clean_ec_page(pg, ec, target_seq);
				bw_memcpy(ec_hdr, pg, sizeof(ec_hdr));
				if (nand_write_page(blk, 0, pg) != 0)
					continue;
				for (p = 1; p < NAND_PAGES_PER_BLK; p++) {
					const uint8_t *src_pg = peb_src + p * NAND_PAGE_SIZE;
					if (is_page_all_ff(src_pg))
						continue;
					/* Re-stamp the VID page with this flash's
					 * sequence number.  Stale VID pages left
					 * behind by a block whose erase failed keep
					 * sqnum 0, so the boot scanner (which
					 * prefers the higher sqnum) always picks
					 * the fresh copy instead of the stale one. */
					if (p == 1 && be32_r(src_pg) == UBI_VID_MAGIC) {
						bw_memcpy(pg1, src_pg, NAND_PAGE_SIZE);
						be32_w(pg1 + 40, 0);
						be32_w(pg1 + 44, target_seq);
						be32_w(pg1 + 60,
						       crc32_ubi_raw(0xffffffffU, pg1, 60));
						if (write_page_verified(blk, p, pg1) != 0) {
							wfail = 1;
							break;
						}
						continue;
					}
					if (write_page_verified(blk, p, src_pg) != 0) {
						wfail = 1;
						break;
					}
				}
				if (wfail)
					continue;
				if (verify_ec_header(blk, ec_hdr, &vst) == 0)
					ok = 1;
			}

			if (!ok) {
				/* Worn block: program "succeeds" but read-back is
				 * wrong (typically uncorrectable ECC).  Erase it so
				 * no stale EC/VID/data pages survive as duplicate
				 * LEBs, mark it bad for this session and use the
				 * next good block. */
				int er;
				for (er = 0; er < 3; er++) {
					if (nand_erase_block(blk) == 0)
						break;
					udelay(2000);
				}
				s_bad_blk[i] = 1;
				skipped++;
				bprintf("[BootWeb] blk %u 写后回读校验未通过 (st=0x%02x)，已擦除并改用后续块承载\n",
					blk, vst);
				ubi_invalidate_cache();
				continue;
			}
			wrote_peb++;
			if ((wrote_peb % 16U) == 0 || wrote_peb == need_pebs)
				bprintf("[BootWeb] Flash progress: %u / %u PEBs\n",
					wrote_peb, need_pebs);
		} else {
			/* Fast skip if tail block is already a clean empty PEB with matching seq */
			if (ec_valid_arr[i] && old_seq_arr[i] == target_seq &&
			    nand_read_page(blk, 1, pg1) == 0 && is_page_all_ff(pg1))
				continue;

			if (nand_erase_block(blk) != 0) {
				ubi_invalidate_cache();
				bsnprintf(msg_buf, msg_sz, "清理剩余块 %u 失败", blk);
				return -1;
			}
			build_clean_ec_page(pg, ec, target_seq);
			if (nand_write_page(blk, 0, pg) != 0) {
				ubi_invalidate_cache();
				bsnprintf(msg_buf, msg_sz, "写入空闲 EC 头失败 (%u)", blk);
				return -1;
			}
		}

		led_set(GPIO_LED_WAN, (i & 1U) ? 1 : 0);
	}
	led_set(GPIO_LED_WAN, 1);

	if (wrote_peb < need_pebs) {
		ubi_invalidate_cache();
		bsnprintf(msg_buf, msg_sz, "可用块不足：仅写入 %u/%u 个 PEB（%u 个块写后校验未通过）",
			  wrote_peb, need_pebs, skipped);
		return -1;
	}

	/* Re-scan the freshly written UBI: if the kernel volume or its FIT
	 * header is unreadable the box would just fall back to this recovery
	 * page on the next boot, so report it now instead of a false "done". */
	if (verify_kernel_fit_header(NULL) != 0) {
		ubi_invalidate_cache();
		bsnprintf(msg_buf, msg_sz,
			  "固件已写入但内核 FIT 校验失败（%u 个块写后校验未通过），请重新刷写或更换固件",
			  skipped);
		return -1;
	}

	{
		struct zxbw_state st;
		zxbw_load_state(&st);
		st.mode = ZXBW_MODE_OWRT;
		st.reserved0 |= ZXBW_FLAG_UBI_REBUILT;
		zxbw_save_state(&st);
	}

	ubi_invalidate_cache();
	if (skipped)
		bsnprintf(msg_buf, msg_sz,
			  "固件写入并校验完成（%u 个块写后回读校验未通过，已跳过，其余块承载完整镜像）",
			  skipped);
	else
		bsnprintf(msg_buf, msg_sz, "固件写入并校验完成");
	return 0;
}

int mtd8_flash_image(const uint8_t *img, size_t img_len, char *msg_buf, size_t msg_sz)
{
	int ubi_ready = 0;

	ubi_get_status(&ubi_ready, NULL, NULL, NULL, NULL);
	if (!ubi_ready) {
		bsnprintf(msg_buf, msg_sz, "首次刷机请先点击「重建 UBI」，完成后再上传固件刷机");
		return -1;
	}

	if (img_len >= 512 && be32_r(img) == UBI_EC_MAGIC) {
		return flash_raw_ubi_to_part(img, img_len, msg_buf, msg_sz);
	}
	if (img_len >= 1024 && bw_memcmp(img + 257, "ustar", 5) == 0) {
		uint8_t *synth = (uint8_t *)SYNTH_UBI_ADDR;
		size_t synth_len = 0;
		if (build_ubi_from_sysupgrade(img, img_len, synth, &synth_len,
					      msg_buf, msg_sz) != 0)
			return -1;
		return flash_raw_ubi_to_part(synth, synth_len, msg_buf, msg_sz);
	}
	bsnprintf(msg_buf, msg_sz, "不支持的固件格式（请上传 factory-ubi.bin 或 sysupgrade.bin）");
	return -1;
}

/* ---------- BootWeb self-update (with 8 strict uImage safety checks) ---------- */
int validate_bootweb_uimage(const uint8_t *img, size_t img_len,
			    uint32_t *ih_size_out, char *msg_buf, size_t msg_sz)
{
	uint8_t hdr[64];
	uint32_t hcrc_stored, hcrc_calc, ih_size, dcrc_stored, dcrc_calc;

	if (img_len < 4096U || img_len > BOOTWEB_MAX_UIMAGE_SIZE) {
		bsnprintf(msg_buf, msg_sz, "BootWeb 文件大小异常 (%u 字节)", (unsigned)img_len);
		return -1;
	}
	if (be32_r(img + 0) != 0x27051956U) {
		bsnprintf(msg_buf, msg_sz, "无效镜像：不是 U-Boot uImage 格式");
		return -1;
	}
	bw_memcpy(hdr, img, 64U);
	hcrc_stored = be32_r(hdr + 4U);
	bw_memset(hdr + 4U, 0, 4U);
	hcrc_calc = crc32_ieee(hdr, 64U);
	if (hcrc_calc != hcrc_stored) {
		bsnprintf(msg_buf, msg_sz, "BootWeb 镜像头部 CRC 校验失败");
		return -1;
	}

	ih_size = be32_r(img + 12U);
	if (ih_size > img_len - 64U || 64U + ih_size != img_len) {
		bsnprintf(msg_buf, msg_sz, "BootWeb 镜像长度字段与文件大小不匹配");
		return -1;
	}
	if (be32_r(img + 16U) != 0x8f000000U || be32_r(img + 20U) != 0x8f000000U) {
		bsnprintf(msg_buf, msg_sz, "加载/入口地址校验失败，非 BootWeb 镜像");
		return -1;
	}
	if (img[28] != 17U || img[29] != 22U || img[30] != 1U || img[31] != 0U) {
		bsnprintf(msg_buf, msg_sz, "架构或镜像类型不匹配（非 ARM64 Standalone BootWeb）");
		return -1;
	}
	if (bw_strncmp((const char *)(img + 32U), "F7610U BootWeb", 14U) != 0) {
		bsnprintf(msg_buf, msg_sz, "镜像标识不是 F7610U BootWeb");
		return -1;
	}

	dcrc_stored = be32_r(img + 24U);
	dcrc_calc = crc32_ieee(img + 64U, ih_size);
	if (dcrc_calc != dcrc_stored) {
		bsnprintf(msg_buf, msg_sz, "BootWeb 镜像数据 CRC32 校验失败");
		return -1;
	}

	if (ih_size_out)
		*ih_size_out = ih_size;
	return 0;
}

int bootweb_self_update(const uint8_t *img, size_t img_len, char *msg_buf, size_t msg_sz)
{
	static uint8_t pg[NAND_PAGE_SIZE];
	static uint8_t vpg[NAND_PAGE_SIZE];
	uint32_t ih_size = 0;
	uint32_t good_blks[4];
	uint32_t good_cnt = 0, need_blks, b, off = 0;

	if (validate_bootweb_uimage(img, img_len, &ih_size, msg_buf, msg_sz) != 0)
		return -1;

	/* Use only first half of mtd6 (blocks 44..47); blocks 48..51 store zxbw_state */
	for (b = 0; b < 4U; b++) {
		uint32_t blk = MTD6_MW_START_BLK + b;
		if (!nand_block_is_bad(blk))
			good_blks[good_cnt++] = blk;
	}

	need_blks = ((uint32_t)img_len + NAND_BLOCK_SIZE - 1U) / NAND_BLOCK_SIZE;
	if (need_blks == 0 || need_blks > good_cnt) {
		bsnprintf(msg_buf, msg_sz, "BootWeb 分区可用好块不足 (%u < %u)",
			  good_cnt, need_blks);
		return -1;
	}

	bprintf("[BootWeb] Self-updating BootWeb (%u bytes, %u blocks)...\n",
		(unsigned)img_len, need_blks);

	if (good_cnt > need_blks) {
		uint32_t test_blk = good_blks[good_cnt - 1];
		uint32_t take = ((uint32_t)img_len > NAND_PAGE_SIZE) ? NAND_PAGE_SIZE : (uint32_t)img_len;

		bw_memset(pg, 0xff, NAND_PAGE_SIZE);
		bw_memcpy(pg, img, take);
		if (nand_erase_block(test_blk) != 0 ||
		    nand_write_page(test_blk, 0, pg) != 0 ||
		    nand_read_page(test_blk, 0, vpg) != 0 ||
		    bw_memcmp(pg, vpg, NAND_PAGE_SIZE) != 0 ||
		    nand_erase_block(test_blk) != 0) {
			bsnprintf(msg_buf, msg_sz, "闪存写入预检失败 (%u)，原引导未受影响", test_blk);
			return -1;
		}
	}

	for (b = 0; b < need_blks; b++) {
		uint32_t blk = good_blks[b];
		uint32_t p;

		if (nand_erase_block(blk) != 0) {
			bsnprintf(msg_buf, msg_sz, "擦除 BootWeb 块 %u 失败", blk);
			return -1;
		}
		for (p = 0; p < NAND_PAGES_PER_BLK && off < (uint32_t)img_len; p++) {
			uint32_t take = (uint32_t)img_len - off;
			if (take > NAND_PAGE_SIZE)
				take = NAND_PAGE_SIZE;
			bw_memset(pg, 0xff, NAND_PAGE_SIZE);
			bw_memcpy(pg, img + off, take);

			if (nand_write_page(blk, p, pg) != 0) {
				bsnprintf(msg_buf, msg_sz, "写入 BootWeb 失败 (%u:%u)", blk, p);
				return -1;
			}
			if (nand_read_page(blk, p, vpg) != 0 ||
			    bw_memcmp(pg, vpg, NAND_PAGE_SIZE) != 0) {
				bsnprintf(msg_buf, msg_sz, "校验 BootWeb 失败 (%u:%u)", blk, p);
				return -1;
			}
			off += take;
		}
	}

	uboot_env_ensure_order();
	{
		struct zxbw_state st;
		zxbw_load_state(&st);
		st.mode = ZXBW_MODE_BOOTWEB;
		zxbw_save_state(&st);
	}

	bprintf("[BootWeb] Self-update verified (%u bytes).\n", (unsigned)img_len);
	bsnprintf(msg_buf, msg_sz, "BootWeb 固件校验并写入成功，重启后生效");
	return 0;
}

int uboot_env_ensure_order(void)
{
	static uint8_t s_env_buf[NAND_BLOCK_SIZE];
	static uint8_t s_env_new[NAND_BLOCK_SIZE];
	static uint8_t pg[NAND_PAGE_SIZE];
	uint32_t env_blk = 0;
	int found_blk = 0;
	uint32_t p, off, dst_off, npages;
	uint32_t stored_crc, calc_crc;
	uint32_t ent_off[96], ent_len[96];
	int n = 0, flags_idx = -1, bootcmd_idx = -1, i;

	for (env_blk = MTD1_ENV_START_BLK;
	     env_blk < MTD1_ENV_START_BLK + MTD1_ENV_NR_BLKS; env_blk++) {
		if (!nand_block_is_bad(env_blk)) {
			found_blk = 1;
			break;
		}
	}
	if (!found_blk) {
		bprintf("[BootWeb] warn: no good U-Boot env block!\n");
		return -1;
	}

	for (p = 0; p < NAND_PAGES_PER_BLK; p++) {
		if (nand_read_page(env_blk, p, s_env_buf + p * NAND_PAGE_SIZE) != 0) {
			bprintf("[BootWeb] warn: failed reading U-Boot env blk=%u pg=%u\n",
				env_blk, p);
			return -1;
		}
	}

	stored_crc = le32_r(s_env_buf);
	calc_crc = crc32_ieee(s_env_buf + 4, NAND_BLOCK_SIZE - 4U);
	if (stored_crc != calc_crc) {
		bprintf("[BootWeb] warn: U-Boot env CRC mismatch (0x%08x != 0x%08x)\n",
			stored_crc, calc_crc);
		return -1;
	}

	off = 4;
	while (off < NAND_BLOCK_SIZE && s_env_buf[off] != 0U &&
	       s_env_buf[off] != 0xffU && n < 96) {
		uint32_t end = off;
		while (end < NAND_BLOCK_SIZE && s_env_buf[end] != 0U)
			end++;
		if (end >= NAND_BLOCK_SIZE) {
			bprintf("[BootWeb] warn: unterminated U-Boot env entry\n");
			return -1;
		}
		ent_off[n] = off;
		ent_len[n] = end - off;
		if (ent_len[n] >= 7U &&
		    bw_strncmp((const char *)&s_env_buf[off], ".flags=", 7) == 0)
			flags_idx = n;
		else if (ent_len[n] >= 8U &&
			 bw_strncmp((const char *)&s_env_buf[off], "bootcmd=", 8) == 0)
			bootcmd_idx = n;
		n++;
		off = end + 1U;
	}

	if (flags_idx < 0 || bootcmd_idx < 0 || bootcmd_idx < flags_idx)
		return 0;

	bw_memset(s_env_new, 0xff, NAND_BLOCK_SIZE);
	dst_off = 4;
	for (i = 0; i < n; i++) {
		int src = i;
		uint32_t len;
		if (i == flags_idx)
			src = bootcmd_idx;
		else if (i == bootcmd_idx)
			src = flags_idx;

		len = ent_len[src];
		if (dst_off + len + 2U > NAND_BLOCK_SIZE) {
			bprintf("[BootWeb] warn: U-Boot env overflow while reordering\n");
			return -1;
		}
		bw_memcpy(s_env_new + dst_off, s_env_buf + ent_off[src], len);
		dst_off += len;
		s_env_new[dst_off++] = 0;
	}
	s_env_new[dst_off++] = 0;
	le32_w(s_env_new, crc32_ieee(s_env_new + 4, NAND_BLOCK_SIZE - 4U));

	npages = (dst_off + NAND_PAGE_SIZE - 1U) / NAND_PAGE_SIZE;
	if (nand_erase_block(env_blk) != 0) {
		bprintf("[BootWeb] warn: erase U-Boot env blk=%u failed\n", env_blk);
		return -1;
	}
	for (p = 0; p < npages; p++) {
		if (nand_write_page(env_blk, p, s_env_new + p * NAND_PAGE_SIZE) != 0) {
			bprintf("[BootWeb] warn: write U-Boot env blk=%u pg=%u failed\n",
				env_blk, p);
			return -1;
		}
	}

	for (p = 0; p < npages; p++) {
		if (nand_read_page(env_blk, p, pg) != 0 ||
		    bw_memcmp(pg, s_env_new + p * NAND_PAGE_SIZE, NAND_PAGE_SIZE) != 0) {
			bprintf("[BootWeb] warn: verify U-Boot env blk=%u pg=%u failed\n",
				env_blk, p);
			return -1;
		}
	}
	if (npages < NAND_PAGES_PER_BLK) {
		if (nand_read_page(env_blk, npages, pg) != 0) {
			bprintf("[BootWeb] warn: read tail page blk=%u pg=%u failed\n",
				env_blk, npages);
			return -1;
		}
		for (i = 0; i < (int)NAND_PAGE_SIZE; i++) {
			if (pg[i] != 0xffU) {
				bprintf("[BootWeb] warn: U-Boot env tail page not 0xff\n");
				return -1;
			}
		}
	}

	bprintf("[BootWeb] Restored bootcmd order in U-Boot env (blk=%u, %u pages)\n",
		env_blk, npages);
	return 0;
}

/* 在 U-Boot 环境里把 bootcmd 的 "setenv bootargs;" 改成带 root= 的完整
 * bootargs。u-boot 的 image_setup_libfdt()/fdt_chosen() 会用环境变量
 * bootargs 覆盖 FIT 里 /chosen/bootargs，所以只改 FIT 不够。 */
#define ENV_BOOTARGS_ARG	"console=ttyAMA0 root=/dev/ubiblock0_1 rootfstype=squashfs"

static int env_substr(const char *hay, uint32_t hlen, const char *needle)
{
	uint32_t nl = (uint32_t)bw_strlen(needle), i;
	if (nl == 0U || hlen < nl)
		return -1;
	for (i = 0; i + nl <= hlen; i++) {
		if (bw_strncmp(hay + i, needle, nl) == 0)
			return (int)i;
	}
	return -1;
}

int uboot_env_fix_bootargs(void)
{
	static uint8_t s_env_buf[NAND_BLOCK_SIZE];
	static uint8_t s_env_new[NAND_BLOCK_SIZE];
	static uint8_t pg[NAND_PAGE_SIZE];
	uint32_t env_blk = 0;
	int found_blk = 0;
	uint32_t p, off, dst_off, npages;
	uint32_t stored_crc, calc_crc;
	uint32_t ent_off[96], ent_len[96];
	int n = 0, bootcmd_idx = -1, i;
	char newcmd[512];
	uint32_t nl;
	const char *bc;
	const char *rest;
	int hit;
	uint32_t bl, rl;

	for (env_blk = MTD1_ENV_START_BLK;
	     env_blk < MTD1_ENV_START_BLK + MTD1_ENV_NR_BLKS; env_blk++) {
		if (!nand_block_is_bad(env_blk)) {
			found_blk = 1;
			break;
		}
	}
	if (!found_blk)
		return -1;

	for (p = 0; p < NAND_PAGES_PER_BLK; p++) {
		if (nand_read_page(env_blk, p, s_env_buf + p * NAND_PAGE_SIZE) != 0)
			return -1;
	}
	stored_crc = le32_r(s_env_buf);
	calc_crc = crc32_ieee(s_env_buf + 4, NAND_BLOCK_SIZE - 4U);
	if (stored_crc != calc_crc)
		return -1;

	off = 4;
	while (off < NAND_BLOCK_SIZE && s_env_buf[off] != 0U &&
	       s_env_buf[off] != 0xffU && n < 96) {
		uint32_t end = off;
		while (end < NAND_BLOCK_SIZE && s_env_buf[end] != 0U)
			end++;
		if (end >= NAND_BLOCK_SIZE)
			return -1;
		ent_off[n] = off;
		ent_len[n] = end - off;
		if (ent_len[n] >= 8U &&
		    bw_strncmp((const char *)&s_env_buf[off], "bootcmd=", 8) == 0)
			bootcmd_idx = n;
		n++;
		off = end + 1U;
	}
	if (bootcmd_idx < 0)
		return -1;

	bc = (const char *)&s_env_buf[ent_off[bootcmd_idx]];
	bl = ent_len[bootcmd_idx];
	/* The env entry includes the "bootcmd=" key; operate on the value only,
	 * and strip a duplicated "bootcmd=" left behind by an older build. */
	if (bl < 8U || bw_strncmp(bc, "bootcmd=", 8) != 0)
		return -1;
	bc += 8;
	bl -= 8U;
	if (bl >= 8U && bw_strncmp(bc, "bootcmd=", 8) == 0) {
		bc += 8;
		bl -= 8U;
	}
	if (env_substr(bc, bl, "root=/dev/ubiblock0_1") >= 0)
		return 0;	/* 已经修好 */
	hit = env_substr(bc, bl, "setenv bootargs;");
	if (hit < 0) {
		bprintf("[BootWeb] warn: bootcmd lacks 'setenv bootargs;'\n");
		return -1;
	}
	bw_memcpy(newcmd, "bootcmd=", 8);
	nl = 8;
	bw_memcpy(newcmd + nl, bc, (uint32_t)hit);
	nl += (uint32_t)hit;
	nl += (uint32_t)bsnprintf(newcmd + nl, sizeof(newcmd) - nl,
				  "setenv bootargs " ENV_BOOTARGS_ARG ";");
	rest = bc + hit + 16;	/* strlen("setenv bootargs;") == 16 */
	rl = (uint32_t)bw_strlen(rest);
	if (nl + rl + 1U > sizeof(newcmd))
		return -1;
	bw_memcpy(newcmd + nl, rest, rl + 1U);
	nl += rl;

	bw_memset(s_env_new, 0xff, NAND_BLOCK_SIZE);
	dst_off = 4;
	for (i = 0; i < n; i++) {
		const uint8_t *src;
		uint32_t len;
		if (i == bootcmd_idx) {
			src = (const uint8_t *)newcmd;
			len = nl;
		} else {
			src = s_env_buf + ent_off[i];
			len = ent_len[i];
		}
		if (dst_off + len + 2U > NAND_BLOCK_SIZE)
			return -1;
		bw_memcpy(s_env_new + dst_off, src, len);
		dst_off += len;
		s_env_new[dst_off++] = 0;
	}
	s_env_new[dst_off++] = 0;
	le32_w(s_env_new, crc32_ieee(s_env_new + 4, NAND_BLOCK_SIZE - 4U));

	npages = (dst_off + NAND_PAGE_SIZE - 1U) / NAND_PAGE_SIZE;
	if (nand_erase_block(env_blk) != 0)
		return -1;
	for (p = 0; p < npages; p++) {
		if (nand_write_page(env_blk, p, s_env_new + p * NAND_PAGE_SIZE) != 0)
			return -1;
	}
	for (p = 0; p < npages; p++) {
		if (nand_read_page(env_blk, p, pg) != 0 ||
		    bw_memcmp(pg, s_env_new + p * NAND_PAGE_SIZE, NAND_PAGE_SIZE) != 0)
			return -1;
	}
	bprintf("[BootWeb] Fixed U-Boot env bootargs (blk=%u): %s\n",
		env_blk, ENV_BOOTARGS_ARG);
	return 0;
}

/* --- NAND 读写自检（诊断用）：写一页 → 回读 → 报告差异 --- */

