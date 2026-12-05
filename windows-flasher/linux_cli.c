/* SPDX-License-Identifier: GPL-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "flasher_core.h"

static void cli_log(void *ctx, const char *line)
{
	(void)ctx;
	printf("%s\n", line);
	fflush(stdout);
}

static void cli_prog(void *ctx, int pct, const char *stage)
{
	(void)ctx;
	printf("[%3d%%] %s\n", pct, stage);
	fflush(stdout);
}

int main(int argc, char **argv)
{
	struct flasher_config cfg;
	struct flasher_callbacks cb;
	int rc = 1, state = 0;

	if (argc < 2) {
		fprintf(stderr, "Usage: %s <status|verify-upload|install|bootweb> [host] [port]\n", argv[0]);
		return 2;
	}

	memset(&cfg, 0, sizeof(cfg));
	snprintf(cfg.host, sizeof(cfg.host), "%s", (argc >= 3) ? argv[2] : "192.168.1.1");
	cfg.port = (argc >= 4) ? atoi(argv[3]) : 23;
	if (cfg.port <= 0)
		cfg.port = 23;
	snprintf(cfg.user, sizeof(cfg.user), "root");
	snprintf(cfg.pass, sizeof(cfg.pass), "Zte521");

	cb.ctx = NULL;
	cb.log = cli_log;
	cb.progress = cli_prog;

	flasher_net_init();

	if (strcmp(argv[1], "status") == 0) {
		rc = flasher_check_status(&cfg, &cb, &state);
		printf("SUMMARY state=%d rc=%d\n", state, rc);
	} else if (strcmp(argv[1], "verify-upload") == 0) {
		cfg.verify_only = 1;
		rc = flasher_install_bootweb(&cfg, &cb);
	} else if (strcmp(argv[1], "install") == 0) {
		cfg.verify_only = 0;
		rc = flasher_install_bootweb(&cfg, &cb);
	} else if (strcmp(argv[1], "bootweb") == 0) {
		rc = flasher_enter_bootweb(&cfg, &cb);
	} else {
		fprintf(stderr, "Invalid arguments.\n");
		rc = 2;
	}

	flasher_net_cleanup();
	return rc == 0 ? 0 : 1;
}
