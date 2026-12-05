/* SPDX-License-Identifier: GPL-2.0 */
/* Minimal zero-libc AArch64 Linux TCP file receiver with IEEE CRC32 report.
 * Usage: zx_recv <port> <output_path>
 */

#define SYS_openat	56
#define SYS_close	57
#define SYS_read	63
#define SYS_write	64
#define SYS_fsync	82
#define SYS_exit	93
#define SYS_socket	198
#define SYS_bind	200
#define SYS_listen	201
#define SYS_accept	202
#define SYS_setsockopt	208

#define AT_FDCWD	(-100L)
#define O_WRONLY	1
#define O_CREAT		0100
#define O_TRUNC		01000
#define AF_INET		2
#define SOCK_STREAM	1
#define SOL_SOCKET	1
#define SO_REUSEADDR	2

struct sockaddr_in {
	unsigned short sin_family;
	unsigned short sin_port;
	unsigned int sin_addr;
	unsigned char sin_zero[8];
};

static long sc3(long nr, long a0, long a1, long a2)
{
	register long x8 asm("x8") = nr;
	register long x0 asm("x0") = a0;
	register long x1 asm("x1") = a1;
	register long x2 asm("x2") = a2;
	asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
	return x0;
}

static long sc4(long nr, long a0, long a1, long a2, long a3)
{
	register long x8 asm("x8") = nr;
	register long x0 asm("x0") = a0;
	register long x1 asm("x1") = a1;
	register long x2 asm("x2") = a2;
	register long x3 asm("x3") = a3;
	asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
	return x0;
}

static long sc5(long nr, long a0, long a1, long a2, long a3, long a4)
{
	register long x8 asm("x8") = nr;
	register long x0 asm("x0") = a0;
	register long x1 asm("x1") = a1;
	register long x2 asm("x2") = a2;
	register long x3 asm("x3") = a3;
	register long x4 asm("x4") = a4;
	asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory");
	return x0;
}

__attribute__((noreturn))
static void sys_exit(int code)
{
	sc3(SYS_exit, code, 0, 0);
	__builtin_unreachable();
}

static int write_all(int fd, const unsigned char *buf, long len)
{
	long off = 0;
	while (off < len) {
		long w = sc3(SYS_write, fd, (long)(buf + off), len - off);
		if (w <= 0)
			return -1;
		off += w;
	}
	return 0;
}

static unsigned int parse_u16(const char *s)
{
	unsigned int v = 0;
	while (*s >= '0' && *s <= '9') {
		v = v * 10 + (unsigned int)(*s - '0');
		s++;
	}
	return v;
}

static unsigned int crc32_update(unsigned int crc, const unsigned char *buf, long len)
{
	long i;
	int b;
	crc = ~crc;
	for (i = 0; i < len; i++) {
		crc ^= buf[i];
		for (b = 0; b < 8; b++)
			crc = (crc & 1U) ? ((crc >> 1) ^ 0xedb88320U) : (crc >> 1);
	}
	return ~crc;
}

static int fmt_reply(char *dst, unsigned long long total, unsigned int crc)
{
	char tmp[32];
	int n = 0, i = 0, j;
	static const char hex[] = "0123456789abcdef";

	if (total == 0) {
		tmp[n++] = '0';
	} else {
		while (total > 0) {
			tmp[n++] = (char)('0' + (total % 10));
			total /= 10;
		}
	}
	while (n > 0)
		dst[i++] = tmp[--n];
	dst[i++] = ' ';
	for (j = 7; j >= 0; j--)
		dst[i++] = hex[(crc >> (j * 4)) & 0xfU];
	dst[i++] = '\n';
	return i;
}

static unsigned char rx_buf[65536];

void c_main(long *sp)
{
	long argc = sp[0];
	const char **argv = (const char **)(sp + 1);
	unsigned int port;
	const char *out_path;
	int srv, cli, fd, opt = 1;
	struct sockaddr_in addr;
	unsigned long long total = 0;
	unsigned int crc = 0;
	char reply[64];
	int rlen;

	if (argc < 3)
		sys_exit(1);

	port = parse_u16(argv[1]);
	out_path = argv[2];
	if (port == 0 || port > 65535)
		sys_exit(2);

	srv = (int)sc3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	if (srv < 0)
		sys_exit(3);

	sc5(SYS_setsockopt, srv, SOL_SOCKET, SO_REUSEADDR, (long)&opt, sizeof(opt));

	for (rlen = 0; rlen < (int)sizeof(addr); rlen++)
		((unsigned char *)&addr)[rlen] = 0;
	addr.sin_family = AF_INET;
	addr.sin_port = (unsigned short)(((port & 0xffU) << 8) | ((port >> 8) & 0xffU));
	addr.sin_addr = 0;

	if (sc3(SYS_bind, srv, (long)&addr, sizeof(addr)) < 0)
		sys_exit(4);
	if (sc3(SYS_listen, srv, 1, 0) < 0)
		sys_exit(5);

	cli = (int)sc4(SYS_accept, srv, 0, 0, 0);
	if (cli < 0)
		sys_exit(6);

	fd = (int)sc4(SYS_openat, AT_FDCWD, (long)out_path,
		      O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0) {
		sc3(SYS_close, cli, 0, 0);
		sc3(SYS_close, srv, 0, 0);
		sys_exit(7);
	}

	for (;;) {
		long n = sc3(SYS_read, cli, (long)rx_buf, sizeof(rx_buf));
		if (n < 0)
			sys_exit(8);
		if (n == 0)
			break;
		if (write_all(fd, rx_buf, n) < 0)
			sys_exit(9);
		crc = crc32_update(crc, rx_buf, n);
		total += (unsigned long long)n;
	}

	sc3(SYS_fsync, fd, 0, 0);
	sc3(SYS_close, fd, 0, 0);

	rlen = fmt_reply(reply, total, crc);
	write_all(cli, (const unsigned char *)reply, rlen);
	sc3(SYS_close, cli, 0, 0);
	sc3(SYS_close, srv, 0, 0);
	sys_exit(0);
}

__asm__(
".text\n"
".global _start\n"
".type _start, %function\n"
"_start:\n"
"	mov x0, sp\n"
"	mov x29, xzr\n"
"	mov x30, xzr\n"
"	bl c_main\n"
"	b .\n"
);
