#include <linux/kernel.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/version.h>
#include <linux/delay.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 12, 0)
#include <asm/set_memory.h>
#endif
#include <linux/uaccess.h>
#include <linux/dma-mapping.h>
#include <linux/ktime.h>
#include "bm_common.h"
#include "bm_memcpy.h"
#include "bm_cdma.h"
#include "vpu/vpu.h"
#include "bm_gmem.h"
#include "bm1684/bm1684_jpu.h"
#include "bm1684/bm1684_pcie.h"

int bmdrv_memcpy_init(struct bm_device_info *bmdi)
{
	int ret = 0;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;

	init_completion(&memcpy_info->cdma_done);
	init_completion(&memcpy_info->cdma_done0);
	init_completion(&memcpy_info->cdma_done1);
	mutex_init(&memcpy_info->cdma_mutex);
	mutex_init(&memcpy_info->cdma_mutex0);
	mutex_init(&memcpy_info->cdma_mutex1);
	mutex_init(&memcpy_info->p2p_mutex);
	spin_lock_init(&memcpy_info->dual_cdma_lock);
	init_waitqueue_head(&memcpy_info->dual_cdma_wq);

	ret = bmdrv_stagemem_init(bmdi, &memcpy_info->stagemem_s2d, true);
	if (ret < 0)
		return ret;

	ret = bmdrv_stagemem_init(bmdi, &memcpy_info->stagemem_d2s, true);
	if (ret < 0) {
		bmdrv_stagemem_release(bmdi, &bmdi->memcpy_info.stagemem_s2d);
		return ret;
	}

	switch (bmdi->cinfo.chip_id) {
	case 0x1682:
		memcpy_info->bm_cdma_transfer = bm1682_cdma_transfer;
		memcpy_info->bm_disable_smmu_transfer = bm1682_disable_smmu_transfer;
		memcpy_info->bm_enable_smmu_transfer = bm1682_enable_smmu_transfer;
		break;
	case 0x1684:
	case 0x1686:
		memcpy_info->bm_cdma_transfer = bm1684_cdma_transfer;
		memcpy_info->bm_disable_smmu_transfer = bm1684_disable_smmu_transfer;
		memcpy_info->bm_enable_smmu_transfer = bm1684_enable_smmu_transfer;
		break;
	case BM_CHIP_ID_1688:
		memcpy_info->bm_cdma_transfer = bm1688_cdma_transfer;
		memcpy_info->bm_dual_cdma_transfer = bm1688_dual_cdma_transfer;
		break;
	case BM_CHIP_ID_84X6:
		memcpy_info->bm_cdma_transfer = bm84x6_cdma_transfer;
		memcpy_info->bm_dual_cdma_transfer = bm84x6_cdma_transfer;
		break;
	default:
		return -EINVAL;
	}
	return ret;
}

void bmdrv_memcpy_deinit(struct bm_device_info *bmdi)
{
	bmdrv_stagemem_release(bmdi, &bmdi->memcpy_info.stagemem_s2d);
	bmdrv_stagemem_release(bmdi, &bmdi->memcpy_info.stagemem_d2s);
}

int bmdrv_stagemem_init(struct bm_device_info *bmdi, struct bm_stagemem *stagemem,
		bool cached)
{
	int ret = 0;

	mutex_init(&stagemem->stage_mutex);
	init_completion(&stagemem->stagemem_done);
	ret = bmdrv_stagemem_alloc(bmdi, CONFIG_HOST_REALMEM_SIZE, &stagemem->p_addr,
			&stagemem->v_addr, cached);
	if (ret)
		return ret;
	stagemem->size = CONFIG_HOST_REALMEM_SIZE;
	stagemem->cached = cached;
	return ret;
}

int bmdrv_stagemem_release(struct bm_device_info *bmdi, struct bm_stagemem *stagemem)
{
	return bmdrv_stagemem_free(bmdi, stagemem->p_addr, stagemem->v_addr,
				   stagemem->size, stagemem->cached);
}

int bmdrv_stagemem_free(struct bm_device_info *bmdi, u64 paddr, void *vaddr,
			u64 size, bool cached)
{
#ifdef USE_DMA_COHERENT
	if (cached) {
		dma_unmap_single(bmdi->cinfo.device, paddr, size,
				 DMA_BIDIRECTIONAL);
		free_pages((unsigned long)vaddr, get_order(size));
	} else {
		dma_free_coherent(bmdi->cinfo.device, size, vaddr, paddr);
	}
#else
	if (!cached)
		set_memory_wb((unsigned long)vaddr, size / PAGE_SIZE);
	free_pages((unsigned long)vaddr, get_order(size));
#endif
	return 0;
}

static void bmdrv_memory_flush(struct bm_device_info *bmdi, u64 paddr, u32 size)
{
	dma_sync_single_for_device(bmdi->cinfo.device,
				   paddr & 0xffffffffff, size, DMA_TO_DEVICE);
}

static void bmdrv_memory_invalidate(struct bm_device_info *bmdi, u64 paddr, u32 size)
{
	dma_sync_single_for_cpu(bmdi->cinfo.device,
				 paddr & 0xffffffffff, size, DMA_FROM_DEVICE);
}

/*bit_n == 0, slot n is free, bit_n == 1, slot n is used*/
static int caculate_stage_index(int *bitmap, int *index)
{
	int i = 0;

	for (i = 0; i < STAGEMEM_SLOT_NUM; i++) {
		if ((*bitmap & (0x1 << i)) == 0) {
			*index = i;
			*bitmap = *bitmap | (0x1 << i);
			return 0;
		}
	}
	return -1;
}

static int bmdrv_free_stagemem(struct bm_device_info *bmdi, MEMCPY_DIR dir, int index) {
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;

	if (dir == HOST2CHIP) {
		mutex_lock(&memcpy_info->stagemem_s2d.stage_mutex);
		memcpy_info->stagemem_s2d.bitmap = memcpy_info->stagemem_s2d.bitmap & ~(0x1 << index);
		mutex_unlock(&memcpy_info->stagemem_s2d.stage_mutex);
		complete(&memcpy_info->stagemem_s2d.stagemem_done);

	} else if (dir == CHIP2HOST) {
		mutex_lock(&memcpy_info->stagemem_d2s.stage_mutex);
		memcpy_info->stagemem_d2s.bitmap = memcpy_info->stagemem_d2s.bitmap & ~(0x1 << index);
		mutex_unlock(&memcpy_info->stagemem_d2s.stage_mutex);
		complete(&memcpy_info->stagemem_d2s.stagemem_done);
	}
	return 0;
}

static int bmdrv_get_stagemem(struct bm_device_info *bmdi, u64 *ppaddr,
		void **pvaddr, MEMCPY_DIR dir, int *index)
{

	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
retry:
	if (dir == HOST2CHIP) {
		mutex_lock(&memcpy_info->stagemem_s2d.stage_mutex);
		if (memcpy_info->stagemem_s2d.bitmap == STAGEMEM_FULL) {
			mutex_unlock(&memcpy_info->stagemem_s2d.stage_mutex);
			wait_for_completion(&memcpy_info->stagemem_s2d.stagemem_done);
			goto retry;
		}
		if (caculate_stage_index(&memcpy_info->stagemem_s2d.bitmap, index) < 0) {
			mutex_unlock(&memcpy_info->stagemem_s2d.stage_mutex);
			pr_err("bm-sophon%d caculate stage index fail\n", bmdi->dev_index);
			return -1;
		}

		*ppaddr = memcpy_info->stagemem_s2d.p_addr + (*index) * STAGEMEM_SLOT_SIZE;
		*pvaddr = memcpy_info->stagemem_s2d.v_addr + (*index) * STAGEMEM_SLOT_SIZE;

		mutex_unlock(&memcpy_info->stagemem_s2d.stage_mutex);
	} else if (dir == CHIP2HOST) {
		mutex_lock(&memcpy_info->stagemem_d2s.stage_mutex);
		if (memcpy_info->stagemem_d2s.bitmap == STAGEMEM_FULL) {
			mutex_unlock(&memcpy_info->stagemem_d2s.stage_mutex);
			wait_for_completion(&memcpy_info->stagemem_d2s.stagemem_done);
			goto retry;
		}

		if (caculate_stage_index(&memcpy_info->stagemem_d2s.bitmap, index) < 0) {
			mutex_unlock(&memcpy_info->stagemem_s2d.stage_mutex);
			pr_err("bm-sophon%d caculate stage index fail\n", bmdi->dev_index);
			return -1;
		}

		*ppaddr = memcpy_info->stagemem_d2s.p_addr + (*index) * STAGEMEM_SLOT_SIZE;
		*pvaddr = memcpy_info->stagemem_d2s.v_addr + (*index) * STAGEMEM_SLOT_SIZE;
		mutex_unlock(&memcpy_info->stagemem_d2s.stage_mutex);
	}
	return 0;
}

int bmdrv_stagemem_alloc(struct bm_device_info *bmdi, u64 size, dma_addr_t *ppaddr,
		void **pvaddr, bool cached)
{
	u32 arg32l;
	void *vaddr;
	dma_addr_t paddr;

	arg32l = (u32)size;

#ifdef USE_DMA_COHERENT
	if (cached) {
		vaddr = (void *)__get_free_pages(GFP_KERNEL, get_order(size));
		if (!vaddr) {
			dev_err(bmdi->dev, "cached stagemem alloc failed\n");
			return -ENOMEM;
		}
		memset(vaddr, 0, size);
		paddr = dma_map_single(bmdi->cinfo.device, vaddr, size,
				       DMA_BIDIRECTIONAL);
		if (dma_mapping_error(bmdi->cinfo.device, paddr)) {
			free_pages((unsigned long)vaddr, get_order(size));
			dev_err(bmdi->dev, "dma_map_single failed\n");
			return -ENOMEM;
		}
	} else {
		vaddr = dma_alloc_coherent(bmdi->cinfo.device, arg32l,
					   &paddr, GFP_USER);
	}
#else
	vaddr = (void *)__get_free_pages(GFP_DMA | GFP_USER, get_order(size));
	if (vaddr) {
		memset(vaddr, 0, size);
		paddr = virt_to_phys(vaddr);
		if (!cached)
			set_memory_uc((unsigned long)vaddr, size / PAGE_SIZE);
	}
#endif
	if (!vaddr) {
		dev_err(bmdi->dev, "buffer allocation failed\n");
		return -ENOMEM;
	}
	*ppaddr = paddr;
	if (pvaddr != NULL)
		*pvaddr = vaddr;
	return 0;
}

int bmdev_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct bm_device_info *bmdi = file->private_data;
#ifdef SOC_MODE
	u64 cache_flag_mask = (bmdi->cinfo.chip_id == BM_CHIP_ID_84X6) ? (1ULL << 28) : (1ULL << 24);
	u64 flag = vma->vm_pgoff & cache_flag_mask;

	vma->vm_pgoff = vma->vm_pgoff & ~cache_flag_mask;
#else
	u64 vpu_vmem_addr = 0, vpu_vmem_size = 0;

	vpu_vmem_addr = bmdi->vpudrvctx.s_video_memory.base;
	vpu_vmem_size = bmdi->vpudrvctx.s_video_memory.size;
#endif

	if (vma->vm_pgoff != 0) {
#ifdef SOC_MODE
		if(flag != 0){
			return bmdrv_gmem_map_no_cache(bmdi, vma->vm_pgoff<<PAGE_SHIFT, vma->vm_end-vma->vm_start, vma);
		} else {
			return bmdrv_gmem_map(bmdi, vma->vm_pgoff<<PAGE_SHIFT, vma->vm_end-vma->vm_start, vma);
		}
#else
		if (((vma->vm_pgoff >= (vpu_vmem_addr >> PAGE_SHIFT)) &&
		     (vma->vm_pgoff <= ((vpu_vmem_addr + vpu_vmem_size)) >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.instance_pool[0].phys_addr >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.instance_pool[1].phys_addr >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.instance_pool[2].phys_addr >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.instance_pool[3].phys_addr >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.instance_pool[4].phys_addr >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.s_vpu_register[0].phys_addr >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.s_vpu_register[1].phys_addr >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.s_vpu_register[2].phys_addr >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.s_vpu_register[3].phys_addr >> PAGE_SHIFT))
		    || (vma->vm_pgoff == (bmdi->vpudrvctx.s_vpu_register[4].phys_addr >> PAGE_SHIFT))) {

			return bm_vpu_mmap(file, vma);

		} else if (!bm_jpu_addr_judge(vma->vm_pgoff, bmdi)) {
			return bm_jpu_mmap(file, vma);
		} else {
			dev_err(bmdi->dev, "pcie mode unsupport mmap, mmap failed!\n");
			return -EINVAL;
		}
#endif
	} else {
		dev_err(bmdi->dev, "vm_pgoff is 0, mmap failed!\n");
		return -EINVAL;
	}
}

void bmdev_construct_cdma_arg(pbm_cdma_arg parg,
		u64 src,
		u64 dst,
		u64 size,
		MEMCPY_DIR dir,
		bool intr,
		bool use_iommu)
{
	parg->src = src;
	parg->dst = dst;
	parg->size = size;
	parg->dir = dir;
	parg->intr = intr;
	parg->type = TRANS_1D;
	parg->use_iommu = use_iommu;
}

static void bmdev_construct_2d_cdma_arg(pbm_cdma_arg parg,
		u64 src,
		u64 dst,
		struct bm_memcpy_param *memcpy_param,
		bool use_iommu)
{

	if (memcpy_param->type == 0) {
		parg->size = memcpy_param->size;
	} else {
		parg->width = memcpy_param->width;
		parg->height = memcpy_param->height;
		parg->src_width = memcpy_param->src_width;
		parg->dst_width = memcpy_param->dst_width;
		parg->fixed_data = memcpy_param->fixed_data;
		parg->format = memcpy_param->format;
		parg->flush = memcpy_param->flush;
	}
	parg->src = src;
	parg->dst = dst;
	parg->type = memcpy_param->type;
	parg->dir = memcpy_param->dir;
	parg->intr = memcpy_param->intr;
	parg->use_iommu = use_iommu;
}

static void bmdev_construct_smmu_arg(struct iommu_region *iommu_rgn,
		u64 user_start,
		u64 user_size,
		u32 is_dst,
		u32 dir)
{
	iommu_rgn->user_start = user_start;
	iommu_rgn->user_size = user_size;
	iommu_rgn->is_dst = is_dst;
	iommu_rgn->dir = dir;
}

int bmdev_memcpy_s2d(struct bm_device_info *bmdi, struct file *file, uint64_t dst, void __user *src, int size,
		bool intr, bm_cdma_iommu_mode cdma_iommu_mode)
{
	int pass_idx = 0;
	int cur_addr_inc = 0;
	int size_step;
	int realmem_size = CONFIG_HOST_REALMEM_SIZE / STAGEMEM_SLOT_NUM;
	void __user *src_cpy;
	bm_cdma_arg cdma_arg;
	int ret = 0;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	void *v_addr = NULL;
	u64 p_addr = 0;
	int index = 0;
	int chunk_size = 128 * 1024;
	int bytes_copied = 0;
	int copy_ret = 0;
	int size_copy_step;
	int retry = 3;

	if (!access_ok(src, size)) {
	    pr_err("bmdev_memcpy_s2d: user buffer(size:%d) is not accessible.\n", size);
	    return -EFAULT;
	}

	PR_DEBUG("[%s] params:dst=%lld, src=%p, size=%d, inter=%d\n", __func__, dst, src, size, intr);

	if (cdma_iommu_mode == KERNEL_USER_SETUP_IOMMU) {
		struct bm_buffer_object *bo_src = NULL;

		while (cur_addr_inc < size) {
			struct iommu_region iommu_rgn_src, iommu_rgn_dst;

			mutex_lock(&memcpy_info->cdma_mutex);
			memset(&iommu_rgn_src, 0, sizeof(struct iommu_region));
			memset(&iommu_rgn_dst, 0, sizeof(struct iommu_region));
			bmdev_construct_smmu_arg(&iommu_rgn_src, (u64)src + cur_addr_inc, size - cur_addr_inc, 0, DMA_H2D);
			bmdev_construct_smmu_arg(&iommu_rgn_dst, (u64)dst + cur_addr_inc, size - cur_addr_inc, 1, DMA_H2D);
			if ((memcpy_info->bm_enable_smmu_transfer(memcpy_info, &iommu_rgn_src, &iommu_rgn_dst, &bo_src) != 0)) {
				dev_err(bmdi->dev, "s2d enable smmu_trnasfer error\n");
				ret = -ENOMEM;
				mutex_unlock(&memcpy_info->cdma_mutex);
				break;
			}

			bmdev_construct_cdma_arg(&cdma_arg,
				(iommu_rgn_src.user_start - iommu_rgn_src.start_aligned) + iommu_rgn_src.entry_start * PAGE_SIZE,
				(iommu_rgn_dst.user_start - iommu_rgn_dst.start_aligned) + iommu_rgn_dst.entry_start * PAGE_SIZE,
				iommu_rgn_src.real_size,
				HOST2CHIP, intr, true);
			memcpy_info->bm_cdma_transfer(bmdi, file, &cdma_arg, false);

			cur_addr_inc += iommu_rgn_src.real_size;

			if ((memcpy_info->bm_disable_smmu_transfer(memcpy_info, &iommu_rgn_src, &iommu_rgn_dst, &bo_src) != 0)) {
				dev_err(bmdi->dev, "s2d disable smmu_trnasfer error\n");
				ret = -ENOMEM;
				mutex_unlock(&memcpy_info->cdma_mutex);
				break;
			}
			mutex_unlock(&memcpy_info->cdma_mutex);
		}
	} else {
		for (pass_idx = 0, cur_addr_inc = 0; pass_idx < (size + realmem_size - 1) / realmem_size; pass_idx++) {
			if ((pass_idx + 1) * realmem_size < size)
				size_step = realmem_size;
			else
				size_step = size - pass_idx * realmem_size;

			bmdrv_get_stagemem(bmdi, &p_addr,&v_addr, HOST2CHIP, &index);
			bytes_copied = 0;
            while (bytes_copied < size_step) {
	            size_copy_step = (size_step - bytes_copied) < chunk_size ?
	                    (size_step - bytes_copied) : chunk_size;
	            src_cpy = (u8 __user *)src + cur_addr_inc + bytes_copied;

			    retry = 3;
			    do {
                    copy_ret = copy_from_user(v_addr + bytes_copied, src_cpy, size_copy_step);
                    if (copy_ret) {
                      retry--;
                      msleep(1);
                    } 
                } while (copy_ret && retry > 0);
	            if (copy_ret) {
	              pr_err("bmdev_memcpy_s2d: copy_from_user failed! pass_idx=%d, total_offset=%u, chunk_offset=%u, failed_bytes=%d\n",
                             pass_idx, cur_addr_inc + bytes_copied, bytes_copied, copy_ret);
	              bmdrv_free_stagemem(bmdi, HOST2CHIP, index);
	              return -EFAULT;
	            }
	            bytes_copied += size_copy_step;
		        }

			bmdrv_memory_flush(bmdi, p_addr, size_step);

			bmdev_construct_cdma_arg(&cdma_arg, p_addr & 0xffffffffff,
				dst + cur_addr_inc, size_step, HOST2CHIP, intr, false);
			if (memcpy_info->bm_dual_cdma_transfer(bmdi, file, &cdma_arg, true)) {
				bmdrv_free_stagemem(bmdi, HOST2CHIP, index);
				return -EBUSY;
			}

			bmdrv_free_stagemem(bmdi, HOST2CHIP, index);
			cur_addr_inc += size_step;
		}
	}
	return ret;
}

int bmdev_memcpy_2d_s2d(struct bm_device_info *bmdi, struct file *file, struct bm_memcpy_param *memcpy_param)
{
	bm_cdma_arg cdma_arg;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	void *v_addr = NULL;
	u64 p_addr = 0;
	int index = 0;
	u32 size = memcpy_param->src_width * memcpy_param->height * memcpy_param->format;

	bmdrv_get_stagemem(bmdi, &p_addr,&v_addr, HOST2CHIP, &index);
	if (copy_from_user(v_addr, memcpy_param->host_addr, size)) {
		pr_err("bmdev_memcpy_s2d copy_from_user fail\n");
		bmdrv_free_stagemem(bmdi, HOST2CHIP, index);
		return -EFAULT;
	}
	bmdrv_memory_flush(bmdi, p_addr, size);
	bmdev_construct_2d_cdma_arg(&cdma_arg, p_addr & 0xffffffffff,
		 memcpy_param->device_addr, memcpy_param, false);
	if (memcpy_info->bm_dual_cdma_transfer(bmdi, file, &cdma_arg, true)) {
		bmdrv_free_stagemem(bmdi, HOST2CHIP, index);
		return -EBUSY;
	}

	bmdrv_free_stagemem(bmdi, HOST2CHIP, index);

	return 0;
}

//for now, ignore mmu mode in memcpy_s2d_internal
int bmdev_memcpy_s2d_internal(struct bm_device_info *bmdi, u64 dst, const void *src, u32 size, bool intr)
{
	u32 pass_idx = 0;
	u32 cur_addr_inc = 0;
	unsigned long size_step;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	u32 realmem_size = memcpy_info->stagemem_s2d.size / STAGEMEM_SLOT_NUM;
	void *src_cpy;
	bm_cdma_arg cdma_arg;
        void *v_addr = NULL;
	u64 p_addr = 0;
	int index = 0x0;

	PR_DEBUG("[%s] params:dst=%lld, src=%p, size=%d\n", __func__, dst, src, size);

	for (pass_idx = 0, cur_addr_inc = 0; pass_idx < (size + realmem_size - 1) / realmem_size; pass_idx++) {
		if ((pass_idx + 1) * realmem_size < size)
			size_step = realmem_size;
		else
			size_step = size - pass_idx * realmem_size;
		src_cpy = (u8 *)src + cur_addr_inc;
		bmdrv_get_stagemem(bmdi, &p_addr,&v_addr, HOST2CHIP, &index);
		memcpy(v_addr, src_cpy, size_step);
		bmdrv_memory_flush(bmdi, p_addr, size_step);
		bmdev_construct_cdma_arg(&cdma_arg, p_addr & 0xffffffffff,
				dst + cur_addr_inc, size_step, HOST2CHIP, intr, false);
		if (memcpy_info->bm_dual_cdma_transfer(bmdi, NULL, &cdma_arg, true)) {
			bmdrv_free_stagemem(bmdi, HOST2CHIP, index);
			return -EBUSY;
		}
		bmdrv_free_stagemem(bmdi, HOST2CHIP, index);
		cur_addr_inc += size_step;
	}
	return 0;
}

int bmdev_memcpy_d2s_internal(struct bm_device_info *bmdi, void *dst, u64 src, u32 size, bool intr)
{
	u32 pass_idx = 0;
	u32 cur_addr_inc = 0;
	unsigned long size_step;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	u32 realmem_size = memcpy_info->stagemem_d2s.size / STAGEMEM_SLOT_NUM;
	void *dst_cpy;
	bm_cdma_arg cdma_arg;
	int ret = 0;
	void *v_addr = NULL;
	u64 p_addr = 0;
	int index = 0x0;

	PR_DEBUG("[%s] params:dst=%p, src=%lld, size=%d\n", __func__, dst, src, size);

	for (pass_idx = 0, cur_addr_inc = 0; pass_idx < (size + realmem_size - 1) / realmem_size; pass_idx++) {
		if ((pass_idx + 1) * realmem_size < size)
			size_step = realmem_size;
		else
			size_step = size - pass_idx * realmem_size;
		dst_cpy = (u8 __user *)dst + cur_addr_inc;
		bmdrv_get_stagemem(bmdi, &p_addr,&v_addr, CHIP2HOST, &index);
		bmdev_construct_cdma_arg(&cdma_arg, src + cur_addr_inc,
			p_addr & 0xffffffffff,
			size_step, CHIP2HOST, intr, false);
		if (memcpy_info->bm_dual_cdma_transfer(bmdi, NULL, &cdma_arg, true)) {
			bmdrv_free_stagemem(bmdi, CHIP2HOST, index);
			return -EBUSY;
		}

		bmdrv_memory_invalidate(bmdi, p_addr, size_step);
		memcpy(dst_cpy, v_addr, size_step);
		bmdrv_free_stagemem(bmdi, CHIP2HOST, index);
		cur_addr_inc += size_step;
	}

	return ret;
}
int bmdrv_compare_fw_stage(struct bm_device_info *bmdi, u64 src, u32 size, const unsigned int *firmware)
{
	u32 pass_idx = 0;
	u32 cur_addr_inc = 0;
	unsigned long size_step;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	u32 realmem_size = memcpy_info->stagemem_d2s.size / STAGEMEM_SLOT_NUM;
	// void *dst_cpy;
	bm_cdma_arg cdma_arg;
	int ret = 0;
	void *v_addr = NULL;
	u64 p_addr = 0;
	int index = 0x0;
	int i = 0;
	unsigned int *p = NULL;
	for (pass_idx = 0, cur_addr_inc = 0; pass_idx < (size + realmem_size - 1) / realmem_size; pass_idx++) {
		if ((pass_idx + 1) * realmem_size < size)
			size_step = realmem_size;
		else
			size_step = size - pass_idx * realmem_size;
		// dst_cpy = (u8 __user *)dst + cur_addr_inc;
		bmdrv_get_stagemem(bmdi, &p_addr,&v_addr, CHIP2HOST, &index);
		bmdev_construct_cdma_arg(&cdma_arg, src + cur_addr_inc,
			p_addr & 0xffffffffff,
			size_step, CHIP2HOST, false, false);
		if (memcpy_info->bm_cdma_transfer(bmdi, NULL, &cdma_arg, true)) {
			bmdrv_free_stagemem(bmdi, CHIP2HOST, index);
			return -EBUSY;
		}

		bmdrv_memory_invalidate(bmdi, p_addr, size_step);
		p = (unsigned int *)v_addr;
		for (i = 0; i < size_step/sizeof(u32); i++) {
			if (p[i] != firmware[cur_addr_inc/sizeof(u32) + i]) {
				pr_info("compare fw fail, host = 0x%x, chip = 0x%x, index = %d\n", p[i], firmware[cur_addr_inc/sizeof(u32) + i], (int)(cur_addr_inc/sizeof(u32) + i));
				return -EFAULT;
			}
		}
		bmdrv_free_stagemem(bmdi, CHIP2HOST, index);
		cur_addr_inc += size_step;
	}

	return ret;
}
int bmdev_memcpy_d2s(struct bm_device_info *bmdi, struct file *file, void __user *dst, u64 src, u32 size,
		bool intr, bm_cdma_iommu_mode cdma_iommu_mode)
{
	u32 pass_idx = 0;
	u32 cur_addr_inc = 0;
	unsigned long size_step;
	u32 realmem_size = CONFIG_HOST_REALMEM_SIZE / STAGEMEM_SLOT_NUM ;
	void __user *dst_cpy;
	bm_cdma_arg cdma_arg;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	int ret = 0;
        void *v_addr = NULL;
	u64 p_addr = 0;
	int index = 0x0;

	PR_DEBUG("[%s] params:dst=%p, src=%lld, size=%d, inter=%d\n", __func__, dst, src, size, intr);

	if (cdma_iommu_mode == KERNEL_USER_SETUP_IOMMU) {
		struct bm_buffer_object *bo_dst = NULL;

		while (cur_addr_inc < size) {
			struct iommu_region iommu_rgn_src, iommu_rgn_dst;

			mutex_lock(&memcpy_info->cdma_mutex);
			memset(&iommu_rgn_src, 0, sizeof(struct iommu_region));
			memset(&iommu_rgn_dst, 0, sizeof(struct iommu_region));
			bmdev_construct_smmu_arg(&iommu_rgn_src, (u64)src + cur_addr_inc, size - cur_addr_inc, 0, DMA_D2H);
			bmdev_construct_smmu_arg(&iommu_rgn_dst, (u64)dst + cur_addr_inc, size - cur_addr_inc, 1, DMA_D2H);
			if ((memcpy_info->bm_enable_smmu_transfer(memcpy_info, &iommu_rgn_src, &iommu_rgn_dst, &bo_dst) != 0)) {
				dev_err(bmdi->dev, "d2s enable smmu_trnasfer error\n");
				mutex_unlock(&memcpy_info->cdma_mutex);
				ret = -ENOMEM;
				break;
			}

			bmdev_construct_cdma_arg(&cdma_arg,
				(iommu_rgn_src.user_start - iommu_rgn_src.start_aligned) + iommu_rgn_src.entry_start * PAGE_SIZE,
				(iommu_rgn_dst.user_start - iommu_rgn_dst.start_aligned) + iommu_rgn_dst.entry_start * PAGE_SIZE,
				iommu_rgn_src.real_size, CHIP2HOST, intr, true);
			memcpy_info->bm_cdma_transfer(bmdi, file, &cdma_arg, false);

			cur_addr_inc += iommu_rgn_src.real_size;

			if ((memcpy_info->bm_disable_smmu_transfer(memcpy_info, &iommu_rgn_src, &iommu_rgn_dst, &bo_dst) != 0)) {
				dev_err(bmdi->dev, "d2s disable smmu_trnasfer error\n");
				ret = -ENOMEM;
				mutex_unlock(&memcpy_info->cdma_mutex);
				break;
			}
			mutex_unlock(&memcpy_info->cdma_mutex);
		}
	} else {
		for (pass_idx = 0, cur_addr_inc = 0; pass_idx < (size + realmem_size - 1) / realmem_size; pass_idx++) {
			if ((pass_idx + 1) * realmem_size < size)
				size_step = realmem_size;
			else
				size_step = size - pass_idx * realmem_size;
			dst_cpy = (u8 __user *)dst + cur_addr_inc;

			bmdrv_get_stagemem(bmdi, &p_addr,&v_addr, CHIP2HOST, &index);
			bmdev_construct_cdma_arg(&cdma_arg, src + cur_addr_inc,
				p_addr & 0xffffffffff,
				size_step, CHIP2HOST, intr, false);
			if (memcpy_info->bm_dual_cdma_transfer(bmdi, file, &cdma_arg, true)) {
				bmdrv_free_stagemem(bmdi, CHIP2HOST, index);
				return -EBUSY;
			}

			bmdrv_memory_invalidate(bmdi, p_addr, size_step);
			if (copy_to_user(dst_cpy, v_addr, size_step)) {
				bmdrv_free_stagemem(bmdi, CHIP2HOST, index);
				pr_err("bmdev_memcpy_d2s copy_to_user fail\n");
				return -EFAULT;
			}

			bmdrv_free_stagemem(bmdi, CHIP2HOST, index);
			cur_addr_inc += size_step;
		}
	}
	return ret;
}

int bmdev_memcpy_2d_d2s(struct bm_device_info *bmdi, struct file *file, struct bm_memcpy_param *memcpy_param)
{
	bm_cdma_arg cdma_arg;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	void *v_addr = NULL;
	u64 p_addr = 0;
	int index = 0x0;
	u32 size = memcpy_param->dst_width * memcpy_param->height * memcpy_param->format;

	bmdrv_get_stagemem(bmdi, &p_addr, &v_addr, CHIP2HOST, &index);
	bmdev_construct_2d_cdma_arg(&cdma_arg, memcpy_param->device_addr,
		p_addr & 0xffffffffff,
		memcpy_param, false);
	if (memcpy_info->bm_dual_cdma_transfer(bmdi, file, &cdma_arg, true)) {
		bmdrv_free_stagemem(bmdi, CHIP2HOST, index);
		return -EBUSY;
	}
	bmdrv_memory_invalidate(bmdi, p_addr, size);
	if (copy_to_user(memcpy_param->host_addr, v_addr, size)) {
		bmdrv_free_stagemem(bmdi, CHIP2HOST, index);
		pr_err("bmdev_memcpy_d2s copy_to_user fail\n");
		return -EFAULT;
	}
	bmdrv_free_stagemem(bmdi, CHIP2HOST, index);

	return 0;
}

int bmdev_memcpy_c2c(struct bm_device_info *bmdi, struct file *file, u64 src, u64 dst, u32 size,
		bool intr, bm_cdma_iommu_mode cdma_iommu_mode)
{
	int ret = 0;
	bm_cdma_arg cdma_arg;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;

	bmdev_construct_cdma_arg(&cdma_arg, src,
			dst, size, CHIP2CHIP, intr, false);
	if (memcpy_info->bm_dual_cdma_transfer(bmdi, file, &cdma_arg, true))
		return -EBUSY;
	return ret;
}

int bmdev_memcpy_2d_c2c(struct bm_device_info *bmdi, struct file *file, struct bm_memcpy_param *memcpy_param)
{
	int ret = 0;
	bm_cdma_arg cdma_arg;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;

	bmdev_construct_2d_cdma_arg(&cdma_arg, memcpy_param->src_device_addr, memcpy_param->device_addr, memcpy_param, false);
	if (memcpy_info->bm_dual_cdma_transfer(bmdi, file, &cdma_arg, true))
		return -EBUSY;
	return ret;
}

int bmdev_memcpy(struct bm_device_info *bmdi, struct file *file, unsigned long arg)
{
	int ret = 0;
	struct bm_memcpy_param memcpy_param;

	ret = copy_from_user(&memcpy_param, (const struct bm_memcpy_param __user *)arg,
			sizeof(memcpy_param));
	if (ret) {
		pr_err("bm-sophon%d copy_from_user fail\n", bmdi->dev_index);
		return ret;
	}
	if (memcpy_param.type == 0) {
		if (memcpy_param.dir == HOST2CHIP)
			ret = bmdev_memcpy_s2d(bmdi, file, memcpy_param.device_addr, memcpy_param.host_addr,
					memcpy_param.size, memcpy_param.intr, memcpy_param.cdma_iommu_mode);
		else if (memcpy_param.dir == CHIP2HOST)
			ret = bmdev_memcpy_d2s(bmdi, file, memcpy_param.host_addr, memcpy_param.device_addr,
					memcpy_param.size, memcpy_param.intr, memcpy_param.cdma_iommu_mode);
		else if (memcpy_param.dir == CHIP2CHIP)
			ret = bmdev_memcpy_c2c(bmdi, file, memcpy_param.src_device_addr, memcpy_param.device_addr,
					memcpy_param.size, memcpy_param.intr, memcpy_param.cdma_iommu_mode);
		else {
			pr_err("bm-sophon%d memcpy_param dir err\n", bmdi->dev_index);
			ret = -EINVAL;
		}
	} else {
		if (memcpy_param.dir == HOST2CHIP)
			ret = bmdev_memcpy_2d_s2d(bmdi, file, &memcpy_param);
		else if (memcpy_param.dir == CHIP2HOST)
			ret = bmdev_memcpy_2d_d2s(bmdi, file, &memcpy_param);
		else if (memcpy_param.dir == CHIP2CHIP)
			ret = bmdev_memcpy_2d_c2c(bmdi, file, &memcpy_param);
	}
	//pr_err("%s:line %d, 1111\n", __func__, __LINE__);
	return ret;
}

struct bm_dual_cdma_memcpy_param {
	struct bm_memcpy_param cdma_param[2];
};

static int dual_cdma_transfer_prepare(struct bm_device_info *bmdi, struct bm_stagemem *stagemem,
		struct bm_memcpy_param *memcpy_param, struct bm_cdma_arg *cdma_arg)
{
	u64 size = 0;
	int ret = 0;
	if (memcpy_param->dir == HOST2CHIP) {
		if (memcpy_param->type == 0) {
			size = memcpy_param->size;
		} else {
			size = memcpy_param->src_width * memcpy_param->height;
			size = memcpy_param->format == 2 ? (size * 2) : size;
		}
		pr_info("dual_cdma_transfer_prepare: size=%llx\n", size);
		ret = bmdrv_stagemem_alloc(bmdi, size, &stagemem->p_addr, &stagemem->v_addr, false);
		if (ret) {
			pr_err("bm-sophon%d dual_cdma_transfer_prepare fail\n", bmdi->dev_index);
			return -1;
		}
		stagemem->size = size;
		stagemem->cached = false;
		ret = copy_from_user(stagemem->v_addr, (void __user *)memcpy_param->host_addr, size);
		if (ret) {
			pr_err("bm-sophon%d copy_from_user fail\n", bmdi->dev_index);
			return -1;
		}
		bmdev_construct_2d_cdma_arg(cdma_arg, stagemem->p_addr,
				memcpy_param->device_addr, memcpy_param, false);
	} else if (memcpy_param->dir == CHIP2HOST) {
		if (memcpy_param->type == 0) {
			size = memcpy_param->size;
		} else {
			size = memcpy_param->dst_width * memcpy_param->height;
			size = memcpy_param->format == 2 ? (size * 2) : size;
		}
		pr_info("dual_cdma_transfer_prepare: size=%llx\n", size);
		ret = bmdrv_stagemem_alloc(bmdi, size, &stagemem->p_addr, &stagemem->v_addr, false);
		if (ret) {
			pr_err("bm-sophon%d dual_cdma_transfer_prepare fail\n", bmdi->dev_index);
			return -1;
		}
		stagemem->size = size;
		stagemem->cached = false;
		bmdev_construct_2d_cdma_arg(cdma_arg, memcpy_param->device_addr,
				stagemem->p_addr, memcpy_param, false);
	} else if (memcpy_param->dir == CHIP2CHIP) {
		bmdev_construct_2d_cdma_arg(cdma_arg, memcpy_param->src_device_addr,
				memcpy_param->device_addr, memcpy_param, false);
	}
	return 0;
}

static void dual_cdma_post_transfer(struct bm_device_info *bmdi, struct bm_stagemem *stagemem,
		struct bm_memcpy_param *memcpy_param, struct bm_cdma_arg *cdma_arg)
{
	int ret = 0;
	if (memcpy_param->dir == HOST2CHIP) {
		bmdrv_stagemem_free(bmdi, stagemem->p_addr, stagemem->v_addr,
				    stagemem->size, stagemem->cached);
	} else if (memcpy_param->dir == CHIP2HOST) {
		ret = copy_to_user(memcpy_param->host_addr, stagemem->v_addr, stagemem->size);
		if (ret) {
			pr_err("bm-sophon%d copy_to_user fail\n", bmdi->dev_index);
			return;
		}
		bmdrv_stagemem_free(bmdi, stagemem->p_addr, stagemem->v_addr,
				    stagemem->size, stagemem->cached);
	} else if (memcpy_param->dir == CHIP2CHIP) {
		//TBD donothing
	}
}

int bmdev_dual_cdma_memcpy_for_test(struct bm_device_info *bmdi, struct file *file, unsigned long arg)
{
	int ret = 0;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	struct bm_cdma_arg *cdma0_arg_ptr = NULL;
	struct bm_cdma_arg *cdma1_arg_ptr = NULL;
	struct bm_cdma_arg cdma0_arg, cdma1_arg;
	//struct bm_memcpy_param cdma0_param, cdma1_param;
	struct bm_stagemem cdma_stagemem[2];
	struct bm_dual_cdma_memcpy_param dual_param;

	ret = copy_from_user(&dual_param, (void __user *)arg, sizeof(dual_param));
	if (ret) {
		pr_err("bm-sophon%d copy_from_user fail\n", bmdi->dev_index);
		return ret;
	}
	if (0 != dual_param.cdma_param[0].size) {
		pr_info("dual_cdma_transfer_prepare: size=%x\n", dual_param.cdma_param[0].size);
		ret = dual_cdma_transfer_prepare(bmdi, &cdma_stagemem[0], &dual_param.cdma_param[0], &cdma0_arg);
		if(!ret) {
			cdma0_arg_ptr = &cdma0_arg;
		}
	}
	if (0 != dual_param.cdma_param[1].size) {
		pr_info("dual_cdma_transfer_prepare: size=%x\n", dual_param.cdma_param[1].size);
		ret = dual_cdma_transfer_prepare(bmdi, &cdma_stagemem[1], &dual_param.cdma_param[1], &cdma1_arg);
		if(!ret) {
			cdma1_arg_ptr = &cdma1_arg;
		}
	}

	if (!(cdma0_arg_ptr || cdma1_arg_ptr)) {
		return -1;
	} else {
		if (memcpy_info->bm_dual_cdma_transfer_for_test) {
			memcpy_info->bm_dual_cdma_transfer_for_test(bmdi, file, cdma0_arg_ptr, cdma1_arg_ptr, true);
		}
		if (NULL != cdma0_arg_ptr) {
			dual_cdma_post_transfer(bmdi, &cdma_stagemem[0], &dual_param.cdma_param[0], &cdma0_arg);
		}
		if (NULL != cdma1_arg_ptr) {
			dual_cdma_post_transfer(bmdi, &cdma_stagemem[1], &dual_param.cdma_param[1], &cdma1_arg);
		}
	}
	return 0;
}

#ifndef SOC_MODE
int bmdev_memcpy_p2p(struct bm_device_info *bmdi, struct file *file, unsigned long arg)
{
	int ret = 0;
	struct bm_memcpy_p2p_param memcpy_param;
	u64 bar4_addr;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	bm_cdma_arg cdma_arg;
	struct bm_device_info *chip_bmdi = NULL;
	int bar4_size = 0x100000;
	int trans_over = 0;
	int i;
	int size, trans_size;
	int init_index;

	ret = copy_from_user(&memcpy_param, (const struct bm_memcpy_p2p_param __user *)arg,
			sizeof(memcpy_param));
	if (ret) {
		pr_err("bm-sophon%d copy_from_user fail\n", bmdi->dev_index);
		return ret;
	}

	init_index = bmdi->bmcd->card_bmdi[0]->dev_index;

	chip_bmdi = bmdi->bmcd->card_bmdi[memcpy_param.dst_num - init_index];
	bar4_addr = chip_bmdi->cinfo.bar_info.bar4_start;
	size = memcpy_param.size;

	mutex_lock(&chip_bmdi->memcpy_info.p2p_mutex);
	for(i=0; trans_over == 0; i++) {
		if (size > bar4_size) {
			size -= bar4_size;
			trans_size = bar4_size;
		} else {
			trans_size = size;
			trans_over = 1;
		}

		bm1684_map_bar_p2p(chip_bmdi, memcpy_param.dst_device_addr + i*bar4_size);

		bmdev_construct_cdma_arg(&cdma_arg, memcpy_param.src_device_addr + i*bar4_size,
			bar4_addr, trans_size, CHIP2HOST, memcpy_param.intr, false);
		if (memcpy_info->bm_dual_cdma_transfer(bmdi, file, &cdma_arg, true)) {
			pr_info("bm_dual_cdma_transfer error\n");
			return -EBUSY;
		}
	}
	mutex_unlock(&chip_bmdi->memcpy_info.p2p_mutex);

	return ret;
}
#endif
