/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLASHER_CORE_H
#define _FLASHER_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FLASHER_RECV_PORT 18089

#define FLASHER_STATE_OEM     0
#define FLASHER_STATE_PONWRT  1
#define FLASHER_STATE_BOOTWEB 2

struct flasher_config {
	char host[64];
	int port;
	char user[64];
	char pass[64];
	int verify_only;
};

struct flasher_callbacks {
	void *ctx;
	void (*log)(void *ctx, const char *utf8_line);
	void (*progress)(void *ctx, int percent, const char *utf8_stage);
};

/* Initialize/cleanup socket subsystem (WSAStartup on Windows, no-op on Linux). */
int flasher_net_init(void);
void flasher_net_cleanup(void);

/* Check current device mode (BootWeb / PonWrt / OEM Telnet), /proc/mtd, and owrt status.
 * Returns 0 on success (reachable), -1 on connection/protocol failure.
 * *out_state is set to FLASHER_STATE_* when reachable.
 */
int flasher_check_status(const struct flasher_config *cfg,
			 const struct flasher_callbacks *cb,
			 int *out_state);

/* Install BootWeb (mtd6 + mtd1+0xA0000 env) from OEM Telnet and reboot into BootWeb.
 * If cfg->verify_only != 0, pushes and CRC32-verifies BootWeb assets then cleans /upgtempfile/
 * without modifying Flash or rebooting.
 * Returns 0 on success, -1 on failure.
 */
int flasher_install_bootweb(const struct flasher_config *cfg,
			    const struct flasher_callbacks *cb);

/* Reboot from OEM firmware (with BootWeb already installed) directly into BootWeb HTTP console. */
int flasher_enter_bootweb(const struct flasher_config *cfg,
			  const struct flasher_callbacks *cb);

#ifdef __cplusplus
}
#endif

#endif /* _FLASHER_CORE_H */
