/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <unistd.h>
#include <stdarg.h>
#ifndef PONWRT_FIRMWARE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mount.h>
#include <sys/socket.h>
#endif

#define MTD_PAGE_SIZE		2048U
#define MTD_BLOCK_SIZE		(128U * 1024U)
#define MTD1_SIZE		0xe0000U
#define MTD1_ENV_OFF		0xa0000U
#define MTD1_ENV_SIZE		0x20000U
#define MTD6_SIZE		0x100000U
#define MTD7_SIZE_CU		0x3000000U
#define MTD7_SIZE_CT		0x2300000U
#define MTD8_SIZE_CU		0x3000000U
#define MTD8_SIZE_CT		0x2300000U
#define MTD8_UNIFIED_SIZE	0x0c980000U

#define ZXBW_STATE_MAGIC	0x5742585aU
#define ZXBW_STATE_VERSION	1U
#define ZXBW_MODE_OWRT		0U
#define ZXBW_MODE_BOOTWEB	2U
#define ZXBW_BOARD_MASK		0x30U
#define ZXBW_BOARD_F7610U	0x10U
#define ZXBW_BOARD_F7610M0	0x20U

/* Linux mtd-abi ioctl definitions (avoid kernel-header version dependency) */
struct mtd_erase_info_user {
	uint32_t start;
	uint32_t length;
};
#define MEMERASE		_IOW('M', 2, struct mtd_erase_info_user)
#define MEMGETBADBLOCK		_IOW('M', 11, int64_t)

struct zxbw_state {
	uint32_t magic;
	uint32_t version;
	uint32_t mode;
	uint8_t  mac[6];
	uint8_t  mac_valid;
	uint8_t  reserved0;
	char     sn[32];
	uint32_t crc32;
};

static uint32_t crc32_ieee(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xffffffffU;
	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc & 1U) ? ((crc >> 1) ^ 0xedb88320U) : (crc >> 1);
	}
	return crc ^ 0xffffffffU;
}

#ifndef PONWRT_FIRMWARE
static void step(const char *fmt, ...)
{
	va_list ap;
	fputs("[ctl] ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static uint32_t le32_r(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void le32_w(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}
#endif

static uint32_t be32_r(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

static int find_mtd_info(const char *label, int *idx_out, uint32_t *size_out)
{
	FILE *fp = fopen("/proc/mtd", "r");
	char line[256];
	int found = -1;
	uint32_t found_sz = 0;
	if (!fp) {
		perror("fopen /proc/mtd");
		return -1;
	}
	while (fgets(line, sizeof(line), fp)) {
		int idx = -1;
		unsigned long sz = 0, esz = 0;
		char name[64] = {0};
		if (sscanf(line, "mtd%d: %lx %lx \"%63[^\"]\"", &idx, &sz, &esz, name) == 4) {
			if (strcmp(name, label) == 0) {
				if (esz != MTD_BLOCK_SIZE) {
					fprintf(stderr,
						"Error: mtd%d (%s) erasesize=0x%lx mismatch!\n",
						idx, name, esz);
					fclose(fp);
					return -1;
				}
				found = idx;
				found_sz = (uint32_t)sz;
				break;
			}
		}
	}
	fclose(fp);
	if (found < 0)
		return -1;
	*idx_out = found;
	if (size_out)
		*size_out = found_sz;
	return 0;
}

static int detect_device_mtd(int *mtd1_idx, int *mtd6_idx, int *mtd8_idx,
			     uint8_t *board_flag)
{
	int m1 = -1, m6 = -1, m7 = -1, m8 = -1;
	uint32_t s1 = 0, s6 = 0, s7 = 0, s8 = 0;
	int is_middle = 0;

	if (find_mtd_info("u-boot", &m1, &s1) != 0 || s1 != MTD1_SIZE) {
		fprintf(stderr, "Error: valid 'u-boot' partition (0x%x) not found\n", MTD1_SIZE);
		return -1;
	}

	if (find_mtd_info("middleware", &m6, &s6) == 0) {
		is_middle = 0;
	} else if (find_mtd_info("middle", &m6, &s6) == 0) {
		is_middle = 1;
	} else {
		fprintf(stderr, "Error: MTD partition 'middleware' or 'middle' not found\n");
		return -1;
	}
	if (s6 != MTD6_SIZE) {
		fprintf(stderr, "Error: mtd%d size=0x%x mismatch (expected 0x%x)\n",
			m6, s6, MTD6_SIZE);
		return -1;
	}

	if (find_mtd_info("kernel1", &m7, &s7) != 0 ||
	    (s7 != MTD7_SIZE_CU && s7 != MTD7_SIZE_CT)) {
		fprintf(stderr, "Error: valid 'kernel1' partition not found (sz=0x%x)\n", s7);
		return -1;
	}

	if (find_mtd_info("kernel2", &m8, &s8) != 0 ||
	    (s8 != MTD8_SIZE_CU && s8 != MTD8_SIZE_CT && s8 != MTD8_UNIFIED_SIZE)) {
		fprintf(stderr, "Error: valid 'kernel2' partition not found (sz=0x%x)\n", s8);
		return -1;
	}
	(void)m7;

	if (is_middle || s7 == MTD7_SIZE_CT || s8 == MTD8_SIZE_CT) {
		if (s7 != MTD7_SIZE_CT) {
			fprintf(stderr, "Error: F7610M0 kernel1 size=0x%x mismatch\n", s7);
			return -1;
		}
		*board_flag = ZXBW_BOARD_F7610M0;
	} else {
		*board_flag = ZXBW_BOARD_F7610U;
	}

	*mtd1_idx = m1;
	*mtd6_idx = m6;
	*mtd8_idx = m8;
	return 0;
}

static int read_exact(int fd, off_t off, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t got = 0;
	if (lseek(fd, off, SEEK_SET) < 0)
		return -1;
	while (got < len) {
		ssize_t r = read(fd, p + got, len - got);
		if (r <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			return -1;
		}
		got += (size_t)r;
	}
	return 0;
}

static int write_exact(int fd, off_t off, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t put = 0;
	if (lseek(fd, off, SEEK_SET) < 0)
		return -1;
	while (put < len) {
		ssize_t w = write(fd, p + put, len - put);
		if (w <= 0) {
			if (w < 0 && errno == EINTR)
				continue;
			return -1;
		}
		put += (size_t)w;
	}
	return 0;
}

static int is_bad_block(int fd, uint32_t off)
{
	int64_t o = (int64_t)off;
	int r = ioctl(fd, MEMGETBADBLOCK, &o);
	return (r > 0) ? 1 : 0;
}

static int erase_block(int fd, uint32_t off)
{
	struct mtd_erase_info_user ei = { off, MTD_BLOCK_SIZE };
	return ioctl(fd, MEMERASE, &ei);
}

static int find_mtd6_state_offset(int fd, uint32_t *off_out)
{
	for (int off = (int)(MTD6_SIZE - MTD_BLOCK_SIZE);
	     off >= (int)(MTD6_SIZE / 2U); off -= (int)MTD_BLOCK_SIZE) {
		if (!is_bad_block(fd, (uint32_t)off)) {
			*off_out = (uint32_t)off;
			return 0;
		}
	}
	return -1;
}

static int load_state(int mtd6_idx, struct zxbw_state *st)
{
	char dev[32];
	uint8_t pg[MTD_PAGE_SIZE];
	uint32_t off = 0;
	int fd;

	memset(st, 0, sizeof(*st));
	st->magic = ZXBW_STATE_MAGIC;
	st->version = ZXBW_STATE_VERSION;
	st->mode = ZXBW_MODE_OWRT;

	snprintf(dev, sizeof(dev), "/dev/mtd%d", mtd6_idx);
	fd = open(dev, O_RDONLY);
	if (fd < 0)
		return -1;
	if (find_mtd6_state_offset(fd, &off) != 0 ||
	    read_exact(fd, (off_t)off, pg, sizeof(pg)) != 0) {
		close(fd);
		return -1;
	}
	close(fd);

	const struct zxbw_state *disk = (const struct zxbw_state *)pg;
	if (disk->magic != ZXBW_STATE_MAGIC || disk->version != ZXBW_STATE_VERSION)
		return -1;
	if (crc32_ieee(disk, offsetof(struct zxbw_state, crc32)) != disk->crc32)
		return -1;
	memcpy(st, disk, sizeof(*st));
	return 0;
}

static int save_state(int mtd6_idx, const struct zxbw_state *st_in)
{
	char dev[32];
	uint8_t pg[MTD_PAGE_SIZE], verify[MTD_PAGE_SIZE];
	struct zxbw_state st = *st_in;
	uint32_t off = 0;
	int fd;

	st.magic = ZXBW_STATE_MAGIC;
	st.version = ZXBW_STATE_VERSION;
	st.crc32 = crc32_ieee(&st, offsetof(struct zxbw_state, crc32));
	memset(pg, 0xff, sizeof(pg));
	memcpy(pg, &st, sizeof(st));

	snprintf(dev, sizeof(dev), "/dev/mtd%d", mtd6_idx);
	fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror("open mtd6 rw");
		return -1;
	}
	if (find_mtd6_state_offset(fd, &off) != 0 ||
	    erase_block(fd, off) != 0 ||
	    write_exact(fd, (off_t)off, pg, sizeof(pg)) != 0 ||
	    read_exact(fd, (off_t)off, verify, sizeof(verify)) != 0 ||
	    memcmp(pg, verify, sizeof(pg)) != 0) {
		fprintf(stderr, "Error: failed writing ZXBW state to %s @ 0x%x\n", dev, off);
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

#ifndef PONWRT_FIRMWARE
static int parse_mac_str(const char *s, uint8_t mac[6])
{
	unsigned int b[6];
	if (sscanf(s, "%02x:%02x:%02x:%02x:%02x:%02x",
		   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6)
		return -1;
	for (int i = 0; i < 6; i++)
		mac[i] = (uint8_t)b[i];
	return ((mac[0] & 1U) == 0) ? 0 : -1;
}

static void detect_identity_from_system(uint8_t mac[6], uint8_t *mac_ok, char sn[32])
{
	*mac_ok = 0;
	sn[0] = '\0';

	/* 1. Try /tagparam/paramtag or /sys/class/net/lan1/address */
	FILE *fp = fopen("/tagparam/paramtag", "rb");
	if (fp) {
		uint8_t buf[2048];
		size_t n = fread(buf, 1, sizeof(buf), fp);
		fclose(fp);
		if (n >= 28 && memcmp(buf, "TAGH", 4) == 0) {
			size_t pos = 20;
			while (pos + 6 <= n) {
				uint16_t tag = (uint16_t)(buf[pos] | (buf[pos + 1] << 8));
				uint16_t alen = (uint16_t)(buf[pos + 4] | (buf[pos + 5] << 8));
				if (pos + 6 + alen > n)
					break;
				if (tag == 0x0100 && alen == 6) {
					memcpy(mac, buf + pos + 6, 6);
					*mac_ok = 1;
				} else if (tag == 0x0300 && alen > 0 && alen < 32) {
					memcpy(sn, buf + pos + 6, alen);
					sn[alen] = '\0';
				}
				size_t step = ((6 + alen + 3) / 4) * 4;
				if (!step)
					break;
				pos += step;
			}
		}
	}

	if (!*mac_ok) {
		fp = fopen("/sys/class/net/lan1/address", "r");
		if (!fp)
			fp = fopen("/sys/class/net/eth0/address", "r");
		if (fp) {
			char line[64];
			if (fgets(line, sizeof(line), fp) && parse_mac_str(line, mac) == 0)
				*mac_ok = 1;
			fclose(fp);
		}
	}
}
#endif

static int check_bootweb_installed(int mtd6_idx)
{
	char dev[32];
	uint8_t hdr[64];
	int fd, ok = 0;
	snprintf(dev, sizeof(dev), "/dev/mtd%d", mtd6_idx);
	fd = open(dev, O_RDONLY);
	if (fd < 0)
		return 0;
	for (uint32_t off = 0; off < MTD6_SIZE / 2U; off += MTD_BLOCK_SIZE) {
		if (is_bad_block(fd, off))
			continue;
		if (read_exact(fd, (off_t)off, hdr, sizeof(hdr)) == 0 &&
		    be32_r(hdr) == 0x27051956U && be32_r(hdr + 16) == 0x8f000000U)
			ok = 1;
		break;
	}
	close(fd);
	return ok;
}

static const char *mode_str(uint32_t m)
{
	if (m == ZXBW_MODE_BOOTWEB)
		return "bootweb";
	return "owrt";
}

static int cmd_status(int mtd6_idx)
{
	struct zxbw_state st;
	int st_ok = (load_state(mtd6_idx, &st) == 0);
	int bw_ok = check_bootweb_installed(mtd6_idx);

	printf("boot_mode: %s\n", st_ok ? mode_str(st.mode) : "owrt (default)");
	printf("bootweb: %s (mtd%d)\n", bw_ok ? "installed" : "not_installed", mtd6_idx);
	return 0;
}

#ifndef PONWRT_FIRMWARE
static int cmd_diag(int mtd1_idx, int mtd6_idx, int mtd8_idx, uint8_t board_flag)
{
	struct rlimit rl;
	uint8_t buf[4096];
	char dev[32];

	printf("uid=%u\n", (unsigned)getuid());
	if (getrlimit(RLIMIT_STACK, &rl) == 0)
		printf("stack_rlimit: cur=%llu max=%llu\n",
		       (unsigned long long)rl.rlim_cur,
		       (unsigned long long)rl.rlim_max);
	printf("detected: mtd1=%d mtd6=%d mtd8=%d board=0x%02x\n",
	       mtd1_idx, mtd6_idx, mtd8_idx, board_flag);

	FILE *fp = fopen("/proc/mtd", "r");
	if (fp) {
		char line[256];
		while (fgets(line, sizeof(line), fp))
			fputs(line, stdout);
		fclose(fp);
	} else {
		perror("/proc/mtd");
	}

	snprintf(dev, sizeof(dev), "/dev/mtd%d", mtd1_idx);
	int fd = open(dev, O_RDONLY);
	if (fd < 0) {
		perror(dev);
	} else {
		if (read_exact(fd, 0, buf, sizeof(buf)) == 0)
			printf("%s first words: %08x %08x %08x %08x\n", dev,
			       le32_r(buf), le32_r(buf + 4), le32_r(buf + 8), le32_r(buf + 12));
		else
			perror("read mtd1");
		uint8_t *env = malloc(MTD1_ENV_SIZE);
		if (!env) {
			fprintf(stderr, "diag: out of memory\n");
		} else if (read_exact(fd, MTD1_ENV_OFF, env, MTD1_ENV_SIZE) == 0) {
			uint32_t stored = le32_r(env);
			uint32_t calc = crc32_ieee(env + 4, MTD1_ENV_SIZE - 4);
			printf("mtd1 env crc stored=%08x calc=%08x %s\n",
			       stored, calc, stored == calc ? "OK" : "MISMATCH");
		} else {
			perror("read mtd1 env");
		}
		free(env);
		close(fd);
	}

	snprintf(dev, sizeof(dev), "/dev/mtd%d", mtd6_idx);
	fd = open(dev, O_RDONLY);
	if (fd < 0) {
		perror(dev);
	} else {
		if (read_exact(fd, 0, buf, 64) == 0)
			printf("%s magic=%08x type=%08x\n", dev, be32_r(buf), be32_r(buf + 16));
		else
			perror("read mtd6");
		close(fd);
	}

	snprintf(dev, sizeof(dev), "/dev/mtd%d", mtd8_idx);
	fd = open(dev, O_RDONLY);
	if (fd < 0) {
		perror(dev);
	} else {
		if (read_exact(fd, 0, buf, 64) == 0)
			printf("%s first words: %08x %08x %08x %08x\n", dev,
			       le32_r(buf), le32_r(buf + 4), le32_r(buf + 8), le32_r(buf + 12));
		else
			perror("read mtd8");
		close(fd);
	}
	return 0;
}
#endif

static int cmd_mode(int mtd6_idx, const char *target, uint8_t board_flag)
{
	struct zxbw_state st;
	uint32_t new_mode;

	if (strcmp(target, "owrt") == 0)
		new_mode = ZXBW_MODE_OWRT;
	else if (strcmp(target, "bootweb") == 0)
		new_mode = ZXBW_MODE_BOOTWEB;
	else {
		fprintf(stderr, "Invalid mode '%s' (expect owrt|bootweb)\n", target);
		return 1;
	}

	load_state(mtd6_idx, &st);
#ifndef PONWRT_FIRMWARE
	if (!st.mac_valid || !st.sn[0]) {
		uint8_t mac[6];
		uint8_t mac_ok = 0;
		char sn[32];
		detect_identity_from_system(mac, &mac_ok, sn);
		if (!st.mac_valid && mac_ok) {
			memcpy(st.mac, mac, 6);
			st.mac_valid = 1;
		}
		if (!st.sn[0] && sn[0])
			snprintf(st.sn, sizeof(st.sn), "%s", sn);
	}
#endif
	if ((st.reserved0 & ZXBW_BOARD_MASK) == 0U && board_flag != 0U)
		st.reserved0 |= (board_flag & ZXBW_BOARD_MASK);
	st.mode = new_mode;
	if (save_state(mtd6_idx, &st) != 0)
		return 1;
	printf("Next boot target set to '%s'.\n", target);
	return 0;
}

#ifndef PONWRT_FIRMWARE
struct kv_pair {
	char key[64];
	char val[512];
};

static int update_env_block(uint8_t *env_blk)
{
	uint32_t stored_crc = le32_r(env_blk);
	uint32_t calc_crc = crc32_ieee(env_blk + 4, MTD1_ENV_SIZE - 4);
	if (stored_crc != calc_crc) {
		fprintf(stderr, "Error: U-Boot env CRC mismatch (0x%08x != 0x%08x)!\n",
			stored_crc, calc_crc);
		return -1;
	}

	/* static: keep this 54 KiB table out of the (possibly small) stack */
	static struct kv_pair kvs[96];
	int nkv = 0;
	const char *p = (const char *)(env_blk + 4);
	const char *end = (const char *)(env_blk + MTD1_ENV_SIZE);

	while (p < end && *p != '\0' && (uint8_t)*p != 0xffU && nkv < 96) {
		const char *eq = strchr(p, '=');
		size_t slen = strlen(p);
		if (eq && eq > p) {
			size_t klen = (size_t)(eq - p);
			size_t vlen = slen - klen - 1;
			if (klen < sizeof(kvs[0].key) && vlen < sizeof(kvs[0].val)) {
				memcpy(kvs[nkv].key, p, klen);
				kvs[nkv].key[klen] = '\0';
				memcpy(kvs[nkv].val, eq + 1, vlen);
				kvs[nkv].val[vlen] = '\0';
				nkv++;
			}
		}
		p += slen + 1;
	}

	static const char *const bootcmd_val =
		"mw.l 0x8c000000 0; nand read 0x8e000000 0x580000 0x40000; "
		"bootm 0x8e000000; setenv bootargs console=ttyAMA0 root=/dev/ubiblock0_1 rootfstype=squashfs; bootm 0x8c000000";

	struct kv_pair updates[] = {
		{ "bootdelay", "1" },
		{ "ethact", "none" },
		{ "ethrotate", "no" },
		{ "serverip", "0.0.0.0" },
		{ "bootcmd", "" },
		{ ".flags", "bootcmd:sr" },
	};
	snprintf(updates[4].val, sizeof(updates[4].val), "%s", bootcmd_val);

	for (size_t u = 0; u < sizeof(updates) / sizeof(updates[0]); u++) {
		int found = 0;
		for (int i = 0; i < nkv; i++) {
			if (strcmp(kvs[i].key, updates[u].key) == 0) {
				snprintf(kvs[i].val, sizeof(kvs[i].val), "%s", updates[u].val);
				found = 1;
				break;
			}
		}
		if (!found && nkv < 96) {
			kvs[nkv++] = updates[u];
		}
	}

	/* Remove obsolete dual-system oemboot variable if present */
	for (int i = 0; i < nkv; i++) {
		if (strcmp(kvs[i].key, "oemboot") == 0) {
			for (int j = i; j + 1 < nkv; j++)
				kvs[j] = kvs[j + 1];
			nkv--;
			break;
		}
	}

	/* Ensure ".flags" is placed AFTER "bootcmd" so env_import creates bootcmd first */
	int flags_idx = -1, bootcmd_idx = -1;
	for (int i = 0; i < nkv; i++) {
		if (strcmp(kvs[i].key, ".flags") == 0)
			flags_idx = i;
		else if (strcmp(kvs[i].key, "bootcmd") == 0)
			bootcmd_idx = i;
	}
	if (flags_idx >= 0 && bootcmd_idx >= 0 && flags_idx < bootcmd_idx) {
		struct kv_pair tmp = kvs[flags_idx];
		kvs[flags_idx] = kvs[bootcmd_idx];
		kvs[bootcmd_idx] = tmp;
	}

	memset(env_blk, 0xff, MTD1_ENV_SIZE);
	size_t off = 4;
	for (int i = 0; i < nkv; i++) {
		size_t need = strlen(kvs[i].key) + 1 + strlen(kvs[i].val) + 1;
		if (off + need + 1 >= MTD1_ENV_SIZE) {
			fprintf(stderr, "Error: env overflow\n");
			return -1;
		}
		int w = snprintf((char *)(env_blk + off), MTD1_ENV_SIZE - off,
				 "%s=%s", kvs[i].key, kvs[i].val);
		off += (size_t)w + 1;
	}
	env_blk[off] = '\0';
	le32_w(env_blk, crc32_ieee(env_blk + 4, MTD1_ENV_SIZE - 4));
	return 0;
}
#endif

static int write_bootweb_image(int mtd6_idx, const char *img_path)
{
	struct stat st_file;
	if (stat(img_path, &st_file) != 0 || st_file.st_size < 128 ||
	    st_file.st_size > 0x80000) {
		fprintf(stderr, "Error: invalid bootweb.uImage '%s'\n", img_path);
		return 1;
	}

	size_t padded_len = (((size_t)st_file.st_size + MTD_PAGE_SIZE - 1U) / MTD_PAGE_SIZE) *
			    MTD_PAGE_SIZE;
	uint8_t *img_buf = malloc(padded_len);
	uint8_t *verify_buf = malloc(padded_len);
	if (!img_buf || !verify_buf) {
		free(img_buf);
		free(verify_buf);
		return 1;
	}
	memset(img_buf, 0xff, padded_len);

	FILE *fp = fopen(img_path, "rb");
	if (!fp || fread(img_buf, 1, (size_t)st_file.st_size, fp) != (size_t)st_file.st_size) {
		fprintf(stderr, "Error: failed reading '%s'\n", img_path);
		if (fp) fclose(fp);
		free(img_buf);
		free(verify_buf);
		return 1;
	}
	fclose(fp);

	if (be32_r(img_buf) != 0x27051956U || be32_r(img_buf + 16) != 0x8f000000U) {
		fprintf(stderr, "Error: '%s' is not a valid BootWeb uImage\n", img_path);
		free(img_buf);
		free(verify_buf);
		return 1;
	}

	char dev6[32];
	snprintf(dev6, sizeof(dev6), "/dev/mtd%d", mtd6_idx);
	int fd6 = open(dev6, O_RDWR);
	if (fd6 < 0) {
		perror("open mtd6 rw");
		free(img_buf);
		free(verify_buf);
		return 1;
	}

	size_t left = padded_len, img_off = 0;
	uint32_t cur_blk_off = 0;
	while (left > 0 && cur_blk_off < MTD6_SIZE / 2U) {
		if (is_bad_block(fd6, cur_blk_off)) {
			cur_blk_off += MTD_BLOCK_SIZE;
			continue;
		}
		size_t chunk = (left > MTD_BLOCK_SIZE) ? MTD_BLOCK_SIZE : left;
		if (erase_block(fd6, cur_blk_off) != 0 ||
		    write_exact(fd6, (off_t)cur_blk_off, img_buf + img_off, chunk) != 0 ||
		    read_exact(fd6, (off_t)cur_blk_off, verify_buf + img_off, chunk) != 0 ||
		    memcmp(img_buf + img_off, verify_buf + img_off, chunk) != 0) {
			fprintf(stderr, "Error: write/verify failed on %s @ 0x%x\n",
				dev6, cur_blk_off);
			close(fd6);
			free(img_buf);
			free(verify_buf);
			return 1;
		}
		left -= chunk;
		img_off += chunk;
		cur_blk_off += MTD_BLOCK_SIZE;
	}
	close(fd6);
	free(img_buf);
	free(verify_buf);
	if (left > 0) {
		fprintf(stderr, "Error: insufficient good blocks in %s\n", dev6);
		return 1;
	}
	printf("[OK] Wrote bootweb.uImage (%zu bytes) to %s and verified.\n",
	       (size_t)st_file.st_size, dev6);
	return 0;
}

static int cmd_update_bootweb(int mtd6_idx, const char *img_path, uint8_t board_flag)
{
	struct zxbw_state st;

	if (write_bootweb_image(mtd6_idx, img_path) != 0)
		return 1;

	if (load_state(mtd6_idx, &st) != 0) {
#ifndef PONWRT_FIRMWARE
		uint8_t mac[6];
		uint8_t mac_ok = 0;
		char sn[32];
		detect_identity_from_system(mac, &mac_ok, sn);
		if (mac_ok) {
			memcpy(st.mac, mac, 6);
			st.mac_valid = 1;
		}
		if (sn[0])
			snprintf(st.sn, sizeof(st.sn), "%s", sn);
#endif
		if ((st.reserved0 & ZXBW_BOARD_MASK) == 0U && board_flag != 0U)
			st.reserved0 |= (board_flag & ZXBW_BOARD_MASK);
		st.mode = ZXBW_MODE_OWRT;
		if (save_state(mtd6_idx, &st) != 0)
			return 1;
		printf("[OK] Initialized ZXBW state in /dev/mtd%d (mode=owrt).\n", mtd6_idx);
	} else {
		printf("[OK] Preserved existing ZXBW state in /dev/mtd%d (mode=%s).\n",
		       mtd6_idx, mode_str(st.mode));
	}
	return 0;
}

#ifndef PONWRT_FIRMWARE
static int verify_oem_kernel1_intact(void)
{
	FILE *fp = fopen("/proc/csp/versionstates", "r");
	char line[256];
	unsigned int v1 = 0;
	int found = 0;
	int m7 = -1;
	uint32_t s7 = 0;
	int fd = -1;
	int ok = 0;
	uint8_t buf[4096];

	if (fp) {
		while (fgets(line, sizeof(line), fp)) {
			if (sscanf(line, "version1states : 0x%x", &v1) == 1) {
				found = 1;
				break;
			}
		}
		fclose(fp);
	}

	if (found && (v1 & 0x0cU) == 0x0cU)
		return 0;

	/*
	 * When OEM boots from kernel2 (Index 1), ZTE U-Boot sets version2states=0x8f
	 * and leaves version1states=0x83 (magic/header valid, active payload CRC bits
	 * 0x0c only populated for the booted slot). Reject 0x83 without checking mtd7
	 * only if header/CRC on flash actually fails.
	 */
	if (found && (v1 & 0x83U) != 0x83U) {
		fprintf(stderr,
			"Error: OEM kernel1 (Index 0) missing/invalid (version1states=0x%x); refusing install to protect U-Boot boot chain.\n",
			v1);
		return -1;
	}

	if (find_mtd_info("kernel1", &m7, &s7) != 0 || s7 < MTD_BLOCK_SIZE) {
		fprintf(stderr, "Error: valid 'kernel1' partition not found (sz=0x%x)\n", s7);
		return -1;
	}

	{
		char dev7[32];
		snprintf(dev7, sizeof(dev7), "/dev/mtd%d", m7);
		fd = open(dev7, O_RDONLY);
		if (fd < 0) {
			perror("open kernel1 ro");
			return -1;
		}
	}

	for (uint32_t blk = 0; blk < 8U && (blk * MTD_BLOCK_SIZE) < s7; blk++) {
		uint32_t off = blk * MTD_BLOCK_SIZE;
		if (is_bad_block(fd, off))
			continue;
		if (read_exact(fd, (off_t)off, buf, sizeof(buf)) == 0) {
			uint32_t hdr_off = le32_r(buf + 16);
			if (le32_r(buf + 0) == 0x99999999U &&
			    le32_r(buf + 4) == 0x44444444U &&
			    le32_r(buf + 8) == 0x55555555U &&
			    le32_r(buf + 12) == 0xaaaaaaaaU &&
			    hdr_off <= 0x400U) {
				uint32_t base = hdr_off + 0x14U;
				uint32_t calc = crc32_ieee(buf + base, 204U);
				uint32_t stored = le32_r(buf + base + 204U);
				if (calc == stored) {
					for (size_t i = 0x200U; i < sizeof(buf); i++) {
						if (buf[i] != 0xffU) {
							ok = 1;
							break;
						}
					}
				}
			}
		}
		break;
	}
	close(fd);

	if (!ok) {
		fprintf(stderr,
			"Error: OEM kernel1 (/dev/mtd%d) header/CRC invalid (version1states=0x%x); refusing install to protect U-Boot boot chain.\n",
			m7, v1);
		return -1;
	}

	printf("[OK] Verified OEM kernel1 (/dev/mtd%d) ZTE header & CRC32 intact (version1states=0x%x).\n",
	       m7, v1);
	return 0;
}

static void unmount_mtd6_if_mounted(int mtd6_idx)
{
	FILE *fp = fopen("/proc/mounts", "r");
	char dev[64], line[512];
	char mnts[8][256];
	int nmnt = 0;

	if (!fp)
		return;
	snprintf(dev, sizeof(dev), "/dev/mtdblock%d", mtd6_idx);
	while (fgets(line, sizeof(line), fp) && nmnt < 8) {
		char src[128] = {0}, dst[256] = {0};
		if (sscanf(line, "%127s %255s", src, dst) == 2 &&
		    strcmp(src, dev) == 0) {
			snprintf(mnts[nmnt], sizeof(mnts[0]), "%s", dst);
			nmnt++;
		}
	}
	fclose(fp);

	for (int i = nmnt - 1; i >= 0; i--) {
		sync();
		if (umount2(mnts[i], 0) != 0)
			umount2(mnts[i], MNT_DETACH);
		printf("[OK] Unmounted %s from %s before flashing BootWeb.\n", dev, mnts[i]);
	}
}

static int cmd_install(int mtd1_idx, int mtd6_idx, const char *img_path, uint8_t board_flag)
{
	step("install start (mtd1=%d mtd6=%d board=0x%02x)", mtd1_idx, mtd6_idx, board_flag);
	if (verify_oem_kernel1_intact() != 0)
		return 1;
	step("kernel1 check passed");

	unmount_mtd6_if_mounted(mtd6_idx);
	step("mtd6 unmount check passed");

	/* 1. Snapshot mtd1 and verify pre-0xA0000 RSA-signed U-Boot code */
	char dev1[32], dev6[32];
	snprintf(dev1, sizeof(dev1), "/dev/mtd%d", mtd1_idx);
	snprintf(dev6, sizeof(dev6), "/dev/mtd%d", mtd6_idx);

	uint8_t *mtd1_buf = malloc(MTD1_SIZE);
	uint8_t *mtd1_post = malloc(MTD1_SIZE);
	if (!mtd1_buf || !mtd1_post) {
		free(mtd1_buf);
		free(mtd1_post);
		return 1;
	}

	int fd1 = open(dev1, O_RDWR);
	if (fd1 < 0) {
		perror("open mtd1 rw");
		free(mtd1_buf);
		free(mtd1_post);
		return 1;
	}
	if (read_exact(fd1, 0, mtd1_buf, MTD1_SIZE) != 0) {
		fprintf(stderr, "Error: failed reading %s\n", dev1);
		close(fd1);
		free(mtd1_buf);
		free(mtd1_post);
		return 1;
	}
	if (is_bad_block(fd1, MTD1_ENV_OFF)) {
		fprintf(stderr, "Error: %s env block @ 0x%x is marked bad!\n", dev1, MTD1_ENV_OFF);
		close(fd1);
		free(mtd1_buf);
		free(mtd1_post);
		return 1;
	}
	uint32_t pre_code_crc = crc32_ieee(mtd1_buf, MTD1_ENV_OFF);
	step("mtd1 snapshot read (%u bytes), env crc=%08x", MTD1_SIZE,
	     le32_r(mtd1_buf + MTD1_ENV_OFF));

	/* 2. Write bootweb.uImage to mtd6 starting blocks (skipping bad blocks) */
	step("writing bootweb.uImage to mtd6 ...");
	if (write_bootweb_image(mtd6_idx, img_path) != 0) {
		close(fd1);
		free(mtd1_buf);
		free(mtd1_post);
		return 1;
	}
	step("bootweb.uImage written");

	/* 3. Initialize ZXBW state in mtd6 tail block */
	struct zxbw_state st;
	load_state(mtd6_idx, &st);
	if (!st.mac_valid || !st.sn[0]) {
		uint8_t mac[6];
		uint8_t mac_ok = 0;
		char sn[32];
		detect_identity_from_system(mac, &mac_ok, sn);
		if (!st.mac_valid && mac_ok) {
			memcpy(st.mac, mac, 6);
			st.mac_valid = 1;
		}
		if (!st.sn[0] && sn[0])
			snprintf(st.sn, sizeof(st.sn), "%s", sn);
	}
	if ((st.reserved0 & ZXBW_BOARD_MASK) == 0U && board_flag != 0U)
		st.reserved0 |= (board_flag & ZXBW_BOARD_MASK);
	st.mode = ZXBW_MODE_BOOTWEB;
	step("saving ZXBW state ...");
	if (save_state(mtd6_idx, &st) != 0) {
		close(fd1);
		free(mtd1_buf);
		free(mtd1_post);
		return 1;
	}
	step("ZXBW state saved");
	printf("[OK] Initialized ZXBW state in %s (mode=bootweb).\n", dev6);

	/* 4. Update ONLY mtd1+0xA0000..0xC0000 and verify pre-0xA0000 is untouched */
	step("updating U-Boot env block ...");
	uint8_t *new_env = malloc(MTD1_ENV_SIZE);
	if (!new_env) {
		close(fd1);
		free(mtd1_buf);
		free(mtd1_post);
		return 1;
	}
	memcpy(new_env, mtd1_buf + MTD1_ENV_OFF, MTD1_ENV_SIZE);
	if (update_env_block(new_env) != 0) {
		free(new_env);
		close(fd1);
		free(mtd1_buf);
		free(mtd1_post);
		return 1;
	}
	if (erase_block(fd1, MTD1_ENV_OFF) != 0 ||
	    write_exact(fd1, (off_t)MTD1_ENV_OFF, new_env, MTD1_ENV_SIZE) != 0 ||
	    read_exact(fd1, 0, mtd1_post, MTD1_SIZE) != 0) {
		fprintf(stderr, "Error: failed updating env block in %s!\n", dev1);
		free(new_env);
		close(fd1);
		free(mtd1_buf);
		free(mtd1_post);
		return 1;
	}
	free(new_env);
	step("env block updated");
	close(fd1);

	uint32_t post_code_crc = crc32_ieee(mtd1_post, MTD1_ENV_OFF);
	free(mtd1_buf);
	free(mtd1_post);
	if (pre_code_crc != post_code_crc) {
		fprintf(stderr, "CRITICAL ERROR: %s code area CRC changed (0x%08x -> 0x%08x)!\n",
			dev1, pre_code_crc, post_code_crc);
		return 1;
	}
	printf("[OK] Updated U-Boot env (%s+0x%x) with .flags=bootcmd:sr; code CRC=0x%08x intact.\n",
	       dev1, MTD1_ENV_OFF, post_code_crc);

	/* 5. Remove legacy dual-system / oem-kboot artifacts if present */
	struct stat st_apps;
	if (stat("/opt/cu/apps", &st_apps) == 0 && S_ISDIR(st_apps.st_mode)) {
		struct stat st_tt;
		if (stat("/opt/cu/apps/tt", &st_tt) == 0 && S_ISDIR(st_tt.st_mode)) {
			FILE *uf = fopen("/opt/cu/apps/tt/ufwmg", "w");
			if (uf) {
				fputs("#!/bin/sh\nexec /bin/ufwmg \"$@\"\n", uf);
				fclose(uf);
				chmod("/opt/cu/apps/tt/ufwmg", 0755);
			}
		}
		unlink("/opt/cu/apps/owrt");
		unlink("/opt/cu/apps/.owrt-boot/zx_kboot.ko");
		unlink("/opt/cu/apps/.owrt-boot/mode");
		printf("[OK] Cleaned legacy dual-system hooks.\n");
	}

	step("install complete");
	return 0;
}

static int cmd_tcp_send(int port, const char *path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		perror("open tcp-send path");
		return 1;
	}
	int srv = socket(AF_INET, SOCK_STREAM, 0);
	if (srv < 0) {
		perror("socket");
		close(fd);
		return 1;
	}
	int one = 1;
	setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)port);
	if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(srv, 1) < 0) {
		perror("bind/listen");
		close(srv);
		close(fd);
		return 1;
	}
	int cli = accept(srv, NULL, NULL);
	close(srv);
	if (cli < 0) {
		perror("accept");
		close(fd);
		return 1;
	}
	uint8_t buf[32768];
	uint64_t total = 0;
	uint32_t crc = 0xffffffffU;
	for (;;) {
		ssize_t r = read(fd, buf, sizeof(buf));
		if (r < 0) {
			if (errno == EINTR) continue;
			close(cli);
			close(fd);
			return 1;
		}
		if (r == 0) break;
		for (ssize_t i = 0; i < r; i++) {
			crc ^= buf[i];
			for (int b = 0; b < 8; b++)
				crc = (crc & 1U) ? ((crc >> 1) ^ 0xedb88320U) : (crc >> 1);
		}
		ssize_t off = 0;
		while (off < r) {
			ssize_t w = write(cli, buf + off, (size_t)(r - off));
			if (w <= 0) {
				if (w < 0 && errno == EINTR) continue;
				close(cli);
				close(fd);
				return 1;
			}
			off += w;
		}
		total += (uint64_t)r;
	}
	close(cli);
	close(fd);
	printf("%llu %08x\n", (unsigned long long)total, crc ^ 0xffffffffU);
	return 0;
}
#endif

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);

#ifndef PONWRT_FIRMWARE
	if (argc >= 4 && strcmp(argv[1], "tcp-send") == 0)
		return cmd_tcp_send(atoi(argv[2]), argv[3]);
#endif

	int mtd1_idx = -1, mtd6_idx = -1, mtd8_idx = -1;
	uint8_t board_flag = 0;

	if (detect_device_mtd(&mtd1_idx, &mtd6_idx, &mtd8_idx, &board_flag) != 0)
		return 1;
	(void)mtd1_idx;
	(void)mtd8_idx;

	if (argc < 2 || strcmp(argv[1], "status") == 0)
		return cmd_status(mtd6_idx);

	if (strcmp(argv[1], "mode") == 0) {
		if (argc < 3) {
			fprintf(stderr, "Usage: %s mode <owrt|bootweb>\n", argv[0]);
			return 1;
		}
		return cmd_mode(mtd6_idx, argv[2], board_flag);
	}

	if (strcmp(argv[1], "owrt") == 0 || strcmp(argv[1], "bootweb") == 0)
		return cmd_mode(mtd6_idx, argv[1], board_flag);

#ifndef PONWRT_FIRMWARE
	if (strcmp(argv[1], "install") == 0) {
		if (argc < 3) {
			fprintf(stderr, "Usage: %s install <bootweb.uImage>\n", argv[0]);
			return 1;
		}
		return cmd_install(mtd1_idx, mtd6_idx, argv[2], board_flag);
	}

	if (strcmp(argv[1], "diag") == 0)
		return cmd_diag(mtd1_idx, mtd6_idx, mtd8_idx, board_flag);
#endif

	if (strcmp(argv[1], "update-bootweb") == 0) {
		if (argc < 3) {
			fprintf(stderr, "Usage: %s update-bootweb <bootweb.uImage>\n", argv[0]);
			return 1;
		}
		return cmd_update_bootweb(mtd6_idx, argv[2], board_flag);
	}

#ifdef PONWRT_FIRMWARE
	fprintf(stderr,
		"Usage: %s {status|mode <owrt|bootweb>|owrt|bootweb|update-bootweb <bootweb.uImage>}\n",
		argv[0]);
#else
	fprintf(stderr,
		"Usage: %s {status|mode <owrt|bootweb>|install <bootweb.uImage>|diag|update-bootweb <bootweb.uImage>}\n",
		argv[0]);
#endif
	return 1;
}
