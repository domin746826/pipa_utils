// SPDX-License-Identifier: BSD-2-Clause-Patent
// Polled bare-metal SM8250 DWC3 USB CDC-ACM console for teto.
// Hardware bring-up and endpoint state machine adapted for the teto
// bootloader from BxiiDN/UniXNU-pipa package/UsbDebugHw.h and
// package/UsbDebugCdc.cpp (BSD-2-Clause-Patent).

#include "usb_cdc.h"
#include "usb_cdc_wire.h"
#include "qcom_rpmh.h"
#include "smmu_bypass.h"
#include "minilibc.h"
#include "keys.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LOG_RING_SIZE 32768u

static uint8_t usb_dma[DMA_TOTAL_BYTES] __attribute__((aligned(4096)));
static uint8_t log_ring[LOG_RING_SIZE];
static uint32_t log_head, log_tail;
static void (*line_cb)(const char *line);
static int usb_inited;

static volatile uint32_t *const usb_core = (volatile uint32_t *)(uintptr_t)PIPA_USB0_CORE_BASE;
static volatile uint32_t *const usb_gcc = (volatile uint32_t *)(uintptr_t)PIPA_GCC_BASE;
static volatile uint32_t *const usb_phy = (volatile uint32_t *)(uintptr_t)PIPA_HSPHY_BASE;
static volatile uint32_t *const usb_eud = (volatile uint32_t *)(uintptr_t)PIPA_EUD_BASE;
static volatile uint32_t *const usb_smmu = (volatile uint32_t *)(uintptr_t)PIPA_APPS_SMMU_BASE;

static uint32_t evt_off;
static uint16_t bulk_mps = 512;
static int ep0_stage;
static bool ep0_three, ep0_in, ep0_zlp;
static unsigned ep0_status_dep = 1;
static unsigned ep0_armed, ep0_trbs;
static uint8_t configured;
static uint16_t line_state;
static bool host_ready;
static bool ep2_armed, ep3_busy;
static uint32_t ep2_rsc, ep3_rsc;
static uint64_t ep3_arm_ms;
static uint8_t line_coding[7] = {0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08};
static uint32_t usb_events, usb_resets;
static uint32_t smmu_bank;
static uint32_t phy_init_mode;
static uint64_t boot_ms;
static uint64_t last_replug_ms;
static bool banner_sent;
static char cmd_line[512];
static unsigned cmd_len;
static uint8_t tx_scratch[DMA_EP3_MAX_CHUNK] __attribute__((aligned(64)));

extern void vformat(char *buf, unsigned cap, const char *fmt, va_list ap);

static const char *const usb_strings[4] = {
	"",
	"Teto",
	"Teto Bootloader CDC",
	"TETODBG01"
};

static inline void dsb(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static void usb_delay_us(uint64_t us)
{
	uint64_t hz = keys_tick_hz();
	uint64_t ticks, start;

	if (!hz)
		return;
	ticks = (us * hz) / 1000000ULL;
	start = keys_ticks();
	while (keys_ticks() - start < ticks)
		__asm__ volatile("yield");
}

static void usb_delay_ms(unsigned ms)
{
	usb_delay_us((uint64_t)ms * 1000ULL);
}

static uint64_t usb_now_ms(void)
{
	return (keys_ticks() * 1000ULL) / keys_tick_hz();
}

static inline uint32_t usb_rd(uint32_t off)
{
	return usb_core[off / 4u];
}

static inline void usb_wr(uint32_t off, uint32_t v)
{
	usb_core[off / 4u] = v;
	dsb();
}

static inline uint32_t gcc_rd(uint32_t off)
{
	return usb_gcc[off / 4u];
}

static inline void gcc_wr(uint32_t off, uint32_t v)
{
	usb_gcc[off / 4u] = v;
	dsb();
}

static inline uint32_t phy_rd(uint32_t off)
{
	return usb_phy[off / 4u];
}

static inline void phy_wr(uint32_t off, uint32_t v)
{
	usb_phy[off / 4u] = v;
	dsb();
}

static void phy_mask(uint32_t off, uint32_t mask, uint32_t val)
{
	phy_wr(off, (phy_rd(off) & ~mask) | (val & mask));
}

static int rpmh_send_active(volatile uint32_t *rsc, const uint32_t *addrs,
			    const uint32_t *vals, unsigned count)
{
	QcomRscLayout layout = qcom_rsc_layout(rsc[0]);
	volatile uint8_t *tcs = (volatile uint8_t *)rsc + PIPA_RSC_TCS_OFFSET;
	QcomRpmhWrite writes[16], fin[8];
	unsigned n, i;
	bool done = false;

	*(volatile uint32_t *)(tcs + 0x00u) |= 3u;
	dsb();
	n = qcom_rpmh_finish(&layout, 0, fin, 8);
	for (i = 0; i < n; i++)
		*(volatile uint32_t *)(tcs + fin[i].offset) = fin[i].value;
	dsb();

	n = qcom_rpmh_active_request(&layout, 0, addrs, vals, count, writes, 16);
	if (!n)
		return -22;
	for (i = 0; i < n; i++)
		*(volatile uint32_t *)(tcs + writes[i].offset) = writes[i].value;
	dsb();
	for (i = 0; i < 10000; i++) {
		if (*(volatile uint32_t *)(tcs + layout.irq_status) & 1u) {
			done = true;
			break;
		}
		usb_delay_us(5);
	}
	n = qcom_rpmh_finish(&layout, 0, fin, 8);
	for (i = 0; i < n; i++)
		*(volatile uint32_t *)(tcs + fin[i].offset) = fin[i].value;
	dsb();
	return done ? 0 : -110;
}

static void usb_vote_rpmh_rails_once(void)
{
	const uint8_t *db = (const uint8_t *)(uintptr_t)PIPA_CMD_DB_BASE;
	volatile uint32_t *rsc = (volatile uint32_t *)(uintptr_t)PIPA_RSC_DRV_BASE;
	QcomRpmhResource res;
	static const struct {
		const char *name;
		uint32_t mv;
	} ldos[5] = {
		{"ldoa5", 880u},
		{"ldoa12", 1800u},
		{"ldoa2", 3072u},
		{"ldoa9", 1200u},
		{"ldoa18", 920u},
	};
	uint32_t a, v, idx;
	unsigned i;

	if (qcom_cmd_db_find(db, PIPA_CMD_DB_SIZE, "xo.lvl", &res) == QcomRpmhOk &&
	    res.address) {
		a = res.address;
		v = 3u;
		(void)rpmh_send_active(rsc, &a, &v, 1);
	}
	if (qcom_cmd_db_find(db, PIPA_CMD_DB_SIZE, "cx.lvl", &res) == QcomRpmhOk &&
	    res.address) {
		if (qcom_rpmh_level_index(&res, 192u, &idx) == QcomRpmhOk) {
			a = res.address;
			(void)rpmh_send_active(rsc, &a, &idx, 1);
		}
	}
	for (i = 0; i < 5; i++) {
		uint32_t addrs[3], vals[3];

		if (qcom_cmd_db_find(db, PIPA_CMD_DB_SIZE, ldos[i].name, &res) != QcomRpmhOk ||
		    !res.address)
			continue;
		addrs[0] = res.address + 0x8u;
		addrs[1] = res.address + 0x0u;
		addrs[2] = res.address + 0x4u;
		vals[0] = 7u;
		vals[1] = ldos[i].mv;
		vals[2] = 1u;
		(void)rpmh_send_active(rsc, addrs, vals, 3);
	}
	usb_delay_us(2000);
}

static uint32_t smmu_io_rd(void *ctx, unsigned off)
{
	return ((volatile uint32_t *)ctx)[off / 4u];
}

static void smmu_io_wr(void *ctx, unsigned off, uint32_t val)
{
	((volatile uint32_t *)ctx)[off / 4u] = val;
	dsb();
}

static void usb_configure_smmu_bypass(void)
{
	static const uint16_t protected_sids[] = {
		0x0060u, 0x00e0u, 0x04e0u,
		0x00c0u, 0x04a0u,
		0x0043u, 0x0056u, 0x0076u, 0x05a3u, 0x05b6u,
		0x0800u, 0x0820u, 0x0821u, 0x0822u,
		0x0c20u, 0x0c21u, 0x0c22u
	};
	struct smmu_io io;
	uint32_t idr0 = smmu_io_rd((void *)usb_smmu, 0x20u);
	uint32_t idr1 = smmu_io_rd((void *)usb_smmu, 0x24u);
	uint32_t idr2 = smmu_io_rd((void *)usb_smmu, 0x28u);
	unsigned count = idr0 & 0xffu;
	unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	unsigned banks = idr1 & 0xffu;
	unsigned bypass_bank;
	unsigned cb_off;
	bool found = false;
	unsigned i;

	if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) ||
	    (idr1 >> 31) || !count || pages > 128 || banks < 2 || banks > 128 ||
	    (pages + banks) * 4096u > 0xd0000u) {
		smmu_bank = 0;
		return;
	}
	io.ctx = (void *)usb_smmu;
	io.rd = smmu_io_rd;
	io.wr = smmu_io_wr;
	if (count > 128u)
		count = 128u;
	bypass_bank = banks - 1u;
	cb_off = (pages + bypass_bank) * 4096u;
	smmu_bank = bypass_bank;

	if (smmu_io_rd(io.ctx, cb_off) != 0u ||
	    smmu_io_rd(io.ctx, 0x1800u + 4u * bypass_bank) != 1u ||
	    smmu_io_rd(io.ctx, 0x1000u + 4u * bypass_bank) != 0x10000u) {
		smmu_io_wr(io.ctx, cb_off, 0u);
		smmu_io_wr(io.ctx, 0x1800u + 4u * bypass_bank, 1u);
		smmu_io_wr(io.ctx, 0x1000u + 4u * bypass_bank, 0x10000u);
	}

	for (i = 0; i < count; i++) {
		uint32_t smr = smmu_io_rd(io.ctx, 0x800u + 4u * i);
		uint32_t s2cr = smmu_io_rd(io.ctx, 0xc00u + 4u * i);
		uint32_t mask = (smr >> 16) & 0x7fffu;
		uint32_t sctlr;
		unsigned cb, p;
		bool is_protected = false;

		if (!(smr & 0x80000000u))
			continue;
		for (p = 0; p < sizeof(protected_sids) / sizeof(protected_sids[0]); p++) {
			if (((smr ^ protected_sids[p]) & 0x7fffu & ~mask) == 0u) {
				is_protected = true;
				break;
			}
		}
		if (is_protected)
			continue;
		if (((smr ^ PIPA_USB0_SMMU_SID_0) & 0x7fffu & ~mask) != 0u)
			continue;
		found = true;
		if ((s2cr & 0x00030000u) != 0u)
			break;
		cb = s2cr & 0xffu;
		if (cb >= banks)
			break;
		sctlr = smmu_io_rd(io.ctx, (pages + cb) * 4096u);
		if (sctlr & 1u) {
			smmu_io_wr(io.ctx, (pages + cb) * 4096u, 0u);
			smmu_io_wr(io.ctx, 0x1800u + 4u * cb, 1u);
			smmu_io_wr(io.ctx, 0x1000u + 4u * cb, 0x10000u);
		}
		break;
	}

	if (!found) {
		struct smmu_plan plan = smmu_plan_bypass(&io, PIPA_USB0_SMMU_SID_0,
							 (uint64_t)(uintptr_t)usb_dma,
							 DMA_TOTAL_BYTES);

		if (!plan.error) {
			const char *err = smmu_configure_bypass(&io, &plan,
							       PIPA_USB0_SMMU_SID_0);
			if (err) {
				smmu_io_wr(io.ctx, 0xc00u + 4u * plan.slot, 0u);
			}
		}
	}
}

static void usb_update_rcg(uint32_t cmd_off, uint32_t cfg_off, uint32_t cfg_val)
{
	unsigned i;

	gcc_wr(cfg_off, cfg_val);
	gcc_wr(cmd_off, gcc_rd(cmd_off) | 1u);
	for (i = 0; i < 1000; i++) {
		if ((gcc_rd(cmd_off) & 1u) == 0u)
			break;
		usb_delay_us(2);
	}
}

static void usb_ensure_gcc_rcg(void)
{
	unsigned i;

	gcc_wr(GCC_APCS_GPLL_ENA_VOTE, gcc_rd(GCC_APCS_GPLL_ENA_VOTE) | 1u);
	for (i = 0; i < 1000; i++) {
		if (gcc_rd(GCC_GPLL0_MODE) & (1u << 31))
			break;
		usb_delay_us(2);
	}
	usb_update_rcg(GCC_USB30_PRIM_MASTER_CMD_RCGR,
		       GCC_USB30_PRIM_MASTER_CFG_RCGR, 0x0601u);
	usb_update_rcg(GCC_USB30_PRIM_MOCK_UTMI_CMD_RCGR,
		       GCC_USB30_PRIM_MOCK_UTMI_CFG_RCGR, 0x0200u);
	usb_update_rcg(GCC_USB3_PRIM_PHY_AUX_CMD_RCGR,
		       GCC_USB3_PRIM_PHY_AUX_CFG_RCGR, 0x0200u);
}

static bool usb_enable_gcc_branches(void)
{
	static const uint32_t branches[] = {
		GCC_USB30_PRIM_MASTER_CLK,
		GCC_USB30_PRIM_SLEEP_CLK,
		GCC_USB30_PRIM_MOCK_UTMI_CLK,
		GCC_USB3_PRIM_PHY_AUX_CLK,
		GCC_USB3_PRIM_PHY_COM_AUX_CLK,
		GCC_USB3_PRIM_PHY_PIPE_CLK,
		GCC_CFG_NOC_USB3_PRIM_AXI_CLK,
		GCC_AGGRE_USB3_PRIM_AXI_CLK,
	};
	bool all_on = true;
	unsigned i, w;

	for (i = 0; i < sizeof(branches) / sizeof(branches[0]); i++)
		gcc_wr(branches[i], gcc_rd(branches[i]) | GCC_BRANCH_ENABLE_BIT);
	for (i = 0; i < sizeof(branches) / sizeof(branches[0]); i++) {
		bool on = false;

		if (branches[i] == GCC_USB3_PRIM_PHY_PIPE_CLK)
			continue;
		for (w = 0; w < 2000; w++) {
			if (!(gcc_rd(branches[i]) & GCC_BRANCH_CLK_OFF)) {
				on = true;
				break;
			}
			usb_delay_us(2);
		}
		if (!on)
			all_on = false;
	}
	return all_on;
}

static void usb_init_femto_hs_phy(void)
{
	phy_init_mode = 1u;
	gcc_wr(GCC_QUSB2PHY_PRIM_BCR, 1u);
	usb_delay_us(150);
	gcc_wr(GCC_QUSB2PHY_PRIM_BCR, 0u);
	usb_delay_us(150);

	phy_mask(FEMTO_CFG0, 0x03u, 0x02u);
	phy_mask(FEMTO_UTMI_CTRL5, 0x02u, 0x02u);
	phy_mask(FEMTO_COMMON0, 0x70u, 0x00u);
	phy_mask(FEMTO_COMMON1, 0x20u, 0x20u);
	phy_mask(FEMTO_REFCLK, 0x03u, 0x02u);
	phy_mask(FEMTO_COMMON1, 0x10u, 0x10u);
	phy_mask(FEMTO_CTRL1, 0x01u, 0x01u);
	phy_mask(FEMTO_RTUNE_SEL, 0x01u, 0x00u);
	phy_wr(FEMTO_PARAM_OVRD_X0, 0x61u);
	phy_wr(FEMTO_PARAM_OVRD_X1, 0x43u);
	phy_wr(FEMTO_PARAM_OVRD_X2, 0x2Eu);
	phy_wr(FEMTO_PARAM_OVRD_X3, 0x03u);
	phy_mask(FEMTO_COMMON2, 0x01u, 0x01u);
	phy_mask(FEMTO_UTMI_CTRL5, 0x01u, 0x00u);
	phy_mask(FEMTO_CHARGING_DET_OUTPUT, 0x10u, 0x00u);
	phy_mask(FEMTO_CHARGING_DET_OUTPUT, 0x40u, 0x00u);
	phy_mask(FEMTO_COMMON0, 0x03u, 0x00u);
	phy_mask(FEMTO_CHARGING_DET_CTRL, 0xFFu, 0x00u);
	phy_mask(FEMTO_CTRL2, 0x08u, 0x08u);
	phy_mask(FEMTO_CTRL2, 0x04u, 0x04u);
	phy_mask(FEMTO_UTMI_CTRL0, 0x01u, 0x01u);
	phy_mask(FEMTO_UTMI_CTRL5, 0x02u, 0x00u);
	phy_mask(FEMTO_CTRL2, 0x08u, 0x00u);
	usb_delay_us(150);
	phy_mask(FEMTO_CFG0, 0x03u, 0x00u);
	usb_delay_us(200);
}

static bool usb_gcc_and_phy_init(void)
{
	unsigned i;

	if (gcc_rd(GCC_USB30_PRIM_GDSCR) & GCC_GDSCR_SW_COLLAPSE) {
		gcc_wr(GCC_USB30_PRIM_GDSCR,
		       gcc_rd(GCC_USB30_PRIM_GDSCR) & ~GCC_GDSCR_SW_COLLAPSE);
		for (i = 0; i < 5000; i++) {
			if (gcc_rd(GCC_USB30_PRIM_GDSCR) & GCC_GDSCR_PWR_ON)
				break;
			usb_delay_us(5);
		}
	}
	if (gcc_rd(GCC_USB3PHY_PHY_PRIM_BCR) & 1u)
		gcc_wr(GCC_USB3PHY_PHY_PRIM_BCR, 0u);
	if (gcc_rd(GCC_USB3_PHY_PRIM_BCR) & 1u)
		gcc_wr(GCC_USB3_PHY_PRIM_BCR, 0u);
	if (gcc_rd(GCC_QUSB2PHY_PRIM_BCR) & 1u)
		gcc_wr(GCC_QUSB2PHY_PRIM_BCR, 0u);
	if (gcc_rd(GCC_USB30_PRIM_BCR) & 1u)
		gcc_wr(GCC_USB30_PRIM_BCR, 0u);

	if (gcc_rd(GCC_USB30_PRIM_MASTER_CLK) & GCC_BRANCH_CLK_OFF)
		usb_ensure_gcc_rcg();
	(void)usb_enable_gcc_branches();

	if (!(usb_eud[EUD_SW_ATTACH_DET / 4u] & 1u)) {
		usb_eud[EUD_SW_ATTACH_DET / 4u] |= 1u;
		dsb();
		usb_delay_us(200);
	}

	{
		bool alive = phy_init_mode == 0u &&
			(phy_rd(FEMTO_UTMI_CTRL0) & 1u) != 0u &&
			(phy_rd(FEMTO_UTMI_CTRL5) & 3u) == 0u;
		if (alive) {
			phy_mask(FEMTO_CFG0, 0x03u, 0x00u);
			phy_mask(FEMTO_COMMON1, 0x10u, 0x10u);
			phy_mask(FEMTO_CTRL1, 0x01u, 0x01u);
			phy_mask(FEMTO_CTRL2, 0x04u, 0x04u);
		} else {
			usb_init_femto_hs_phy();
		}
	}
	return true;
}

static int ep_cmd(unsigned dep, uint32_t cmd, uint32_t p0, uint32_t p1,
		  uint32_t p2, uint32_t *raw_out)
{
	uint32_t cfg = usb_rd(DWC3_GUSB2PHYCFG(0));
	uint32_t drop = cfg & (DWC3_GUSB2PHYCFG_SUSPHY | DWC3_GUSB2PHYCFG_ENBLSLPM);
	int st = -1;
	unsigned i;

	if (drop)
		usb_wr(DWC3_GUSB2PHYCFG(0), cfg & ~drop);
	usb_wr(DWC3_DEPCMDPAR0(dep), p0);
	usb_wr(DWC3_DEPCMDPAR1(dep), p1);
	usb_wr(DWC3_DEPCMDPAR2(dep), p2);
	usb_wr(DWC3_DEPCMD(dep), cmd | DWC3_DEPCMD_CMDACT);
	for (i = 0; i < 20000; i++) {
		uint32_t v = usb_rd(DWC3_DEPCMD(dep));

		if (!(v & DWC3_DEPCMD_CMDACT)) {
			if (raw_out)
				*raw_out = v;
			st = (int)DWC3_DEPCMD_STATUS(v);
			break;
		}
		usb_delay_us(1);
	}
	if (drop)
		usb_wr(DWC3_GUSB2PHYCFG(0), cfg);
	return st;
}

static void end_dep_transfer(unsigned dep, uint32_t *rsc, bool *busy)
{
	if (*rsc != 0u) {
		(void)ep_cmd(dep, DWC3_DEPCMD_ENDTRANSFER | DWC3_DEPCMD_HIPRI_FORCERM |
			     DWC3_DEPCMD_CMDIOC | DWC3_DEPCMD_PARAM(*rsc), 0, 0, 0, NULL);
		usb_delay_us(100);
		*rsc = 0u;
	}
	*busy = false;
}

static volatile uint32_t *ep0_trb_ptr(unsigned slot)
{
	return (volatile uint32_t *)(usb_dma + DMA_EP0_TRB_OFF + slot * 16u);
}

static void ep0_set_trb(unsigned slot, uint64_t pa, uint32_t sz, uint32_t type, bool last)
{
	volatile uint32_t *t = ep0_trb_ptr(slot);

	t[0] = (uint32_t)pa;
	t[1] = (uint32_t)(pa >> 32);
	t[2] = sz;
	t[3] = type | DWC3_TRB_CTRL_ISP_IMI |
	       (last ? (DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_LST) : DWC3_TRB_CTRL_CHN);
}

static void ep0_commit_head(void)
{
	volatile uint32_t *t = ep0_trb_ptr(0);

	dsb();
	t[3] |= DWC3_TRB_CTRL_HWO;
	dsb();
}

static void ep0_start(unsigned dep)
{
	uint64_t pa = (uint64_t)(uintptr_t)usb_dma + DMA_EP0_TRB_OFF;

	(void)ep_cmd(dep, DWC3_DEPCMD_STARTTRANSFER, (uint32_t)(pa >> 32),
		     (uint32_t)pa, 0, NULL);
}

static void ep0_arm_setup(void)
{
	ep0_stage = 0;
	ep0_armed = 0;
	ep0_trbs = 1;
	ep0_set_trb(0, (uint64_t)(uintptr_t)usb_dma + DMA_EP0_BUF_OFF,
		    8u, DWC3_TRBCTL_CONTROL_SETUP, true);
	ep0_commit_head();
	ep0_start(0);
}

static void ep0_restart(void)
{
	(void)ep_cmd(0, DWC3_DEPCMD_SETSTALL, 0, 0, 0, NULL);
	(void)ep_cmd(0, DWC3_DEPCMD_CLEARSTALL, 0, 0, 0, NULL);
	ep0_arm_setup();
}

static void ep0_start_data(unsigned dep, uint32_t len)
{
	uint64_t buf_pa = (uint64_t)(uintptr_t)usb_dma + DMA_EP0_BUF_OFF;

	ep0_stage = 1;
	ep0_armed = len;
	if (dep == 1u) {
		if (ep0_zlp) {
			ep0_zlp = false;
			ep0_trbs = 2;
			ep0_set_trb(1, buf_pa, 0u, DWC3_TRBCTL_CONTROL_DATA, true);
			ep0_trb_ptr(1)[3] |= DWC3_TRB_CTRL_HWO;
			dsb();
			ep0_set_trb(0, buf_pa, len, DWC3_TRBCTL_CONTROL_DATA, false);
		} else {
			ep0_trbs = 1;
			ep0_set_trb(0, buf_pa, len, DWC3_TRBCTL_CONTROL_DATA, true);
		}
	} else {
		ep0_trbs = 1;
		ep0_set_trb(0, buf_pa, 64u, DWC3_TRBCTL_CONTROL_DATA, true);
	}
	ep0_commit_head();
	ep0_start(dep);
}

static void ep0_start_status(unsigned dep)
{
	ep0_stage = 3;
	ep0_trbs = 1;
	ep0_set_trb(0, (uint64_t)(uintptr_t)usb_dma + DMA_EP0_BUF_OFF, 0u,
		    ep0_three ? DWC3_TRBCTL_CONTROL_STATUS3 : DWC3_TRBCTL_CONTROL_STATUS2,
		    true);
	ep0_commit_head();
	ep0_start(dep);
}

static void arm_bulk_out(void)
{
	volatile uint32_t *t;
	uint64_t buf_pa, trb_pa;
	uint32_t raw = 0;

	if (!configured || ep2_armed)
		return;
	buf_pa = (uint64_t)(uintptr_t)usb_dma + DMA_EP2_BUF_OFF;
	trb_pa = (uint64_t)(uintptr_t)usb_dma + DMA_EP2_TRB_OFF;
	t = (volatile uint32_t *)(usb_dma + DMA_EP2_TRB_OFF);
	t[0] = (uint32_t)buf_pa;
	t[1] = (uint32_t)(buf_pa >> 32);
	t[2] = bulk_mps;
	t[3] = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_ISP_IMI |
	       DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_LST;
	dsb();
	t[3] |= DWC3_TRB_CTRL_HWO;
	dsb();
	if (ep_cmd(2, DWC3_DEPCMD_STARTTRANSFER, (uint32_t)(trb_pa >> 32),
		   (uint32_t)trb_pa, 0, &raw) == 0) {
		ep2_rsc = DWC3_DEPCMD_RSC_IDX(raw);
		ep2_armed = true;
	}
}

static bool start_bulk_in(const uint8_t *data, uint32_t len)
{
	volatile uint32_t *t0;
	uint64_t buf_pa, trb_pa;
	bool need_zlp;
	uint32_t raw = 0;

	if (!configured || ep3_busy || !len || len > DMA_EP3_MAX_CHUNK)
		return false;
	memcpy(usb_dma + DMA_EP3_BUF_OFF, data, len);
	t0 = (volatile uint32_t *)(usb_dma + DMA_EP3_TRB_OFF);
	buf_pa = (uint64_t)(uintptr_t)usb_dma + DMA_EP3_BUF_OFF;
	trb_pa = (uint64_t)(uintptr_t)usb_dma + DMA_EP3_TRB_OFF;
	need_zlp = (len % bulk_mps) == 0u;
	if (need_zlp) {
		volatile uint32_t *t1 = t0 + 4;

		t1[0] = (uint32_t)buf_pa;
		t1[1] = (uint32_t)(buf_pa >> 32);
		t1[2] = 0u;
		t1[3] = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_ISP_IMI |
			DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_HWO;
		dsb();
		t0[0] = (uint32_t)buf_pa;
		t0[1] = (uint32_t)(buf_pa >> 32);
		t0[2] = len;
		t0[3] = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_CHN;
	} else {
		t0[0] = (uint32_t)buf_pa;
		t0[1] = (uint32_t)(buf_pa >> 32);
		t0[2] = len;
		t0[3] = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_ISP_IMI |
			DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_LST;
	}
	dsb();
	t0[3] |= DWC3_TRB_CTRL_HWO;
	dsb();
	if (ep_cmd(3, DWC3_DEPCMD_STARTTRANSFER, (uint32_t)(trb_pa >> 32),
		   (uint32_t)trb_pa, 0, &raw) == 0) {
		ep3_rsc = DWC3_DEPCMD_RSC_IDX(raw);
		ep3_busy = true;
		ep3_arm_ms = usb_now_ms();
		return true;
	}
	return false;
}

static void program_ep0(void)
{
	const uint32_t cfg = DWC3_DEPCFG_EP_TYPE(0) | DWC3_DEPCFG_MAX_PACKET_SIZE(64) |
			     DWC3_DEPCFG_FIFO_NUMBER(0);
	const uint32_t ev = DWC3_DEPCFG_XFER_COMPLETE_EN |
			    DWC3_DEPCFG_XFER_NOT_READY_EN;

	(void)ep_cmd(0, DWC3_DEPCMD_DEPSTARTCFG, 0, 0, 0, NULL);
	(void)ep_cmd(0, DWC3_DEPCMD_SETEPCONFIG, cfg, ev | DWC3_DEPCFG_EP_NUMBER(0), 0, NULL);
	(void)ep_cmd(0, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0, NULL);
	(void)ep_cmd(1, DWC3_DEPCMD_SETEPCONFIG, cfg, ev | DWC3_DEPCFG_EP_NUMBER(1), 0, NULL);
	(void)ep_cmd(1, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0, NULL);
	usb_wr(DWC3_DALEPENA, DWC3_DALEPENA_EP(0) | DWC3_DALEPENA_EP(1));
	ep0_arm_setup();
}

static void enable_data_endpoints(void)
{
	const uint32_t ev = DWC3_DEPCFG_XFER_COMPLETE_EN |
			    DWC3_DEPCFG_XFER_IN_PROGRESS_EN;

	end_dep_transfer(2, &ep2_rsc, &ep2_armed);
	end_dep_transfer(3, &ep3_rsc, &ep3_busy);
	(void)ep_cmd(0, DWC3_DEPCMD_DEPSTARTCFG | DWC3_DEPCMD_PARAM(2), 0, 0, 0, NULL);
	(void)ep_cmd(2, DWC3_DEPCMD_SETEPCONFIG,
		     DWC3_DEPCFG_EP_TYPE(2) | DWC3_DEPCFG_MAX_PACKET_SIZE(bulk_mps) |
		     DWC3_DEPCFG_FIFO_NUMBER(0), ev | DWC3_DEPCFG_EP_NUMBER(2), 0, NULL);
	(void)ep_cmd(2, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0, NULL);
	(void)ep_cmd(3, DWC3_DEPCMD_SETEPCONFIG,
		     DWC3_DEPCFG_EP_TYPE(2) | DWC3_DEPCFG_MAX_PACKET_SIZE(bulk_mps) |
		     DWC3_DEPCFG_FIFO_NUMBER(1), ev | DWC3_DEPCFG_EP_NUMBER(3), 0, NULL);
	(void)ep_cmd(3, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0, NULL);
	(void)ep_cmd(5, DWC3_DEPCMD_SETEPCONFIG,
		     DWC3_DEPCFG_EP_TYPE(3) | DWC3_DEPCFG_MAX_PACKET_SIZE(16) |
		     DWC3_DEPCFG_FIFO_NUMBER(2), ev | (8u << 16) | DWC3_DEPCFG_EP_NUMBER(5), 0, NULL);
	(void)ep_cmd(5, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0, NULL);
	usb_wr(DWC3_DALEPENA, usb_rd(DWC3_DALEPENA) |
	       DWC3_DALEPENA_EP(2) | DWC3_DALEPENA_EP(3) | DWC3_DALEPENA_EP(5));
	arm_bulk_out();
}

static unsigned build_string_desc(unsigned idx, uint8_t *out)
{
	const char *s;
	unsigned n = 0, i;

	if (idx == 0) {
		out[0] = 4;
		out[1] = 3;
		out[2] = 0x09;
		out[3] = 0x04;
		return 4;
	}
	if (idx >= 4)
		return 0;
	s = usb_strings[idx];
	while (s[n] && n < 60)
		++n;
	out[0] = (uint8_t)(2 + 2 * n);
	out[1] = 3;
	for (i = 0; i < n; i++) {
		out[2 + 2 * i] = (uint8_t)s[i];
		out[3 + 2 * i] = 0;
	}
	return 2 + 2 * n;
}

static void handle_ep0_setup(void)
{
	uint8_t *setup = usb_dma + DMA_EP0_BUF_OFF;

	dsb();

	uint8_t rt = setup[0];
	uint8_t req = setup[1];
	uint16_t val = (uint16_t)(setup[2] | (setup[3] << 8));
	uint16_t len = (uint16_t)(setup[6] | (setup[7] << 8));
	uint8_t *out = usb_dma + DMA_EP0_BUF_OFF;
	unsigned resp = 0;
	bool stall = false;

	ep0_three = len != 0;
	ep0_in = ep0_three && ((rt & 0x80u) != 0u);
	ep0_zlp = false;
	ep0_status_dep = ep0_in ? 0u : 1u;

	if ((rt & 0x60u) == 0u) {
		switch (req) {
		case 0x00:
			out[0] = 0;
			out[1] = 0;
			resp = 2;
			break;
		case 0x01:
		case 0x03:
		case 0x0b:
			break;
		case 0x05:
			usb_wr(DWC3_DCFG, (usb_rd(DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK) |
			       DWC3_DCFG_DEVADDR(val & 0x7fu));
			break;
		case 0x06: {
			unsigned dtype = val >> 8;

			if (dtype == 1u) {
				memcpy(out, kUsbCdcDeviceDesc, sizeof(kUsbCdcDeviceDesc));
				resp = sizeof(kUsbCdcDeviceDesc);
			} else if (dtype == 2u) {
				resp = usb_cdc_build_config_desc(out, bulk_mps);
			} else if (dtype == 3u) {
				resp = build_string_desc(val & 0xffu, out);
				if (!resp)
					stall = true;
			} else if (dtype == 6u) {
				static const uint8_t qual[10] = {10, 6, 0, 2, 2, 2, 0, 64, 1, 0};

				memcpy(out, qual, 10);
				resp = 10;
			} else {
				stall = true;
			}
			break;
		}
		case 0x08:
			out[0] = configured;
			resp = 1;
			break;
		case 0x09:
			configured = (uint8_t)(val & 0xffu);
			if (configured)
				enable_data_endpoints();
			break;
		default:
			stall = true;
			break;
		}
	} else if ((rt & 0x60u) == 0x20u) {
		if (req == 0x21u) {
			memcpy(out, line_coding, 7);
			resp = 7;
		} else if (req == 0x20u) {
			resp = len > 64u ? 64u : len;
		} else if (req == 0x22u) {
			line_state = val;
			host_ready = (val & 1u) != 0u;
		} else if (req == 0x23u) {
		} else {
			stall = true;
		}
	} else {
		stall = true;
	}

	if (stall) {
		ep0_restart();
		return;
	}
	if (!ep0_three) {
		ep0_stage = 2;
		return;
	}
	if (ep0_in) {
		if (resp > len)
			resp = len;
		ep0_zlp = resp != 0u && resp < len && (resp % 64u) == 0u;
		ep0_start_data(1u, resp);
	} else {
		ep0_start_data(0u, len > 64u ? 64u : len);
	}
}

static void log_ring_putc(uint8_t c)
{
	uint32_t next = (log_head + 1u) % LOG_RING_SIZE;

	if (next == log_tail)
		log_tail = (log_tail + 1u) % LOG_RING_SIZE;
	log_ring[log_head] = c;
	log_head = next;
}

static void handle_command(char *line)
{
	if (line_cb)
		line_cb(line);
}

static void handle_dep_event(uint32_t ev)
{
	unsigned dep = (ev >> 1) & 0x1fu;
	unsigned kind = (ev >> 6) & 0x0fu;
	unsigned status = (ev >> 12) & 0x0fu;

	if (dep <= 1u) {
		if (kind == DWC3_DEPEVT_XFERNOTREADY) {
			if (status == DEPEVT_STATUS_CONTROL_STATUS &&
			    (ep0_stage == 2 || ep0_stage == 1))
				ep0_start_status(dep <= 1u ? dep : ep0_status_dep);
			return;
		}
		if (kind != DWC3_DEPEVT_XFERCOMPLETE)
			return;
		if (ep0_stage == 0) {
			handle_ep0_setup();
		} else if (ep0_stage == 1) {
			bool setup_pending = false;
			unsigned i;

			for (i = 0; i < ep0_trbs; i++) {
				if (DWC3_TRB_SIZE_TRBSTS(ep0_trb_ptr(i)[2]) ==
				    DWC3_TRBSTS_SETUP_PENDING)
					setup_pending = true;
			}
			if (!ep0_in && ep0_armed == 7u) {
				dsb();
				memcpy(line_coding, usb_dma + DMA_EP0_BUF_OFF, 7);
			}
			if (setup_pending) {
				ep0_arm_setup();
				return;
			}
			ep0_stage = 2;
		} else if (ep0_stage == 3) {
			ep0_arm_setup();
		}
		return;
	}

	if (dep == 2u && kind == DWC3_DEPEVT_XFERCOMPLETE) {
		volatile uint32_t *t = (volatile uint32_t *)(usb_dma + DMA_EP2_TRB_OFF);
		uint32_t rem = t[2] & DWC3_TRB_SIZE_MASK;
		uint32_t got = rem <= bulk_mps ? bulk_mps - rem : 0u;
		const uint8_t *rx = usb_dma + DMA_EP2_BUF_OFF;
		uint32_t i;

		ep2_armed = false;
		ep2_rsc = 0u;
		host_ready = true;
		dsb();
		for (i = 0; i < got; i++) {
			char c = (char)rx[i];

			if (c == '\r' || c == '\n') {
				if (cmd_len > 0) {
					cmd_line[cmd_len] = '\0';
					cmd_len = 0;
					handle_command(cmd_line);
				}
			} else if (c == '\b' || c == 127) {
				if (cmd_len > 0)
					cmd_len--;
			} else if (c >= 0x20 && c < 0x7f && cmd_len + 1u < sizeof(cmd_line)) {
				cmd_line[cmd_len++] = c;
			}
		}
		arm_bulk_out();
		return;
	}

	if (dep == 3u && kind == DWC3_DEPEVT_XFERCOMPLETE) {
		ep3_busy = false;
		ep3_rsc = 0u;
	}
}

static void poll_usb_events(void)
{
	volatile uint32_t *ring = (volatile uint32_t *)(usb_dma + DMA_EVT_OFF);

	for (unsigned guard = 0; guard < 64; guard++) {
		uint32_t count = usb_rd(DWC3_GEVNTCOUNT(0)) & 0xfffcu;
		uint32_t left;

		if (!count)
			break;
		if (count > 4096u) {
			evt_off = (evt_off + count) % 4096u;
			usb_wr(DWC3_GEVNTCOUNT(0), count);
			continue;
		}
		left = count;
		while (left >= 4u) {
			uint32_t ev = ring[evt_off / 4u];

			++usb_events;
			if (ev & 1u) {
				unsigned type = (ev >> 8) & 0x0fu;

				if (type == DWC3_DEV_EVENT_RESET) {
					++usb_resets;
					end_dep_transfer(2, &ep2_rsc, &ep2_armed);
					end_dep_transfer(3, &ep3_rsc, &ep3_busy);
					configured = 0;
					host_ready = false;
					usb_wr(DWC3_DCFG, usb_rd(DWC3_DCFG) &
					       ~DWC3_DCFG_DEVADDR_MASK);
					ep0_restart();
				} else if (type == DWC3_DEV_EVENT_CONNECT_DONE) {
					uint32_t spd = usb_rd(DWC3_DSTS) &
						       DWC3_DSTS_CONNECTSPD_MASK;

					bulk_mps = spd == DWC3_DCFG_HIGHSPEED ? 512u : 64u;
				} else if (type == DWC3_DEV_EVENT_DISCONNECT) {
					end_dep_transfer(2, &ep2_rsc, &ep2_armed);
					end_dep_transfer(3, &ep3_rsc, &ep3_busy);
					configured = 0;
					host_ready = false;
				}
			} else {
				handle_dep_event(ev);
			}
			evt_off = (evt_off + 4u) % 4096u;
			left -= 4u;
		}
		usb_wr(DWC3_GEVNTCOUNT(0), count);
	}
}

static int usb_bringup_controller(void)
{
	uint32_t gsnpsid;
	uint32_t fifo_addr;

	memset(usb_dma, 0, DMA_TOTAL_BYTES);
	dsb();
	configured = 0;
	host_ready = false;
	ep2_armed = false;
	ep3_busy = false;
	ep2_rsc = 0;
	ep3_rsc = 0;
	ep0_stage = 0;
	ep0_trbs = 0;
	cmd_len = 0;
	usb_configure_smmu_bypass();
	(void)usb_gcc_and_phy_init();

	gsnpsid = usb_rd(DWC3_GSNPSID);
	{
		uint32_t sid = gsnpsid & DWC3_GSNPSID_MASK;

		if (sid != DWC3_GSNPSID_USB3 && sid != DWC3_GSNPSID_USB31 &&
		    sid != DWC3_GSNPSID_USB31_3331)
			return -1;
	}

	if ((gcc_rd(GCC_USB3_PRIM_PHY_PIPE_CLK) & GCC_BRANCH_CLK_OFF) ||
	    phy_init_mode == 1u) {
		uint32_t qcfg;

		usb_wr(QSCRATCH_GENERAL_CFG, usb_rd(QSCRATCH_GENERAL_CFG) |
		       QSCRATCH_PIPE_UTMI_CLK_DIS);
		usb_delay_us(100);
		qcfg = usb_rd(QSCRATCH_GENERAL_CFG);
		usb_wr(QSCRATCH_GENERAL_CFG,
		       (qcfg & ~0x200u) | QSCRATCH_PIPE_UTMI_CLK_SEL |
		       QSCRATCH_PIPE3_PHYSTATUS_SW);
		usb_delay_us(100);
		usb_wr(QSCRATCH_GENERAL_CFG,
		       usb_rd(QSCRATCH_GENERAL_CFG) & ~QSCRATCH_PIPE_UTMI_CLK_DIS);
	}
	usb_wr(QSCRATCH_CGCTL, usb_rd(QSCRATCH_CGCTL) | 0x02u);
	usb_wr(QSCRATCH_HS_PHY_CTRL,
	       usb_rd(QSCRATCH_HS_PHY_CTRL) | QSCRATCH_UTMI_OTG_VBUS_VALID);
	usb_wr(QSCRATCH_HS_PHY_CTRL,
	       usb_rd(QSCRATCH_HS_PHY_CTRL) | QSCRATCH_SW_SESSVLD_SEL);
	usb_wr(QSCRATCH_SS_PHY_CTRL,
	       usb_rd(QSCRATCH_SS_PHY_CTRL) | QSCRATCH_LANE0_PWR_PRESENT);

	usb_wr(DWC3_DCTL,
	       (usb_rd(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP) | DWC3_DCTL_CSFTRST);
	for (unsigned i = 0; i < 100000; i++) {
		if ((usb_rd(DWC3_DCTL) & DWC3_DCTL_CSFTRST) == 0u)
			break;
		usb_delay_us(5);
	}
	usb_wr(DWC3_DCTL,
	       (usb_rd(DWC3_DCTL) & ~(0x1f000000u | DWC3_DCTL_RUN_STOP)) |
	       0x10f00000u);
	usb_wr(DWC3_GSBUSCFG0, usb_rd(DWC3_GSBUSCFG0) | 0x0eu);
	usb_wr(DWC3_GSBUSCFG1, (usb_rd(DWC3_GSBUSCFG1) & ~0xf00u) | 0xe00u);
	usb_wr(DWC3_GUSB2PHYCFG(0),
	       usb_rd(DWC3_GUSB2PHYCFG(0)) & ~DWC3_GUSB2PHYCFG_ENBLSLPM);
	usb_wr(DWC3_GUSB2PHYCFG(0),
	       usb_rd(DWC3_GUSB2PHYCFG(0)) & ~DWC3_GUSB2PHYCFG_SUSPHY);
	usb_wr(DWC3_GUSB3PIPECTL(0), usb_rd(DWC3_GUSB3PIPECTL(0)) & ~1u);

	fifo_addr = usb_rd(DWC3_GTXFIFOSIZ(0)) & 0xffffu;
	for (unsigned ep = 1; ep <= 15; ep++) {
		uint32_t depth = ep < 7u ? 0x0184u : 0x0082u;

		usb_wr(DWC3_GTXFIFOSIZ(ep), (fifo_addr << 16) | depth);
		fifo_addr += depth;
	}

	usb_wr(DWC3_GCTL, usb_rd(DWC3_GCTL) & ~0x00010000u);
	usb_wr(DWC3_GCTL, (usb_rd(DWC3_GCTL) & ~0x00003000u) |
	       DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_DEVICE));
	usb_wr(DWC3_GCTL, (usb_rd(DWC3_GCTL) & 0x0007ffffu) | 0x00100000u);

	usb_wr(DWC3_DCFG,
	       (usb_rd(DWC3_DCFG) & ~(DWC3_DCFG_SPEED_MASK | DWC3_DCFG_DEVADDR_MASK)) |
	       (1u << 22) | DWC3_DCFG_HIGHSPEED);
	usb_wr(DWC3_DEVTEN, 0x07u);
	(void)ep_cmd(0, DWC3_DEPCMD_DEPSTARTCFG, 0, 0, 0, NULL);

	usb_wr(DWC3_GEVNTADRLO(0), (uint32_t)(uintptr_t)usb_dma + DMA_EVT_OFF);
	usb_wr(DWC3_GEVNTADRHI(0), 0u);
	usb_wr(DWC3_GEVNTSIZ(0), 4096u);
	usb_wr(DWC3_GEVNTCOUNT(0), 0u);
	evt_off = 0u;
	program_ep0();
	usb_delay_ms(30);
	usb_wr(DWC3_DCTL, usb_rd(DWC3_DCTL) | DWC3_DCTL_RUN_STOP);
	return 0;
}

void usb_cdc_init(void)
{
	if (usb_inited)
		return;
	usb_inited = 1;
	usb_vote_rpmh_rails_once();
	(void)usb_bringup_controller();
	boot_ms = usb_now_ms();
	last_replug_ms = boot_ms;
}

void usb_cdc_poll(void)
{
	if (!usb_inited)
		return;
	poll_usb_events();

	if (usb_events == 0 && usb_now_ms() > last_replug_ms + 1500ULL) {
		last_replug_ms = usb_now_ms();
		phy_init_mode = 1u;
		usb_wr(DWC3_DCTL, usb_rd(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP);
		usb_delay_ms(50);
		(void)usb_bringup_controller();
	}

	if (ep3_busy && usb_now_ms() > ep3_arm_ms + 2000ULL)
		end_dep_transfer(3, &ep3_rsc, &ep3_busy);

	if (configured && host_ready && !banner_sent) {
		banner_sent = true;
		usb_cdc_write("\r\nTeto USB serial console. Type 'help' for commands.\r\n");
	} else if (!configured || !host_ready) {
		banner_sent = false;
	}

	if (configured && host_ready && !ep3_busy && log_tail != log_head) {
		uint32_t n = 0;

		while (n < DMA_EP3_MAX_CHUNK && log_tail != log_head) {
			tx_scratch[n++] = log_ring[log_tail];
			log_tail = (log_tail + 1u) % LOG_RING_SIZE;
		}
		if (!start_bulk_in(tx_scratch, n)) {
			/* Put the bytes back so a retry does not lose output. */
			log_tail = (log_tail + LOG_RING_SIZE - n) % LOG_RING_SIZE;
		}
	}
}

void usb_cdc_log_write(const char *s)
{
	if (!s)
		return;
	while (*s)
		log_ring_putc((uint8_t)*s++);
}

void usb_cdc_write(const char *s)
{
	usb_cdc_log_write(s);
}

void usb_cdc_printf(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	unsigned pos = 0;

	va_start(ap, fmt);
	vformat(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	while (pos < sizeof(buf) && buf[pos])
		log_ring_putc((uint8_t)buf[pos++]);
}

int usb_cdc_ready(void)
{
	return configured && host_ready;
}

int usb_cdc_host_ready(void)
{
	return configured && host_ready;
}

void usb_cdc_set_line_cb(void (*cb)(const char *line))
{
	line_cb = cb;
}

void usb_cdc_drain(unsigned timeout_ms)
{
	uint64_t start;

	if (!configured || !host_ready)
		return;
	start = usb_now_ms();
	do {
		usb_cdc_poll();
		if (configured && host_ready && log_tail == log_head && !ep3_busy)
			break;
		usb_delay_ms(1);
	} while (usb_now_ms() - start < timeout_ms);
}
