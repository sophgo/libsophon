#include <linux/uaccess.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include "bm_ctl.h"
#include "bm_common.h"
#include "bm_attr.h"
#include "i2c.h"
#include <linux/kthread.h>
#include <linux/string.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include "bm1684/bm1684_card.h"
#include "bm1684/bm1684_jpu.h"
#include "vpu/vpu.h"
#include "bm1684_clkrst.h"
#include "bm1688_clkrst.h"
#include "bm_debug.h"
#include "bm_card.h"
#include "version.h"
#ifndef SOC_MODE
#include <linux/pci.h>
#include <bm_pcie.h>
#include <bm_card.h>
#include "bm1684/bm1684_flash.h"
#endif
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include <linux/version.h>

//static struct proc_dir_entry *bmsophon_total_node;
static struct proc_dir_entry *bmsophon_proc_dir;
static struct proc_dir_entry *bmsophon_card_num;
static struct proc_dir_entry *bmsophon_chip_num;
static struct proc_dir_entry *bmsophon_dump_bitstream;
static struct proc_dir_entry *bmsophon_driver_version;
static int jpeg_dump_bitstream;
static char debug_node_name[] = "bmsophon";
#ifndef SOC_MODE
/* Serializes card/chip proc file creation and teardown. */
static DEFINE_MUTEX(bmdrv_card_proc_lock);
#endif
extern const struct BM_PROC_FILE_OPS bmdrv_driver_version_file_ops;
extern struct bm_ctrl_info *bmci;
extern int dev_count;
extern char release_date[];
#ifdef SOC_MODE
extern struct proc_dir_entry *bmdi_folder;
#else
struct proc_dir_entry *bmdi_folder = NULL;
#endif




#define MAX_MSG_COUNT 40
#define MAX_CORE_SUPPORT 16

struct core_file_state {
    int current_file;
    int msg_count;
    char filename[2][64];
};

static struct core_file_state file_states[MAX_CORE_SUPPORT];

static void init_filenames(int core_id, struct core_file_state *state)
{
    snprintf(state->filename[0], sizeof(state->filename[0]),
            "/tmp/msgfifo_core%d_a.raw", core_id);
    snprintf(state->filename[1], sizeof(state->filename[1]),
            "/tmp/msgfifo_core%d_b.raw", core_id);
    state->current_file = 0;
    state->msg_count = 0;
}

static struct core_file_state* get_file_state(int core_id)
{
    if (core_id >= 0 && core_id < MAX_CORE_SUPPORT) {
        return &file_states[core_id];
    } else {
        return &file_states[0];
    }
}

static int switch_to_alternate_file(struct core_file_state *state)
{
    int new_file_index = 1 - state->current_file;
#ifdef SOC_MODE
    struct file *filep;

    filep = filp_open(state->filename[new_file_index], O_WRONLY | O_TRUNC | O_CREAT, 0644);
    if (IS_ERR(filep)) {
        return PTR_ERR(filep);
    }
    filp_close(filep, NULL);
#endif
    state->current_file = new_file_index;
    state->msg_count = 0;

    return 0;
}

#ifdef SOC_MODE
static int save_to_current_file(struct core_file_state *state, void *data, size_t data_size)
{
    struct file *filep;
    loff_t pos = 0;
    ssize_t write_ret;
    int ret = 0;

    filep = filp_open(state->filename[state->current_file], O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (IS_ERR(filep)) {
        return PTR_ERR(filep);
    }

    write_ret = kernel_write(filep, data, data_size, &pos);
    if (write_ret == data_size) {
        state->msg_count++;
        ret = 0;
    } else {
        ret = -EIO;
    }

    vfs_fsync(filep, 0);
    filp_close(filep, NULL);

    return ret;
}
#endif
int save_msgfifo_alternate_files_simple(struct bm_device_info *bmdi,
                                             bm_kapi_header_t *api_header_p,
                                             bm_api_t *bm_api_p,
                                             bm_kapi_opt_header_t *api_opt_header_p,
                                             bool api_from_userspace)
{
    struct core_file_state *state;
    char *data_buf = NULL;
    size_t total_size = 0, data_offset = 0;
    int ret = 0;
    u32 idx, msg_buf;
    int core_id;

    core_id = bm_api_p->core_id;

    state = get_file_state(core_id);
    if (state->msg_count == 0 && state->filename[0][0] == '\0') {
        init_filenames(core_id, state);
    }

    if (state->msg_count >= MAX_MSG_COUNT) {
        ret = switch_to_alternate_file(state);
        if (ret != 0) {
            return ret;
        }
    }

    total_size = sizeof(bm_kapi_header_t) +
                (api_opt_header_p ? sizeof(bm_kapi_opt_header_t) : 0) +
                (api_header_p->api_size * sizeof(u32));

    data_buf = kmalloc(total_size, GFP_KERNEL);
    if (!data_buf) {
        return -ENOMEM;
    }

    memcpy(data_buf + data_offset, api_header_p, sizeof(bm_kapi_header_t));
    data_offset += sizeof(bm_kapi_header_t);

    if (api_opt_header_p != NULL) {
        memcpy(data_buf + data_offset, api_opt_header_p, sizeof(bm_kapi_opt_header_t));
        data_offset += sizeof(bm_kapi_opt_header_t);
    }

    for (idx = 0; idx < api_header_p->api_size; idx++) {
        char *data_ptr = data_buf + data_offset + (idx * sizeof(u32));

        if (api_from_userspace) {
            ret = get_user(msg_buf, (u32 __user *)(bm_api_p->api_addr) + idx);
            if (ret) {
                kfree(data_buf);
                return ret;
            }
        } else {
            msg_buf = *((u32 *)(bm_api_p->api_addr) + idx);
        }
        memcpy(data_ptr, &msg_buf, sizeof(u32));
    }
#ifdef SOC_MODE
    ret = save_to_current_file(state, data_buf, total_size);
#endif
    kfree(data_buf);
    return ret;
}



static int bmdi_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "libsophon git version:%s\n", GIT_VER_STRING);

	seq_printf(m, "bmdi info:%d\n", bmdi->status);
	seq_printf(m, "bmdi.core_id:%d\n", bmdi->core_id);
	seq_printf(m, "############### bmd.cinfo beg#################\n");
	seq_printf(m, "bmdi.cinfo.share_mem_size:%d\n", bmdi->cinfo.share_mem_size);
	seq_printf(m, "bmdi.cinfo.delay_ms:%u\n", bmdi->cinfo.delay_ms);
	seq_printf(m, "bmdi.cinfo.chip_id:0x%x\n", bmdi->cinfo.chip_id);
	seq_printf(m, "bmdi.cinfo.tpu_core_num:0x%x\n", bmdi->cinfo.tpu_core_num);
	seq_printf(m, "bmdi.cinfo.mode:0x%x\n", bmdi->cinfo.mode);

	seq_printf(m, "############### bmd.cinfo end#################\n");
	seq_printf(m, "bmdi.enable_dyn_freq:%d\n", bmdi->enable_dyn_freq);
	seq_printf(m, "bmdi.dump_reg_type:%d\n", bmdi->dump_reg_type);
	seq_printf(m, "bmdi.fixed_fan_speed:%d\n", bmdi->fixed_fan_speed);
	seq_printf(m, "bmdi.status:%d\n", bmdi->status);
	seq_printf(m, "bmdi.status_pcie:%d\n", bmdi->status_pcie);
	seq_printf(m, "bmdi.status_over_temp:%d\n", bmdi->status_over_temp);
	seq_printf(m, "bmdi.status_sync_api:%d\n", bmdi->status_sync_api);
	seq_printf(m, "bmdi.dev_refcount:%llu\n", bmdi->dev_refcount);

	return 0;
}

static int seq_bmdi_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdi_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdi_proc_ops = {
	BM_PROC_OPEN = seq_bmdi_open,
	BM_PROC_READ = seq_read,
	BM_PROC_RELEASE = single_release,
};

static int lib_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bmcpu_lib *lib_node;
	struct bmcpu_lib *lib_temp, *lib_next;
	struct bmcpu_lib *lib_info = bmdi->lib_dyn_info;
	char hex_str[33];
	int i = 0;

	seq_puts(m, "lib_name                      md5                                refcount    core_id\n");

	mutex_lock(&lib_info->bmcpu_lib_mutex);
	list_for_each_entry_safe(lib_temp, lib_next, &lib_info->lib_list, lib_list) {
		lib_node = lib_temp;
		for (i = 0; i < 16; i++) {
			sprintf(hex_str + (i * 2), "%02x", lib_node->md5[i]);
		}
		hex_str[32] = '\0';
		seq_printf(m, "%-30s%-35s%-12d%-7d\n", lib_node->lib_name, hex_str,
					lib_node->refcount, lib_node->core_id);
	}
	mutex_unlock(&lib_info->bmcpu_lib_mutex);

	return 0;
}

static int seq_lib_open(struct inode *inode, struct file *file)
{
	return single_open(file, lib_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS lib_proc_ops = {
	BM_PROC_OPEN = seq_lib_open,
	BM_PROC_READ = seq_read,
	BM_PROC_RELEASE = single_release,
};

extern int bm1688_base_get_core_num(struct bm_device_info *bmdi);
static int api_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct api_fifo_entry api_entry;
	struct bm_api_info *api_info;
	int count = 0;
	int core_num = 0;
	int api_num = 0;
	int i = 0;
	u64 glob_api_num = 0;
	u64 sync_api_num = 0;

	core_num = bm1688_base_get_core_num(bmdi);
	for (i = 0; i < core_num; i++) {
		if (i == 0) {
			sync_api_num = bmdi->bm_sync_api_seq;
			glob_api_num = bmdi->bm_send_api_seq;
		} else if (i == 1) {
			sync_api_num = bmdi->bm_sync_api_seq1;
			glob_api_num = bmdi->bm_send_api_seq1;
		}
		api_info = &bmdi->api_info[i][GP_REG_MESSAGE_WP_CHANNEL_XPU];
		api_num = kfifo_len(&api_info->api_fifo) / API_ENTRY_SIZE;
		seq_printf(m, "there is %d apis in core_%d fifo\n", api_num, i);
		seq_printf(m, "%lld apis has send, %lld has sync\n", glob_api_num, sync_api_num);
		if (api_num > 0) {
			count = kfifo_out(&api_info->api_fifo, &api_entry, API_ENTRY_SIZE);
			if (count < API_ENTRY_SIZE) {
				pr_err("core_id %d: The dequeue entry size %d is not correct!\n", i, count);
				break;
			}
			seq_printf(m, "first api info:\n    api_id:%d\n", api_entry.api_id);
			seq_printf(m, "    global_api_seq:%lld\n", api_entry.global_api_seq);
		}
		seq_printf(m, " dump current file :%d\n", file_states[core_num].current_file);
		seq_puts(m, "\n");
	}

	return 0;
}

static int seq_api_open(struct inode *inode, struct file *file)
{
	return single_open(file, api_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS api_proc_ops = {
	BM_PROC_OPEN = seq_api_open,
	BM_PROC_READ = seq_read,
	BM_PROC_RELEASE = single_release,
};

static int tiu_gdma_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int addr = 0;
	int value = 0;
	int core_num = 0;
	int core_offset = BD_ENGINE_TPU1_OFFSET;
	void *tiu_reg_base_addr = bmdi->cinfo.bar_info.io_bar_vaddr.tpu_bar_vaddr;
	void *gdma_reg_base_addr = bmdi->cinfo.bar_info.io_bar_vaddr.gdma_bar_vaddr;
	int read_count = 128;
	int i, j;

	core_num = bm1688_base_get_core_num(bmdi);
	for (i = 0; i < core_num; i++) {
		for (j = 0; j < read_count; j++) {
			addr = (i * core_offset) + (j * 4) + *(u32 *)tiu_reg_base_addr;
			value = bm_read32(bmdi, addr);
			seq_printf(m, "tiu core=%d addr=0x%x, value=0x%x\n", i, addr, value);
		}
	}

	for (i = 0; i < core_num; i++) {
		for (j = 0; j < read_count; j++) {
			addr = (i * core_offset) + (j * 4) + *(u32 *)gdma_reg_base_addr;
			value = bm_read32(bmdi, addr);
			seq_printf(m, "gdma core=%d addr=0x%x, value=0x%x\n", i, addr, value);
		}
	}

	return 0;
}


static void reg_proc_show(struct bm_device_info *bmdi)
{
	int addr = 0;
	int value = 0;
	int core_num = 0;
	int core_offset = 0x10000;
	int tiu_reg_base_addr = 0x26000000;
	int gdma_reg_base_addr = 0x26020000;
	int read_count = 128;
	int i, j;

	core_num = bm1688_base_get_core_num(bmdi);
	for (i = 0; i < core_num; i++) {
		for (j = 0; j < read_count; j++) {
			addr = (i * core_offset) + (j * 4) + tiu_reg_base_addr;
			value = bm_read32(bmdi, addr);
			pr_err("tiu core=%d addr=0x%x, value=0x%x\n", i, addr, value);
		}
	}

	for (i = 0; i < core_num; i++) {
		for (j = 0; j < read_count; j++) {
			addr = (i * core_offset) + (j * 4) + gdma_reg_base_addr;
			value = bm_read32(bmdi, addr);
			pr_err("gdma core=%d addr=0x%x, value=0x%x\n", i, addr, value);
		}
	}

}


static int seq_reg_open(struct inode *inode, struct file *file)
{
	return single_open(file, tiu_gdma_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS reg_proc_ops = {
	BM_PROC_OPEN = seq_reg_open,
	BM_PROC_READ = seq_read,
	BM_PROC_RELEASE = single_release,
};


void add_tpu_soc_proc(struct platform_device *pdev, struct bm_device_info *bmdi)
{
	struct proc_dir_entry *proc_bmdi;
	struct proc_dir_entry *proc_lib;
	struct proc_dir_entry *proc_api;
	struct proc_dir_entry *proc_reg;
	const char *name;

	name = pdev->dev.of_node ? pdev->dev.of_node->full_name : "bmtpu";
	if (!bmdi_folder)
		bmdi_folder = proc_mkdir(name, NULL);
	if (!bmdi_folder) {
		dev_err(&pdev->dev, "Error creating bmdi proc folder entry\n");
		return;
	}

	proc_bmdi = proc_create_data("bmdi_base_info", 0664, bmdi_folder, &bmdi_proc_ops, bmdi);
	if (!proc_bmdi)
		dev_err(&pdev->dev, "Create bmdi base info proc failed!\n");

	proc_lib = proc_create_data("bmdi_lib_info", 0664, bmdi_folder, &lib_proc_ops, bmdi);
	if (!proc_lib)
		dev_err(&pdev->dev, "Create bmdi lib info proc failed!\n");

	proc_api = proc_create_data("bmdi_api_info", 0664, bmdi_folder, &api_proc_ops, bmdi);
	if (!proc_api)
		dev_err(&pdev->dev, "Create bmdi api info proc failed!\n");

	proc_reg = proc_create_data("tpu_reg_info", 0664, bmdi_folder, &reg_proc_ops, bmdi);
	if (!proc_reg)
		dev_err(&pdev->dev, "Create bmdi reg info proc failed!\n");
}

static void remove_tpu_proc(void)
{
	remove_proc_entry("bmdi_base_info", bmdi_folder);
	remove_proc_entry("bmdi_lib_info", bmdi_folder);
	remove_proc_entry("bmdi_api_info", bmdi_folder);
	remove_proc_entry("tpu_reg_info", bmdi_folder);
	remove_proc_entry("bmtpu", NULL);
}


static int bmdrv_card_nums_proc_show(struct seq_file *m, void *v)
{
	int card_num = 1;
#ifndef SOC_MODE
	card_num = bm_get_card_num_from_system();
#endif
	seq_printf(m, "%d\n", card_num);
	return 0;
}

static int bmdrv_card_nums_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_card_nums_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_card_nums_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN           = bmdrv_card_nums_proc_open,
	BM_PROC_READ           = seq_read,
	BM_PROC_LLSEEK         = seq_lseek,
	BM_PROC_RELEASE        = single_release,
};

static int bmdrv_chip_nums_proc_show(struct seq_file *m, void *v)
{
	int chip_num = 1;
#ifndef SOC_MODE
	chip_num = bm_get_chip_num_from_system();
#endif
	seq_printf(m, "%d\n", chip_num);
	return 0;
}

static int bmdrv_chip_nums_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_chip_nums_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_chip_nums_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_chip_nums_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

int bm_jpeg_dump_bitstream_enabled(void)
{
	return jpeg_dump_bitstream;
}

static int bmdrv_dump_bitstream_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", jpeg_dump_bitstream);
	seq_puts(m, "echo 0 disable, echo 1 dump jpeg bitstream on decode failure\n");
	return 0;
}

static int bmdrv_dump_bitstream_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_dump_bitstream_proc_show, NULL);
}

static ssize_t bmdrv_dump_bitstream_proc_write(struct file *file,
	const char __user *ubuf, size_t count, loff_t *ppos)
{
	char buf[8];
	size_t len = min_t(size_t, count, sizeof(buf) - 1);

	if (!count)
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (buf[0] == '1')
		jpeg_dump_bitstream = 1;
	else if (buf[0] == '0')
		jpeg_dump_bitstream = 0;
	else
		return -EINVAL;
	return count;
}

static const struct BM_PROC_FILE_OPS bmdrv_dump_bitstream_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_dump_bitstream_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_WRITE		= bmdrv_dump_bitstream_proc_write,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE		= single_release,
};

int bmdrv_proc_init(void)
{
	bmsophon_proc_dir = proc_mkdir(debug_node_name, NULL);
	if (!bmsophon_proc_dir)
		return -ENOMEM;

	bmsophon_card_num = proc_create("card_num", 0444, bmsophon_proc_dir, &bmdrv_card_nums_file_ops);
	if (!bmsophon_card_num) {
		proc_remove(bmsophon_card_num);
		return -ENOMEM;
	}
	bmsophon_chip_num = proc_create("chip_num", 0444, bmsophon_proc_dir, &bmdrv_chip_nums_file_ops);
	if (!bmsophon_chip_num) {
		proc_remove(bmsophon_chip_num);
		return -ENOMEM;
	}
	bmsophon_dump_bitstream = proc_create("dump_bitstream", 0644, bmsophon_proc_dir,
		&bmdrv_dump_bitstream_file_ops);
	if (!bmsophon_dump_bitstream) {
		proc_remove(bmsophon_chip_num);
		proc_remove(bmsophon_card_num);
		proc_remove(bmsophon_proc_dir);
		return -ENOMEM;
	}

	/*
	 * driver_version is module-wide state; create it once at module init so
	 * a per-device remove can never delete it while other devices remain.
	 */
	bmsophon_driver_version = proc_create("driver_version", 0444,
		bmsophon_proc_dir, &bmdrv_driver_version_file_ops);
	if (!bmsophon_driver_version) {
		proc_remove(bmsophon_dump_bitstream);
		proc_remove(bmsophon_chip_num);
		proc_remove(bmsophon_card_num);
		proc_remove(bmsophon_proc_dir);
		return -ENOMEM;
	}

	return 0;
}

void bmdrv_proc_deinit(void)
{
	proc_remove(bmsophon_driver_version);
	bmsophon_driver_version = NULL;
	proc_remove(bmsophon_card_num);
	proc_remove(bmsophon_chip_num);
	proc_remove(bmsophon_dump_bitstream);
	proc_remove(bmsophon_proc_dir);
}

#define MAX_NAMELEN 128

static int bmdrv_chipid_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	if (bmdi->cinfo.chip_id== 0x1686)
		seq_printf(m, "0x1684x\n");
	else
		seq_printf(m, "0x%x\n", bmdi->cinfo.chip_id);

	return 0;
}

static int bmdrv_chipid_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_chipid_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_chipid_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_chipid_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_tpuid_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%d\n", bmdi->dev_index);
	return 0;
}

static int bmdrv_tpuid_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpuid_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_tpuid_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpuid_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_mode_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%s\n", bmdi->misc_info.pcie_soc_mode ? "soc" : "pcie");
	return 0;
}

static int bmdrv_mode_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_mode_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_mode_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_mode_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

/*
 * driver_version is module-wide state and is created by bmdrv_proc_init(),
 * which is common code; keep the definition outside the PCIe-only block so
 * the SOC_MODE build links as well.
 */
static int bmdrv_driver_version_proc_show(struct seq_file *m, void *v)
{
	/* Module-wide node, deliberately not tied to any bm_device_info. */
	seq_printf(m, "release version:%d.%d.%d", BM_CHIP_VERSION,
		BM_MAJOR_VERSION, BM_MINOR_VERSION);
	seq_printf(m,"   release date: %s\n", BUILD_DATE);
	return 0;
}

static int bmdrv_driver_version_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_driver_version_proc_show, PDE_DATA(inode));
}

const struct BM_PROC_FILE_OPS bmdrv_driver_version_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_driver_version_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

#ifndef SOC_MODE
static int bmdrv_dbdf_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%03x:%02x:%02x.%1x\n", bmdi->misc_info.domain_bdf>>16,
		(bmdi->misc_info.domain_bdf&0xffff)>>8,
		(bmdi->misc_info.domain_bdf&0xff)>>3,
		(bmdi->misc_info.domain_bdf&0x7));
	return 0;
}

static int bmdrv_dbdf_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_dbdf_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_dbdf_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_dbdf_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_status_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int stat = bmdi->status;

	if (stat == 0) {
		seq_printf(m, "%s\n", "Active");
	} else {
		seq_printf(m, "%s\n", "Fault");
	}
	return 0;
}

static int bmdrv_status_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_status_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_status_file_ops = {
        BM_PROC_OWNER(THIS_MODULE)
        BM_PROC_OPEN           = bmdrv_status_proc_open,
        BM_PROC_READ           = seq_read,
        BM_PROC_LLSEEK         = seq_lseek,
        BM_PROC_RELEASE        = single_release,
};

static int bmdrv_tpu_minclk_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%dMHz\n", bmdi->boot_info.tpu_min_clk);
	return 0;
}

static int bmdrv_tpu_minclk_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpu_minclk_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_tpu_minclk_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpu_minclk_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_tpu_maxclk_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%dMHz\n", bmdi->boot_info.tpu_max_clk);
	return 0;
}

static int bmdrv_tpu_maxclk_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpu_maxclk_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_tpu_maxclk_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpu_maxclk_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_tpu_maxboardp_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_board_power != NULL)
		seq_printf(m, "%d W\n", bmdi->boot_info.max_board_power);
	else
		seq_printf(m, "N/A\n");
	return 0;
}

static int bmdrv_tpu_maxboardp_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpu_maxboardp_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_tpu_maxboardp_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpu_maxboardp_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_ecc_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%s\n", bmdi->misc_info.ddr_ecc_enable ? "on" : "off");
	return 0;
}

static int bmdrv_ecc_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_ecc_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_ecc_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_ecc_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_dynfreq_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%d\n", bmdi->enable_dyn_freq);
	return 0;
}

static int bmdrv_dynfreq_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_dynfreq_proc_show, PDE_DATA(inode));
}

static ssize_t bmdrv_dynfreq_proc_write(struct file *file,
	const char __user *ubuf, size_t count, loff_t *ppos)
{
	char buf[2];
	struct bm_device_info *bmdi = NULL;
	struct seq_file *s = NULL;

	s = file->private_data;
	bmdi = s->private;

	if (copy_from_user(&buf, ubuf, min_t(size_t, sizeof(buf) - 1, count)))
		return -EFAULT;

	if (!strncmp(buf, "0", 1))
		bmdi->enable_dyn_freq = 0;
	else if (!strncmp(buf, "1", 1))
		bmdi->enable_dyn_freq = 1;
	else
		pr_err("invalid val for dyn freq\n");
	return count;
}

static const struct BM_PROC_FILE_OPS bmdrv_dynfreq_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_dynfreq_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_WRITE		= bmdrv_dynfreq_proc_write,
};

static int bmdrv_dumpreg_proc_show(struct seq_file *m, void *v)
{
    struct bm_device_info *bmdi = m->private;
    int i=0;

    if(bmdi->dump_reg_type == 0)
        seq_printf(m, " echo parameter is 0 ,echo 0 don't dump register\n help tips: echo 1 dump tpu register; echo 2 dump gdma register; echo others not supported\n");
    else if(bmdi->dump_reg_type == 1){
        seq_printf(m, "DEV %d tpu command reg:\n", bmdi-> dev_index);
        for(i=0; i<32; i++)
          seq_printf(m, "BDC_CMD_REG %d: addr= 0x%08x, value = 0x%08x\n",i, bmdi->cinfo.bm_reg->tpu_base_addr + i*4, bm_read32(bmdi, bmdi->cinfo.bm_reg->tpu_base_addr + i*4));

        seq_printf(m, "DEV %d tpu control reg:\n", bmdi-> dev_index);
        for(i=0; i<64; i++)
          seq_printf(m, "BDC_CTL_REG %d: addr= 0x%08x, value = 0x%08x\n",i, bmdi->cinfo.bm_reg->tpu_base_addr + 0x100 + i*4, bm_read32(bmdi, bmdi->cinfo.bm_reg->tpu_base_addr + 0x100 + i*4));
    }
    else if(bmdi->dump_reg_type == 2){
        seq_printf(m, "DEV %d gdma all reg:\n", bmdi-> dev_index);
        for(i=0; i<32; i++)
          seq_printf(m, "GDMA_ALL_REG %d: addr= 0x%08x, value = 0x%08x\n",i, bmdi->cinfo.bm_reg->gdma_base_addr + i*4, bm_read32(bmdi, bmdi->cinfo.bm_reg->gdma_base_addr + i*4));
        }
    else{
        seq_printf(m, "invalid echo val for dumpreg,shoud be 0,1,2\n");
        }

    return 0;
}

static int bmdrv_dumpreg_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_dumpreg_proc_show, PDE_DATA(inode));
}

static ssize_t bmdrv_dumpreg_proc_write(struct file *file,
	const char __user *ubuf, size_t count, loff_t *ppos)
{
	char buf[2];
	struct bm_device_info *bmdi = NULL;
	struct seq_file *s = NULL;

	s = file->private_data;
	bmdi = s->private;

	if (copy_from_user(&buf, ubuf, min_t(size_t, sizeof(buf) - 1, count)))
		return -EFAULT;

	if (!strncmp(buf, "0", 1))
		bmdi->dump_reg_type = 0;
	else if (!strncmp(buf, "1", 1))
		bmdi->dump_reg_type = 1;
	else if (!strncmp(buf, "2", 1))
		bmdi->dump_reg_type = 2;
	else
		bmdi->dump_reg_type = 0xff;
	return count;
}


static const struct BM_PROC_FILE_OPS bmdrv_dumpreg_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_dumpreg_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_WRITE		= bmdrv_dumpreg_proc_write,
};

static int bmdrv_fan_speed_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	u32 fan;

	if (bmdi->boot_info.fan_exist) {
		c_attr = &bmdi->c_attr;
		mutex_lock(&c_attr->attr_mutex);
		fan = bm_get_fan_speed(bmdi);
		mutex_unlock(&c_attr->attr_mutex);

		seq_printf(m, "duty  %d\n", fan);
		seq_printf(m, "fan_speed  %d\n", c_attr->fan_rev_read);
	} else {
		seq_printf(m, "N/A\n");
	}

	return 0;
}

static int bmdrv_fan_speed_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_fan_speed_proc_show, PDE_DATA(inode));
}

static ssize_t bmdrv_fan_speed_proc_write(struct file *file,
		const char __user *ubuf, size_t count, loff_t *ppos)
{
	char buf[3];
	struct bm_device_info *bmdi = NULL;
	struct seq_file *s = NULL;
	int res;

	s = file->private_data;
	bmdi = s->private;
	if (bmdi->boot_info.fan_exist) {
		if (copy_from_user(&buf, ubuf, min_t(size_t, sizeof(buf), count)))
			return -EFAULT;

		if ((kstrtoint(buf, 10, &res)) != 0) {
			return -EFAULT;
		} /* String to integer data */

		if ((res < 0) || (res > 100)) {
			pr_err("Error, valid value range is 0 ~ 100\n");
			return -1;
		} else {
			bmdi->fixed_fan_speed = res;
			return count;
		}
	} else {
		pr_err("not supprot\n");
		return -1;
	}
}

static const struct BM_PROC_FILE_OPS bmdrv_fan_speed_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN = bmdrv_fan_speed_proc_open,
	BM_PROC_READ = seq_read,
	BM_PROC_WRITE = bmdrv_fan_speed_proc_write,
};

static int bmdrv_pcie_link_speed_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct pci_dev *pdev = bmdi->cinfo.pcidev;
	u32 link_status = 0;

	pci_read_config_dword(pdev, 0x80, &link_status);
	link_status = (link_status >> 16) & 0xf;
	seq_printf(m, "gen%d\n", link_status);
	return 0;
}

static int bmdrv_pcie_link_speed_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_pcie_link_speed_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_pcie_link_speed_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_pcie_link_speed_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_pcie_link_width_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct pci_dev *pdev = bmdi->cinfo.pcidev;
	u32 link_status = 0;

	pci_read_config_dword(pdev, 0x80, &link_status);
	link_status = (link_status >> 20) & 0x3f;
	seq_printf(m, "x%d\n", link_status);
	return 0;
}

static int bmdrv_pcie_link_width_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_pcie_link_width_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_pcie_link_width_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_pcie_link_width_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_pcie_cap_speed_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct pci_dev *pdev = bmdi->cinfo.pcidev;
	u32 link_status = 0;

	pci_read_config_dword(pdev, 0x7c, &link_status);
	link_status = (link_status >> 0) & 0xf;
	seq_printf(m, "gen%d\n", link_status);
	return 0;
}

static int bmdrv_pcie_cap_speed_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_pcie_cap_speed_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_pcie_cap_speed_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_pcie_cap_speed_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_pcie_cap_width_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct pci_dev *pdev = bmdi->cinfo.pcidev;
	u32 link_status = 0;

	pci_read_config_dword(pdev, 0x7c, &link_status);
	link_status = (link_status >> 4) & 0x3f;
	seq_printf(m, "x%d\n", link_status);
	return 0;
}

static int bmdrv_pcie_cap_width_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_pcie_cap_width_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_pcie_cap_width_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_pcie_cap_width_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_pcie_region_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_bar_info bar_info = bmdi->cinfo.bar_info;
	int size = 1024 * 1024;

	seq_printf(m, "%lldM, %lldM, %lldM, %lldM\n",
		bar_info.bar0_len / size, bar_info.bar1_len / size,
		bar_info.bar2_len / size, bar_info.bar4_len / size);
	return 0;
}

static int bmdrv_pcie_region_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_pcie_region_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_pcie_region_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_pcie_region_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_tpu_freq_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int vdd_tpu_freq = 0x0;

	c_attr = &bmdi->c_attr;
	mutex_lock(&c_attr->attr_mutex);
	if (bmdi->cinfo.chip_id == 0x1686a200)
		vdd_tpu_freq = bm1688_clk_get_tpu_freq(bmdi);
	else
		vdd_tpu_freq = bmdrv_1684_clk_get_tpu_freq(bmdi);
	mutex_unlock(&c_attr->attr_mutex);
	seq_printf(m, "%d MHz\n",vdd_tpu_freq);
	return 0;
}

static ssize_t bmdrv_tpu_freq_proc_write(struct file *file, const char __user *buffer,
                             size_t count, loff_t *f_pos)
{
	char *buf = kzalloc((count+1), GFP_KERNEL);
	struct bm_device_info *bmdi = NULL;
	struct seq_file *s = NULL;
	int min_freq = 0;
	int max_freq = 0;
	int ret = 0;
	int res;

	s = file->private_data;
	bmdi = s->private;
	if(copy_from_user(buf, buffer, min_t(size_t, sizeof(buf), count)))
	{
		kfree(buf);
        return EFAULT;
	}
	if ((kstrtoint(buf, 10, &res)) != 0) {
		kfree(buf);
		return -EFAULT;
	}

	min_freq = bmdi->boot_info.tpu_min_clk;
	max_freq = bmdi->boot_info.tpu_max_clk;
	if (min_freq <= 0 || max_freq <= 0 || min_freq > max_freq) {
		pr_err("bm-sophon%d invalid tpu freq range from boot_info, min=%d max=%d\n",
		       bmdi->dev_index, min_freq, max_freq);
		kfree(buf);
		return -EINVAL;
	}
	if ((res < min_freq) || (res > max_freq)) {
		pr_err("Error, valid value range is %dMHz ~ %dMHz\n",
		       min_freq, max_freq);
		kfree(buf);
		return -EINVAL;
	}

	mutex_lock(&bmdi->clk_reset_mutex);
	if (bmdi->cinfo.chip_id == 0x1686a200)
		ret = bm1688_clk_set_tpu_target_freq(bmdi, res);
	else
		ret = bmdrv_clk_set_tpu_target_freq(bmdi, res);
	mutex_unlock(&bmdi->clk_reset_mutex);
	if (ret) {
		pr_err("bm-sophon%d set tpu freq failed, target=%dMHz ret=%d\n",
		       bmdi->dev_index, res, ret);
		kfree(buf);
		return ret;
	}

	kfree(buf);
	return count;
}

static int bmdrv_tpu_freq_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpu_freq_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_tpu_freq_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpu_freq_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
	BM_PROC_WRITE = bmdrv_tpu_freq_proc_write,
};

static int bmdrv_tpu_volt_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int vdd_tpu_volt = 0x0;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_tpu_power != NULL) {
		mutex_lock(&c_attr->attr_mutex);
		bm_read_vdd_tpu_voltage(bmdi, &vdd_tpu_volt);
		mutex_unlock(&c_attr->attr_mutex);
		seq_printf(m, "%d mV\n", vdd_tpu_volt);
	} else {
		seq_printf(m, "N/A\n");
	}

	return 0;
}

static ssize_t bmdrv_tpu_volt_proc_write(struct file *file, const char __user *buffer,
                             size_t count, loff_t *f_pos)
{
	char *buf = kzalloc((count+1), GFP_KERNEL);
	struct bm_device_info *bmdi = NULL;
	struct seq_file *s = NULL;
	u32 res;

	s = file->private_data;
	bmdi = s->private;
	if(copy_from_user(buf, buffer, min_t(size_t, sizeof(buf), count)))
	{
		kfree(buf);
        return EFAULT;
	}
	if ((kstrtouint(buf, 10, &res)) != 0) {
		kfree(buf);
		return -EFAULT;
	}
	if ((res < 550) || (res > 820)) {
		pr_err("Error, valid value range is 550mv ~ 820mv\n");
		kfree(buf);
		return -1;
	} else {
		bm_set_vdd_tpu_voltage(bmdi,res);
		kfree(buf);
		return count;
	}
}

static int bmdrv_tpu_volt_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpu_volt_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_tpu_volt_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpu_volt_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
	BM_PROC_WRITE = bmdrv_tpu_volt_proc_write,
};

static int bmdrv_vddc_volt_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int vddc_volt = 0x0;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_vddc_power != NULL) {
		mutex_lock(&c_attr->attr_mutex);
		bm_read_vddc_voltage(bmdi, &vddc_volt);
		mutex_unlock(&c_attr->attr_mutex);
		seq_printf(m, "%d mV\n", vddc_volt);
	} else {
		seq_printf(m, "N/A\n");
	}

	return 0;
}

static ssize_t bmdrv_vddc_volt_proc_write(struct file *file, const char __user *buffer,
                             size_t count, loff_t *f_pos)
{
	char *buf = kzalloc((count+1), GFP_KERNEL);
	struct bm_device_info *bmdi = NULL;
	struct seq_file *s = NULL;
	u32 res;

	s = file->private_data;
	bmdi = s->private;
	if(copy_from_user(buf, buffer, min_t(size_t, sizeof(buf), count)))
	{
		kfree(buf);
		return EFAULT;
	}
	if ((kstrtouint(buf, 10, &res)) != 0) {
		kfree(buf);
		return -EFAULT;
	}
	if ((res < 750) || (res > 950)) {
		pr_err("Error, valid value range is 750mv ~ 950mv\n");
		kfree(buf);
		return -1;
	} else {
		bm_set_vddc_voltage(bmdi,res);
		kfree(buf);
		return count;
	}
}

static int bmdrv_vddc_volt_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_vddc_volt_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_vddc_volt_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_vddc_volt_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
	BM_PROC_WRITE = bmdrv_vddc_volt_proc_write,
};

static int bmdrv_tpu_cur_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int vdd_tpu_cur = 0x0;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_tpu_power != NULL) {
		mutex_lock(&c_attr->attr_mutex);
		bm_read_vdd_tpu_current(bmdi, &vdd_tpu_cur);
		mutex_unlock(&c_attr->attr_mutex);
		seq_printf(m, "%d mA\n", vdd_tpu_cur);
	} else {
		seq_printf(m, "N/A\n");
	}

	return 0;
}

static int bmdrv_tpu_cur_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpu_cur_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_tpu_cur_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpu_cur_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_tpu_power_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int tpu_power = 0;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_tpu_power != NULL) {
		mutex_lock(&c_attr->attr_mutex);
		c_attr->bm_get_tpu_power(bmdi, &tpu_power);
		mutex_unlock(&c_attr->attr_mutex);
		seq_printf(m, "%d W\n", tpu_power);
	} else {
		seq_printf(m, "N/A\n");
	}
	return 0;
}

static int bmdrv_tpu_power_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpu_power_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_tpu_power_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpu_power_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_vddc_power_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int vddc_power = 0;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_vddc_power != NULL) {
		mutex_lock(&c_attr->attr_mutex);
		c_attr->bm_get_vddc_power(bmdi, &vddc_power);
		mutex_unlock(&c_attr->attr_mutex);
		seq_printf(m, "%d W\n", vddc_power);
	} else {
		seq_printf(m, "N/A\n");
	}

	return 0;
}

static int bmdrv_vddc_power_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_vddc_power_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_vddc_power_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_vddc_power_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE		= single_release,
};

static int bmdrv_vddphy_power_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int vddphy_power = 0;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_vddphy_power != NULL) {
		mutex_lock(&c_attr->attr_mutex);
		c_attr->bm_get_vddphy_power(bmdi, &vddphy_power);
		mutex_unlock(&c_attr->attr_mutex);
		seq_printf(m, "%d W\n", vddphy_power);
	} else {
		seq_printf(m, "N/A\n");
	}
	return 0;
}

static int bmdrv_vddphy_power_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_vddphy_power_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_vddphy_power_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_vddphy_power_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE		= single_release,
};

static int bmdrv_chip_power_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int chip_power = 0;

	c_attr = &bmdi->c_attr;
	if ((c_attr->bm_get_vddphy_power != NULL) &&
		(c_attr->bm_get_tpu_power != NULL) &&
		(c_attr->bm_get_vddc_power != NULL)) {
		mutex_lock(&c_attr->attr_mutex);
		chip_power = c_attr->vddc_power + c_attr->tpu_power + c_attr->vddphy_power;
		mutex_unlock(&c_attr->attr_mutex);
		seq_printf(m, "%d W\n", chip_power);
	} else {
		seq_printf(m, "N/A\n");
	}
	return 0;
}

static int bmdrv_chip_power_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_chip_power_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_chip_power_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_chip_power_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE		= single_release,
};

static int bmdrv_firmware_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%s\n", bmdi->firmware_info);

	return 0;
}

static int bmdrv_firmware_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_firmware_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_firmware_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_firmware_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_board_power_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int board_power = 0;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_board_power != NULL) {
		mutex_lock(&c_attr->attr_mutex);
		c_attr->bm_get_board_power(bmdi, &board_power);
		mutex_unlock(&c_attr->attr_mutex);
		seq_printf(m, "%d W\n", board_power);
	} else {
		seq_printf(m, "N/A\n");
	}
	return 0;
}

static int bmdrv_board_power_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_board_power_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_board_power_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_board_power_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_chip_temp_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int chip_temp = 0;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_chip_temp != NULL) {
		mutex_lock(&c_attr->attr_mutex);
		c_attr->bm_get_chip_temp(bmdi, &chip_temp);
		mutex_unlock(&c_attr->attr_mutex);
		/* BM1688: bm_read_temp returns milli-Celsius */
		if (bmdi->cinfo.chip_id == 0x1686a200)
			seq_printf(m, "%d mC\n", chip_temp);
		else
			seq_printf(m, "%d C\n", chip_temp);
	} else {
		seq_printf(m, "N/A\n");
	}
	return 0;
}

static int bmdrv_chip_temp_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_chip_temp_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_chip_temp_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_chip_temp_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_board_temp_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	int board_temp = 0;

	c_attr = &bmdi->c_attr;
	if (c_attr->bm_get_board_temp != NULL) {
		mutex_lock(&c_attr->attr_mutex);
		c_attr->bm_get_board_temp(bmdi, &board_temp);
		mutex_unlock(&c_attr->attr_mutex);
		seq_printf(m, "%d C\n", board_temp);
	} else {
		seq_printf(m, "N/A\n");
	}
	return 0;
}

static int bmdrv_board_temp_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_board_temp_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_board_temp_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_board_temp_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_board_sn_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_chip_attr *c_attr;
	char sn[18] = "";
	struct bm_device_info *tmp_bmdi = bmdi;

	if ((BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC5_PRO) ||
		(BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC7_PRO) ||
		(BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC7_PLUS)) {
		if ((bmdi->bmcd->sc5p_mcu_bmdi) != NULL && (bmdi->bmcd != NULL))
			tmp_bmdi = bmdi->bmcd->sc5p_mcu_bmdi;
		else {
			pr_err("bmsopho %d, debug board get sc5p_mcu_bmdi fail\n", bmdi->dev_index);
			return -1;
		}
	}

	c_attr = &tmp_bmdi->c_attr;
	mutex_lock(&c_attr->attr_mutex);
	bm_get_sn(tmp_bmdi, sn);
	mutex_unlock(&c_attr->attr_mutex);

	seq_printf(m, "%s\n", sn);
	return 0;
}

static int bmdrv_board_sn_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_board_sn_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_board_sn_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_board_sn_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_mcu_version_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	seq_printf(m, "V%d\n", BM1684_MCU_VERSION(bmdi));
	return 0;
}

static int bmdrv_mcu_versions_proc_show(struct bm_device_info *bmdi, struct seq_file *m, void *v)
{
	seq_printf(m, "V%d\n", BM1684_MCU_VERSION(bmdi));
	return 0;
}

static int bmdrv_mcu_version_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_mcu_version_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_mcu_version_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_mcu_version_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_board_type_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	char type[10] = "";
	int board_id = BM1684_BOARD_TYPE(bmdi);

	if (bmdi->cinfo.chip_id != 0x1682) {
		bm1684_get_board_type_by_id(bmdi, type, board_id);
		seq_printf(m, "%s\n", type);
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_board_type_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_board_type_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_board_type_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_board_type_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_board_version_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	char version[10] = "";
	struct bm_device_info *card_bmdi = bmctl_get_card_bmdi(bmdi);
	int board_version = 0x0;
	int board_id = 0x0;
	int pcb_version = 0x0;
	int bom_version = 0x0;

	if (card_bmdi != NULL)
		bmdi = card_bmdi;

	board_version = bmdi->misc_info.board_version;
	board_id = BM1684_BOARD_TYPE(bmdi);
	pcb_version = (board_version >> 4) & 0xf;
	bom_version = board_version & 0xf;

	if (bmdi->cinfo.chip_id != 0x1682) {
		bm1684_get_board_version_by_id(bmdi, version, board_id,
			pcb_version, bom_version);
		seq_printf(m, "%s\n", version);
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_board_version_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_board_version_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_board_version_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_board_version_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_bom_version_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_device_info *card_bmdi = bmctl_get_card_bmdi(bmdi);
	int board_version = 0x0;
	int bom_version = 0x0;

	if (card_bmdi != NULL)
		bmdi = card_bmdi;

	board_version = bmdi->misc_info.board_version;
	bom_version = board_version & 0xf;

	if (bmdi->cinfo.chip_id != 0x1682) {
		if (BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC5_H ||
			BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SM5_P) {
			seq_printf(m, "V%d\n", bom_version);
		} else {
			seq_printf(m, "N/A\n");
		}

	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_bom_version_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_bom_version_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_bom_version_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_bom_version_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_pcb_version_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	struct bm_device_info *card_bmdi = bmctl_get_card_bmdi(bmdi);
	int board_version = 0x0;
	int pcb_version = 0x0;

	if (card_bmdi != NULL)
		bmdi = card_bmdi;

	board_version = bmdi->misc_info.board_version;
	pcb_version = (board_version >> 4) & 0xf;

	if (bmdi->cinfo.chip_id != 0x1682) {
		if (BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC5_H ||
			BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SM5_P) {
			seq_printf(m, "V%d\n", pcb_version);
		} else {
			seq_printf(m, "N/A\n");
		}
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_pcb_version_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_pcb_version_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_pcb_version_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_pcb_version_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_boot_loader_version_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int value = 0x0;
	int boot_mode_mask = 0x1 << 6;

	value = top_reg_read(bmdi, 0x4);
	value = (value & boot_mode_mask) >> 0x6;

	if (bmdi->cinfo.chip_id != 0x1682) {
		if(bmdi->cinfo.version.bl2_version[0] == 'v') {
			if (value != 0)
				seq_printf(m, "BL1: %s\n", bmdi->cinfo.version.bl1_version);
			seq_printf(m, "BL2: %s\n", bmdi->cinfo.version.bl2_version);
		} else {
			if (bmdi->cinfo.boot_loader_version[0][0] == 0 ||
				bmdi->cinfo.boot_loader_version[1][0] == 0)
				bm1684_get_bootload_version(bmdi);
			seq_printf(m, "%s   %s\n", bmdi->cinfo.boot_loader_version[0],
					bmdi->cinfo.boot_loader_version[1]);
		}
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_boot_loader_versions_proc_show(struct bm_device_info *bmdi, struct seq_file *m, void *v)
{
	if (bmdi->cinfo.chip_id != 0x1682) {
		if(bmdi->cinfo.version.bl2_version[0] == 'v') {
			seq_printf(m, "%s\n", bmdi->cinfo.version.bl2_version);
		} else {
			if (bmdi->cinfo.boot_loader_version[0][0] == 0 ||
				bmdi->cinfo.boot_loader_version[1][0] == 0)
				bm1684_get_bootload_version(bmdi);
			seq_printf(m, "%s   %s\n", bmdi->cinfo.boot_loader_version[0],
					bmdi->cinfo.boot_loader_version[1]);
		}
	} else {
		seq_printf(m, "1682 not support\n");
	}
        return 0;

}

static int bmdrv_boot_loader_version_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_boot_loader_version_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_boot_loader_version_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_boot_loader_version_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_calc_clk(int value)
{
	int refdiv = 0;
	int postdiv = 0;
	int postdiv2 = 0;
	int fbdiv = 0;

	refdiv = value & 0x1f;
	postdiv = (value >> 8) & 0x7;
	postdiv2 = (value >> 12) & 0x7;
	fbdiv = (value >> 16) & 0xfff;
	if (refdiv == 0x0 || postdiv == 0x0
		|| postdiv2 == 0x0 || fbdiv == 0x0)
		return -1;
	return 25*fbdiv/refdiv/(postdiv*postdiv2);

}

static int bmdrv_clk_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int mpll = 0;
	int tpll = 0;
	int vpll = 0;
	int fpll = 0;
	int dpll0 = 0;
	int dpll1 = 0;

	if (bmdi->cinfo.chip_id == 0x1686a200) {
		seq_printf(m, "mpll: N/A\n");
		seq_printf(m, "tpll: N/A\n");
		seq_printf(m, "fpll: N/A\n");
		seq_printf(m, "vpll: N/A\n");
		seq_printf(m, "dpll0: N/A\n");
		seq_printf(m, "dpll1: N/A\n");
		seq_printf(m, "vpu: N/A\n");
		seq_printf(m, "jpu: N/A\n");
		seq_printf(m, "vpp: N/A\n");
		seq_printf(m, "tpu: %d MHz\n", bm1688_clk_get_tpu_freq(bmdi));
		seq_printf(m, "ddr: N/A\n");
	} else if (bmdi->cinfo.chip_id != 0x1682) {
		mpll = top_reg_read(bmdi, 0xe8);
		tpll = top_reg_read(bmdi, 0xec);
		fpll = top_reg_read(bmdi, 0xf0);
		vpll = top_reg_read(bmdi, 0xf4);
		dpll0 = top_reg_read(bmdi, 0xf8);
		dpll1 = top_reg_read(bmdi, 0xfc);
		seq_printf(m, "mpll: %d MHz\n", bmdrv_calc_clk(mpll));
		seq_printf(m, "tpll: %d MHz\n", bmdrv_calc_clk(tpll));
		seq_printf(m, "fpll: %d MHz\n", bmdrv_calc_clk(fpll));
		seq_printf(m, "vpll: %d MHz\n", bmdrv_calc_clk(vpll));
		seq_printf(m, "dpll0: %d MHz\n", bmdrv_calc_clk(dpll0));
		seq_printf(m, "dpll1: %d MHz\n", bmdrv_calc_clk(dpll1));
		seq_printf(m, "vpu: %d MHz\n", bmdrv_calc_clk(vpll));
		seq_printf(m, "jpu: %d MHz\n", bmdrv_calc_clk(vpll));
		seq_printf(m, "vpp: %d MHz\n", bmdrv_calc_clk(vpll));
		seq_printf(m, "tpu: %d MHz\n", bmdrv_calc_clk(tpll));
		seq_printf(m, "ddr: %d MHz\n", 4*bmdrv_calc_clk(dpll0));
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_clk_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_clk_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_clk_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_clk_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_versions_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int i, j;

	if (bmdi->cinfo.chip_id != 0x1682) {
		seq_printf(m, "driver_version: ");
		bmdrv_driver_version_proc_show(m, v);
		seq_printf(m, "board_version: ");
		bmdrv_board_version_proc_show(m, v);
		seq_printf(m, "board_type: ");
		bmdrv_board_type_proc_show(m, v);
		j = 0;
		for (i = bmdi->bmcd->dev_start_index; i < bmdi->bmcd->chip_num + bmdi->bmcd->dev_start_index; i++) {
			seq_printf(m, "card%d bmsophon%d boot_loader_version:", bmdi->bmcd->card_index, i);
			bmdrv_boot_loader_versions_proc_show(bmdi->bmcd->card_bmdi[j], m, v);
			seq_printf(m, "card%d bmsophon%d mcu_version:", bmdi->bmcd->card_index, i);
			bmdrv_mcu_versions_proc_show(bmdi->bmcd->card_bmdi[j], m, v);
			j++;
		}
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_versions_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_versions_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_versions_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_versions_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_a53_enable_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int value = 0x0;
	int enable_a53_mask = 0x1;

	if (bmdi->cinfo.chip_id != 0x1682) {
		value = gpio_reg_read(bmdi, 0x50);
		if ((value & enable_a53_mask) == 0x1) {
			seq_printf(m, "disable\n");
		} else {
			seq_printf(m, "enable\n");
		}
		if (bmdi->cinfo.a53_enable == 0x0) {
			seq_printf(m, "boot_info a53_disable\n");
		} else {
			seq_printf(m, "boot_info a53_enable\n");
		}
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_a53_enable_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_a53_enable_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_a53_enable_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_a53_enable_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_bmcpu_status_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	if (bmdi->cinfo.chip_id == 0x1684 || bmdi->cinfo.chip_id == 0x1686) {
		if (bmdi->status_bmcpu == BMCPU_IDLE)
			seq_printf(m, "idle\n");
		else if (bmdi->status_bmcpu == BMCPU_RUNNING)
			seq_printf(m, "running\n");
		else
			seq_printf(m, "fault\n");
	} else {
		seq_printf(m, "unsupport\n");
	}

	return 0;
}

static int bmdrv_bmcpu_status_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_bmcpu_status_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_bmcpu_status_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_bmcpu_status_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_heap_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
 	struct reserved_mem_info *resmem_info = &bmdi->gmem_info.resmem_info;
	int i = 0;

	if (bmdi->cinfo.chip_id != 0x1682) {
		for (i = 0; i < 3; i++) {
			seq_printf(m, "heap%d, size = 0x%llx, start_addr =0x%llx\n", i,
				resmem_info->npureserved_size[i], resmem_info->npureserved_addr[i]);
		}
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_heap_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_heap_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_heap_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_heap_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_boot_mode_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int value = 0x0;
	int boot_mode_mask = 0x1 << 6;

	if (bmdi->cinfo.chip_id != 0x1682) {
		value = top_reg_read(bmdi, 0x4);
		value = (value & boot_mode_mask) >> 0x6;
		if (value == 0x0) {
			seq_printf(m, "rom_boot\n");
		} else {
			seq_printf(m, "spi_boot\n");
		}
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_boot_mode_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_boot_mode_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_boot_mode_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_boot_mode_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_pmu_infos_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int vdd_tpu_voltage = 0, vdd_tpu_current = 0;
	int tpu_power = 0, pmu_tpu_temp = 0;
	int vdd_tpu_mem_voltage = 0, vdd_tpu_mem_current = 0;
	int tpu_mem_power = 0, pmu_tpu_mem_temp = 0;
	int vddc_voltage = 0, vddc_current = 0;
	int vddc_power = 0, pmu_vddc_temp = 0;
	struct bm_chip_attr *c_attr = NULL;

	c_attr = &bmdi->c_attr;
	if (bmdi->cinfo.chip_id != 0x1682) {

		if (BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC5_H) {

			mutex_lock(&c_attr->attr_mutex);
			bm_read_vdd_tpu_voltage(bmdi, &vdd_tpu_voltage);
			bm_read_vdd_tpu_current(bmdi, &vdd_tpu_current);
			bm_read_vdd_tpu_power(bmdi, &tpu_power);
			bm_read_vdd_pmu_tpu_temp(bmdi, &pmu_tpu_temp);
			mutex_unlock(&c_attr->attr_mutex);

			mutex_lock(&c_attr->attr_mutex);
			bm_read_vdd_tpu_mem_voltage(bmdi, &vdd_tpu_mem_voltage);
			bm_read_vdd_tpu_mem_current(bmdi, &vdd_tpu_mem_current);
			bm_read_vdd_tpu_mem_power(bmdi, &tpu_mem_power);
			bm_read_vdd_pmu_tpu_mem_temp(bmdi, &pmu_tpu_mem_temp);
			mutex_unlock(&c_attr->attr_mutex);

			mutex_lock(&c_attr->attr_mutex);
			bm_read_vddc_voltage(bmdi, &vddc_voltage);
			bm_read_vddc_current(bmdi, &vddc_current);
			bm_read_vddc_power(bmdi, &vddc_power);
			bm_read_vddc_pmu_vddc_temp(bmdi, &pmu_vddc_temp);
			mutex_unlock(&c_attr->attr_mutex);

			seq_printf(m, "-------------pmu pxc1331 infos ---------------\n");

			seq_printf(m, "vdd_tpu_voltage     %6dmV\tvdd_tpu_current      %6dmA\n",
					vdd_tpu_voltage, vdd_tpu_current);
			seq_printf(m, "vdd_tpu_power        %6dW\tvdd_pmu_tpu_temp      %6dC\n",
					tpu_power, pmu_tpu_temp);
			seq_printf(m, "vdd_tpu_mem_voltage %6dmV\tvdd_tpu_mem_current  %6dmA\n",
					vdd_tpu_mem_voltage, vdd_tpu_mem_current);
			seq_printf(m, "vdd_tpu_mem_power    %6dW\tvdd_pmu_tpu_mem_temp  %6dC\n",
					tpu_mem_power, pmu_tpu_mem_temp);
			seq_printf(m, "vddc_voltage        %6dmV\tvddc_current         %6dmA\n",
					vddc_voltage, vddc_current);
			seq_printf(m, "vddc_power           %6dW\tvddc_pmu_vddc_temp    %6dC\n",
					vddc_power, pmu_vddc_temp);
		} else {
			mutex_lock(&c_attr->attr_mutex);
			bm_read_vdd_tpu_voltage(bmdi, &vdd_tpu_voltage);
			bm_read_vdd_tpu_current(bmdi, &vdd_tpu_current);
			mutex_unlock(&c_attr->attr_mutex);

			mutex_lock(&c_attr->attr_mutex);
			bm_read_vddc_voltage(bmdi, &vddc_voltage);
			bm_read_vddc_current(bmdi, &vddc_current);
			mutex_unlock(&c_attr->attr_mutex);

			if (BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_BM1684X_EVB)
				seq_printf(m, "-------------68224 infos ---------------\n");
			else
				seq_printf(m, "-------------68127 infos ---------------\n");
			seq_printf(m, "vdd_tpu_voltage %6dmV\tvdd_tpu_current %6dmA\n",
					vdd_tpu_voltage, vdd_tpu_current);
			seq_printf(m, "vddc_voltage    %6dmV\tvddc_current    %6dmA\n",
					vddc_voltage, vddc_current);
		}
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_pmu_infos_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_pmu_infos_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_pmu_infos_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_pmu_infos_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_location_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int value = 0x0;

	if (bmdi->cinfo.chip_id != 0x1682) {
		if ((BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC5_PRO) ||
		(BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC7_PRO) ||
		(BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC7_PLUS)) {
			value = gpio_reg_read(bmdi, 0x50);
			value = value >> 0x5;
			value &= 0xf;
		} else
			value = bmdi->dev_index;
		seq_printf(m, "location_%d, bmsophon_%d, card_index_%d\n", value, bmdi->dev_index, bmdi->bmcd->card_index);
	} else {
		seq_printf(m, "1682 not support\n");
	}
	return 0;
}

static int bmdrv_location_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_location_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_location_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_location_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};
#endif

static int bmdrv_cdma_in_counter_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%lld\n", bmdi->profile.cdma_in_counter);
	return 0;
}

static int bmdrv_cdma_in_counter_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_cdma_in_counter_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_cdma_in_counter_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_cdma_in_counter_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_cdma_out_counter_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%lld\n", bmdi->profile.cdma_out_counter);
	return 0;
}

static int bmdrv_cdma_out_counter_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_cdma_out_counter_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_cdma_out_counter_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_cdma_out_counter_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_cdma_in_time_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%lld us\n", bmdi->profile.cdma_in_time);
	return 0;
}

static int bmdrv_cdma_in_time_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_cdma_in_time_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_cdma_in_time_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_cdma_in_time_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_cdma_out_time_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%lld us\n", bmdi->profile.cdma_out_time);
	return 0;
}

static int bmdrv_cdma_out_time_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_cdma_out_time_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_cdma_out_time_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_cdma_out_time_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_tpu_process_time_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%lld us\n", bmdi->profile.tpu_process_time);
	return 0;
}

static int bmdrv_tpu1_process_time_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%lld us\n", bmdi->profile.tpu1_process_time);
	return 0;
}

static int bmdrv_tpu_process_time_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpu_process_time_proc_show, PDE_DATA(inode));
}

static int bmdrv_tpu1_process_time_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_tpu1_process_time_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_tpu_process_time_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpu_process_time_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static const struct BM_PROC_FILE_OPS bmdrv_tpu1_process_time_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_tpu1_process_time_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_sent_api_counter_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%lld\n", bmdi->profile.sent_api_counter);
	return 0;
}

static int bmdrv_sent_api_counter_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_sent_api_counter_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_sent_api_counter_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_sent_api_counter_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_completed_api_counter_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;

	seq_printf(m, "%lld\n", bmdi->profile.completed_api_counter);
	return 0;
}

static int bmdrv_completed_api_counter_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_completed_api_counter_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_completed_api_counter_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_completed_api_counter_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_arm9_cache_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	int status = gp_reg_read_enh(bmdi, GP_REG_FW_STATUS);

	status = (status >> 28) & 0xf;
	if (status == 0x0)
		seq_printf(m, "disable\n");
	else
		seq_printf(m, "enable\n");

	return 0;
}

static int bmdrv_arm9_cache_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_arm9_cache_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_arm9_cache_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_arm9_cache_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_ddr_config_proc_show(struct seq_file *m, void *v)
{
	struct bm_device_info *bmdi = m->private;
	u64 gbyte = 1024*1024*1024;

	seq_printf(m, "%lldg, %lldg, %lldg, %lldg, %lldg\n",  bmdi->boot_info.ddr_0a_size/gbyte,
			 bmdi->boot_info.ddr_0b_size/gbyte,  bmdi->boot_info.ddr_1_size/gbyte,
			 bmdi->boot_info.ddr_2_size/gbyte,
			 (bmdi->boot_info.ddr_0a_size + bmdi->boot_info.ddr_0b_size +
			 bmdi->boot_info.ddr_1_size +  bmdi->boot_info.ddr_2_size)/gbyte);

	return 0;
}

static int bmdrv_ddr_config_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_ddr_config_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_ddr_config_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_ddr_config_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

static int bmdrv_chip_num_on_card_proc_show(struct seq_file *m, void *v)
{
#ifndef SOC_MODE
	struct bm_device_info *bmdi = m->private;
	int chip_num = bmdi->bmcd->chip_num;
	seq_printf(m, "%d\n", chip_num);
#endif

	return 0;
}

static int bmdrv_chip_num_on_card_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bmdrv_chip_num_on_card_proc_show, PDE_DATA(inode));
}

static const struct BM_PROC_FILE_OPS bmdrv_chip_num_on_card_file_ops = {
	BM_PROC_OWNER(THIS_MODULE)
	BM_PROC_OPEN		= bmdrv_chip_num_on_card_proc_open,
	BM_PROC_READ		= seq_read,
	BM_PROC_LLSEEK		= seq_lseek,
	BM_PROC_RELEASE	= single_release,
};

int bmdrv_proc_file_init(struct bm_device_info *bmdi)
{
#ifndef SOC_MODE
	char card_name[MAX_NAMELEN];
	char name[MAX_NAMELEN];
	mutex_lock(&bmdrv_card_proc_lock);
	if (bmdi->bmcd == NULL) {
		mutex_unlock(&bmdrv_card_proc_lock);
		return -ENODEV;
	}
	if (bmdi->bmcd->card_proc_dir == NULL) {
		sprintf(card_name, "card%d", bmdi->bmcd->card_index);
		bmdi->card_proc_dir = proc_mkdir(card_name, bmsophon_proc_dir);
		if (!bmdi->card_proc_dir) {
			mutex_unlock(&bmdrv_card_proc_lock);
			return -ENOMEM;
		}
		bmdi->bmcd->card_proc_dir = bmdi->card_proc_dir;
		proc_create_data("chipid", 0444, bmdi->card_proc_dir, &bmdrv_chipid_file_ops,
			(void *)bmdi);
		proc_create_data("mode", 0444, bmdi->card_proc_dir, &bmdrv_mode_file_ops,
			(void *)bmdi);
		proc_create_data("chip_num_on_card", 0444, bmdi->card_proc_dir, &bmdrv_chip_num_on_card_file_ops,
			(void *)bmdi);
		proc_create_data("tpu_minclk", 0444, bmdi->card_proc_dir, &bmdrv_tpu_minclk_file_ops,
			(void *)bmdi);
		proc_create_data("tpu_maxclk", 0444, bmdi->card_proc_dir, &bmdrv_tpu_maxclk_file_ops,
			(void *)bmdi);
		proc_create_data("maxboardp", 0444, bmdi->card_proc_dir, &bmdrv_tpu_maxboardp_file_ops,
			(void *)bmdi);
		proc_create_data("board_power", 0444, bmdi->card_proc_dir, &bmdrv_board_power_file_ops,
			(void *)bmdi);
		proc_create_data("fan_speed", 0644, bmdi->card_proc_dir, &bmdrv_fan_speed_file_ops,
			(void *)bmdi);
		proc_create_data("board_temp", 0444, bmdi->card_proc_dir, &bmdrv_board_temp_file_ops,
			(void *)bmdi);
		proc_create_data("sn", 0444, bmdi->card_proc_dir, &bmdrv_board_sn_file_ops,
			(void *)bmdi);
		proc_create_data("board_type", 0444, bmdi->card_proc_dir, &bmdrv_board_type_file_ops,
			(void *)bmdi);
		proc_create_data("board_version", 0444, bmdi->card_proc_dir, &bmdrv_board_version_file_ops,
			(void *)bmdi);
		proc_create_data("versions", 0444, bmdi->card_proc_dir, &bmdrv_versions_file_ops,
			(void *)bmdi);
		proc_create_data("pcb_version", 0444, bmdi->card_proc_dir, &bmdrv_pcb_version_file_ops,
			(void *)bmdi);
		proc_create_data("bom_version", 0444, bmdi->card_proc_dir, &bmdrv_bom_version_file_ops,
			(void *)bmdi);
		if (bmdi->bmcd->chip_num == 8) {
			proc_create_data("mcu_version", 0444, bmdi->card_proc_dir, &bmdrv_mcu_version_file_ops,
			(void *)bmdi);
		}
	}
	bmdi->card_proc_dir = bmdi->bmcd->card_proc_dir;
	sprintf(name, "bmsophon%d", bmdi->dev_index);
	bmdi->proc_dir = proc_mkdir(name, bmdi->card_proc_dir);
	if (!bmdi->proc_dir) {
		mutex_unlock(&bmdrv_card_proc_lock);
		return -ENOMEM;
	}
	mutex_unlock(&bmdrv_card_proc_lock);
	proc_create_data("tpuid", 0444, bmdi->proc_dir, &bmdrv_tpuid_file_ops,
		(void *)bmdi);
	proc_create_data("dbdf", 0444, bmdi->proc_dir, &bmdrv_dbdf_file_ops,
		(void *)bmdi);
	proc_create_data("status", 0444, bmdi->proc_dir, &bmdrv_status_file_ops,
		(void *)bmdi);
	proc_create_data("ecc", 0444, bmdi->proc_dir, &bmdrv_ecc_file_ops,
		(void *)bmdi);
	proc_create_data("jpu", 0644, bmdi->proc_dir, &bmdrv_jpu_file_ops,
		(void *)bmdi);
	proc_create_data("media", 0644, bmdi->proc_dir, &bmdrv_vpu_file_ops,
		(void *)bmdi);
	proc_create_data("dynfreq", 0644, bmdi->proc_dir, &bmdrv_dynfreq_file_ops,
		(void *)bmdi);
	proc_create_data("dumpreg", 0644, bmdi->proc_dir, &bmdrv_dumpreg_file_ops,
		(void *)bmdi);
	proc_create_data("pcie_link_speed", 0444, bmdi->proc_dir, &bmdrv_pcie_link_speed_file_ops,
		(void *)bmdi);
	proc_create_data("pcie_link_width", 0444, bmdi->proc_dir, &bmdrv_pcie_link_width_file_ops,
		(void *)bmdi);
	proc_create_data("pcie_cap_speed", 0444, bmdi->proc_dir, &bmdrv_pcie_cap_speed_file_ops,
		(void *)bmdi);
	proc_create_data("pcie_cap_width", 0444, bmdi->proc_dir, &bmdrv_pcie_cap_width_file_ops,
		(void *)bmdi);
	proc_create_data("pcie_region", 0444, bmdi->proc_dir, &bmdrv_pcie_region_file_ops,
		(void *)bmdi);
	proc_create_data("tpu_power", 0444, bmdi->proc_dir, &bmdrv_tpu_power_file_ops,
		(void *)bmdi);
	proc_create_data("firmware_info", 0444, bmdi->proc_dir, &bmdrv_firmware_file_ops,
			(void *)bmdi);
	proc_create_data("tpu_cur", 0444, bmdi->proc_dir, &bmdrv_tpu_cur_file_ops,
		(void *)bmdi);
	proc_create_data("tpu_volt", 0444, bmdi->proc_dir, &bmdrv_tpu_volt_file_ops,
		(void *)bmdi);
	proc_create_data("tpu_freq", 0644, bmdi->proc_dir, &bmdrv_tpu_freq_file_ops,
		(void *)bmdi);
	proc_create_data("chip_temp", 0444, bmdi->proc_dir, &bmdrv_chip_temp_file_ops,
		(void *)bmdi);
	proc_create_data("vddc_volt", 0444, bmdi->proc_dir, &bmdrv_vddc_volt_file_ops,
		(void *)bmdi);
	proc_create_data("vddc_power", 0444, bmdi->proc_dir, &bmdrv_vddc_power_file_ops,
		(void *)bmdi);
	proc_create_data("vddphy_power", 0444, bmdi->proc_dir, &bmdrv_vddphy_power_file_ops,
		(void *)bmdi);
	proc_create_data("chip_power", 0444, bmdi->proc_dir, &bmdrv_chip_power_file_ops,
		(void *)bmdi);
	if (bmdi->bmcd->chip_num != 8) {
		proc_create_data("mcu_version", 0444, bmdi->proc_dir, &bmdrv_mcu_version_file_ops,
		(void *)bmdi);
	}
	proc_create_data("boot_loader_version", 0444, bmdi->proc_dir, &bmdrv_boot_loader_version_file_ops,
		(void *)bmdi);
	proc_create_data("clk", 0444, bmdi->proc_dir, &bmdrv_clk_file_ops,
		(void *)bmdi);
	proc_create_data("pmu_infos", 0444, bmdi->proc_dir, &bmdrv_pmu_infos_file_ops,
		(void *)bmdi);
	proc_create_data("boot_mode", 0444, bmdi->proc_dir, &bmdrv_boot_mode_file_ops,
		(void *)bmdi);
	proc_create_data("a53_enable", 0444, bmdi->proc_dir, &bmdrv_a53_enable_file_ops,
		(void *)bmdi);
	proc_create_data("bmcpu_status", 0444, bmdi->proc_dir, &bmdrv_bmcpu_status_file_ops,
		(void *)bmdi);
	proc_create_data("heap", 0444, bmdi->proc_dir, &bmdrv_heap_file_ops,
		(void *)bmdi);
	proc_create_data("location", 0444, bmdi->proc_dir, &bmdrv_location_file_ops,
		(void *)bmdi);

	proc_create_data("cdma_in_time", 0444, bmdi->proc_dir, &bmdrv_cdma_in_time_file_ops,
		(void *)bmdi);
	proc_create_data("cdma_in_counter", 0444, bmdi->proc_dir, &bmdrv_cdma_in_counter_file_ops,
		(void *)bmdi);
	proc_create_data("cdma_out_time", 0444, bmdi->proc_dir,	&bmdrv_cdma_out_time_file_ops,
		(void *)bmdi);
	proc_create_data("cdma_out_counter", 0444, bmdi->proc_dir, &bmdrv_cdma_out_counter_file_ops,
		(void *)bmdi);
	proc_create_data("tpu_process_time", 0444, bmdi->proc_dir, &bmdrv_tpu_process_time_file_ops,
		(void *)bmdi);
	proc_create_data("tpu1_process_time", 0444, bmdi->proc_dir, &bmdrv_tpu1_process_time_file_ops,
		(void *)bmdi);
	proc_create_data("sent_api_counter", 0444, bmdi->proc_dir, &bmdrv_sent_api_counter_file_ops,
		(void *)bmdi);
	proc_create_data("completed_api_counter", 0444, bmdi->proc_dir,	&bmdrv_completed_api_counter_file_ops,
		(void *)bmdi);
	proc_create_data("arm9_cache", 0444, bmdi->proc_dir, &bmdrv_arm9_cache_file_ops,
		(void *)bmdi);
	proc_create_data("ddr_capacity", 0444, bmdi->proc_dir, &bmdrv_ddr_config_file_ops,
		(void *)bmdi);
#ifdef MEDIA_ENABLE
	vpss_proc_init(bmdi->proc_dir, &bmdi->vppdrvctx.vpss_dev);
#endif
#endif
	return 0;
}

#ifndef SOC_MODE
static void bmdrv_chip_proc_remove(struct bm_device_info *bmdi)
{
	remove_proc_entry("tpuid", bmdi->proc_dir);

	remove_proc_entry("dbdf", bmdi->proc_dir);
	remove_proc_entry("status", bmdi->proc_dir);
	remove_proc_entry("ecc", bmdi->proc_dir);
	remove_proc_entry("jpu", bmdi->proc_dir);
	remove_proc_entry("media", bmdi->proc_dir);
	remove_proc_entry("dynfreq", bmdi->proc_dir);
	remove_proc_entry("dumpreg", bmdi->proc_dir);
	remove_proc_entry("pcie_link_speed", bmdi->proc_dir);
	remove_proc_entry("pcie_link_width", bmdi->proc_dir);
	remove_proc_entry("pcie_cap_speed", bmdi->proc_dir);
	remove_proc_entry("pcie_cap_width", bmdi->proc_dir);
	remove_proc_entry("pcie_region", bmdi->proc_dir);
	remove_proc_entry("tpu_power", bmdi->proc_dir);
	remove_proc_entry("firmware_info", bmdi->proc_dir);
	remove_proc_entry("tpu_cur", bmdi->proc_dir);
	remove_proc_entry("tpu_volt", bmdi->proc_dir);
	remove_proc_entry("tpu_freq", bmdi->proc_dir);
	remove_proc_entry("chip_temp", bmdi->proc_dir);
	remove_proc_entry("vddc_power", bmdi->proc_dir);
	remove_proc_entry("vddphy_power", bmdi->proc_dir);
	remove_proc_entry("chip_power", bmdi->proc_dir);
	remove_proc_entry("boot_loader_version", bmdi->proc_dir);
	remove_proc_entry("clk", bmdi->proc_dir);
	remove_proc_entry("pmu_infos", bmdi->proc_dir);
	remove_proc_entry("boot_mode", bmdi->proc_dir);
	remove_proc_entry("a53_enable", bmdi->proc_dir);
	remove_proc_entry("bmcpu_status", bmdi->proc_dir);
	remove_proc_entry("heap", bmdi->proc_dir);
	remove_proc_entry("location", bmdi->proc_dir);

	remove_proc_entry("cdma_in_time", bmdi->proc_dir);
	remove_proc_entry("cdma_in_counter", bmdi->proc_dir);
	remove_proc_entry("cdma_out_time", bmdi->proc_dir);
	remove_proc_entry("cdma_out_counter", bmdi->proc_dir);
	remove_proc_entry("tpu_process_time", bmdi->proc_dir);
	remove_proc_entry("tpu1_process_time", bmdi->proc_dir);
	remove_proc_entry("sent_api_counter", bmdi->proc_dir);
	remove_proc_entry("completed_api_counter", bmdi->proc_dir);
	remove_proc_entry("arm9_cache", bmdi->proc_dir);
	remove_proc_entry("ddr_capacity", bmdi->proc_dir);
#ifdef MEDIA_ENABLE
	vpss_proc_remove(bmdi->proc_dir, &bmdi->vppdrvctx.vpss_dev);
#endif
	proc_remove(bmdi->proc_dir);
}

void bmdrv_proc_file_deinit(struct bm_device_info *bmdi)
{
	struct proc_dir_entry *card_proc_dir;
	struct bm_card *bmcd;
	int live = 0;

	mutex_lock(&bmdrv_card_proc_lock);

	if (bmdi->proc_dir) {
		bmdrv_chip_proc_remove(bmdi);
		bmdi->proc_dir = NULL;
	}

	/*
	 * Use the per-chip copy of the card directory; bmdi->bmcd may already be
	 * gone on some teardown paths, so never rely on it for the pointer.
	 */
	card_proc_dir = bmdi->card_proc_dir;
	bmdi->card_proc_dir = NULL;
	bmcd = bmdi->bmcd;
	if (card_proc_dir != NULL) {
		/*
		 * This function runs before bmdrv_card_deinit(), so the current
		 * chip is still counted as live: live == 1 means it is the last
		 * chip of the card and the shared directory can be removed.
		 */
		if (bmcd != NULL)
			live = bmdrv_card_live_chip_num(bmcd);
		if (live == 1) {
			bmdrv_card_proc_deinit(bmcd);
		} else if (live > 1) {
			/*
			 * TODO: the card-level entries still carry this chip's
			 * bmdi as private data. Rebind them to
			 * bmcd->first_probe_bmdi while other chips remain.
			 */
		}
	}
	/* driver_version is module-owned; bmdrv_proc_deinit() removes it. */
	mutex_unlock(&bmdrv_card_proc_lock);
}
#endif

/*
 * Remove the shared card proc directory. Called either by the last chip's
 * proc_file_deinit (normal case) or by bmdrv_card_deinit() when concurrent
 * chip removals raced past the live-count check in proc teardown. No locking
 * here: callers serialize either on bmdrv_card_proc_lock or on the card lock
 * and the card is unreachable to new chips once it is being freed.
 */
void bmdrv_card_proc_deinit(struct bm_card *bmcd)
{
	struct proc_dir_entry *dir;

	if (bmcd == NULL)
		return;
	dir = bmcd->card_proc_dir;
	if (dir == NULL)
		return;

	remove_proc_entry("chipid", dir);
	remove_proc_entry("mode", dir);
	remove_proc_entry("chip_num_on_card", dir);

	remove_proc_entry("tpu_minclk", dir);
	remove_proc_entry("tpu_maxclk", dir);
	remove_proc_entry("maxboardp", dir);
	remove_proc_entry("fan_speed", dir);
	remove_proc_entry("board_power", dir);
	remove_proc_entry("board_temp", dir);
	remove_proc_entry("sn", dir);
	remove_proc_entry("board_type", dir);
	remove_proc_entry("board_version", dir);
	remove_proc_entry("versions", dir);
	remove_proc_entry("pcb_version", dir);
	remove_proc_entry("bom_version", dir);
	if (bmcd->chip_num == 8)
		remove_proc_entry("mcu_version", dir);

	proc_remove(dir);
	bmcd->card_proc_dir = NULL;
}

#undef MAX_NAMELEN

static bool bm_arm9fw_log_buffer_empty(struct bm_device_info *bmdi, int core_id)
{
	int read_index = 0;
	int write_index = 0;

	read_index = bmdi->monitor_thread_info.log_mem[core_id].read_pos;
	if (core_id == 1) {
		write_index = gp_reg_read_enh(bmdi, GP_REG_FW1_LOG_WP);
	} else {
		write_index = gp_reg_read_enh(bmdi, GP_REG_FW0_LOG_WP);
	}
//	PR_TRACE("read_index = 0x%x, write_index = 0x%x\n", read_index, write_index);
	return read_index == write_index;

}

static int bm_get_arm9fw_log_from_device(struct bm_device_info *bmdi, int core_id)
{
	int size = 0;
	int write_p = 0;
	int read_p = bmdi->monitor_thread_info.log_mem[core_id].read_pos;
	int arm9fw_buffer_size = bmdi->monitor_thread_info.log_mem[core_id].device_size;
	int host_size = bmdi->monitor_thread_info.log_mem[core_id].host_size;
	u64 device_paddr = bmdi->monitor_thread_info.log_mem[core_id].device_paddr;
	u64 host_paddr = bmdi->monitor_thread_info.log_mem[core_id].host_paddr;
	struct bm_memcpy_info *memcpy_info = &bmdi->memcpy_info;
	bm_cdma_arg cdma_arg;
	int available = 0;
	int chunk = 0;
	int first = 0;
	int second = 0;

	if (core_id == 1) {
		write_p = gp_reg_read_enh(bmdi, GP_REG_FW1_LOG_WP);
	} else {
		write_p = gp_reg_read_enh(bmdi, GP_REG_FW0_LOG_WP);
	}

	/* Defensive: keep pointers within ring range. */
	if (arm9fw_buffer_size <= 0 || host_size <= 0)
		return 0;
	if (read_p >= arm9fw_buffer_size)
		read_p %= arm9fw_buffer_size;
	if (write_p >= arm9fw_buffer_size)
		write_p %= arm9fw_buffer_size;

	PR_TRACE("wp = %d, rp = %d, device_paddr = %llx\n", write_p, read_p, device_paddr);

	/* Compute available bytes in ring (FW writes a ring buffer with WP). */
	if (write_p >= read_p)
		available = write_p - read_p;
	else
		available = (arm9fw_buffer_size - read_p) + write_p;

	if (available <= 0)
		goto out;

	chunk = available;
	if (chunk > host_size)
		chunk = host_size;

	/*
	 * Never let one DMA cross the ring end; split into [read_p..end) and [0..].
	 * Host buffer is linear, so second part is written after first.
	 */
	first = arm9fw_buffer_size - read_p;
	if (first > chunk)
		first = chunk;
	second = chunk - first;

	bmdev_construct_cdma_arg(&cdma_arg, device_paddr + read_p,
		host_paddr & 0xffffffffff, first, CHIP2HOST, false, false);
	if (memcpy_info->bm_dual_cdma_transfer(bmdi, NULL, &cdma_arg, true)) {
		pr_err("[%s: %d] bm-sophon%d get arm9 log failed\n", __func__, __LINE__, bmdi->dev_index);
		return 0;
	}

	if (second > 0) {
		bmdev_construct_cdma_arg(&cdma_arg, device_paddr,
			(host_paddr + first) & 0xffffffffff, second, CHIP2HOST, false, false);
		if (memcpy_info->bm_dual_cdma_transfer(bmdi, NULL, &cdma_arg, true)) {
			pr_err("[%s: %d] bm-sophon%d get arm9 log failed\n", __func__, __LINE__, bmdi->dev_index);
			return 0;
		}
	}

	read_p += chunk;
	if (read_p >= arm9fw_buffer_size)
		read_p -= arm9fw_buffer_size;
	size = chunk;

out:
	// gp_reg_write_enh(bmdi, GP_REG_ARM9FW_LOG_RP, read_p);
	bmdi->monitor_thread_info.log_mem[core_id].read_size = size;
	bmdi->monitor_thread_info.log_mem[core_id].read_pos = read_p;
	PR_TRACE("size = 0x%x\n", size);
	return size;
}

#define ARM9FW_LOG_HOST_BUFFER_SIZE (1024 * 512)
#define ARM9FW_LOG_DEVICE_BUFFER_SIZE (1024 * 1024 * 1)
#define ARM9FW_LOG_LINE_SIZE 64

static void bm_print_arm9fw_log(struct bm_device_info *bmdi, int core_id)
{
	char str[ARM9FW_LOG_LINE_SIZE] = "";
	int i = 0;
	int size = bmdi->monitor_thread_info.log_mem[core_id].read_size;
	char *p = bmdi->monitor_thread_info.log_mem[core_id].host_vaddr;

	for (i = 0; i < size/ARM9FW_LOG_LINE_SIZE; i++) {
		strncpy(str, p, ARM9FW_LOG_LINE_SIZE - 1);
		str[ARM9FW_LOG_LINE_SIZE - 1] = '\0';
		PR_TRACE("bm-sophon%d core_%d: %.*s",
		       bmdi->dev_index, core_id, ARM9FW_LOG_LINE_SIZE - 1, str);
		p += ARM9FW_LOG_LINE_SIZE;
	}
	memset(bmdi->monitor_thread_info.log_mem[core_id].host_vaddr, 0, size);
}

int bm_arm9fw_log_init(struct bm_device_info *bmdi, int core_id)
{
	int ret = 0;

	if (core_id == 0) {
		bmdi->monitor_thread_info.log_mem[core_id].device_paddr = bmdi->gmem_info.resmem_info.armfw_addr + (bmdi->gmem_info.resmem_info.armfw_size>>1) - ARM9FW_LOG_DEVICE_BUFFER_SIZE;
	} else {
		bmdi->monitor_thread_info.log_mem[core_id].device_paddr = bmdi->gmem_info.resmem_info.armfw_addr + (bmdi->gmem_info.resmem_info.armfw_size - ARM9FW_LOG_DEVICE_BUFFER_SIZE);
	}
	bmdi->monitor_thread_info.log_mem[core_id].device_size = ARM9FW_LOG_DEVICE_BUFFER_SIZE;
	bmdi->monitor_thread_info.log_mem[core_id].host_size = ARM9FW_LOG_HOST_BUFFER_SIZE;
	ret = bmdrv_stagemem_alloc(bmdi, bmdi->monitor_thread_info.log_mem[core_id].host_size,
			&bmdi->monitor_thread_info.log_mem[core_id].host_paddr,
			&bmdi->monitor_thread_info.log_mem[core_id].host_vaddr, false);
	if (ret) {
		pr_err("bm-sophon%d alloc arm9fw log buffer failed\n", bmdi->dev_index);
		return ret;
	}

	memset(bmdi->monitor_thread_info.log_mem[core_id].host_vaddr, 0,
			bmdi->monitor_thread_info.log_mem[core_id].host_size);

	// gp_reg_write_enh(bmdi, GP_REG_ARM9FW_LOG_RP, 0);
	bmdi->monitor_thread_info.log_mem[core_id].read_pos = 0;
	PR_TRACE("host size = 0x%x, device_addr = 0x%llx, device size = 0x%x\n",
		bmdi->monitor_thread_info.log_mem[core_id].host_size, bmdi->monitor_thread_info.log_mem[core_id].device_paddr,
		bmdi->monitor_thread_info.log_mem[core_id].device_size);

	if (core_id == 1) {
		gp_reg_write_enh(bmdi, GP_REG_FW1_LOG_WP, 0);
	} else {
		gp_reg_write_enh(bmdi, GP_REG_FW0_LOG_WP, 0);
	}

	return ret;
}

#ifndef SOC_MODE
void bm_i2c2_reset(struct bm_device_info *bmdi)
{
	u32 value = 0;
        struct bm_chip_attr *c_attr = &bmdi->c_attr;

	mutex_lock(&c_attr->attr_mutex);
	/* reset i2c2 by software */
	value = top_reg_read(bmdi, 0xc00);
	value &= ~(1 << 28);
	top_reg_write(bmdi, 0xc00 , value);
	mdelay(1);
	value = top_reg_read(bmdi, 0xc00);
	value |= 1 << 28;
	top_reg_write(bmdi, 0xc00 , value);
	mutex_unlock(&c_attr->attr_mutex);
}

void bm_i2c2_recovey(struct bm_device_info *bmdi) {
	u32 i2c_index = 0x2;
	u32 addr = i2c_reg_read(bmdi, i2c_index, 0x8);
	u32 intc_mask = i2c_reg_read(bmdi, i2c_index, 0x30);
	u32 speed = i2c_reg_read(bmdi, i2c_index, 0x0);
	u32 rx_tl = i2c_reg_read(bmdi, i2c_index, 0x38);
	u32 tx_tl = i2c_reg_read(bmdi, i2c_index, 0x3c);
	u32 fs_spklen = i2c_reg_read(bmdi, i2c_index, 0xa0);
	u32 hs_spklen =  i2c_reg_read(bmdi, i2c_index, 0xa4);

	bm_i2c2_reset(bmdi);

	i2c_reg_write(bmdi, i2c_index, 0x6c, 0);
	i2c_reg_write(bmdi, i2c_index, 0x8, addr);
	i2c_reg_write(bmdi, i2c_index, 0x30, intc_mask);
	i2c_reg_write(bmdi, i2c_index, 0x0, speed);
	i2c_reg_write(bmdi, i2c_index, 0x38, rx_tl);
	i2c_reg_write(bmdi, i2c_index, 0x3c, tx_tl);
	i2c_reg_write(bmdi, i2c_index, 0xa0, fs_spklen);
	i2c_reg_write(bmdi, i2c_index, 0xa4, hs_spklen);
	i2c_reg_write(bmdi, i2c_index, 0x6c, 1);
}

int is_i2c2_idle(struct bm_device_info *bmdi) {
	int i = 0x0;
	u32 i2c2_status = 0;
	u32 i2c_index = 0x2;
	for (i = 0; i < 300; i++) {
                i2c2_status = i2c_reg_read(bmdi, i2c_index, 0x70);
                i2c2_status = (i2c2_status >> 0x6) & 0x1;
                if (i2c2_status == 0x0)
                        return 1;
                udelay(100);
        }

	return 0;
}

int i2c2_disable(struct bm_device_info *bmdi) {
	int i2c_index = 0x2;
	bm_i2c2_reset(bmdi);
	i2c_reg_write(bmdi, i2c_index, 0x6c, 0);
	return 0;
}

int i2c2_deinit(struct bm_device_info *bmdi) {
	if (is_i2c2_idle(bmdi)) {
		i2c2_disable(bmdi);
	} else {
		i2c2_disable(bmdi); //force disbale
	}
	return 0;
}

int bm_i2c2_need_recovery(struct bm_device_info *bmdi) {
	u32 i2c2_status = 0;
	u32 i2c2_count_old = 0;
	u32 i2c2_count_new = 0;
	int i = 0;
	u32 i2c_index = 0x2;

	if(bmdi->cinfo.chip_id != BM_CHIP_ID_1684) {
		return 0;
	}

	i2c2_count_old = gp_reg_read_enh(bmdi, GP_REG_I2C2_IRQ_COUNT);

	for (i = 0; i < 300; i++) {
		i2c2_status = i2c_reg_read(bmdi, i2c_index, 0x70);
		i2c2_status = (i2c2_status >> 0x6) & 0x1;
		if (i2c2_status == 0x0)
			return 0;
		udelay(100);
	}

	i2c2_count_new = gp_reg_read_enh(bmdi, GP_REG_I2C2_IRQ_COUNT);

	if (i2c2_count_old == i2c2_count_new)
		return 1;
	else
		return 0;

}
#endif

void bm_dump_arm9fw_log(struct bm_device_info *bmdi, int count)
{
	int size = 0;
	long start=0;
	long end =0;
	int delt = 0;
	int core_id=0;

	if (bmdi->status_over_temp || bmdi->status_pcie || bmdi->status_sync_api) {
		msleep_interruptible(20);
		return;
	}

	start = jiffies;
	bm_npu_utilization_stat(bmdi);
	if(count % 3 == 0) {
		for (core_id=0; core_id<2; core_id++) {
			if (!bm_arm9fw_log_buffer_empty(bmdi, core_id)) {
				size = bm_get_arm9fw_log_from_device(bmdi, core_id);
				bm_print_arm9fw_log(bmdi, core_id);
				end  = jiffies;
				delt = jiffies_to_msecs(end-start);
				//PR_TRACE("dev_index=%d,bm_dump_arm9fw_log time is %d ms\n",bmdi->dev_index, delt);
				msleep_interruptible(((10-delt)>0)? 10-delt : 0);
			}
		}
	} else if (count % 10 == 0x0) {
#ifndef SOC_MODE
		if (bm_i2c2_need_recovery(bmdi)) {
			bm_i2c2_recovey(bmdi);
			pr_info("sophon%d recovery i2c2\n", bmdi->dev_index);
		}
#endif
		end  = jiffies;
		delt = jiffies_to_msecs(end-start);
		//PR_TRACE("dev_index=%d,bm_dump_arm9fw_log time is %d ms\n",bmdi->dev_index, delt);
		msleep_interruptible(((10-delt)>0)? 10-delt : 0);
	} else {
		msleep_interruptible(10);
		//PR_TRACE("buffer is empty\n");
	}
}

char *bmdrv_get_error_string(int error){
   int er = abs(error);
   switch(er){
        case EPERM:
            return "Operation not permitted";
        case ENOENT:
            return "No such file or directory";
        case ESRCH:
            return "No such process";
        case EINTR:
            return "Interrupted system call";
        case EIO:
            return "I/O error";
        case ENXIO:
            return "No such device or address";
        case E2BIG:
            return "Argument list too long";
        case ENOEXEC:
            return "Exec format error";
        case EBADF:
            return "Bad file number";
        case ECHILD:
            return "No child processes";
        case EAGAIN:
            return "Try again Or Operation would block";
        case ENOMEM:
            return "Out of memory";
        case EACCES:
            return "Permission denied";
        case EFAULT:
            return "Bad address";
        case ENOTBLK:
            return "Block device required";
        case EBUSY:
            return "Device or resource busy";
        case EEXIST:
            return "File exists";
        case EXDEV:
            return "Cross-device link";
        case ENODEV:
            return "No such device";
        case ENOTDIR:
            return "Not a directory";
        case EISDIR:
            return "Is a directory";
        case EINVAL:
            return "Invalid argument";
        case ENFILE:
            return "File table overflow";
        case EMFILE:
            return "Too many open files";
        case ENOTTY:
            return "Not a typewriter";
        case ETXTBSY:
            return "Text file busy";
        case EFBIG:
            return "File too large";
        case ENOSPC:
            return "No space left on device";
        case ESPIPE:
            return "Illegal seek";
        case EROFS:
            return "Read-only file system";
        case EMLINK:
            return "Too many links";
        case EPIPE:
            return "Broken pipe";
        case EDOM:
            return "Math argument out of domain of func";
        case ERANGE:
            return "Math result not representable";

        case EDEADLK:
            return "Resource deadlock would occur";
        case ENAMETOOLONG:
            return "File name too long";
        case ENOLCK:
            return "No record locks available";
        case ENOSYS:
            return "Invalid system call number";
        case ENOTEMPTY:
            return "Directory not empty";
        case ELOOP:
            return "Too many symbolic links encountered";
        case ENOMSG:
            return "No message of desired type";
        case EIDRM:
            return "Identifier removed";
        case ECHRNG:
            return "Channel number out of range";
        case EL2NSYNC:
            return "Level 2 not synchronized";
        case EL3HLT:
            return "Level 3 halted";
        case EL3RST:
            return "Level 3 reset";
        case ELNRNG:
            return "Link number out of range";
        case EUNATCH:
            return "Protocol driver not attached";
        case ENOCSI:
            return "No CSI structure available";
        case EL2HLT:
            return "Level 2 halted";
        case EBADE:
            return "Invalid exchange";
        case EBADR:
            return "Invalid request descriptor";
        case EXFULL:
            return "Exchange full";
        case ENOANO:
            return "No anode";
        case EBADRQC:
            return "Invalid request code";
        case EBADSLT:
            return "Invalid slot";
        case EBFONT:
            return "Bad font file format";
        case ENOSTR:
            return "Device not a stream";
        case ENODATA:
            return "No data available";
        case ETIME:
            return "Timer expired";
        case ENOSR:
            return "Out of streams resources";
        case ENONET:
            return "Machine is not on the network";
        case ENOPKG:
            return "Package not installed";
        case EREMOTE:
            return "Object is remote";
        case ENOLINK:
            return "Link has been severed";
        case EADV:
            return "Advertise error";
        case ESRMNT:
            return "Srmount error";
        case ECOMM:
            return "Communication error on send";
        case EPROTO:
            return "Protocol error";
        case EMULTIHOP:
            return "Multihop attempted";
        case EDOTDOT:
            return "RFS specific error";
        case EBADMSG:
            return "Not a data message";
        case EOVERFLOW:
            return "Value too large for defined data type";
        case ENOTUNIQ:
            return "Name not unique on network";
        case EBADFD:
            return "File descriptor in bad state";
        case EREMCHG:
            return "Remote address changed";
        case ELIBACC:
            return "Can not access a needed shared library";
        case ELIBBAD:
            return "Accessing a corrupted shared library";
        case ELIBSCN:
            return ".lib section in a.out corrupted";
        case ELIBMAX:
            return "Attempting to link in too many shared libraries";
        case ELIBEXEC:
            return "Cannot exec a shared library directly";
        case EILSEQ:
            return "Illegal byte sequence";
        case ERESTART:
            return "Interrupted system call should be restarted";
        case ESTRPIPE:
            return "Streams pipe error";
        case EUSERS:
            return "Too many users";
        case ENOTSOCK:
            return "Socket operation on non-socket";
        case EDESTADDRREQ:
            return "Destination address required";
        case EMSGSIZE:
            return "Message too long";
        case EPROTOTYPE:
            return "Protocol wrong type for socket";
        case ENOPROTOOPT:
            return "Protocol not available";
        case EPROTONOSUPPORT:
            return "Protocol not supported";
        case ESOCKTNOSUPPORT:
            return "Socket type not supported";
        case EOPNOTSUPP:
            return "Operation not supported on transport endpoint";
        case EPFNOSUPPORT:
            return "Protocol family not supported";
        case EAFNOSUPPORT:
            return "Address family not supported by protocol";
        case EADDRINUSE:
            return "Address already in use";
        case EADDRNOTAVAIL:
            return "Cannot assign requested address";
        case ENETDOWN:
            return "Network is down";
        case ENETUNREACH:
            return "Network is unreachable";
        case ENETRESET:
            return "Network dropped connection because of reset";
        case ECONNABORTED:
            return "Software caused connection abort";
        case ECONNRESET:
            return "Connection reset by peer";
        case ENOBUFS:
            return "No buffer space available";
        case EISCONN:
            return "Transport endpoint is already connected";
        case ENOTCONN:
            return "Transport endpoint is not connected";
        case ESHUTDOWN:
            return "Cannot send after transport endpoint shutdown";
        case ETOOMANYREFS:
            return "Too many references: cannot splice";
        case ETIMEDOUT:
            return "Connection timed out";
        case ECONNREFUSED:
            return "Connection refused";
        case EHOSTDOWN:
            return "Host is down";
        case EHOSTUNREACH:
            return "No route to host";
        case EALREADY:
            return "Operation already in progress";
        case EINPROGRESS:
            return "Operation now in progress";
        case ESTALE:
            return "Stale file handle";
        case EUCLEAN:
            return "Structure needs cleaning";
        case ENOTNAM:
            return "Not a XENIX named type file";
        case ENAVAIL:
            return "No XENIX semaphores available";
        case EISNAM:
            return "Is a named type file";
        case EREMOTEIO:
            return "Remote I/O error";
        case EDQUOT:
            return "Quota exceeded";
        case ENOMEDIUM:
            return "No medium found";
        case EMEDIUMTYPE:
            return "Wrong medium type";
        case ECANCELED:
            return "Operation Canceled";
        case ENOKEY:
            return "Required key not available";
        case EKEYREVOKED:
            return "Key has been revoked";
        case EKEYREJECTED:
            return "Key was rejected by service";
        case EOWNERDEAD:
            return "Owner died";
        case ENOTRECOVERABLE:
            return "State not recoverable";
        case ERFKILL:
            return "Operation not possible due to RF-kill";
        case EHWPOISON:
            return "Memory page has hardware error";
    }
    return "Unknown Error Dash!";
}
