#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include <linux/completion.h>
#include "bm_common.h"
#include "bm_debug.h"
#include "bm_irq.h"
#include "bm_msgfifo.h"
#include "bm_drv.h"
#include "bm_thread.h"
#include "bm1684/bm1684_clkrst.h"
#include <linux/version.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/time.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>


static void bmdrv_msg_irq_handler(struct bm_device_info *bmdi, int core_id)
{
	struct api_fifo_entry api_entry;
	struct list_head *handle_list = NULL;
	struct bm_api_info *api_info;
	u32 pending_msgirq_cnt;
	int count;
	u32 channel;
#ifdef PCIE_MODE_ENABLE_CPU
	struct list_head list_tmp;
	struct list_head *list = NULL;
	u32 next_rp;
	u32 tmp;
	u64 global_seq;
	u64 api_data;
	u32 find_device_sync_flag;
	int timeout_ms = bmdi->cinfo.delay_ms * 2;
#endif
	u64 time_us;

	// clear irq
	if (bmdi->cinfo.chip_id == 0x1686a200) {
		bmdi->cinfo.bmdrv_clear_msgirq_by_core(bmdi, core_id);
	} else {
		bmdi->cinfo.bmdrv_clear_msgirq(bmdi);
	}
	pending_msgirq_cnt = bmdi->cinfo.bmdrv_pending_msgirq_cnt(bmdi);
	PR_TRACE("The pending msg irq is %d\n", pending_msgirq_cnt);

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 3, 0) || (LINUX_VERSION_CODE == KERNEL_VERSION(4, 18, 0) \
      && CENTOS_KERNEL_FIX >= 408))
	time_us = ktime_get_boottime_ns() / 1000;
#else
	time_us = ktime_get_boot_ns() / 1000;
#endif

#ifdef PCIE_MODE_ENABLE_CPU
	if (bmdi->cinfo.irq_id == MSG_IRQ_ID_CHANNEL_XPU ||
	    bmdi->cinfo.irq_id == MSG_IRQ_ID_CHANNEL_XPU_A2_0 ||
	    bmdi->cinfo.irq_id == MSG_IRQ_ID_CHANNEL_XPU_A2_1)
		channel = BM_MSGFIFO_CHANNEL_XPU;
	else
		channel = BM_MSGFIFO_CHANNEL_CPU;

	if (BM_MSGFIFO_CHANNEL_CPU == channel) {
		if (bmdi->api_info[core_id][channel].sw_rp == gp_reg_read_enh(bmdi, GP_REG_MESSAGE_RP_CHANNEL_CPU))
			return;
	}

#else
	channel = BM_MSGFIFO_CHANNEL_XPU;
#endif

	api_info = &bmdi->api_info[core_id][channel];
	mutex_lock(&api_info->api_fifo_mutex);

	while (pending_msgirq_cnt) {
		if (BM_MSGFIFO_CHANNEL_XPU == channel) {
			count = kfifo_out(&api_info->api_fifo, &api_entry, API_ENTRY_SIZE);
			if (count < API_ENTRY_SIZE) {
				pr_err("core_id %d: The dequeue entry size %d is not correct!\n", core_id, count);
				break;
			}
		}
#ifdef PCIE_MODE_ENABLE_CPU
		else {
			next_rp = bmdev_msgfifo_add_pointer(bmdi, bmdi->api_info[core_id][channel].sw_rp, sizeof(bm_kapi_header_t) / sizeof(u32));
			tmp = shmem_reg_read_enh(bmdi, next_rp, channel, 0);
			next_rp = bmdev_msgfifo_add_pointer(bmdi, next_rp, 1);
			global_seq = ((u64)tmp << 32) + shmem_reg_read_enh(bmdi, next_rp, channel, 0);

			next_rp = bmdev_msgfifo_add_pointer(bmdi, next_rp, 1);
			tmp = shmem_reg_read_enh(bmdi, next_rp, channel, 0);
			next_rp = bmdev_msgfifo_add_pointer(bmdi, next_rp, 1);
			api_data = ((u64)tmp << 32) + shmem_reg_read_enh(bmdi, next_rp, channel, 0);

			find_device_sync_flag = 1;
			list_for_each(list, &api_info->api_list) {
				if ((1 == find_device_sync_flag)
					&& ((u64)(((struct api_list_entry *)list)->api_entry.thd_info) == DEVICE_SYNC_MARKER)) {
					// device sync marker; NOT a real api entry
					api_info->device_sync_cpl = (u64)(((struct api_list_entry *)list)->api_entry.dev_api_seq);
					complete(&api_info->dev_sync_done);
					list_tmp.next = list->next;
					list_tmp.prev = list->prev;
					list_del(list);
					kfree(list);
					list = &list_tmp;
					continue;
				} else {
					find_device_sync_flag = 0;
				}
				if ((((struct api_list_entry *)list)->api_entry.api_done_flag & API_FLAG_FINISH)
					|| ((((struct api_list_entry *)list)->api_entry.api_done_flag == API_FLAG_DONE)
						&& (time_us - ((struct api_list_entry *)list)->api_entry.sent_time_us > ((u64)timeout_ms * 1000)))) {
					list_tmp.next = list->next;
					list_tmp.prev = list->prev;
					list_del(list);
					kfree(list);
					list = &list_tmp;
					continue;
				}
				if (((struct api_list_entry *)list)->api_entry.global_api_seq == global_seq) {
					((struct api_list_entry *)list)->api_entry.api_data = api_data;
					((struct api_list_entry *)list)->api_entry.api_done_flag |= API_FLAG_DONE;
					complete(&(((struct api_list_entry *)list)->api_entry.api_done));
					memcpy(&api_entry, &((struct api_list_entry *)list)->api_entry, sizeof(struct api_fifo_entry));
					break; /* list_for_each */
				}
			}
			if (list == (&api_info->api_list)) {
				break; /* while (pending_msgirq_cnt) */
			}
		}
#endif
		if ((u64)api_entry.thd_info == DEVICE_SYNC_MARKER) {
			// device sync marker; NOT a real api entry
			api_info->device_sync_cpl = api_entry.dev_api_seq;
			complete(&api_info->dev_sync_done);
			continue;
		} else {
			// msg api done
			mutex_lock(&bmdi->gmem_info.gmem_mutex);
			list_for_each(handle_list, &bmdi->handle_list) {
				if (container_of(handle_list, struct bm_handle_info, list) ==  api_entry.h_info)
					break;
			}
			if (handle_list == &bmdi->handle_list) {
				api_entry.thd_info = NULL;
				api_entry.h_info = NULL;
			}
			if (api_entry.thd_info && api_entry.h_info) {
				api_entry.thd_info->cpl_api_seq[core_id] = api_entry.thd_api_seq[core_id];
				api_entry.h_info->h_cpl_api_seq[core_id] = api_entry.thd_info->cpl_api_seq[core_id];
			}
			if (core_id == 0) {
				bmdi->bm_sync_api_seq = api_entry.global_api_seq;
			} else if (core_id == 1) {
				bmdi->bm_sync_api_seq1 = api_entry.global_api_seq;
			}
			bmdrv_post_api_process(bmdi, api_entry, channel, core_id);
			if (api_entry.h_info)
				wake_up_all(&api_entry.h_info->h_msg_done);
			if (api_entry.thd_info)	{
				complete(&api_entry.thd_info->msg_done);
				PR_TRACE("pid %d complete api %lld\n", api_entry.thd_info->user_pid,
						 api_entry.thd_api_seq[core_id]);
			}

			mutex_unlock(&bmdi->gmem_info.gmem_mutex);

			if (BM_MSGFIFO_CHANNEL_XPU == channel) {
				pending_msgirq_cnt--;
			} else {
				if (bmdi->api_info[core_id][channel].sw_rp == gp_reg_read_enh(bmdi, GP_REG_MESSAGE_RP_CHANNEL_CPU))
					pending_msgirq_cnt--;
			}
		}
	}
	complete(&api_info->msg_done);

	if (BM_MSGFIFO_CHANNEL_XPU == channel) {
		// possible more device sync markers after processing msg done
		do {
			count = kfifo_out_peek(&api_info->api_fifo, &api_entry, API_ENTRY_SIZE);
			if (count == API_ENTRY_SIZE) {
				if ((u64)api_entry.thd_info == DEVICE_SYNC_MARKER) {
					// device sync marker
					count = kfifo_out(&api_info->api_fifo, &api_entry, API_ENTRY_SIZE);
					api_info->device_sync_cpl = api_entry.dev_api_seq;
					complete(&api_info->dev_sync_done);
				} else {
					// msg api
					break;
				}
			} else {
				// msg api
				break;
			}
		} while (count != 0);
	}
	mutex_unlock(&api_info->api_fifo_mutex);
}

#ifdef SOC_MODE
irqreturn_t bmdrv_irq_handler_msg0(int irq, void *data)
{
	struct bm_device_info *bmdi = data;

	PR_TRACE("bmdrv: msg irq received.\n");
	bmdrv_msg_irq_handler(bmdi, 0);
	return IRQ_HANDLED;
}

irqreturn_t bmdrv_irq_handler_msg1(int irq, void *data)
{
	struct bm_device_info *bmdi = data;

	PR_TRACE("bmdrv: msg irq received.\n");
	bmdrv_msg_irq_handler(bmdi, 1);
	return IRQ_HANDLED;
}
#else
void bmdrv_msg_irq_handler_xpu_0(struct bm_device_info *bmdi)
{
	bmdrv_msg_irq_handler(bmdi, 0);
}

void bmdrv_msg_irq_handler_xpu_1(struct bm_device_info *bmdi)
{
	bmdrv_msg_irq_handler(bmdi, 1);
}

void bmdrv_msg_irq_handler_cpu(struct bm_device_info *bmdi)
{
	bmdrv_msg_irq_handler(bmdi, 0);
}
#endif

int bmdev_msgfifo_add_pointer(struct bm_device_info *bmdi, u32 cur_pointer, int val)
{
	u32 max_len = bmdi->cinfo.share_mem_size / BM_MSGFIFO_CHANNEL_NUM;
	u32 cur;
	u32 add;

	if (max_len == 0)
		return 0;
	cur = cur_pointer % max_len;
	if (val <= 0)
		return cur;
	add = (u32)val % max_len;
	return (cur + add) % max_len;
}

void bmdev_msgfifo_reset_core(struct bm_device_info *bmdi, int core, u32 channel)
{
	if (core < 0 || core >= BM_MAX_CORE_NUM || channel >= BM_MSGFIFO_CHANNEL_NUM)
		return;
	bmdi->api_info[core][channel].sw_rp = 0;
	if (bmdi->cinfo.chip_id != BM_CHIP_ID_1688)
		return;
	if (channel == BM_MSGFIFO_CHANNEL_XPU) {
		gp_reg_write_idx(bmdi, GP_REG_MESSAGE_WP_CHANNEL_XPU, 0, core);
		gp_reg_write_idx(bmdi, GP_REG_MESSAGE_RP_CHANNEL_XPU, 0, core);
	} else if (core == 0) {
		gp_reg_write_enh(bmdi, GP_REG_MESSAGE_WP_CHANNEL_CPU, 0);
		gp_reg_write_enh(bmdi, GP_REG_MESSAGE_RP_CHANNEL_CPU, 0);
	}
}

void bmdev_msgfifo_reset_pointers(struct bm_device_info *bmdi)
{
	int core;
	int core_num = bmdi->cinfo.tpu_core_num;
	u32 channel;

	if (bmdi->cinfo.chip_id != BM_CHIP_ID_1688)
		return;
	if (core_num > BM_MAX_CORE_NUM)
		core_num = BM_MAX_CORE_NUM;
	if (core_num < 1)
		core_num = 1;
	for (core = 0; core < core_num; core++) {
		for (channel = 0; channel < BM_MSGFIFO_CHANNEL_NUM; channel++)
			bmdev_msgfifo_reset_core(bmdi, core, channel);
	}
}

int bmdev_copy_to_msgfifo(struct bm_device_info *bmdi, bm_kapi_header_t *api_header_p, bm_api_t *bm_api_p, bm_kapi_opt_header_t *api_opt_header_p, u32 channel, bool api_from_userspace)
{
	u32 cur_wp;
	u32 next_wp;
	u32 idx, msg_buf;
	u32 word_size;
	int ret;
	u32 header_size;
	int core_id = 0;

	if (channel == BM_MSGFIFO_CHANNEL_XPU)
		core_id = bm_api_p->core_id;

	mutex_lock(&bmdi->fifo_msg_mutex[core_id]);
	if (BM_MSGFIFO_CHANNEL_XPU == channel)
		cur_wp = gp_reg_read_idx(bmdi, GP_REG_MESSAGE_WP_CHANNEL_XPU, core_id);
	else if (BM_MSGFIFO_CHANNEL_CPU == channel)
		cur_wp = gp_reg_read_enh(bmdi, GP_REG_MESSAGE_WP_CHANNEL_CPU);
	else {
		mutex_unlock(&bmdi->fifo_msg_mutex[core_id]);
		pr_err("invalid channel: %d\n", channel);
		return 0;
	}

	shmem_reg_write_enh(bmdi, cur_wp, api_header_p->api_id, channel, core_id);
	next_wp = bmdev_msgfifo_add_pointer(bmdi, cur_wp, offsetof(bm_kapi_header_t, api_size) / sizeof(u32));
	if (api_header_p->api_id == BM_API_QUIT) {
		shmem_reg_write_enh(bmdi, next_wp, 0, channel, core_id);
	}else
		shmem_reg_write_enh(bmdi, next_wp, api_header_p->api_size, channel, core_id);
	next_wp = bmdev_msgfifo_add_pointer(bmdi, cur_wp, offsetof(bm_kapi_header_t, api_handle) / sizeof(u32));
	shmem_reg_write_enh(bmdi, next_wp, (u32)(api_header_p->api_handle), channel, core_id);
	next_wp = bmdev_msgfifo_add_pointer(bmdi, next_wp, 1);
	shmem_reg_write_enh(bmdi, next_wp, (u32)(api_header_p->api_handle >> 32), channel, core_id);
	next_wp = bmdev_msgfifo_add_pointer(bmdi, cur_wp, offsetof(bm_kapi_header_t, api_seq) / sizeof(u32));
	shmem_reg_write_enh(bmdi, next_wp, api_header_p->api_seq, channel, core_id);
#if 0
	// no need to write, but should left the space
	next_wp = bmdev_msgfifo_add_pointer(bmdi, cur_wp, offsetof(bm_kapi_header_t, duration)/sizeof(u32));
	shmem_reg_write_enh(bmdi, next_wp & SHAREMEM_MASK, api_header_p->duration);
	next_wp = bmdev_msgfifo_add_pointer(bmdi, cur_wp, offsetof(bm_kapi_header_t, result)/sizeof(u32));
	shmem_reg_write_enh(bmdi, next_wp & SHAREMEM_MASK, api_header_p->result);
#endif

	if (api_opt_header_p != NULL) {
		next_wp = bmdev_msgfifo_add_pointer(bmdi, cur_wp, sizeof(bm_kapi_header_t) / sizeof(u32));
		shmem_reg_write_enh(bmdi, next_wp, (u32)(api_opt_header_p->global_api_seq >> 32), channel, core_id);
		next_wp = bmdev_msgfifo_add_pointer(bmdi, next_wp, 1);
		shmem_reg_write_enh(bmdi, next_wp, (u32)(api_opt_header_p->global_api_seq), channel, core_id);
		next_wp = bmdev_msgfifo_add_pointer(bmdi, next_wp, 1);
		shmem_reg_write_enh(bmdi, next_wp, (u32)(api_opt_header_p->api_data >> 32), channel, core_id);
		next_wp = bmdev_msgfifo_add_pointer(bmdi, next_wp, 1);
		shmem_reg_write_enh(bmdi, next_wp, (u32)(api_opt_header_p->api_data), channel, core_id);
		header_size = sizeof(bm_kapi_header_t) + sizeof(bm_kapi_opt_header_t);
	} else {
		header_size = sizeof(bm_kapi_header_t);
	}
	word_size = api_header_p->api_size + header_size / sizeof(u32);

	if (api_header_p->api_id == BM_API_QUIT) {
		mutex_unlock(&bmdi->fifo_msg_mutex[core_id]);
		return 0;
	}

	for (idx = 0; idx < api_header_p->api_size; idx++) {
		next_wp = bmdev_msgfifo_add_pointer(bmdi, cur_wp, header_size / sizeof(u32) + idx);
		if (api_from_userspace) {
			ret = get_user(msg_buf, (u32 __user *)(bm_api_p->api_addr) + idx);
			if (ret)
				pr_err("copy_from_user fail, addr %p\n", (u32 __user *)(bm_api_p->api_addr) + idx);
			}
		else
			msg_buf = *((u32 *)(bm_api_p->api_addr) + idx);
		//pr_debug("msg_buf = 0x%x, core_id=%d\n", msg_buf, core_id);
		shmem_reg_write_enh(bmdi, next_wp, msg_buf, channel, core_id);
	}
	next_wp = bmdev_msgfifo_add_pointer(bmdi, cur_wp, word_size);
	if (BM_MSGFIFO_CHANNEL_XPU == channel)
		gp_reg_write_idx(bmdi, GP_REG_MESSAGE_WP_CHANNEL_XPU, next_wp, core_id);
	else
		gp_reg_write_enh(bmdi, GP_REG_MESSAGE_WP_CHANNEL_CPU, next_wp);

	mutex_unlock(&bmdi->fifo_msg_mutex[core_id]);
#ifdef SOC_MODE
	if(tpu_dump_msg)
		save_msgfifo_alternate_files_simple(bmdi, api_header_p, bm_api_p, 
                                          api_opt_header_p, api_from_userspace);
#endif

	return 0;
}

int bmdev_invalidate_pending_apis(struct bm_device_info *bmdi, struct bm_handle_info *h_info, int core_id)
{
	u32 channel, cur_rp, next_rp, wp;
	u32 word_size, api_size;
	u64 api_handle;

	channel = BM_MSGFIFO_CHANNEL_XPU;

	mutex_lock(&bmdi->api_info[core_id][channel].api_mutex);

	if (BM_MSGFIFO_CHANNEL_XPU == channel) {
		cur_rp = gp_reg_read_idx(bmdi, GP_REG_MESSAGE_RP_CHANNEL_XPU, core_id);
		wp = gp_reg_read_idx(bmdi, GP_REG_MESSAGE_WP_CHANNEL_XPU, core_id);
	} else if (BM_MSGFIFO_CHANNEL_CPU == channel) {
		cur_rp = gp_reg_read_enh(bmdi, GP_REG_MESSAGE_RP_CHANNEL_CPU);
		wp = gp_reg_read_enh(bmdi, GP_REG_MESSAGE_WP_CHANNEL_CPU);
	} else {
		pr_err("invalid channel: %d\n", channel);
		return -1;
	}

	PR_TRACE("cur_rp %d, wp %d\n", cur_rp, wp);
	while (cur_rp != wp) {
		PR_TRACE("start invalidating\n");
		next_rp = bmdev_msgfifo_add_pointer(bmdi, cur_rp, offsetof(bm_kapi_header_t, api_size) / sizeof(u32));
		api_size = shmem_reg_read_enh(bmdi, next_rp, channel, core_id);
		word_size = api_size + sizeof(bm_kapi_header_t) / sizeof(u32);
		next_rp = bmdev_msgfifo_add_pointer(bmdi, cur_rp, offsetof(bm_kapi_header_t, api_handle) / sizeof(u32));
		api_handle = shmem_reg_read_enh(bmdi, next_rp, channel, core_id);
		next_rp = bmdev_msgfifo_add_pointer(bmdi, cur_rp, offsetof(bm_kapi_header_t, api_handle) / sizeof(u32) + 1);
		api_handle |= (u64)shmem_reg_read_enh(bmdi, next_rp, channel, core_id) << 32;
		if (api_handle == (u64)h_info->file) {
			next_rp = bmdev_msgfifo_add_pointer(bmdi, cur_rp, offsetof(bm_kapi_header_t, api_handle) / sizeof(u32));
			shmem_reg_write_enh(bmdi, next_rp, 0, channel, core_id);
			next_rp = bmdev_msgfifo_add_pointer(bmdi, cur_rp, offsetof(bm_kapi_header_t, api_handle) / sizeof(u32) + 1);
			shmem_reg_write_enh(bmdi, next_rp, 0, channel, core_id);
			PR_TRACE("api handle %llx in msgfifo is invalidated\n", api_handle);
		}
		cur_rp = bmdev_msgfifo_add_pointer(bmdi, cur_rp, word_size);
	}
	PR_TRACE("invalidate complete\n");
	mutex_unlock(&bmdi->api_info[core_id][channel].api_mutex);
	return 0;
}

int bmdev_msgfifo_get_api_data(struct bm_device_info *bmdi, u32 channel, u64 api_handle, u64 *data, s32 timeout)
{
#ifdef PCIE_MODE_ENABLE_CPU
	struct bm_api_info *api_info;
	struct list_head *list;
	struct api_fifo_entry *api_entry = NULL;
	int ret = 1;
	int match = 0;
	int timeout_ms;

	if (channel == BM_MSGFIFO_CHANNEL_XPU)
		return -1;

	if (timeout < 0)
		timeout_ms = bmdi->cinfo.delay_ms;
	else
		timeout_ms = timeout;

	api_info = &bmdi->api_info[0][channel];
	mutex_lock(&api_info->api_fifo_mutex);
	list_for_each(list, &api_info->api_list) {
		api_entry = &((struct api_list_entry *)list)->api_entry;
		if (api_entry->global_api_seq == api_handle) {
			api_entry->api_done_flag |= API_FLAG_WAIT;

			match = 1;
			break;
		}
	}
	mutex_unlock(&api_info->api_fifo_mutex);

	if (1 == match) {
		if (0 == (api_entry->api_done_flag & API_FLAG_DONE))
			ret = wait_for_completion_timeout(&api_entry->api_done, msecs_to_jiffies(timeout_ms));
		if (ret) {
			*data = api_entry->api_data;
			api_entry->api_done_flag |= API_FLAG_FINISH;
			PR_TRACE("pcie_cpu_mode get api data success\n");
			return 0;
		} else {
			if (bmdi->status_bmcpu == BMCPU_RUNNING)
				pr_err("pcie_cpu_mode get api data time out\n");
		}
	}
#endif
	return -1;
}

bool bmdev_msgfifo_empty(struct bm_device_info *bmdi, u32 channel, int core_id)
{
	u32 wp, rp;

	if (channel == BM_MSGFIFO_CHANNEL_XPU) {
		wp = gp_reg_read_idx(bmdi, GP_REG_MESSAGE_WP_CHANNEL_XPU, core_id);
		rp = bmdi->api_info[core_id][BM_MSGFIFO_CHANNEL_XPU].sw_rp;

		return (wp == rp);
	}
#ifdef PCIE_MODE_ENABLE_CPU
	else {
		wp = gp_reg_read_enh(bmdi, GP_REG_MESSAGE_WP_CHANNEL_CPU);
		rp = bmdi->api_info[core_id][BM_MSGFIFO_CHANNEL_CPU].sw_rp;

		return (wp == rp);
	}
#else
	return true;
#endif
}

static int bmdev_msgfifo_get_free_slots(struct bm_device_info *bmdi, u32 channel, int core_id)
{
	u32 wp, rp;

	if (channel == BM_MSGFIFO_CHANNEL_XPU) {
		wp = gp_reg_read_idx(bmdi, GP_REG_MESSAGE_WP_CHANNEL_XPU, core_id);
#if SYNC_API_INT_MODE == 1
		rp = bmdi->api_info[core_id][channel].sw_rp;
#else
		rp = gp_reg_read_idx(bmdi, GP_REG_MESSAGE_RP_CHANNEL_XPU, core_id);
#endif
		if (wp >= rp)
			return (bmdi->cinfo.share_mem_size / BM_MSGFIFO_CHANNEL_NUM - (wp - rp) - 1);
		else
			return (rp - wp - 1);
	}
#ifdef PCIE_MODE_ENABLE_CPU
	else {
		wp = gp_reg_read_enh(bmdi, GP_REG_MESSAGE_WP_CHANNEL_CPU);
#if SYNC_API_INT_MODE == 1
		rp = bmdi->api_info[core_id][channel].sw_rp;
#else
		rp = gp_reg_read_enh(bmdi, GP_REG_MESSAGE_RP_CHANNEL_CPU);
#endif
		if (wp >= rp)
			return (bmdi->cinfo.share_mem_size / BM_MSGFIFO_CHANNEL_NUM - (wp - rp) - 1);
		else
			return (rp - wp - 1);
	}
#endif
	return 0;
}

static const char *api_desc(int api_id) {
	switch (api_id) {
	case BM_API_ID_RESERVED                         : return "BM_API_ID_RESERVED ";
	case BM_API_ID_MEM_SET                          : return "BM_API_ID_MEM_SET  ";
	case BM_API_ID_MEM_CPY                          : return "BM_API_ID_MEM_CPY  ";
	/*
	 * Basic Computation APIs
	 */
	case BM_API_ID_MD_SCALAR                        : return "BM_API_ID_MD_SCALAR";
	case BM_API_ID_MD_SUM                           : return "BM_API_ID_MD_SUM   ";
	case BM_API_ID_MD_LINEAR                        : return "BM_API_ID_MD_LINEAR";
	case BM_API_ID_MD_CMP                           : return "BM_API_ID_MD_CMP   ";
	case BM_API_ID_MD_SFU                           : return "BM_API_ID_MD_SFU   ";
	case BM_API_ID_IMG_SUM                          : return "BM_API_ID_IMG_SUM  ";
	case BM_API_ID_FLOAT2INT8                        : return "BM_API_ID_FLOAT2INT8";
	/*
	 * Layer APIs
	 */
	case BM_API_ID_DROPOUT_FWD                      : return "BM_API_ID_DROPOUT_FWD                   ";
	case BM_API_ID_DROPOUT_BWD                      : return "BM_API_ID_DROPOUT_BWD                   ";
	case BM_API_ID_ACCURACY_LAYER                   : return "BM_API_ID_ACCURACY_LAYER                ";
	case BM_API_ID_LOG_FWD                          : return "BM_API_ID_LOG_FWD                       ";
	case BM_API_ID_LOG_BWD                          : return "BM_API_ID_LOG_BWD                       ";
	case BM_API_ID_SIGMOID_CROSS_ENTROPY_LOSS_FWD   : return "BM_API_ID_SIGMOID_CROSS_ENTROPY_LOSS_FWD";
	case BM_API_ID_SIGMOID_CROSS_ENTROPY_LOSS_BWD   : return "BM_API_ID_SIGMOID_CROSS_ENTROPY_LOSS_BWD";
	case BM_API_ID_CONTRASTIVE_LOSS_FWD             : return "BM_API_ID_CONTRASTIVE_LOSS_FWD          ";
	case BM_API_ID_CONTRASTIVE_LOSS_BWD             : return "BM_API_ID_CONTRASTIVE_LOSS_BWD          ";
	case BM_API_ID_FILTER_FWD                       : return "BM_API_ID_FILTER_FWD                    ";
	case BM_API_ID_FILTER_BWD                       : return "BM_API_ID_FILTER_BWD                    ";
	case BM_API_ID_SPLIT_BWD                        : return "BM_API_ID_SPLIT_BWD                     ";
	case BM_API_ID_PRELU_FWD                        : return "BM_API_ID_PRELU_FWD                     ";
	case BM_API_ID_PRELU_BWD                        : return "BM_API_ID_PRELU_BWD                     ";
	case BM_API_ID_SCALE_FWD                        : return "BM_API_ID_SCALE_FWD                     ";
	case BM_API_ID_SCALE_BWD                        : return "BM_API_ID_SCALE_BWD                     ";
	case BM_API_ID_THRESHOLD_FWD                    : return "BM_API_ID_THRESHOLD_FWD                 ";
	case BM_API_ID_EXP_FWD                          : return "BM_API_ID_EXP_FWD                       ";
	case BM_API_ID_EXP_BWD                          : return "BM_API_ID_EXP_BWD                       ";
	case BM_API_ID_POWER_FWD                        : return "BM_API_ID_POWER_FWD                     ";
	case BM_API_ID_POWER_BWD                        : return "BM_API_ID_POWER_BWD                     ";
	case BM_API_ID_EUCLIDEAN_LOSS_FWD               : return "BM_API_ID_EUCLIDEAN_LOSS_FWD            ";
	case BM_API_ID_EUCLIDEAN_LOSS_BWD               : return "BM_API_ID_EUCLIDEAN_LOSS_BWD            ";
	case BM_API_ID_SILENCE_BWD                      : return "BM_API_ID_SILENCE_BWD                   ";
	case BM_API_ID_LSTM_UNIT_FWD                    : return "BM_API_ID_LSTM_UNIT_FWD                 ";
	case BM_API_ID_LSTM_UNIT_BWD                    : return "BM_API_ID_LSTM_UNIT_BWD                 ";
	case BM_API_ID_ELTWISE_FWD                      : return "BM_API_ID_ELTWISE_FWD                   ";
	case BM_API_ID_ELTWISE_BWD                      : return "BM_API_ID_ELTWISE_BWD                   ";
	case BM_API_ID_BIAS_FWD                         : return "BM_API_ID_BIAS_FWD                      ";
	case BM_API_ID_BIAS_BWD                         : return "BM_API_ID_BIAS_BWD                      ";
	case BM_API_ID_ELU_FWD                          : return "BM_API_ID_ELU_FWD                       ";
	case BM_API_ID_ELU_BWD                          : return "BM_API_ID_ELU_BWD                       ";
	case BM_API_ID_ABSVAL_FWD                       : return "BM_API_ID_ABSVAL_FWD                    ";
	case BM_API_ID_ABSVAL_BWD                       : return "BM_API_ID_ABSVAL_BWD                    ";
	case BM_API_ID_BNLL_FWD                         : return "BM_API_ID_BNLL_FWD                      ";
	case BM_API_ID_BNLL_BWD                         : return "BM_API_ID_BNLL_BWD                      ";
	case BM_API_ID_PERMUTE                          : return "BM_API_ID_PERMUTE                       ";
	case BM_API_ID_ROI_POOLING_FWD                  : return "BM_API_ID_ROI_POOLING_FWD               ";
	case BM_API_ID_PSROIPOOLING_FWD                 : return "BM_API_ID_PSROIPOOLING_FWD              ";
	case BM_API_ID_NORMALIZE_FWD                    : return "BM_API_ID_NORMALIZE_FWD                 ";
	case BM_API_ID_ACTIVE_FWD                       : return "BM_API_ID_ACTIVE_FWD                    ";
	case BM_API_ID_ACTIVE_FWD_FIX8B                 : return "BM_API_ID_ACTIVE_FWD_FIX8B              ";
	/*
	 * Layer APIs Parallel version
	 */
	case BM_API_ID_CONV_FWD_PARALLEL                : return "BM_API_ID_CONV_FWD_PARALLEL          ";
	case BM_API_ID_DECONV_FWD_PARALLEL              : return "BM_API_ID_DECONV_FWD_PARALLEL        ";
	case BM_API_ID_CONV_BWD_BIAS_PARALLEL           : return "BM_API_ID_CONV_BWD_BIAS_PARALLEL     ";
	case BM_API_ID_POOLING_FWD_PARALLEL             : return "BM_API_ID_POOLING_FWD_PARALLEL       ";
	case BM_API_ID_POOLING_BWD_PARALLEL             : return "BM_API_ID_POOLING_BWD_PARALLEL       ";
	case BM_API_ID_POOLING_FWD_TRAIN_PARALLEL       : return "BM_API_ID_POOLING_FWD_TRAIN_PARALLEL ";
	case BM_API_ID_POOLING_FWD_TRAIN_INDEX_PARALLEL : return "BM_API_ID_POOLING_FWD_TRAIN_INDEX_PARALLEL ";
	case BM_API_ID_FC_FWD_PARALLEL                  : return "BM_API_ID_FC_FWD_PARALLEL            ";
	case BM_API_ID_FC_BWD_PARALLEL                  : return "BM_API_ID_FC_BWD_PARALLEL            ";
	case BM_API_ID_LRN_FWD_PARALLEL                 : return "BM_API_ID_LRN_FWD_PARALLEL           ";
	case BM_API_ID_LRN_BWD_PARALLEL                 : return "BM_API_ID_LRN_BWD_PARALLEL           ";
	case BM_API_ID_BN_FWD_INF_PARALLEL              : return "BM_API_ID_BN_FWD_INF_PARALLEL        ";
	case BM_API_ID_BN_FWD_TRAIN_PARALLEL            : return "BM_API_ID_BN_FWD_TRAIN_PARALLEL      ";
	case BM_API_ID_BN_BWD_PARALLEL                  : return "BM_API_ID_BN_BWD_PARALLEL            ";
	case BM_API_ID_SIGMOID_FWD_PARALLEL             : return "BM_API_ID_SIGMOID_FWD_PARALLEL       ";
	case BM_API_ID_SIGMOID_FWD_PARALLEL_FIX8B       : return "BM_API_ID_SIGMOID_FWD_PARALLEL_FIX8B ";
	case BM_API_ID_SIGMOID_BWD_PARALLEL             : return "BM_API_ID_SIGMOID_BWD_PARALLEL       ";
	case BM_API_ID_TANH_FWD_PARALLEL                : return "BM_API_ID_TANH_FWD_PARALLEL          ";
	case BM_API_ID_TANH_FWD_PARALLEL_FIX8B          : return "BM_API_ID_TANH_FWD_PARALLEL_FIX8B    ";
	case BM_API_ID_TANH_BWD_PARALLEL                : return "BM_API_ID_TANH_BWD_PARALLEL          ";
	case BM_API_ID_RELU_FWD_PARALLEL                : return "BM_API_ID_RELU_FWD_PARALLEL          ";
	case BM_API_ID_RELU_BWD_PARALLEL                : return "BM_API_ID_RELU_BWD_PARALLEL          ";
	case BM_API_ID_SOFTMAX_FWD_PARALLEL             : return "BM_API_ID_SOFTMAX_FWD_PARALLEL       ";
	case BM_API_ID_SOFTMAX_BWD_PARALLEL             : return "BM_API_ID_SOFTMAX_BWD_PARALLEL       ";
	case BM_API_ID_SOFTMAX_LOSS_FWD_PARALLEL        : return "BM_API_ID_SOFTMAX_LOSS_FWD_PARALLEL  ";
	case BM_API_ID_SOFTMAX_LOSS_BWD_PARALLEL        : return "BM_API_ID_SOFTMAX_LOSS_BWD_PARALLEL  ";
	case BM_API_ID_SOFTMAX_LOSS_BIDIR_PARALLEL      : return "BM_API_ID_SOFTMAX_LOSS_BIDIR_PARALLEL";
	case BM_API_ID_COEFF_UPDATE_SGD_PARALLEL        : return "BM_API_ID_COEFF_UPDATE_SGD_PARALLEL  ";
	case BM_API_ID_MULTI_FULLNET                    : return "BM_API_ID_MULTI_FULLNET              ";
	case BM_API_ID_DYNAMIC_FULLNET                  : return "BM_API_ID_DYNAMIC_FULLNET            ";
	case BM_API_ID_DYNAMIC_FULLNET_EX               : return "BM_API_ID_DYNAMIC_FULLNET_EX          ";
	/*
	 layer APIS int8
	 */
	case BM_API_ID_CONV_FWD_FIX8B_PARALLEL          : return "BM_API_ID_CONV_FWD_FIX8B_PARALLEL    ";
	case BM_API_ID_FC_FWD_FIX8B_PARALLEL            : return "BM_API_ID_FC_FWD_FIX8B_PARALLEL      ";
	case BM_API_ID_FC_WEIGHT_DECOMPRESS             : return "BM_API_ID_FC_WEIGHT_DECOMPRESS      ";
	case BM_API_ID_ELTWISE_FWD_FIX8B_PARALLEL       : return "BM_API_ID_ELTWISE_FWD_FIX8B_PARALLEL ";
	case BM_API_ID_DECONV_FIX8B_FWD_PARALLEL        : return "BM_API_ID_DECONV_FIX8B_FWD_PARALLEL  ";
	// bm_blas api
	case BM_API_ID_SCALE                            : return "BM_API_ID_SCALE";
	case BM_API_ID_AXPY                             : return "BM_API_ID_AXPY ";
	case BM_API_ID_DOT                              : return "BM_API_ID_DOT  ";
	case BM_API_ID_ASUM                             : return "BM_API_ID_ASUM ";
	case BM_API_ID_NRM2                             : return "BM_API_ID_NRM2 ";
	case BM_API_ID_ROT                              : return "BM_API_ID_ROT  ";
	case BM_API_ID_ROTM                             : return "BM_API_ID_ROTM ";
	case BM_API_ID_GEMM                             : return "BM_API_ID_GEMM ";
	case BM_API_ID_SYMM                             : return "BM_API_ID_SYMM ";
	case BM_API_ID_TRMM                             : return "BM_API_ID_TRMM ";
	case BM_API_ID_TPMV                             : return "BM_API_ID_TPMV ";
	case BM_API_ID_TBMV                             : return "BM_API_ID_TBMV ";
	// image process api
	case BM_API_ID_DEPTHWISE_FWD                    : return "BM_API_ID_DEPTHWISE_FWD";
	case BM_API_ID_DEPTHWISE_BWD_INPUT              : return "BM_API_ID_DEPTHWISE_BWD_INPUT";
	case BM_API_ID_DEPTHWISE_BWD_FILTER             : return "BM_API_ID_DEPTHWISE_BWD_FILTER";
	case BM_API_ID_LSTM_FWD                         : return "BM_API_ID_LSTM_FWD";
	// bmcv APIs
	case BM_API_ID_CV_WARP                          : return "BM_API_ID_CV_WARP";
	case BM_API_ID_CV_RESIZE                        : return "BM_API_ID_CV_RESIZE";

	case BM_API_ID_BNSCALE_FWD_FIX8B_PARALLEL       : return "BM_API_ID_BNSCALE_FWD_FIX8B_PARALLEL";

	/*
	 * End
	 */
	default:
	    return "";
	}
}

#ifdef SOC_MODE
static DEFINE_MUTEX(msg_lock);

void bmdev_dump_msgfifo(struct bm_device_info *bmdi, u32 channel, int core_id)
{
	u32 wp, rp, new_rp;
	u32 header_size;
	struct file *filep;
        loff_t pos = 0;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 0, 0)
    mm_segment_t old_fs;
#endif
    u32 message_value; 
	char filename[64];
	struct timespec64 ts;
	ssize_t write_ret;

	mutex_lock(&msg_lock);

	ktime_get_ts64(&ts);
	snprintf(filename, sizeof(filename), "/data/tpu_msg_core%d_%lld_%09lu.bin",
             core_id, (long long)ts.tv_sec, ts.tv_nsec);
	filep = filp_open(filename, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (IS_ERR(filep)) {
        pr_err("Failed to open /data/dump.bin for binary dumping.\n");
        mutex_unlock(&msg_lock);
        return;
    }

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 0, 0)
	old_fs = get_fs();
    set_fs(KERNEL_DS);
#endif
	pr_err("dump tpu core[%d] fifo msg...\n", core_id);

	if (GP_REG_MESSAGE_WP_CHANNEL_XPU == channel) {
		header_size = sizeof(bm_kapi_header_t) / sizeof(u32);

		wp = gp_reg_read_idx(bmdi, GP_REG_MESSAGE_WP_CHANNEL_XPU, core_id);
#if SYNC_API_INT_MODE == 1
		rp = bmdi->api_info[core_id][BM_MSGFIFO_CHANNEL_XPU].sw_rp;
#else
		rp = gp_reg_read_idx(bmdi, GP_REG_MESSAGE_RP_CHANNEL_XPU, core_id);
#endif
		new_rp = rp;

		if (wp == rp) {
			pr_err("the fifo is empty.\n");
		} else {
			while (new_rp != wp) {
			    message_value = shmem_reg_read_enh(bmdi, new_rp, BM_MSGFIFO_CHANNEL_XPU, 0);
			    
			    do {
			        write_ret = kernel_write(filep, (char *)&message_value, sizeof(message_value), &pos);
			    } while (write_ret == -EINTR); 

			    if (write_ret != sizeof(message_value)) {
			        pr_err("Write failed or incomplete, ret = %zd\n", write_ret);
			        break;
			    }
			    pos += write_ret;
			    new_rp = bmdev_msgfifo_add_pointer(bmdi, new_rp, 1);
			}
		}
	}
#ifdef PCIE_MODE_ENABLE_CPU
	else {
		wp = gp_reg_read_enh(bmdi, GP_REG_MESSAGE_WP_CHANNEL_CPU);
#if SYNC_API_INT_MODE == 1
		rp = bmdi->api_info[core_id][BM_MSGFIFO_CHANNEL_CPU].sw_rp;
#else
		rp = gp_reg_read_enh(bmdi, GP_REG_MESSAGE_RP_CHANNEL_CPU);
#endif
		new_rp = rp;

		if (wp == rp)
			pr_err("the fifo is empty.\n");
		else {
			while (new_rp != wp) {
				message_value = shmem_reg_read_enh(bmdi, new_rp, BM_MSGFIFO_CHANNEL_CPU, 0);
				write_ret = kernel_write(filep, (char *)&message_value, sizeof(message_value), &pos);
                if (write_ret != sizeof(message_value)) {
                    pr_err("Binary write to file failed, ret = %zd\n", write_ret);
                }
                pos += sizeof(message_value);
                new_rp = bmdev_msgfifo_add_pointer(bmdi, new_rp, 1);
			}
		}
	}
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 0, 0)
	set_fs(old_fs);
#endif
	filp_close(filep, NULL);

	mutex_unlock(&msg_lock);
}
#endif

int bmdev_wait_msgfifo(struct bm_device_info *bmdi, u32 slot_number, u32 ms, u32 channel, int core_id)
{
	int ret_wait = 1;

	while (!(bmdev_msgfifo_get_free_slots(bmdi, channel, core_id) >= slot_number) && (ret_wait != 0)) {
		if (channel == BM_MSGFIFO_CHANNEL_XPU)
			ret_wait = wait_for_completion_timeout(&bmdi->api_info[core_id][BM_MSGFIFO_CHANNEL_XPU].msg_done, msecs_to_jiffies(ms));
		else if (channel == BM_MSGFIFO_CHANNEL_CPU)
			ret_wait = wait_for_completion_timeout(&bmdi->api_info[core_id][BM_MSGFIFO_CHANNEL_CPU].msg_done, msecs_to_jiffies(ms));
	}
	if (ret_wait)
		return 0;
	//bmdev_dump_msgfifo(bmdi, channel, core_id);
	PR_TRACE("bmdev : wait msg fifo empty slot %d timeout!\n", slot_number);
	return -EBUSY;
}

static int bmdev_get_api_num_in_msgfifo(struct bm_device_info *bmdi, u32 channel, int core_id)
{
	int num = 0;
	struct bm_api_info *api_info;

	if (core_id < 0 || core_id >= BM_MAX_CORE_NUM ||
	    core_id >= bmdi->cinfo.tpu_core_num)
		return 0;

	api_info = &bmdi->api_info[core_id][channel];
	mutex_lock(&api_info->api_fifo_mutex);
	num = kfifo_len(&api_info->api_fifo);
	mutex_unlock(&api_info->api_fifo_mutex);
	num = num / API_ENTRY_SIZE;

	return num;
}

int bmdev_get_idle_coreid(struct bm_device_info *bmdi)
{
	int core0_api_num = 0;
	int core1_api_num = 0;
	int core_to_send = 0;

	if (bmdi->cinfo.tpu_core_num <= 1)
		return 0;

	core0_api_num = bmdev_get_api_num_in_msgfifo(bmdi, BM_MSGFIFO_CHANNEL_XPU, 0);
	core1_api_num = bmdev_get_api_num_in_msgfifo(bmdi, BM_MSGFIFO_CHANNEL_XPU, 1);
	pr_debug("core0 api num = %d,core1 api num = %d\n", core0_api_num, core1_api_num);
	if (core0_api_num > core1_api_num)
		core_to_send = 1;

	return core_to_send;
}

#ifndef SOC_MODE
void bm_msg_request_irq(struct bm_device_info *bmdi)
{
	if (bmdi->cinfo.chip_id == BM_CHIP_ID_84X6)
		return;

	if (bmdi->cinfo.chip_id == BM_CHIP_ID_1688) {
		bmdrv_submodule_request_irq(bmdi, MSG_IRQ_ID_CHANNEL_XPU_A2_0, bmdrv_msg_irq_handler_xpu_0);
		bmdrv_submodule_request_irq(bmdi, MSG_IRQ_ID_CHANNEL_XPU_A2_1, bmdrv_msg_irq_handler_xpu_1);
#ifdef PCIE_MODE_ENABLE_CPU
		bmdrv_submodule_request_irq(bmdi, MSG_IRQ_ID_CHANNEL_CPU_A2, bmdrv_msg_irq_handler_cpu);
#endif
	} else {
		bmdrv_submodule_request_irq(bmdi, MSG_IRQ_ID_CHANNEL_XPU, bmdrv_msg_irq_handler_xpu_0);
#ifdef PCIE_MODE_ENABLE_CPU
		bmdrv_submodule_request_irq(bmdi, MSG_IRQ_ID_CHANNEL_CPU, bmdrv_msg_irq_handler_xpu_0);
#endif
	}
}

void bm_msg_free_irq(struct bm_device_info *bmdi)
{
	if (bmdi->cinfo.chip_id == BM_CHIP_ID_84X6)
		return;

	if (bmdi->cinfo.chip_id == BM_CHIP_ID_1688) {
		bmdrv_submodule_free_irq(bmdi, MSG_IRQ_ID_CHANNEL_XPU_A2_0);
		bmdrv_submodule_free_irq(bmdi, MSG_IRQ_ID_CHANNEL_XPU_A2_1);
#ifdef PCIE_MODE_ENABLE_CPU
		bmdrv_submodule_free_irq(bmdi, MSG_IRQ_ID_CHANNEL_CPU_A2);
#endif
	} else {
		bmdrv_submodule_free_irq(bmdi, MSG_IRQ_ID_CHANNEL_XPU);
#ifdef PCIE_MODE_ENABLE_CPU
		bmdrv_submodule_free_irq(bmdi, MSG_IRQ_ID_CHANNEL_CPU);
#endif
	}
}
#endif
