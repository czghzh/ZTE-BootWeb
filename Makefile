.PHONY: all bootweb flasher dist clean

all: bootweb flasher

bootweb:
	$(MAKE) -C bootweb all

flasher: bootweb
	$(MAKE) -C windows-flasher all

dist: bootweb
	mkdir -p dist
	cp bootweb/bootweb.uImage dist/bootweb.uImage
	cp bootweb/ctl/zx_bootweb_ctl dist/zx_bootweb_ctl
	cp bootweb/ctl/zx_bootweb_ctl_ponwrt dist/zx_bootweb_ctl_ponwrt
	$(MAKE) -C windows-flasher dist OUT_DIR="$(abspath dist)"

clean:
	$(MAKE) -C bootweb clean
	$(MAKE) -C windows-flasher clean
	rm -rf dist
