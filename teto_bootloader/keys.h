#pragma once
#include <stdint.h>

/* Initialise SPMI observer for Power / Vol- / Vol+. Returns 0 on success. */
int keys_init(void);

/* 1 = pressed. Read-only; safe to call after keys_init(). */
int keys_read(int *power, int *vol_down, int *vol_up);

/* Write bootloader cookie to PMIC PON spare and reset via PSCI. */
void keys_reboot_bootloader(void);

/* Cold reset via PSCI; ABL boots the active slot again. */
void keys_reboot(void);

/* Power off via PSCI SYSTEM_OFF. */
void keys_poweroff(void);

/* ARM generic counter helpers for button hold timing. */
uint64_t keys_ticks(void);
uint64_t keys_tick_hz(void);
void keys_pause(void);
