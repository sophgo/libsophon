#include "bm_common.h"
#include "bm_io.h"

#ifdef SOC_MODE
void bm_get_bar_offset(struct bm_bar_info *pbar_info, u64 address,
		void __iomem **bar_vaddr, u32 *offset)
{
	/* Choose bar the address belongs to, and compute the offset on bar */
	if (address >= pbar_info->bar4_dev_start &&
			address < pbar_info->bar4_dev_start + pbar_info->bar4_len) {
		*bar_vaddr = pbar_info->bar4_vaddr;
		*offset = address - pbar_info->bar4_dev_start;
	} else if (address >= pbar_info->bar2_dev_start &&
			address < pbar_info->bar2_dev_start + pbar_info->bar2_len) {
		*bar_vaddr = pbar_info->bar2_vaddr;
		*offset = address - pbar_info->bar2_dev_start;
	} else if (address >= pbar_info->bar1_dev_start &&
			address < pbar_info->bar1_dev_start + pbar_info->bar1_len) {
		*bar_vaddr = pbar_info->bar1_vaddr;
		*offset = address - pbar_info->bar1_dev_start;
	} else if (address >= pbar_info->bar0_dev_start &&
			address < pbar_info->bar0_dev_start + pbar_info->bar0_len) {
		*bar_vaddr = pbar_info->bar0_vaddr;
		*offset = address - pbar_info->bar0_dev_start;
	} else {
		*bar_vaddr = NULL;
		*offset = 0;
		pr_err("%s invalid address = 0x%llx\n", __func__, address);
	}
}
#else
#include "bm1688/bm1688_pcie.h"
#include "84x6/84x6_pcie.h"
void bm_get_bar_offset(struct bm_bar_info *pbar_info, u64 address,
		void __iomem **bar_vaddr, u32 *offset)
{
	u16 index;
	/* Choose bar the address belongs to, and compute the offset on bar */
	if (address >= pbar_info->bar4_dev_start &&
			address < pbar_info->bar4_dev_start + pbar_info->bar4_len) {
		*bar_vaddr = pbar_info->bar4_vaddr;
		*offset = address - pbar_info->bar4_dev_start;
	} else if (address >= pbar_info->bar2_dev_start &&
			address < pbar_info->bar2_dev_start + pbar_info->bar2_len) {
		*bar_vaddr = pbar_info->bar2_vaddr;
		*offset = address - pbar_info->bar2_dev_start;
	} else if (address >= pbar_info->bar0_dev_start &&
			address < pbar_info->bar0_dev_start + pbar_info->bar0_len) {
		*bar_vaddr = pbar_info->bar0_vaddr;
		*offset = address - pbar_info->bar0_dev_start;
	} else if (address >= pbar_info->bar1_dev_start &&
			address < pbar_info->bar1_dev_start + pbar_info->bar1_len) {
		*bar_vaddr = pbar_info->bar1_vaddr;
		*offset = address - pbar_info->bar1_dev_start;
	} else {
		*bar_vaddr = NULL;
		*offset = 0;
		for(index=0; index<PCIE_BAR1_PART_MAX; index++) {
			u64 start = pbar_info->bar1_part_info[index].dev_start;
			u64 end = pbar_info->bar1_part_info[index].dev_start +  pbar_info->bar1_part_info[index].len;
			if(address >= start && address < end) {
				*bar_vaddr = pbar_info->bar1_vaddr;
				*offset = address - start + pbar_info->bar1_part_info[index].offset;
				break;//return;
			}
		}
		for(index=0; index<PCIE_BAR2_PART_MAX; index++) {
			u64 start = pbar_info->bar2_part_info[index].dev_start;
			u64 end = pbar_info->bar2_part_info[index].dev_start +  pbar_info->bar2_part_info[index].len;
			if(address >= start && address < end) {
				*bar_vaddr = pbar_info->bar2_vaddr;
				*offset = address - start + pbar_info->bar2_part_info[index].offset;
				break;//return;
			}
		}
	}
	if (!*bar_vaddr) {
		/* report each 4K page only once: monitor-thread polling of unmapped
		 * registers (e.g. VPU/JPU clk regs on 84x6) would otherwise flood dmesg
		 */
		static u64 seen_pages[64];
		static u32 seen_count;
		u64 page = address & ~0xfffULL;
		u32 i;
		bool seen = false;

		for (i = 0; i < seen_count && i < ARRAY_SIZE(seen_pages); i++) {
			if (seen_pages[i] == page) {
				seen = true;
				break;
			}
		}
		if (!seen) {
			pr_err("%s invalid address value = 0x%llx\n", __func__, address);
			if (seen_count < ARRAY_SIZE(seen_pages))
				seen_pages[seen_count++] = page;
		}
		//TBD: slide bar4 for invalid address access
		//bm1688_pci_slider_bar4_config_device_addr(pbar_info, address);
		//bm84x6_pci_slider_bar4_config_device_addr(pbar_info, address);
		//*bar_vaddr = pbar_info->bar4_vaddr;
		//*offset = address & 0xfffff;
	}
	//pr_info("bar addr = 0x%p, offset = 0x%x, address 0x%x\n", *bar_vaddr, *offset, address);
}

void bm_get_bar_base(struct bm_bar_info *pbar_info, u64 address, u64 *base)
{
	u16 index;
	/* Choose bar the address belongs to, and compute the offset on bar */
	if (address >= pbar_info->bar2_dev_start &&
			address < pbar_info->bar2_dev_start + pbar_info->bar2_len) {
		*base = pbar_info->bar2_start;
	} else if (address >= pbar_info->bar0_dev_start &&
			address < pbar_info->bar0_dev_start + pbar_info->bar0_len) {
		*base = pbar_info->bar0_start;
	} else if (address >= pbar_info->bar4_dev_start &&
			address < pbar_info->bar4_dev_start + pbar_info->bar4_len) {
		*base = pbar_info->bar4_start;
	} else {
		for(index=0; index<PCIE_BAR1_PART_MAX; index++) {
			u64 start = pbar_info->bar1_part_info[index].dev_start;
			u64 end = pbar_info->bar1_part_info[index].dev_start +  pbar_info->bar1_part_info[index].len;
			if(address >= start && address < end) {
				*base = pbar_info->bar1_start ;
				break;
			}
		}
	}
	if (!base) {
		pr_err("%s pcie mode invalid address\n", __func__);
	}
}
#endif

void __iomem *bm_get_devmem_vaddr(struct bm_device_info *bmdi, u64 address)
{
	u32 offset = 0;
	void __iomem *bar_vaddr = NULL;
	struct bm_bar_info *pbar_info = &bmdi->cinfo.bar_info;

	bm_get_bar_offset(pbar_info, address, &bar_vaddr, &offset);
	return bar_vaddr + offset;
}

u32 bm_read32(struct bm_device_info *bmdi, u64 address)
{
	u32 offset = 0;
	u32 val = 0;
	void __iomem *bar_vaddr = NULL;
	struct bm_bar_info *pbar_info = &bmdi->cinfo.bar_info;

	/* Per-chip sliding BAR1 windows (84x6).  The callback reprograms the
	 * window and performs the access under bari->slide_lock, so another
	 * task (debug proc, load-fw ioctl, INTC hardirq) cannot retarget the
	 * window between resolve and use.  NULL on 1684/1688 and SOC builds,
	 * so those paths stay unchanged.
	 *
	 * Only 32-bit accesses resolve sliding windows.  The 8/16-bit
	 * accessors go through bm_get_devmem_vaddr() and do not; no user
	 * touches the intercepted ranges with those widths.  bm_read64() is
	 * two bm_read32() calls and therefore does resolve each half. */
	if (pbar_info->slide_read32 &&
	    pbar_info->slide_read32(pbar_info, address, &val))
		return val;

	bm_get_bar_offset(pbar_info, address, &bar_vaddr, &offset);
	if (bar_vaddr) {
		return ioread32(bar_vaddr + offset);
	} else {
		return -1;
	}
}

u32 bm_write32(struct bm_device_info *bmdi, u64 address, u32 data)
{
	u32 offset = 0;
	void __iomem *bar_vaddr = NULL;
	struct bm_bar_info *pbar_info = &bmdi->cinfo.bar_info;

	/* See bm_read32(): the callback keeps resolve + MMIO atomic with
	 * respect to other tasks that reprogram the same sliding window. */
	if (pbar_info->slide_write32 &&
	    pbar_info->slide_write32(pbar_info, address, data))
		return 0;

	bm_get_bar_offset(pbar_info, address, &bar_vaddr, &offset);
	if (bar_vaddr) {
		iowrite32(data, bar_vaddr + offset);
		return 0;
	} else {
		return -1;
	}
}

u8 bm_read8(struct bm_device_info *bmdi, u64 address)
{
	return ioread8(bm_get_devmem_vaddr(bmdi, address));
}

u32 bm_write8(struct bm_device_info *bmdi, u64 address, u8 data)
{
	iowrite8(data, bm_get_devmem_vaddr(bmdi, address));
	return 0;
}

u16 bm_read16(struct bm_device_info *bmdi, u64 address)
{
	return ioread16(bm_get_devmem_vaddr(bmdi, address));
}

u32 bm_write16(struct bm_device_info *bmdi, u64 address, u16 data)
{
	iowrite16(data, bm_get_devmem_vaddr(bmdi, address));
	return 0;
}

u64 bm_read64(struct bm_device_info *bmdi, u64 address)
{
	u64 temp = 0;

	temp = bm_read32(bmdi, address + 4);
	temp = (u64)bm_read32(bmdi, address) | (temp << 32);
	return temp;
}

u64 bm_write64(struct bm_device_info *bmdi, u64 address, u64 data)
{
	bm_write32(bmdi, address, data & 0xFFFFFFFF);
	bm_write32(bmdi, address + 4, data >> 32);
	return 0;
}

static void bm_reg_init_vaddr(struct bm_device_info *bmdi, u64 address, void __iomem **reg_base_vaddr)
{
	u32 offset = 0;
	struct bm_bar_info *pbar_info = &bmdi->cinfo.bar_info;

	if (address == 0) {
		*reg_base_vaddr = NULL;
		return;
	}
	bm_get_bar_offset(pbar_info, address, reg_base_vaddr, &offset);
	*reg_base_vaddr += offset;
	PR_TRACE("device address = 0x%llx, vaddr = 0x%p\n", address, *reg_base_vaddr);
}

/* Define register operation as a generic marco. it provide
 * xxx_reg_read/write wrapper, currently support read/write u32,
 * using bm_read/write APIs directly for access u16/u8.
 */
void mcu_info_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.mcu_info_bar_vaddr + reg_offset);
}

u32 mcu_info_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.mcu_info_bar_vaddr + reg_offset);
}

void dev_info_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val, int len)
{
	int i, j;
	char *p = (u8 *)&val;

	for (i = len - 1, j = 0; i >= 0; i--)
		iowrite8(*(p + i), bmdi->cinfo.bar_info.io_bar_vaddr.dev_info_bar_vaddr + reg_offset + j++);
}

u8 dev_info_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread8(bmdi->cinfo.bar_info.io_bar_vaddr.dev_info_bar_vaddr + reg_offset);
}

void dev_info_write_byte(struct bm_device_info *bmdi, u8 reg_offset, u8 val)
{
	iowrite8(val, bmdi->cinfo.bar_info.io_bar_vaddr.dev_info_bar_vaddr + reg_offset);
}

u8 dev_info_read_byte(struct bm_device_info *bmdi, u8 reg_offset)
{
	return ioread8(bmdi->cinfo.bar_info.io_bar_vaddr.dev_info_bar_vaddr + reg_offset);
}

void shmem_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val, u32 channel)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.shmem_bar_vaddr + channel *
			(bmdi->cinfo.share_mem_size / BM_MSGFIFO_CHANNEL_NUM) * 4  + reg_offset);
}

u32 shmem_reg_read(struct bm_device_info *bmdi, u32 reg_offset, u32 channel)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.shmem_bar_vaddr + channel *
			(bmdi->cinfo.share_mem_size / BM_MSGFIFO_CHANNEL_NUM) * 4 + reg_offset);
}

u32 top_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	if (!bmdi->cinfo.bar_info.io_bar_vaddr.top_bar_vaddr)
		return 0;
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.top_bar_vaddr + reg_offset);
}

void top_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	if (!bmdi->cinfo.bar_info.io_bar_vaddr.top_bar_vaddr)
		return;
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.top_bar_vaddr + reg_offset);
}

void gp_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.gp_bar_vaddr + reg_offset);
}

u32 gp_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.gp_bar_vaddr + reg_offset);
}

void i2c_reg_write_byte(struct bm_device_info *bmdi, u8 i2c_index, u32 reg_offset, u8 val)
{
	iowrite8(val, bmdi->cinfo.bar_info.io_bar_vaddr.i2c_bar_vaddr + reg_offset + i2c_index*0x2000);
}

u8 i2c_reg_read_byte(struct bm_device_info *bmdi, u8 i2c_index, u32 reg_offset)
{
	return ioread8(bmdi->cinfo.bar_info.io_bar_vaddr.i2c_bar_vaddr + reg_offset + i2c_index*0x2000);
}

void i2c_reg_write(struct bm_device_info *bmdi, u32 i2c_index, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.i2c_bar_vaddr + reg_offset + i2c_index*0x2000);
}

u32 i2c_reg_read(struct bm_device_info *bmdi, u32 i2c_index, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.i2c_bar_vaddr + reg_offset + i2c_index*0x2000);
}

void pwm_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.pwm_bar_vaddr + reg_offset);
}

u32 pwm_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.pwm_bar_vaddr + reg_offset);
}

void cdma_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.cdma_bar_vaddr + reg_offset);
}

u32 cdma_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.cdma_bar_vaddr + reg_offset);
}

void ddr_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.ddr_bar_vaddr + reg_offset);
}

u32 ddr_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.ddr_bar_vaddr + reg_offset);
}

void bdc_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.bdc_bar_vaddr + reg_offset);
}

u32 bdc_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.bdc_bar_vaddr + reg_offset);
}

void smmu_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.smmu_bar_vaddr + reg_offset);
}

u32 smmu_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.smmu_bar_vaddr + reg_offset);
}

void intc_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.intc_bar_vaddr + reg_offset);
}

u32 intc_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.intc_bar_vaddr + reg_offset);
}

void cfg_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.cfg_bar_vaddr + reg_offset);
}

u32 cfg_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.cfg_bar_vaddr + reg_offset);
}
void nv_timer_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.nv_timer_bar_vaddr + reg_offset);
}

u32 nv_timer_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.nv_timer_bar_vaddr + reg_offset);
}

void spi_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.spi_bar_vaddr + reg_offset);
}

u32 spi_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.spi_bar_vaddr + reg_offset);
}

void gpio_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.gpio_bar_vaddr + reg_offset);
}

u32 gpio_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.gpio_bar_vaddr + reg_offset);
}

void vpp0_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.vpp0_bar_vaddr + reg_offset);
}

u32 vpp0_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.vpp0_bar_vaddr + reg_offset);
}

void vpp1_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.vpp1_bar_vaddr + reg_offset);
}

u32 vpp1_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.vpp1_bar_vaddr + reg_offset);
}

void uart_reg_write(struct bm_device_info *bmdi, u32 uart_index, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.uart_bar_vaddr + uart_index*0x2000 + reg_offset);
}

u32 uart_reg_read(struct bm_device_info *bmdi, u32 uart_index, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.uart_bar_vaddr + uart_index*0x2000 + reg_offset);
}

void wdt_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.wdt_bar_vaddr + reg_offset);
}

u32 wdt_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.wdt_bar_vaddr + reg_offset);
}

void tpu_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	tpu_reg_write_idx(bmdi, reg_offset, val, 0);
}

u32 tpu_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return tpu_reg_read_idx(bmdi, reg_offset, 0);
}

void tpu_reg_write_idx(struct bm_device_info *bmdi, u32 reg_offset, u32 val, int core_id)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.tpu_bar_vaddr + reg_offset + core_id * BD_ENGINE_TPU1_OFFSET);
}

u32 tpu_reg_read_idx(struct bm_device_info *bmdi, u32 reg_offset, int core_id)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.tpu_bar_vaddr + reg_offset + core_id * BD_ENGINE_TPU1_OFFSET);
}

void gdma_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	gdma_reg_write_idx(bmdi, reg_offset, val, 0);
}

u32 gdma_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return gdma_reg_read_idx(bmdi, reg_offset, 0);
}

void gdma_reg_write_idx(struct bm_device_info *bmdi, u32 reg_offset, u32 val, int core_id)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.gdma_bar_vaddr + reg_offset + core_id * GDMA_ENGINE_TPU1_OFFSET);
}

u32 gdma_reg_read_idx(struct bm_device_info *bmdi, u32 reg_offset, int core_id)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.gdma_bar_vaddr + reg_offset + core_id * GDMA_ENGINE_TPU1_OFFSET);
}

void thermal_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.thermal_bar_vaddr + reg_offset);
}

u32 thermal_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.thermal_bar_vaddr + reg_offset);
}

void rtc_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.rtc_bar_vaddr + reg_offset);
}

u32 rtc_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.rtc_bar_vaddr + reg_offset);
}

void hwthermal_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.hwthermal_bar_vaddr + reg_offset);
}

u32 hwthermal_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.hwthermal_bar_vaddr + reg_offset);
}

void hau_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.hau_bar_vaddr + reg_offset);
}

u32 hau_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.hau_bar_vaddr + reg_offset);
}

void spacc_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.spacc_bar_vaddr + reg_offset);
}

u32 spacc_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.spacc_bar_vaddr + reg_offset);
}

void pka_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.pka_bar_vaddr + reg_offset);
}

u32 pka_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.pka_bar_vaddr + reg_offset);
}

void efuse_reg_write(struct bm_device_info *bmdi, u32 reg_offset, u32 val)
{
	iowrite32(val, bmdi->cinfo.bar_info.io_bar_vaddr.efuse_bar_vaddr + reg_offset);
}

u32 efuse_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.efuse_bar_vaddr + reg_offset);
}

u32 otp_reg_read(struct bm_device_info *bmdi, u32 reg_offset)
{
	return ioread32(bmdi->cinfo.bar_info.io_bar_vaddr.otp_bar_vaddr + reg_offset);
}

void io_init(struct bm_device_info *bmdi)
{
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->shmem_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.shmem_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->top_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.top_bar_vaddr);
#ifdef SOC_MODE
	if (!bmdi->cinfo.bar_info.io_bar_vaddr.top_bar_vaddr &&
	    bmdi->cinfo.bm_reg->top_base_addr) {
		bmdi->cinfo.bar_info.io_bar_vaddr.top_bar_vaddr =
			ioremap(bmdi->cinfo.bm_reg->top_base_addr, 0x5000);
		if (!bmdi->cinfo.bar_info.io_bar_vaddr.top_bar_vaddr)
			pr_err("ioremap top_base_addr 0x%x failed\n",
			       bmdi->cinfo.bm_reg->top_base_addr);
	}
#endif
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->gp_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.gp_bar_vaddr);
	// bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->pwm_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.pwm_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->cdma_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.cdma_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->bdc_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.bdc_bar_vaddr);
	// bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->smmu_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.smmu_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->intc_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.intc_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->nv_timer_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.nv_timer_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->gpio_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.gpio_bar_vaddr);
	// bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->vpp0_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.vpp0_bar_vaddr);
	// bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->vpp1_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.vpp1_bar_vaddr);
	// bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->uart_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.uart_bar_vaddr);
	// bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->wdt_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.wdt_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->tpu_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.tpu_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->gdma_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.gdma_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->hau_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.hau_bar_vaddr);
	// bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->spacc_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.spacc_bar_vaddr);
	// bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->pka_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.pka_bar_vaddr);
	// bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->efuse_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.efuse_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->otp_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.otp_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->thermal_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.thermal_bar_vaddr);
#ifdef SOC_MODE
	if (!bmdi->cinfo.bar_info.io_bar_vaddr.thermal_bar_vaddr &&
	    bmdi->cinfo.bm_reg->thermal_base_addr) {
		bmdi->cinfo.bar_info.io_bar_vaddr.thermal_bar_vaddr =
			ioremap(bmdi->cinfo.bm_reg->thermal_base_addr, 0x1000);
		if (!bmdi->cinfo.bar_info.io_bar_vaddr.thermal_bar_vaddr)
			pr_err("ioremap thermal_base_addr 0x%x failed\n",
			       bmdi->cinfo.bm_reg->thermal_base_addr);
	}
#else
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->dev_info_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.dev_info_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->i2c_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.i2c_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->ddr_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.ddr_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->spi_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.spi_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->mcu_info_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.mcu_info_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->rtc_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.rtc_bar_vaddr);
	bm_reg_init_vaddr(bmdi, bmdi->cinfo.bm_reg->hwthermal_base_addr, &bmdi->cinfo.bar_info.io_bar_vaddr.hwthermal_bar_vaddr);
#endif
}

void gp_reg_write_idx(struct bm_device_info *bmdi, u32 idx, u32 data, int core_id)
{
	if(bmdi->cinfo.chip_id == BM_CHIP_ID_84X6) {
		gp_reg_write(bmdi, (idx + core_id * GP_REG_84X6_MAX_COUNT) * 4, data);
	} else if(bmdi->cinfo.chip_id == BM_CHIP_ID_1688) {
		gp_reg_write(bmdi, (idx + core_id * GP_REG_TPU1_OFFSET) * 4, data);
	} else {
		pr_err("invalid chip id:%x\n", bmdi->cinfo.chip_id);
	}
	
}

u32 gp_reg_read_idx(struct bm_device_info *bmdi, u32 idx, int core_id)
{
	if(bmdi->cinfo.chip_id == BM_CHIP_ID_84X6) {
		return gp_reg_read(bmdi, (idx + core_id * GP_REG_84X6_MAX_COUNT) * 4);
	} else if(bmdi->cinfo.chip_id == BM_CHIP_ID_1688) {
		return gp_reg_read(bmdi, (idx + core_id * GP_REG_TPU1_OFFSET) * 4);
	} else {
		pr_err("invalid chip id:%x\n", bmdi->cinfo.chip_id);
		return -EINVAL;
	}
	
}


int bm_get_reg(struct bm_device_info *bmdi, struct bm_reg *reg)
{
	reg->reg_value = bm_read32(bmdi, reg->reg_addr);
	return 0;
}

int bm_set_reg(struct bm_device_info *bmdi, struct bm_reg *reg)
{
#ifdef PR_DEBUG
	bm_write32(bmdi, reg->reg_addr, reg->reg_value);
#endif
	return 0;
}
