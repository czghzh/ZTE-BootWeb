/* SPDX-License-Identifier: GPL-2.0 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define INVALID_SOCK INVALID_SOCKET
#define sock_close closesocket
#define sleep_ms(ms) Sleep(ms)
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define INVALID_SOCK (-1)
#define sock_close close
#define sleep_ms(ms) usleep((unsigned int)(ms) * 1000u)
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "embedded_payloads.h"
#include "flasher_core.h"

static void emit_log(const struct flasher_callbacks *cb, const char *fmt, ...)
{
	char buf[2048];
	va_list ap;

	if (!cb || !cb->log)
		return;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	buf[sizeof(buf) - 1] = '\0';
	cb->log(cb->ctx, buf);
}

static void emit_prog(const struct flasher_callbacks *cb, int pct, const char *stage)
{
	if (!cb || !cb->progress)
		return;
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	cb->progress(cb->ctx, pct, stage ? stage : "");
}

int flasher_net_init(void)
{
#ifdef _WIN32
	WSADATA wsa;
	return WSAStartup(MAKEWORD(2, 2), &wsa) == 0 ? 0 : -1;
#else
	return 0;
#endif
}

void flasher_net_cleanup(void)
{
#ifdef _WIN32
	WSACleanup();
#endif
}

static int set_nonblock(sock_t s, int nb)
{
#ifdef _WIN32
	u_long mode = nb ? 1UL : 0UL;
	return ioctlsocket(s, FIONBIO, &mode);
#else
	int flags = fcntl(s, F_GETFL, 0);
	if (flags < 0)
		return -1;
	return fcntl(s, F_SETFL, nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
#endif
}

static sock_t tcp_connect_timeout(const char *host, int port, int timeout_ms)
{
	struct sockaddr_in sa;
	sock_t s;
	fd_set wfds;
	struct timeval tv;
	int rc;

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, host, &sa.sin_addr) != 1)
		return INVALID_SOCK;

	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s == INVALID_SOCK)
		return INVALID_SOCK;

	set_nonblock(s, 1);
	rc = connect(s, (struct sockaddr *)&sa, sizeof(sa));
	if (rc == 0) {
		set_nonblock(s, 0);
		return s;
	}

	FD_ZERO(&wfds);
	FD_SET(s, &wfds);
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	if (select((int)s + 1, NULL, &wfds, NULL, &tv) > 0) {
		int err = 0;
#ifdef _WIN32
		int elen = (int)sizeof(err);
		getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &elen);
#else
		socklen_t elen = (socklen_t)sizeof(err);
		getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen);
#endif
		if (err == 0) {
			set_nonblock(s, 0);
			return s;
		}
	}

	sock_close(s);
	return INVALID_SOCK;
}

static int send_all(sock_t s, const uint8_t *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		int chunk = (len - off > 65536u) ? 65536 : (int)(len - off);
		int n = send(s, (const char *)(buf + off), chunk, 0);
		if (n <= 0)
			return -1;
		off += (size_t)n;
	}
	return 0;
}

/* Telnet connection state */
struct telnet_conn {
	sock_t s;
	char *buf;
	size_t len;
	size_t cap;
	unsigned long cmd_seq;
};

static int tn_append(struct telnet_conn *tn, const char *data, size_t n)
{
	if (tn->len + n + 1 > tn->cap) {
		size_t ncap = tn->cap ? tn->cap * 2 : 16384;
		char *nb;
		while (ncap < tn->len + n + 1)
			ncap *= 2;
		nb = (char *)realloc(tn->buf, ncap);
		if (!nb)
			return -1;
		tn->buf = nb;
		tn->cap = ncap;
	}
	memcpy(tn->buf + tn->len, data, n);
	tn->len += n;
	tn->buf[tn->len] = '\0';
	return 0;
}

static int tn_recv_step(struct telnet_conn *tn, int timeout_ms)
{
	fd_set rfds;
	struct timeval tv;
	uint8_t raw[4096];
	char clean[4096];
	int n, i, clen = 0;

	FD_ZERO(&rfds);
	FD_SET(tn->s, &rfds);
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	if (select((int)tn->s + 1, &rfds, NULL, NULL, &tv) <= 0)
		return 0;

	n = recv(tn->s, (char *)raw, (int)sizeof(raw), 0);
	if (n <= 0)
		return -1;

	for (i = 0; i < n; ) {
		if (raw[i] == 255 && i + 2 < n) {
			uint8_t cmd = raw[i + 1];
			uint8_t opt = raw[i + 2];
			uint8_t resp[3];
			if (cmd == 251 || cmd == 252) {
				resp[0] = 255; resp[1] = 254; resp[2] = opt;
				send(tn->s, (const char *)resp, 3, 0);
			} else if (cmd == 253 || cmd == 254) {
				resp[0] = 255; resp[1] = 252; resp[2] = opt;
				send(tn->s, (const char *)resp, 3, 0);
			}
			i += 3;
		} else {
			if (raw[i] != '\0')
				clean[clen++] = (char)raw[i];
			i++;
		}
	}
	if (clen > 0)
		tn_append(tn, clean, (size_t)clen);
	return clen > 0 ? 1 : 0;
}

static int tn_read_until(struct telnet_conn *tn, const char *pat, int timeout_ms,
			 char *out, size_t out_cap)
{
	time_t deadline = time(NULL) + (timeout_ms + 999) / 1000;
	char *hit;
	size_t copy_len;

	while ((hit = (tn->buf ? strstr(tn->buf, pat) : NULL)) == NULL) {
		int rem_ms = (int)((deadline - time(NULL)) * 1000);
		int rc;
		if (rem_ms <= 0)
			break;
		if (rem_ms > 500)
			rem_ms = 500;
		rc = tn_recv_step(tn, rem_ms);
		if (rc < 0)
			break;
	}

	if (out && out_cap > 0)
		out[0] = '\0';

	if (!tn->buf)
		return hit ? 0 : -1;

	if (hit) {
		size_t consume = (size_t)(hit - tn->buf) + strlen(pat);
		if (out && out_cap > 0) {
			copy_len = consume < (out_cap - 1) ? consume : (out_cap - 1);
			memcpy(out, tn->buf, copy_len);
			out[copy_len] = '\0';
		}
		memmove(tn->buf, tn->buf + consume, tn->len - consume + 1);
		tn->len -= consume;
		return 0;
	}

	if (out && out_cap > 0) {
		copy_len = tn->len < (out_cap - 1) ? tn->len : (out_cap - 1);
		memcpy(out, tn->buf, copy_len);
		out[copy_len] = '\0';
	}
	tn->len = 0;
	tn->buf[0] = '\0';
	return -1;
}

static int tn_connect_login(struct telnet_conn *tn, const struct flasher_config *cfg,
			    const struct flasher_callbacks *cb)
{
	char tmp[4096];

	memset(tn, 0, sizeof(*tn));
	tn->s = tcp_connect_timeout(cfg->host, cfg->port, 4000);
	if (tn->s == INVALID_SOCK) {
		emit_log(cb, "无法连接到 %s:%d（Telnet 未开启或网线未通）", cfg->host, cfg->port);
		return -1;
	}

	if (tn_read_until(tn, "ogin:", 8000, tmp, sizeof(tmp)) != 0) {
		emit_log(cb, "等待 Login: 提示超时，对端返回: %.120s", tmp);
		sock_close(tn->s);
		free(tn->buf);
		memset(tn, 0, sizeof(*tn));
		return -1;
	}

	snprintf(tmp, sizeof(tmp), "%s\n", cfg->user);
	send_all(tn->s, (const uint8_t *)tmp, strlen(tmp));

	if (tn_read_until(tn, "assword:", 8000, tmp, sizeof(tmp)) != 0) {
		emit_log(cb, "等待 Password: 提示超时");
		sock_close(tn->s);
		free(tn->buf);
		memset(tn, 0, sizeof(*tn));
		return -1;
	}

	snprintf(tmp, sizeof(tmp), "%s\n", cfg->pass);
	send_all(tn->s, (const uint8_t *)tmp, strlen(tmp));

	if (tn_read_until(tn, "# ", 8000, tmp, sizeof(tmp)) != 0) {
		emit_log(cb, "Telnet 登录失败，请核对用户名密码（默认 root / Zte521）");
		sock_close(tn->s);
		free(tn->buf);
		memset(tn, 0, sizeof(*tn));
		return -1;
	}

	tn->cmd_seq = 1000;
	return 0;
}

static void tn_close(struct telnet_conn *tn)
{
	if (tn->s != INVALID_SOCK)
		sock_close(tn->s);
	free(tn->buf);
	memset(tn, 0, sizeof(*tn));
}

static int tn_exec(struct telnet_conn *tn, const char *cmd, int timeout_ms,
		   char *out, size_t out_cap, int *out_rc,
		   void (*line_cb)(void *ctx, const char *line), void *line_ctx)
{
	char tag[32];
	char beg_pat[64];
	char expect_pat[64];
	char line_buf[4096];
	size_t scan_pos = 0;
	int beg_found = 0;
	time_t deadline = time(NULL) + (timeout_ms + 999) / 1000;
	char *hit = NULL;

	tn->cmd_seq++;
	snprintf(tag, sizeof(tag), "%lu", tn->cmd_seq);
	snprintf(beg_pat, sizeof(beg_pat), "__BEG_%s__", tag);
	snprintf(expect_pat, sizeof(expect_pat), "__DONE_%s__:", tag);

	/* Split markers in command line so PTY echo/80-col wrapping never matches */
	snprintf(line_buf, sizeof(line_buf),
		 "echo __BEG_''%s__; %s; _rc=$?; echo __DONE_''%s__:$_rc\n",
		 tag, cmd, tag);
	if (send_all(tn->s, (const uint8_t *)line_buf, strlen(line_buf)) != 0)
		return -1;

	while (1) {
		if (tn->buf) {
			if (!beg_found) {
				char *bh = strstr(tn->buf, beg_pat);
				if (bh) {
					size_t p = (size_t)(bh - tn->buf) + strlen(beg_pat);
					if (tn->buf[p] == '\r')
						p++;
					if (tn->buf[p] == '\n')
						p++;
					scan_pos = p;
					beg_found = 1;
				}
			}
			hit = strstr(tn->buf, expect_pat);
			if (line_cb && beg_found) {
				size_t limit = hit ? (size_t)(hit - tn->buf) : tn->len;
				while (scan_pos < limit) {
					char *nl = strpbrk(tn->buf + scan_pos, "\r\n");
					if (!nl || (size_t)(nl - tn->buf) >= limit)
						break;
					size_t l = (size_t)(nl - (tn->buf + scan_pos));
					if (l > 0) {
						char one[512];
						size_t c = l < sizeof(one) - 1 ? l : sizeof(one) - 1;
						memcpy(one, tn->buf + scan_pos, c);
						one[c] = '\0';
						line_cb(line_ctx, one);
					}
					scan_pos = (size_t)(nl - tn->buf) + 1;
				}
			}
			if (hit) {
				char *after_done = hit + strlen(expect_pat);
				if (strpbrk(after_done, "\r\n") != NULL)
					break;
			}
		}
		int rem_ms = (int)((deadline - time(NULL)) * 1000);
		if (rem_ms <= 0)
			break;
		if (rem_ms > 250)
			rem_ms = 250;
		if (tn_recv_step(tn, rem_ms) < 0)
			break;
	}

	if (!hit)
		return -1;

	/* Drain up to trailing "# " prompt */
	{
		char tail[256];
		char *p = hit + strlen(expect_pat);
		size_t avail = tn->len - (size_t)(p - tn->buf);
		size_t tl = avail < sizeof(tail) - 1 ? avail : sizeof(tail) - 1;
		memcpy(tail, p, tl);
		tail[tl] = '\0';
		if (out_rc)
			*out_rc = atoi(tail);
	}

	if (out && out_cap > 0) {
		const char *body_start = tn->buf;
		const char *beg_hit = strstr(tn->buf, beg_pat);
		if (beg_hit && beg_hit < hit) {
			body_start = beg_hit + strlen(beg_pat);
			if (*body_start == '\r')
				body_start++;
			if (*body_start == '\n')
				body_start++;
		} else {
			const char *first_nl = (const char *)memchr(tn->buf, '\n', (size_t)(hit - tn->buf));
			if (first_nl && first_nl + 1 <= hit)
				body_start = first_nl + 1;
		}
		size_t body_len = (size_t)(hit - body_start);
		size_t c = body_len < out_cap - 1 ? body_len : out_cap - 1;
		memcpy(out, body_start, c);
		out[c] = '\0';
	}

	/* Consume everything including the marker and prompt */
	{
		char prompt_dump[512];
		size_t after = (size_t)(hit - tn->buf) + strlen(expect_pat);
		if (after <= tn->len) {
			memmove(tn->buf, tn->buf + after, tn->len - after + 1);
			tn->len -= after;
		}
		tn_read_until(tn, "# ", 2000, prompt_dump, sizeof(prompt_dump));
	}
	return 0;
}

static const struct embedded_asset *find_asset(const char *name)
{
	size_t i;
	for (i = 0; i < NUM_EMBEDDED_ASSETS; i++) {
		if (strcmp(g_embedded_assets[i].name, name) == 0)
			return &g_embedded_assets[i];
	}
	return NULL;
}

static int upload_zx_recv(struct telnet_conn *tn, const struct flasher_callbacks *cb)
{
	const struct embedded_asset *zr = find_asset("zx_recv");
	char cmd[1024];
	char out[2048];
	int rc = -1;
	size_t off = 0;

	if (!zr)
		return -1;

	emit_log(cb, "[1/4] 正在注入免防火墙高速传输组件 zx_recv (%u 字节)...", (unsigned)zr->size);
	if (tn_exec(tn, "rm -f /tmp/zx_recv /upgtempfile/zx_recv && : > /tmp/zx_recv",
		    5000, out, sizeof(out), &rc, NULL, NULL) != 0 || rc != 0)
		return -1;

	/* Stream via 96-byte octal/hex printf chunks (safe on BusyBox v1.17.2) */
	while (off < zr->size) {
		size_t chunk = zr->size - off;
		size_t pos = 0, i;
		if (chunk > 96)
			chunk = 96;
		pos += (size_t)snprintf(cmd + pos, sizeof(cmd) - pos, "printf '");
		for (i = 0; i < chunk; i++) {
			uint8_t b = zr->data[off + i];
			if (b >= 32 && b <= 126 && b != '\'' && b != '\\' && b != '%') {
				cmd[pos++] = (char)b;
			} else if (b == '%') {
				cmd[pos++] = '%';
				cmd[pos++] = '%';
			} else {
				pos += (size_t)snprintf(cmd + pos, sizeof(cmd) - pos, "\\x%02x", b);
			}
		}
		snprintf(cmd + pos, sizeof(cmd) - pos, "' >> /tmp/zx_recv");
		if (tn_exec(tn, cmd, 8000, out, sizeof(out), &rc, NULL, NULL) != 0 || rc != 0) {
			emit_log(cb, "注入 zx_recv 分片失败 (off=%u rc=%d)", (unsigned)off, rc);
			return -1;
		}
		off += chunk;
	}

	snprintf(cmd, sizeof(cmd),
		 "chmod 755 /tmp/zx_recv && ls -l /tmp/zx_recv && "
		 "iptables -D INPUT -p tcp --dport %d -j ACCEPT 2>/dev/null || true; "
		 "iptables -I INPUT -p tcp --dport %d -j ACCEPT 2>/dev/null || true",
		 FLASHER_RECV_PORT, FLASHER_RECV_PORT);
	if (tn_exec(tn, cmd, 8000, out, sizeof(out), &rc, NULL, NULL) != 0)
		return -1;

	snprintf(cmd, sizeof(cmd), "%u", (unsigned)zr->size);
	if (!strstr(out, cmd)) {
		emit_log(cb, "zx_recv 大小校验失败，设备端输出:\n%s", out);
		return -1;
	}
	emit_log(cb, "zx_recv 就绪，已放行光猫临时接收端口 %d", FLASHER_RECV_PORT);
	return 0;
}

static int push_buf_via_zx_recv(struct telnet_conn *tn,
				const struct flasher_config *cfg,
				const struct flasher_callbacks *cb,
				const char *remote_name,
				const uint8_t *data, size_t size, uint32_t expected_crc,
				int prog_start, int prog_span, const char *stage)
{
	char cmd[512];
	char out[1024];
	char reply[128];
	int rc = -1, tries;
	sock_t s = INVALID_SOCK;
	size_t sent = 0;
	int rlen = 0, n;
	unsigned long long rx_size = 0;
	unsigned int rx_crc = 0;

	snprintf(cmd, sizeof(cmd),
		 "killall zx_recv 2>/dev/null || true; "
		 "( /tmp/zx_recv %d /tmp/%s </dev/null >/dev/null 2>&1 & )",
		 FLASHER_RECV_PORT, remote_name);
	if (tn_exec(tn, cmd, 8000, out, sizeof(out), &rc, NULL, NULL) != 0 || rc != 0) {
		emit_log(cb, "启动接收进程失败: %s", remote_name);
		return -1;
	}

	for (tries = 0; tries < 25; tries++) {
		s = tcp_connect_timeout(cfg->host, FLASHER_RECV_PORT, 300);
		if (s != INVALID_SOCK)
			break;
		sleep_ms(100);
	}
	if (s == INVALID_SOCK) {
		emit_log(cb, "连接接收端口 %s:%d 失败（请检查直连网口及防病毒规则）",
			 cfg->host, FLASHER_RECV_PORT);
		return -1;
	}

	while (sent < size) {
		size_t chunk = size - sent;
		if (chunk > 65536u)
			chunk = 65536u;
		if (send_all(s, data + sent, chunk) != 0) {
			emit_log(cb, "发送 %s 数据中断 (%u/%u)", remote_name, (unsigned)sent, (unsigned)size);
			sock_close(s);
			return -1;
		}
		sent += chunk;
		if (prog_span > 0 && (sent == size || (sent % (512u * 1024u) < 65536u))) {
			int pct = prog_start + (int)((sent * (uint64_t)prog_span) / size);
			emit_prog(cb, pct, stage);
		}
	}

#ifdef _WIN32
	shutdown(s, SD_SEND);
#else
	shutdown(s, SHUT_WR);
#endif

	memset(reply, 0, sizeof(reply));
	while (rlen < (int)sizeof(reply) - 1) {
		n = recv(s, reply + rlen, (int)sizeof(reply) - 1 - rlen, 0);
		if (n <= 0)
			break;
		rlen += n;
	}
	sock_close(s);

	if (sscanf(reply, "%llu %x", &rx_size, &rx_crc) != 2 ||
	    rx_size != (unsigned long long)size || rx_crc != expected_crc) {
		emit_log(cb, "文件 %s CRC32 校验失败! 期望=%u/%08x, 实收=%llu/%08x (回复:%s)",
			 remote_name, (unsigned)size, expected_crc, rx_size, rx_crc, reply);
		return -1;
	}

	emit_log(cb, "  ✓ %s (%u 字节, CRC32=%08x) 传输并校验通过",
		 remote_name, (unsigned)size, expected_crc);
	return 0;
}

static int http_get_root(const char *host, char *resp, size_t resp_cap)
{
	sock_t s = tcp_connect_timeout(host, 80, 1000);
	char req[128];
	int n, total = 0;

	if (s == INVALID_SOCK)
		return -1;
	snprintf(req, sizeof(req), "GET / HTTP/1.0\r\nHost: %s\r\n\r\n", host);
	send_all(s, (const uint8_t *)req, strlen(req));
	while (total < (int)resp_cap - 1) {
		n = recv(s, resp + total, (int)resp_cap - 1 - total, 0);
		if (n <= 0)
			break;
		total += n;
	}
	sock_close(s);
	resp[total] = '\0';
	return total > 0 ? 0 : -1;
}

static int probe_http_bootweb(const char *host)
{
	char resp[1024];
	if (http_get_root(host, resp, sizeof(resp)) != 0)
		return 0;
	return strstr(resp, "BootWeb") != NULL ? 1 : 0;
}

static int check_oem_mtd_table(const char *out, const char **detected_model)
{
	int has_ub = strstr(out, "mtd1: 000e0000") != NULL && strstr(out, "\"u-boot\"") != NULL;
	int is_u = has_ub &&
		   strstr(out, "mtd6: 00100000") != NULL && strstr(out, "\"middleware\"") != NULL &&
		   strstr(out, "mtd8: 03000000") != NULL && strstr(out, "\"kernel2\"") != NULL;
	int is_m0 = has_ub &&
		    strstr(out, "mtd6: 00100000") != NULL && strstr(out, "\"middle\"") != NULL &&
		    strstr(out, "mtd7: 02300000") != NULL && strstr(out, "\"kernel1\"") != NULL &&
		    strstr(out, "mtd8: 02300000") != NULL && strstr(out, "\"kernel2\"") != NULL;

	if (is_m0) {
		if (detected_model)
			*detected_model = "F7610 / F7610M0";
		return 0;
	}
	if (is_u) {
		if (detected_model)
			*detected_model = "F7610U / F4610U";
		return 0;
	}
	if (detected_model)
		*detected_model = NULL;
	return -1;
}

static int probe_http_ponwrt(const char *host)
{
	char resp[1024];
	if (http_get_root(host, resp, sizeof(resp)) != 0)
		return 0;
	return (strstr(resp, "BootWeb") == NULL &&
		(strstr(resp, "luci") != NULL || strstr(resp, "OpenWrt") != NULL ||
		 strstr(resp, "PonWrt") != NULL)) ? 1 : 0;
}

int flasher_check_status(const struct flasher_config *cfg,
			 const struct flasher_callbacks *cb,
			 int *out_state)
{
	sock_t s22, s23;
	struct telnet_conn tn;
	char out[4096];
	int rc = 0;

	if (out_state)
		*out_state = FLASHER_STATE_OEM;

	emit_log(cb, "正在探测设备 %s ...", cfg->host);
	if (probe_http_bootweb(cfg->host)) {
		emit_log(cb, "检测结果：设备当前已处于 BootWeb 网页恢复控制台（http://%s/），可直接打开浏览器刷入固件。", cfg->host);
		if (out_state)
			*out_state = FLASHER_STATE_BOOTWEB;
		return 0;
	}

	s22 = tcp_connect_timeout(cfg->host, 22, 1200);
	if (s22 != INVALID_SOCK) {
		sock_close(s22);
		if (probe_http_ponwrt(cfg->host)) {
			emit_log(cb, "检测结果：设备当前已运行在 OpenWrt 系统（SSH 22 与 LuCI 80 在线）");
		} else {
			emit_log(cb, "检测到 %s:22 开放（当前可能运行在 OpenWrt 系统）", cfg->host);
		}
		emit_log(cb, "提示：如需进入 BootWeb，可在 OpenWrt SSH 中执行 zte-boot bootweb && reboot，或按住 WiFi/LED 键插电。");
		if (out_state)
			*out_state = FLASHER_STATE_PONWRT;
		return 0;
	}

	s23 = tcp_connect_timeout(cfg->host, cfg->port, 1200);
	if (s23 == INVALID_SOCK) {
		emit_log(cb, "探测失败：%s 的 BootWeb(80)、SSH(22) 与 Telnet(%d) 均无响应，请确认网线连接及已开启原厂 Telnet",
			 cfg->host, cfg->port);
		return -1;
	}
	sock_close(s23);

	if (tn_connect_login(&tn, cfg, cb) != 0)
		return -1;

	emit_log(cb, "已登录原厂系统 Telnet，正在检查内核与分区表...");
	if (tn_exec(&tn, "uname -a; cat /proc/mtd", 8000, out, sizeof(out), &rc, NULL, NULL) == 0) {
		const char *model = NULL;
		if (check_oem_mtd_table(out, &model) == 0) {
			emit_log(cb, "原厂分区校验: 识别为 ZTE %s（u-boot / mtd6 / kernel1 / kernel2 正常）", model);
		} else {
			emit_log(cb, "原厂分区校验: 与已知适配机型分区布局不符!\n%s", out);
		}
	}
	tn_close(&tn);
	return 0;
}

static int poll_bootweb_ready(const char *host, const struct flasher_callbacks *cb, int base_pct)
{
	time_t t0;

	sleep_ms(8000);
	t0 = time(NULL);
	while (time(NULL) - t0 < 60) {
		int elapsed = (int)(time(NULL) - t0) + 8;
		int pct = base_pct + (elapsed * (98 - base_pct)) / 60;
		if (pct > 98)
			pct = 98;
		emit_prog(cb, pct, "正在等待 BootWeb 网页恢复控制台上线...");
		if (probe_http_bootweb(host)) {
			emit_prog(cb, 100, "BootWeb 网页恢复控制台已就绪！");
			emit_log(cb, "✓ 就绪！请在浏览器打开 http://%s/ 刷入系统固件。", host);
			return 0;
		}
		sleep_ms(1200);
	}
	emit_log(cb, "等待 BootWeb 上线超时，请检查浏览器访问 http://%s/", host);
	return -1;
}

int flasher_install_bootweb(const struct flasher_config *cfg,
			    const struct flasher_callbacks *cb)
{
	const char *embed_names[2] = {
		"bootweb.uImage", "zx_bootweb_ctl"
	};
	struct telnet_conn tn;
	char out[8192];
	int rc = -1, i;

	if (!cfg->verify_only && probe_http_bootweb(cfg->host)) {
		emit_prog(cb, 100, "设备已处于 BootWeb 网页恢复控制台！");
		emit_log(cb, "设备当前已在 BootWeb（http://%s/），可直接打开浏览器刷入固件。", cfg->host);
		return 0;
	}

	emit_prog(cb, 5, "正在连接并登录原厂 Telnet...");
	if (tn_connect_login(&tn, cfg, cb) != 0)
		return -1;

	/* Verify MTD partition layout strictly before writing anything */
	{
		const char *model = NULL;
		if (tn_exec(&tn, "cat /proc/mtd", 8000, out, sizeof(out), &rc, NULL, NULL) != 0 ||
		    check_oem_mtd_table(out, &model) != 0) {
			emit_log(cb, "安全校验拦截：设备 MTD 分区表与已适配中兴机型预期不符，已中止操作！\n%s", out);
			tn_close(&tn);
			return -1;
		}
		emit_log(cb, "设备 MTD 安全校验通过（已识别为 %s：mtd1=u-boot, mtd6, kernel1/2 完整）", model);
	}

	emit_prog(cb, 15, "正在注入高速接收器 zx_recv...");
	if (upload_zx_recv(&tn, cb) != 0) {
		tn_close(&tn);
		return -1;
	}

	emit_log(cb, "[2/3] 正在推送 BootWeb 引导镜像与控制工具（出站直连 CRC32 校验）...");
	for (i = 0; i < 2; i++) {
		const struct embedded_asset *a = find_asset(embed_names[i]);
		if (!a || push_buf_via_zx_recv(&tn, cfg, cb, a->name, a->data, a->size,
						a->crc32, 25 + i * 15, 15, "正在推送 BootWeb 组件...") != 0) {
			tn_close(&tn);
			return -1;
		}
	}

	if (cfg->verify_only) {
		emit_log(cb, "[干跑模式] 所有文件传输与 CRC32 校验 100%% 通过，正在清理临时文件...");
		tn_exec(&tn, "rm -f /tmp/zx_recv /tmp/bootweb.uImage /tmp/zx_bootweb_ctl /upgtempfile/zx_recv",
			8000, out, sizeof(out), &rc, NULL, NULL);
		tn_close(&tn);
		emit_prog(cb, 100, "协议传输与 CRC32 校验测试通过");
		return 0;
	}

	emit_prog(cb, 65, "正在将 BootWeb 写入 mtd6 并配置 U-Boot 引导项...");
	emit_log(cb, "正在将 BootWeb 安装到 mtd6 并配置 U-Boot 引导保护（切勿断电）...");
	if (tn_exec(&tn,
		    "chmod 755 /tmp/zx_bootweb_ctl && "
		    "/tmp/zx_bootweb_ctl install /tmp/bootweb.uImage",
		    30000, out, sizeof(out), &rc, NULL, NULL) != 0 || rc != 0) {
		emit_log(cb, "安装失败 (rc=%d):\n%s", rc, out);
		tn_exec(&tn, "rm -f /tmp/zx_recv /tmp/bootweb.uImage /tmp/zx_bootweb_ctl /upgtempfile/zx_recv",
			5000, out, sizeof(out), &rc, NULL, NULL);
		tn_close(&tn);
		return -1;
	}
	emit_log(cb, "%s", out);

	if (tn_exec(&tn, "/tmp/zx_bootweb_ctl status", 8000, out, sizeof(out), &rc, NULL, NULL) != 0 ||
	    !strstr(out, "boot_mode: bootweb") || !strstr(out, "bootweb: installed")) {
		emit_log(cb, "安装后状态校验异常:\n%s", out);
		tn_exec(&tn, "rm -f /tmp/zx_recv /tmp/bootweb.uImage /tmp/zx_bootweb_ctl /upgtempfile/zx_recv",
			5000, out, sizeof(out), &rc, NULL, NULL);
		tn_close(&tn);
		return -1;
	}
	emit_log(cb, "BootWeb 安装校验通过:\n%s", out);
	tn_exec(&tn, "rm -f /tmp/zx_recv /tmp/bootweb.uImage /tmp/zx_bootweb_ctl /upgtempfile/zx_recv",
		5000, out, sizeof(out), &rc, NULL, NULL);

	emit_prog(cb, 75, "正在重启设备进入 BootWeb 网页恢复控制台...");
	emit_log(cb, "[3/3] 正在重启设备，约 20~25 秒后将自动进入 BootWeb 网页刷机台...");
	send_all(tn.s, (const uint8_t *)"sync; reboot\n", 13);
	sleep_ms(1500);
	tn_close(&tn);

	return poll_bootweb_ready(cfg->host, cb, 75);
}

int flasher_enter_bootweb(const struct flasher_config *cfg,
			  const struct flasher_callbacks *cb)
{
	const struct embedded_asset *a = find_asset("zx_bootweb_ctl");
	struct telnet_conn tn;
	char out[2048];
	int rc = -1;

	if (probe_http_bootweb(cfg->host)) {
		emit_prog(cb, 100, "设备已处于 BootWeb 网页恢复控制台！");
		emit_log(cb, "设备当前已在 BootWeb（http://%s/），可直接打开浏览器刷入固件。", cfg->host);
		return 0;
	}
	if (!a)
		return -1;

	emit_prog(cb, 10, "正在连接原厂 Telnet...");
	if (tn_connect_login(&tn, cfg, cb) != 0)
		return -1;

	emit_prog(cb, 25, "正在注入临时控制组件...");
	if (upload_zx_recv(&tn, cb) != 0 ||
	    push_buf_via_zx_recv(&tn, cfg, cb, a->name, a->data, a->size,
				 a->crc32, 35, 20, "正在推送 zx_bootweb_ctl...") != 0) {
		tn_close(&tn);
		return -1;
	}

	if (tn_exec(&tn, "chmod 755 /tmp/zx_bootweb_ctl && /tmp/zx_bootweb_ctl status",
		    8000, out, sizeof(out), &rc, NULL, NULL) != 0 ||
	    !strstr(out, "bootweb: installed")) {
		emit_log(cb, "该设备尚未安装 BootWeb 引导，请先点击「一键刷入 BootWeb 引导」。");
		tn_exec(&tn, "rm -f /tmp/zx_recv /tmp/zx_bootweb_ctl /upgtempfile/zx_recv",
			5000, out, sizeof(out), &rc, NULL, NULL);
		tn_close(&tn);
		return -1;
	}

	emit_prog(cb, 60, "正在设置下次启动进入 BootWeb...");
	if (tn_exec(&tn, "/tmp/zx_bootweb_ctl bootweb && rm -f /tmp/zx_recv /tmp/zx_bootweb_ctl /upgtempfile/zx_recv",
		    8000, out, sizeof(out), &rc, NULL, NULL) != 0 || rc != 0) {
		emit_log(cb, "设置 BootWeb 启动标志失败:\n%s", out);
		tn_close(&tn);
		return -1;
	}

	emit_log(cb, "已设置下次启动进入 BootWeb，正在重启（约需 20~25 秒）...");
	send_all(tn.s, (const uint8_t *)"sync; reboot\n", 13);
	sleep_ms(1500);
	tn_close(&tn);

	return poll_bootweb_ready(cfg->host, cb, 60);
}
