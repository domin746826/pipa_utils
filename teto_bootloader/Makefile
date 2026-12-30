CC      = aarch64-linux-gnu-gcc
OBJCOPY = aarch64-linux-gnu-objcopy
OBJDUMP = aarch64-linux-gnu-objdump

# Optional appended DTB for ABL. Override: make DTB=/path/to/pipa.dtb
DTB ?= pipa.dtb

CFLAGS = -O2 -Wall -Wextra -ffreestanding -nostdlib -nostartfiles \
         -mgeneral-regs-only -fno-stack-protector -fno-pic -fno-builtin \
         -fno-strict-aliasing \
         -DNDEBUG -static -I. -Ilibfdt -Ilibufdt -Ilibufdt/include
ifeq ($(findstring clang,$(CC)),)
CFLAGS += -fno-tree-loop-distribute-patterns
endif
CFLAGS += $(EXTRA_CFLAGS)
LDFLAGS = -T linker.ld -Wl,--build-id=none -Wl,-n

.PHONY: all clean disasm

all: teto_bootloader.img

LIBFDT_SRCS = libfdt/fdt.c libfdt/fdt_ro.c libfdt/fdt_rw.c libfdt/fdt_wip.c \
              libfdt/fdt_strerror.c libfdt/fdt_sw.c libfdt/fdt_overlay.c

LIBUFDT_SRCS = libufdt/ufdt_overlay.c libufdt/ufdt_convert.c libufdt/ufdt_node.c \
               libufdt/ufdt_node_pool.c libufdt/ufdt_prop_dict.c \
               libufdt/ufdt_sysdeps_boot.c libufdt/ufdt_qsort.c

SRCS = start.S main.c font.c font_ter232n.c teto_img.c keys.c ufs.c gpt.c \
       blk.c f2fs.c ext4.c fat32.c fs.c vol.c android_boot.c linux_boot.c \
       boot_state.c minilibc.c boot_cfg.c qcom_rpmh.c usb_cdc.c \
       $(LIBFDT_SRCS) $(LIBUFDT_SRCS)

teto_img.h teto_img.c: teto.webp gen_teto.py
	python3 gen_teto.py teto.webp

teto_bootloader.elf: $(SRCS) \
		font_ter232n.h teto_img.h keys.h ufs.h gpt.h blk.h f2fs.h ext4.h \
		fat32.h fs.h vol.h android_boot.h linux_boot.h boot_state.h minilibc.h \
		boot_cfg.h pipa.h qcom_rpmh.h smmu_bypass.h usb_cdc.h \
		usb_cdc_wire.h libfdt/libfdt.h libfdt/libfdt_env.h \
		libufdt/include/ufdt_overlay.h linker.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(SRCS) -o $@

teto_bootloader.bin: teto_bootloader.elf
	$(OBJCOPY) -O binary $< $@
	@python3 -c "import struct,sys; b=open('teto_bootloader.bin','rb').read(64); \
	  sz=struct.unpack_from('<Q',b,16)[0]; fs=__import__('os').path.getsize('teto_bootloader.bin'); \
	  print(f'image_size={sz} file={fs}'); \
	  sys.exit(0 if sz==fs else 1)"

teto_bootloader.Image.gz-dtb: teto_bootloader.bin
	gzip -n -c teto_bootloader.bin > teto_bootloader.bin.gz
	@if [ -f "$(DTB)" ]; then \
	  cat teto_bootloader.bin.gz "$(DTB)" > $@; \
	else \
	  echo "warning: $(DTB) missing; packing gzip without appended DTB"; \
	  cp teto_bootloader.bin.gz $@; \
	fi

teto_bootloader.img: teto_bootloader.Image.gz-dtb
	mkbootimg \
		--kernel teto_bootloader.Image.gz-dtb \
		--base 0xa0000000 \
		--kernel_offset 0x00080000 \
		--ramdisk_offset 0x01000000 \
		--second_offset 0x00000000 \
		--tags_offset 0x00000100 \
		--header_version 0 \
		--pagesize 4096 \
		-o $@
	@echo "built $@"
	@unpack_bootimg --boot_img $@ 2>&1 | sed -n '1,18p'

disasm: teto_bootloader.elf
	$(OBJDUMP) -d $< | head -100

clean:
	rm -f teto_bootloader.elf teto_bootloader.bin teto_bootloader.bin.gz \
		teto_bootloader.Image.gz-dtb teto_bootloader.img \
		teto_img.c teto_img.h
	rm -rf out
