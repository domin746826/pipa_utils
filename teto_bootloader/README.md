# teto_bootloader

v0.3.0

Bootloader for the Xiaomi Pad 6 (`pipa`). ABL loads it like an ARM64 kernel. The menu picks Android or a Linux entry. Volume keys move the selection and Power confirms. The small Power card opens Power off, Reboot, Recovery, and Fastboot. Recovery boots from slot A.

![teto bootloader menu](../img/teto_bootloader.jpg)

## Layout

- **Slot B** (`boot_b`) — teto. To see the menu: `fastboot flash boot_b teto_bootloader.img` and set the active slot to `_b`.
- **Slot A** — Android only, or empty. teto always loads `boot_a` / `vendor_boot_a` / `dtbo_a`. BCB does not choose the slot: while teto is running the active slot is `_b`, and `boot_b` holds teto, not Android.
- **Config search** — `LABEL=arch_rootfs` `/boot/teto/teto.cfg`, then `/linux/boot/teto/teto.cfg`, then `/linux/boot/teto.cfg`, then GPT `cust` `/boot/teto/teto.cfg`, then `cust` `/teto/teto.cfg`.
- **Linux files** — each entry names the volume with `LABEL=` or `PARTLABEL=`. teto detects ext4, F2FS, or FAT32 on that volume.
- **`userdata`** — used as a Linux volume when the config points at it. The rootfs layout is still left to the user.

`super` is unused.

## USB serial console

Teto exposes a CDC-ACM USB serial port on the USB-C connector (VID:PID
`1209:0001`, serial string `TETODBG01`) before Linux starts. Connect the
tablet to a host with a USB-C cable and open the port at 115200 8N1, for
example on Linux:

```sh
picocom -q --imap lfcrlf -b 115200 /dev/ttyACM0
```

All `fb_printf` output is mirrored to the serial port. Opening a serial
terminal (DTR) or pressing a key cancels the boot countdown and holds the
menu; set `timeout 0` in `teto.cfg` to wait indefinitely for key or serial
input.

The serial shell accepts these commands:

```
help                                  show help
list | entries                        list teto.cfg entries
show                                  show the current serial boot target
set kernel <LABEL=...|PARTLABEL=...>  set kernel image
set initrd <LABEL=...|PARTLABEL=...>  set initramfs image
set dtb <LABEL=...|PARTLABEL=...>     set DTB
set cmdline <text|LABEL=...>          set literal cmdline or cmdline file
reset                                 clear the serial boot target
boot                                  boot the serial boot target
boot <entry-id>                       boot an existing teto.cfg entry
boot <k> <i> <d> <cmdline...>         set and boot an arbitrary target
reboot | poweroff                     reset or power off
```

Paths use the same volume specification as `teto.cfg`. For example, to boot
an arbitrary test kernel without changing `teto.cfg`:

```
set kernel LABEL=arch_rootfs:/boot/linux-pipa-dev/Image
set initrd LABEL=arch_rootfs:/boot/linux-pipa-dev/initramfs.img
set dtb LABEL=arch_rootfs:/boot/linux-pipa-dev/dtbs/qcom/sm8250-xiaomi-pipa.dtb
set cmdline LABEL=arch_rootfs:/boot/linux-pipa-dev/cmdline.txt
boot
```

The USB CDC-ACM hardware bring-up is adapted from
[BxiiDN/UniXNU-pipa](https://github.com/BxiiDN/UniXNU-pipa)
(`package/UsbDebugCdc.cpp`, `package/UsbDebugHw.h` and `package/UsbDebugCdc.h`,
BSD-2-Clause-Patent). The register definitions and Shell support live in
`usb_cdc.c`, `usb_cdc.h`, `usb_cdc_wire.h`, `qcom_rpmh.c/h` and
`smmu_bypass.h`. Full third-party license text is in
[`../THIRD_PARTY_NOTICES`](../THIRD_PARTY_NOTICES).

## Build

```
make
```

Requires `aarch64-linux-gnu-gcc`, `mkbootimg`, `python3` + PIL. DTB: `make DTB=/path/to/sm8250-xiaomi-pipa.dtb`. Without a DTB the image still builds, but ABL on pipa usually expects an appended FDT.

Output: `teto_bootloader.img`.

## `teto.cfg`

Search order:

1. filesystem `LABEL=arch_rootfs`, file `/boot/teto/teto.cfg`
2. filesystem `LABEL=arch_rootfs`, file `/linux/boot/teto/teto.cfg`
3. filesystem `LABEL=arch_rootfs`, file `/linux/boot/teto.cfg`
4. GPT `cust`, file `/boot/teto/teto.cfg`
5. GPT `cust`, file `/teto/teto.cfg`

Example: [teto.cfg.example](teto.cfg.example).

- `default <id>`, `timeout <seconds>` (`0` = wait for Power). A timeout above 0 draws a countdown bar; any key cancels it.
- `entry <id>` + `title`, optional `description`, `kernel`, `initrd`, `dtb`, `cmdline`
- `description` is the second line on the menu card. The kernel path is not shown there.
- `kernel`, `initrd`, and `dtb` each name the volume and path: `LABEL=arch_rootfs:/boot/Image` or `PARTLABEL=cust:/teto/arch/Image`
- `cmdline` is the full kernel command line in the same file, or a file spec such as `LABEL=arch_rootfs:/boot/cmdline.txt`
- teto appends `bootloader=teto` to the kernel command line (Linux and Android) before jumping to the kernel
- `pass_fbcon_rotate` appends or replaces `fbcon=rotate:N` on Linux entries. `N` is the detected orientation turned by 180°: logo at the bottom passes `0`, top `2`, right `3`, left `1`. Omitted when the Android logo was not found
- an `android` entry does not need paths

If no valid config is found, the menu shows Android only. Linux does not boot from built-in default paths.

Linux loads an uncompressed `Image` (magic `ARM\x64`). The reader supports ext4 (extents), F2FS, and FAT32, read-only.

## Known issues

- `flashkernel.sh` must not flash the active slot — with `_b` it would overwrite teto.
- Android probe via BCB while slot `_b` is active would load teto as the Android kernel.
- `LOAD_DTB_ADDR` (`0xa8000000`) can overlap the DTB from ABL; `/memory` is snapshotted first.
- Tight RAM map (UFDT, Android scratch, initrd up to `0xbbb00000`).
- `gpt_read` rejects LBA > 32 bit.
- ext4: no journal replay — `sync` after writes. No inline_data, no encryption.
- F2FS: dirty checkpoint, compressed clusters, no crypto.
- AVB skipped, `verifiedbootstate=orange`.
- `gpt_read` / UFS: 4 KiB, max 1 MiB per READ(10).
- `cust` is about 1 GiB — enough for config and a few kernels, not a full rootfs.

## Device checklist

1. A volume with `LABEL=arch_rootfs` or GPT `cust` is readable (ext4, F2FS, or FAT32)
2. `teto.cfg` is at one of the search paths above, including `/linux/boot/teto/teto.cfg` when Linux lives in `userdata:/linux`
3. Each Linux `kernel` / `initrd` / `dtb` line names `LABEL=` or `PARTLABEL=` and a raw ARM64 Image
4. teto on `boot_b`, active slot `_b`
5. Android on slot A still boots from the menu

