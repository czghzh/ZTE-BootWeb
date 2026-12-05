CROSS_COMPILE ?= aarch64-linux-gnu-
ifeq ($(origin CC),default)
CC := $(CROSS_COMPILE)gcc
endif
OBJCOPY := $(CROSS_COMPILE)objcopy
LINUX_CC ?= $(CC)

CFLAGS := -Os -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
	-mstrict-align -mgeneral-regs-only -ffixed-x18 -Wall -Wextra -Werror
LDFLAGS := -nostdlib -static -Wl,--no-warn-rwx-segments -T bootweb.ld

SRCS_C := hw.c ubi_flash.c eth_httpd.c main.c
OBJS := start.o $(SRCS_C:.c=.o)

all: bootweb.uImage ctl/zx_bootweb_ctl ctl/zx_bootweb_ctl_ponwrt

%.o: %.c hw.h webui.h
	$(CC) $(CFLAGS) -c $< -o $@

start.o: start.S
	$(CC) $(CFLAGS) -c $< -o $@

bootweb.elf: $(OBJS) bootweb.ld
	$(CC) $(CFLAGS) $(OBJS) $(LDFLAGS) -o $@

bootweb.bin: bootweb.elf
	$(OBJCOPY) -O binary $< $@

bootweb.uImage: bootweb.bin mkimage_standalone.py
	python3 mkimage_standalone.py bootweb.bin $@ 0x8f000000

ctl/zx_bootweb_ctl: ctl/zx_bootweb_ctl.c
	$(LINUX_CC) -Os -s -static -Wall -Wextra -Werror $< -o $@

ctl/zx_bootweb_ctl_ponwrt: ctl/zx_bootweb_ctl.c
	$(LINUX_CC) -DPONWRT_FIRMWARE -Os -s -static -Wall -Wextra -Werror $< -o $@

clean:
	rm -f *.o *.elf *.bin bootweb.uImage ctl/zx_bootweb_ctl ctl/zx_bootweb_ctl_ponwrt

.PHONY: all clean
