# pipa_utils

v0.3.0

Tools for the Xiaomi Pad 6 (`pipa`).

## Teto bootloader

![teto bootloader menu](img/teto_bootloader.jpg)

- [teto_bootloader/](teto_bootloader/) — teto bootloader on `boot_b`; config is searched on `LABEL=arch_rootfs` (`/boot` and `/linux/boot`) and GPT `cust`.
- [teto_bootloader/README.md](teto_bootloader/README.md) — how to build, flash, and use teto, including the USB serial console and boot shell.
- [android_boot/](android_boot/) — initramfs, kernel cmdline, and copying kernels onto `cust`.

Android stays on slot A. Linux kernels can live on `arch_rootfs` or `cust`.
