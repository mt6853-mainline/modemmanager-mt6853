#ifndef PECM30_DPMAIF_HW_H
#define PECM30_DPMAIF_HW_H

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>

#include "pecm30-dpmaif-regs.h"
#include "../pecm30-dpmaif-format.h"

struct pecm30_dpmaif_hw {
	void __iomem *ao;
	void __iomem *pd;
	void __iomem *md_misc;
	void __iomem *infra;
	void __iomem *infra_mem;
};

static inline bool dpmaif_hw_irq_fault(u32 uplink, u32 downlink)
{
	return (uplink & DPMAIF_UL_INT_ERR_MSK) ||
		(downlink & AP_DL_L2INTR_ERR_En_Msk);
}

static inline void dpmaif_update(void __iomem *base, u32 offset, u32 mask, u32 value)
{
	writel((readl(base + offset) & ~mask) | (value & mask), base + offset);
}

static inline int dpmaif_command(void __iomem *base, u32 offset, u32 command)
{
	u32 value;
	int result;

	result = readl_poll_timeout(base + offset, value, !(value & BIT(31)), 1, 10000);
	if (result)
		return result;
	writel(command, base + offset);
	return readl_poll_timeout(base + offset, value, !(value & BIT(31)), 1, 10000);
}

static inline void dpmaif_hw_mask(struct pecm30_dpmaif_hw *hw)
{
	writel(U32_MAX, hw->ao + NRL2_DPMAIF_AO_UL_AP_L2TIMSR0);
	writel(U32_MAX, hw->ao + NRL2_DPMAIF_AO_UL_APDL_L2TIMSR0);
	dpmaif_update(hw->ao + 0x400, DPMAIF_AO_DL_RDY_CHK_THRES, 0x7f, 0x7f);
	writel(U32_MAX, hw->ao + NRL2_DPMAIF_AO_UL_AP_DL_UL_IP_BUSY_MASK);
}

static inline void dpmaif_hw_unmask(struct pecm30_dpmaif_hw *hw)
{
	writel(AP_UL_L2INTR_En_Msk, hw->ao + NRL2_DPMAIF_AO_UL_AP_L2TIMCR0);
	writel(AP_DL_L2INTR_En_Msk, hw->ao + NRL2_DPMAIF_AO_UL_APDL_L2TIMCR0);
	dpmaif_update(hw->ao + 0x400, DPMAIF_AO_DL_RDY_CHK_THRES,
		      0x7f, ~AP_DL_L2INTR_En_Msk);
	writel(0, hw->ao + NRL2_DPMAIF_AO_UL_AP_DL_UL_IP_BUSY_MASK);
}

static inline void dpmaif_hw_reset_domains(struct pecm30_dpmaif_hw *hw)
{
	writel(BIT(6), hw->infra + 0x140);
	udelay(1);
	writel(BIT(6), hw->infra + 0x144);
	writel(BIT(2), hw->infra + 0x150);
	udelay(1);
	writel(BIT(2), hw->infra + 0x154);
}

static inline void dpmaif_hw_reset(struct pecm30_dpmaif_hw *hw)
{
	dpmaif_update(hw->infra_mem, 0, BIT(10), 0);
	dpmaif_hw_reset_domains(hw);
	dpmaif_update(hw->infra_mem, 0, BIT(10), BIT(10));
}

static inline int dpmaif_hw_bat_enable(struct pecm30_dpmaif_hw *hw,
				     bool fragment, bool enable)
{
	void __iomem *downlink = hw->pd + 0x100;

	dpmaif_update(downlink, DPMAIF_PD_DL_BAT_INIT_CON1,
		      DPMAIF_BAT_EN_MSK, enable ? DPMAIF_BAT_EN_MSK : 0);
	return dpmaif_command(downlink, DPMAIF_PD_DL_BAT_INIT,
		BIT(31) | (fragment ? BIT(16) : 0));
}

static inline int dpmaif_hw_pause_rx(struct pecm30_dpmaif_hw *hw)
{
	void __iomem *downlink = hw->pd + 0x100;
	u32 value;
	int result;

	dpmaif_update(downlink, DPMAIF_PD_DL_PIT_INIT_CON3, BIT(0), 0);
	result = dpmaif_command(downlink, DPMAIF_PD_DL_PIT_INIT, BIT(31));
	if (result)
		return result;
	result = readl_poll_timeout(downlink + DPMAIF_PD_DL_DBG_STA1,
		value, value & BIT(25), 1, 10000);
	if (result)
		return result;
	result = readl_poll_timeout(hw->ao + 0x400 + DPMAIF_AO_DL_PIT_STA3,
		value, !(value & BIT(0)), 1, 10000);
	if (result)
		return result;
	result = readl_poll_timeout(downlink + DPMAIF_PD_DL_DBG_STA7, value,
		((value >> 20) & 0x3f) == ((value >> 5) & 0x3f) &&
		(value & (BIT(16) | BIT(0))) == (BIT(16) | BIT(0)), 1, 10000);
	if (result)
		return result;
	return readl_poll_timeout(downlink + 0x258, value, value & BIT(0), 1, 10000);
}

static inline int dpmaif_hw_drain(struct pecm30_dpmaif_hw *hw)
{
	u32 value;
	int result;

	dpmaif_hw_mask(hw);
	dpmaif_update(hw->ao, NRL2_DPMAIF_AO_UL_CHNL_ARB0, 0xf00, 0);
	result = readl_poll_timeout(hw->pd + DPMAIF_PD_UL_DBG_STA2,
		value, ((value >> 26) & 0x3f) == 1, 1, 10000);
	if (result)
		return result;
	result = dpmaif_hw_bat_enable(hw, false, false);
	if (result)
		return result;
	result = dpmaif_hw_bat_enable(hw, true, false);
	if (result)
		return result;
	return dpmaif_hw_pause_rx(hw);
}

static inline int dpmaif_hw_stop(struct pecm30_dpmaif_hw *hw)
{
	int result = dpmaif_hw_drain(hw);

	if (result)
		return result;
	dpmaif_hw_reset(hw);
	return 0;
}

static inline int dpmaif_hw_bat_init(struct pecm30_dpmaif_hw *hw,
				   dma_addr_t address, bool fragment)
{
	void __iomem *downlink = hw->pd + 0x100;

	writel(lower_32_bits(address), downlink + DPMAIF_PD_DL_BAT_INIT_CON0);
	writel((upper_32_bits(address) << 24) | BIT(22) | PECM30_DPMAIF_BAT_ENTRIES,
	       downlink + DPMAIF_PD_DL_BAT_INIT_CON1);
	return dpmaif_command(downlink, DPMAIF_PD_DL_BAT_INIT,
		BIT(31) | BIT(0) | (fragment ? BIT(16) : 0));
}

static inline bool dpmaif_hw_start_ready(struct pecm30_dpmaif_hw *hw)
{
	if (!(readl(hw->md_misc + NRL2_DPMAIF_PD_MD_DL_RB_PIT_INIT) & BIT(7)) ||
	    (readl(hw->ao + NRL2_DPMAIF_AO_UL_CHNL_ARB0) & 0x1f1f) ||
	    ((readl(hw->pd + DPMAIF_PD_UL_DBG_STA2) >> 26) & 0x3f) != 1 ||
	    readl(hw->ao + 0x400 + DPMAIF_AO_DL_PIT_STA2) ||
	    (readl(hw->ao + 0x400 + DPMAIF_AO_DL_PIT_STA3) & BIT(0)))
		return false;
	for (unsigned int queue = 0; queue < PECM30_DPMAIF_TX_QUEUES; queue++) {
		if (readl(hw->ao + DPMAIF_ULQ_STA0_n(queue)))
			return false;
	}
	return true;
}

static inline int dpmaif_hw_start(struct pecm30_dpmaif_hw *hw,
				 dma_addr_t bat, dma_addr_t fragments,
				 dma_addr_t pit, const dma_addr_t transmit[4])
{
	const u32 remap_registers[] = {
		NRL2_DPMAIF_MISC_AO_REMAP_BANK0_MAPA, NRL2_DPMAIF_MISC_AO_REMAP_BANK0_MAPB,
		NRL2_DPMAIF_MISC_AO_REMAP_BANK0_MAPC, NRL2_DPMAIF_MISC_AO_REMAP_BANK0_MAPD,
		NRL2_DPMAIF_MISC_AO_REMAP_BANK1_MAPA, NRL2_DPMAIF_MISC_AO_REMAP_BANK1_MAPB,
		NRL2_DPMAIF_MISC_AO_REMAP_BANK1_MAPC, NRL2_DPMAIF_MISC_AO_REMAP_BANK1_MAPD,
	};
	void __iomem *ao_downlink = hw->ao + 0x400;
	void __iomem *downlink = hw->pd + 0x100;
	u32 physical = 0xe0000000;
	int result;

	writel(0x7f, hw->pd + 0x400 + NRL2_DPMAIF_AP_MISC_CG_EN);
	dpmaif_update(hw->pd + 0x300, NRL2_DPMAIF_WDMA_WR_CHNL_CMD_CON3,
		      GENMASK(31, 28), 0xe0000000);
	dpmaif_update(hw->pd + 0x300, NRL2_DPMAIF_WDMA_WR_CMD_CON0, 0xffff, 0);
	writel(0x101, hw->ao + 0x800 + NRL2_DPMAIF_MISC_AO_REMAP_DOMAIN);
	writel(0x706, hw->ao + 0x800 + NRL2_DPMAIF_MISC_AO_REMAP_CACHE);
	for (unsigned int bank = 0; bank < ARRAY_SIZE(remap_registers); bank++) {
		u32 remap = ((physical >> 24) & 0xff) |
			(((physical + 0x2000000U) >> 8) & 0xff0000) | BIT(16) | BIT(0);

		writel(remap, hw->ao + 0x800 + remap_registers[bank]);
		physical += 0x4000000U;
	}
	dpmaif_update(hw->ao + 0x800, NRL2_DPMAIF_MISC_AO_CFG1, BIT(0), BIT(0));
	writel(BIT(9) | BIT(10) | BIT(15) | BIT(16),
	       hw->ao + NRL2_DPMAIF_AO_UL_AP_L1TIMR0);
	writel(0xff, downlink + NRL2_DPMAIF_DL_RESERVE_RW);
	writel(U32_MAX, hw->pd + 0x400 + DPMAIF_PD_AP_UL_L2TISAR0);
	writel(U32_MAX, hw->pd + 0x400 + DPMAIF_PD_AP_DL_L2TISAR0);
	writel(U32_MAX, hw->pd + 0x400 + DPMAIF_PD_AP_IP_BUSY);
	writel(0, hw->ao + NRL2_DPMAIF_AO_UL_AP_DL_UL_IP_BUSY_MASK);
	dpmaif_update(hw->infra, 0xc00, BIT(12) | BIT(13), BIT(12));
	dpmaif_hw_mask(hw);

	dpmaif_update(ao_downlink, DPMAIF_AO_DL_PKTINFO_CONO,
		      0xffff, (4 << 8) | 64);
	dpmaif_update(ao_downlink, DPMAIF_AO_DL_PKTINFO_CONO,
		      0xffff0000, 1 << 16);
	writel(3080, ao_downlink + DPMAIF_AO_DL_PKTINFO_CON1);
	dpmaif_update(ao_downlink, DPMAIF_AO_DL_PKTINFO_CON2,
		      0xff01ffff, (124U << 24) | (13 << 8));
	dpmaif_update(ao_downlink, DPMAIF_AO_DL_RDY_CHK_THRES,
		      BIT(31) | (3 << 22) | (0x3f << 16) | BIT(13),
		      BIT(31) | BIT(23) | (62 << 16) | BIT(13));
	dpmaif_update(ao_downlink, DPMAIF_AO_DL_RDY_CHK_FRG_THRES,
		      BIT(28) | 0xffff, BIT(28) | (15 << 8) | 62);
	result = dpmaif_hw_bat_init(hw, bat, false);
	if (result)
		return result;
	writel(lower_32_bits(pit), downlink + DPMAIF_PD_DL_PIT_INIT_CON0);
	writel((upper_32_bits(pit) << 24) | PECM30_DPMAIF_PIT_ENTRIES,
	       downlink + DPMAIF_PD_DL_PIT_INIT_CON1);
	writel(0, downlink + DPMAIF_PD_DL_PIT_INIT_CON2);
	writel((1024 << 16) | BIT(0), downlink + DPMAIF_PD_DL_PIT_INIT_CON3);
	writel(BIT(31) | 1024, hw->pd + NRL2_DPMAIF_UL_RESERVE_RW);
	result = dpmaif_command(downlink, DPMAIF_PD_DL_PIT_INIT, BIT(31) | BIT(0));
	if (result)
		return result;
	result = dpmaif_hw_bat_init(hw, fragments, true);
	if (result)
		return result;
	dma_wmb();
	result = dpmaif_command(downlink, DPMAIF_PD_DL_BAT_ADD,
		BIT(31) | BIT(16) | (PECM30_DPMAIF_BAT_ENTRIES - 1));
	if (result)
		return result;
	result = dpmaif_command(downlink, DPMAIF_PD_DL_BAT_ADD,
		BIT(31) | (PECM30_DPMAIF_BAT_ENTRIES - 1));
	if (result)
		return result;
	result = dpmaif_hw_bat_enable(hw, true, true);
	if (result)
		return result;
	result = dpmaif_hw_bat_enable(hw, false, true);
	if (result)
		return result;
	for (unsigned int queue = 0; queue < PECM30_DPMAIF_TX_QUEUES; queue++) {
		writel(lower_32_bits(transmit[queue]), hw->ao + DPMAIF_ULQSAR_n(queue));
		writel((upper_32_bits(transmit[queue]) << 24) | (PECM30_DPMAIF_DRB_ENTRIES * 2),
		       hw->ao + DPMAIF_UL_DRBSIZE_ADDRH_n(queue));
	}
	dpmaif_update(hw->ao, NRL2_DPMAIF_AO_UL_CHNL_ARB0, 0xf0f, 0xf0f);
	return 0;
}

static inline int dpmaif_hw_reload_dummy(struct pecm30_dpmaif_hw *hw, u32 count)
{
	void __iomem *ao_downlink = hw->ao + 0x400;
	void __iomem *downlink = hw->pd + 0x100;
	u32 indices, read_index, write_index, available, allocated, size, next, md_count;
	int result;

	if (!count)
		return 0;
	writel(0, hw->md_misc + NRL2_DPMAIF_PD_MD_DL_RB_PIT_INIT);
	result = dpmaif_hw_pause_rx(hw);
	if (result)
		return result;
	indices = readl(ao_downlink + DPMAIF_AO_DL_PIT_STA2);
	read_index = indices >> 16;
	write_index = indices & 0xffff;
	allocated = readl(ao_downlink + DPMAIF_AO_DL_PIT_STA3) >> 16;
	size = readl(ao_downlink + DPMAIF_AO_DL_PIT_STA1) & 0xffff;
	if (size != PECM30_DPMAIF_PIT_ENTRIES || read_index >= size ||
	    write_index >= size || allocated >= size || count >= size)
		return -EINVAL;
	available = read_index <= allocated ? size - allocated + read_index : read_index - allocated;
	if (count + 124 >= available) {
		dpmaif_update(downlink, DPMAIF_PD_DL_PIT_INIT_CON3, BIT(0), BIT(0));
		result = dpmaif_command(downlink, DPMAIF_PD_DL_PIT_INIT, BIT(31));
	} else {
		next = (allocated + count) % size;
		writel(readl(ao_downlink + DPMAIF_AO_DL_PIT_STA0), downlink + DPMAIF_PD_DL_PIT_INIT_CON0);
		writel(readl(ao_downlink + DPMAIF_AO_DL_PIT_STA1), downlink + DPMAIF_PD_DL_PIT_INIT_CON1);
		writel(indices, downlink + DPMAIF_PD_DL_PIT_INIT_CON2);
		writel((next << 16) | BIT(0), downlink + DPMAIF_PD_DL_PIT_INIT_CON3);
		result = dpmaif_command(downlink, DPMAIF_PD_DL_PIT_INIT,
			BIT(31) | BIT(0) | (write_index << 4));
		if (result)
			return result;
		md_count = readl(hw->pd + NRL2_DPMAIF_UL_RESERVE_RW) & ~BIT(31);
		md_count = (md_count + count) % 0x3fffff;
		writel(md_count | BIT(31), hw->pd + NRL2_DPMAIF_UL_RESERVE_RW);
		writel(0xff, hw->pd + NRL2_DPMAIF_UL_RESERVE_AO_RW);
		writel(BIT(0), hw->md_misc + NRL2_DPMAIF_PD_MD_MISC_MD_L1TIMSR0);
		result = count;
	}
	writel(BIT(7), hw->md_misc + NRL2_DPMAIF_PD_MD_DL_RB_PIT_INIT);
	return result;
}

#endif
