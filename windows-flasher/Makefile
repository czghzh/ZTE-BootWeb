AARCH64_CC ?= aarch64-linux-gnu-gcc
AARCH64_STRIP ?= aarch64-linux-gnu-strip
MINGW_CC ?= x86_64-w64-mingw32-gcc
MINGW_WINDRES ?= x86_64-w64-mingw32-windres
HOST_CC ?= gcc

BOOTWEB_DIR := $(abspath ../bootweb)
OUT_DIR ?= $(abspath ../dist)

GUI_EXE := F7610U-BootWeb刷机工具.exe
CLI_BIN := flasher-linux-cli
ZIP_OUT := $(OUT_DIR)/F7610U-BootWeb-Windows刷机工具.zip

EMBED_DEPS := zx_recv \
	$(BOOTWEB_DIR)/bootweb.uImage \
	$(BOOTWEB_DIR)/ctl/zx_bootweb_ctl \
	gen_embed.py

all: $(GUI_EXE) $(CLI_BIN)

zx_recv: zx_recv.c
	$(AARCH64_CC) -Os -Wall -Wextra -Werror -nostdlib -static -ffreestanding \
		-fno-pic -fno-pie -no-pie \
		-fno-stack-protector -fno-asynchronous-unwind-tables -fno-unwind-tables \
		-Wl,--build-id=none -o $@ $<
	$(AARCH64_STRIP) -s -R .comment -R .note* $@

embedded_payloads.h support/zx_recv.b64: $(EMBED_DEPS)
	python3 gen_embed.py

app_res.o: app.rc app.manifest
	$(MINGW_WINDRES) app.rc -o $@

$(GUI_EXE): win_main.c flasher_core.c flasher_core.h embedded_payloads.h app_res.o
	$(MINGW_CC) -O2 -Wall -Wextra -Werror -D_WIN32_WINNT=0x0601 -DUNICODE -D_UNICODE \
		-municode -mwindows -static -s \
		-o $@ win_main.c flasher_core.c app_res.o \
		-lws2_32 -lcomctl32 -lcomdlg32 -lshell32 -lgdi32

$(CLI_BIN): linux_cli.c flasher_core.c flasher_core.h embedded_payloads.h
	$(HOST_CC) -O2 -Wall -Wextra -Werror -o $@ linux_cli.c flasher_core.c

dist: all
	mkdir -p "$(OUT_DIR)"
	rm -rf .dist_stage "$(ZIP_OUT)"
	mkdir -p .dist_stage/support
	cp "$(GUI_EXE)" .dist_stage/
	cp support/* .dist_stage/support/
	python3 -c 'import pathlib, zipfile; \
	  stage = pathlib.Path(".dist_stage"); \
	  strip_bom = lambda b: (b[3:] if b.startswith(b"\xef\xbb\xbf") else b); \
	  [(lambda src, dst, bom: (lambda d: dst.write_bytes((b"\xef\xbb\xbf" if bom else b"") + d.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")))(strip_bom(strip_bom(src.read_bytes()))))(pathlib.Path(n), stage / n, bom) for n, bom in [("flash-f7610u.ps1", True), ("使用说明.txt", True), ("一键刷机.bat", False)]]; \
	  zf = zipfile.ZipFile("$(ZIP_OUT)", "w", compression=zipfile.ZIP_DEFLATED); \
	  [zf.write(p, p.relative_to(stage).as_posix()) for p in sorted(stage.rglob("*")) if p.is_file()]; \
	  zf.close()'
	rm -rf .dist_stage
	ls -lh "$(ZIP_OUT)"

clean:
	rm -rf zx_recv embedded_payloads.h app_res.o "$(GUI_EXE)" "$(CLI_BIN)" support .dist_stage

.PHONY: all dist clean
