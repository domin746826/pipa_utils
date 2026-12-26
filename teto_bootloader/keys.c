/*
 * Read Power / Volume Down / Volume Up on Xiaomi Pad 6.
 *
 * The buttons live in PM8150, behind the SPMI arbiter (v5 on SM8250).
 * This file only issues observer-channel READ commands. It never writes a
 * PMIC register, so it does not touch regulators, GPIO mode, or PON control.
 *
 *   Power, Volume Down:  PON real-time status, peripheral 0x08, reg 0x10
 *                         bit0 = power down, bit1 = volume down
 *   Volume Up:           GPIO6 real-time status, peripheral 0xC5, reg 0x10
 *                         bit0 is the pin level, active low (0 = pressed)
 */
#include "keys.h"
#include "font_ter232n.h"

#define SPMI_CORE  0x0c440000UL
#define SPMI_CHNLS 0x0c600000UL
#define SPMI_OBS   0x0e600000UL
#define SPMI_CNFG  0x0c40a000UL

#define PMIC_ARB_OP_EXT_READ 13

#define PON_RT_STS   0x0810u
#define GPIO6_RT_STS 0xC510u
/*
 * pm8998 PON spare at 0x800+0x8f. Linux stores reboot mode in bits [7:1].
 * pipa DTS: mode-bootloader = <0x2>, shift 1, so the cookie is 0x4.
 */
#define PON_SOFT_RB_SPARE 0x088fu
#define PON_REASON_MASK   0xfeu
#define PON_BOOTLOADER    (0x2u << 1)

#define PON_PWR_BIT  (1u << 0)
#define PON_VOLDN_BIT (1u << 1)
#define GPIO_LEVEL_BIT (1u << 0)

static int pon_apid;
static int gpio_apid;
static uint32_t spmi_ver;

/* Defined in start.S. A data abort returns -1 instead of resetting the tablet. */
extern int probe_load32(uintptr_t addr, uint32_t *out);
extern int probe_store32(uintptr_t addr, uint32_t val);

static int mmio_read(uintptr_t addr, uint32_t *out)
{
	return probe_load32(addr, out);
}

static int mmio_write(uintptr_t addr, uint32_t v)
{
	return probe_store32(addr, v);
}

/* v5 map: core+0x900+4*apid, PPID in bits [19:8]. Prefer the entry owned by EE0. */
static int find_apid(uint16_t ppid)
{
	uint32_t feat = 0;
	int found = -1;

	if (mmio_read(SPMI_CORE + 0x4, &feat) != 0)
		return -3;

	uint32_t n = feat & 0x7ffu;
	if (n == 0 || n > 512)
		return -1;

	for (uint32_t i = 0; i < n; i++) {
		uint32_t ent = 0;
		uint32_t owner = 0;

		if (mmio_read(SPMI_CORE + 0x900 + 4u * i, &ent) != 0)
			return -3;
		if (!ent)
			continue;
		if (((ent >> 8) & 0xfffu) != ppid)
			continue;
		if (mmio_read(SPMI_CNFG + 0x700 + 4u * i, &owner) != 0)
			return -3;
		if ((owner & 7u) == 0)
			return (int)i;
		if (found < 0)
			found = (int)i;
	}
	return found;
}

/* One-byte extended read on the observer channel. Returns 0 or a negative status. */
static int spmi_read8(int apid, uint16_t addr, uint8_t *out)
{
	uintptr_t base = SPMI_OBS + 0x80u * (uint32_t)apid;
	uint32_t cmd = (PMIC_ARB_OP_EXT_READ << 27) | ((addr & 0xffu) << 4);

	if (mmio_write(base + 0x00, cmd) != 0)
		return -3;

	for (int i = 0; i < 1000; i++) {
		uint32_t st = 0;

		if (mmio_read(base + 0x08, &st) != 0)
			return -3;
		if (!(st & 1u))
			continue;
		if (st & 0xeu)
			return -(int)st;
		if (mmio_read(base + 0x18, &st) != 0)
			return -3;
		*out = (uint8_t)st;
		return 0;
	}
	return -1;
}

/* Observer reads cannot write. The RW channel for v5 is one 64 KiB slot per APID. */
static int spmi_write8(int apid, uint16_t addr, uint8_t val)
{
	uintptr_t base = SPMI_CHNLS + 0x10000u * (uint32_t)apid;
	uint32_t cmd = (addr & 0xffu) << 4; /* EXT_WRITE, 1 byte */

	if (mmio_write(base + 0x10, val) != 0)
		return -3;
	if (mmio_write(base + 0x00, cmd) != 0)
		return -3;

	for (int i = 0; i < 1000; i++) {
		uint32_t st = 0;

		if (mmio_read(base + 0x08, &st) != 0)
			return -3;
		if (!(st & 1u))
			continue;
		if (st & 0xeu)
			return -(int)st;
		return 0;
	}
	return -1;
}

static int psci_call(uint64_t fid)
{
	register uint64_t x0 asm("x0") = fid;
	register uint64_t x1 asm("x1") = 0;
	register uint64_t x2 asm("x2") = 0;
	register uint64_t x3 asm("x3") = 0;

	asm volatile("smc #0"
		     : "+r"(x0)
		     : "r"(x1), "r"(x2), "r"(x3)
		     : "x4", "x5", "x6", "x7", "x8", "memory");
	return (int)x0;
}

static int psci_system_reset(void)
{
	return psci_call(0x84000009); /* PSCI SYSTEM_RESET */
}

/* Ask ABL to come back in fastboot, then reset. Does not touch regulators. */
void keys_reboot_bootloader(void)
{
	uint8_t spare = 0;

	if (spmi_read8(pon_apid, PON_SOFT_RB_SPARE, &spare) == 0) {
		spare = (uint8_t)((spare & (uint8_t)~PON_REASON_MASK) | PON_BOOTLOADER);
		spmi_write8(pon_apid, PON_SOFT_RB_SPARE, spare);
	}
	asm volatile("dsb sy" ::: "memory");
	psci_system_reset();
}

void keys_reboot(void)
{
	asm volatile("dsb sy" ::: "memory");
	psci_system_reset();
}

void keys_poweroff(void)
{
	asm volatile("dsb sy" ::: "memory");
	psci_call(0x84000008); /* PSCI SYSTEM_OFF */
	for (;;)
		asm volatile("wfe");
}

uint64_t keys_ticks(void)
{
	uint64_t v;
	asm volatile("mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

uint64_t keys_tick_hz(void)
{
	uint64_t v;
	asm volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v ? v : 19200000;
}

int keys_init(void)
{
	pon_apid = -1;
	gpio_apid = -1;
	spmi_ver = 0;
	if (mmio_read(SPMI_CORE + 0x0, &spmi_ver) != 0)
		return -3;

	/* SM8250 arbiter is v5. Other layouts use different channel strides. */
	if (spmi_ver < 0x50000000u || spmi_ver >= 0x70000000u)
		return -1;

	pon_apid = find_apid(PON_RT_STS >> 8);
	gpio_apid = find_apid(GPIO6_RT_STS >> 8);
	if (pon_apid < 0 || gpio_apid < 0)
		return -2;
	return 0;
}

int keys_read(int *power, int *vol_down, int *vol_up)
{
	uint8_t pon = 0;
	uint8_t gpio = 0;
	int rc;

	rc = spmi_read8(pon_apid, PON_RT_STS, &pon);
	if (rc)
		return rc;
	rc = spmi_read8(gpio_apid, GPIO6_RT_STS, &gpio);
	if (rc)
		return rc;

	*power = (pon & PON_PWR_BIT) != 0;
	*vol_down = (pon & PON_VOLDN_BIT) != 0;
	*vol_up = (gpio & GPIO_LEVEL_BIT) == 0;
	return 0;
}

void keys_pause(void)
{
	for (volatile unsigned i = 0; i < 200000u; i++)
		asm volatile("" ::: "memory");
}

