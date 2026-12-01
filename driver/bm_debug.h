#ifndef __BM_DEBUG_H__
#define __BM_DEBUG_H__
#include <linux/kthread.h>
#include <linux/version.h>

int bmdrv_proc_init(void);
void bmdrv_proc_deinit(void);
int bm_jpeg_dump_bitstream_enabled(void);
int bmdrv_proc_file_init(struct bm_device_info *bmdi);
void bmdrv_proc_file_deinit(struct bm_device_info *bmdi);
int bm_arm9fw_log_init(struct bm_device_info *bmdi, int core_id);
void bm_dump_arm9fw_log(struct bm_device_info *bmdi, int core_id);
char *bmdrv_get_error_string(int error);
int i2c2_deinit(struct bm_device_info *bmdi);
#ifdef SOC_MODE
int save_msgfifo_alternate_files_simple(struct bm_device_info *bmdi,
                                             bm_kapi_header_t *api_header_p,
                                             bm_api_t *bm_api_p,
                                             bm_kapi_opt_header_t *api_opt_header_p,
                                             bool api_from_userspace);
extern uint32_t tpu_dump_msg;
void add_tpu_soc_proc(struct platform_device *pdev, struct bm_device_info *bmdi);
#endif
struct bm_arm9fw_log_mem {
	void *host_vaddr;
	u64 host_paddr;
	u32 host_size;
	u64 device_paddr;
	u32 device_size;
	u32 read_pos;
	u32 read_size;
};

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
#define BM_PROC_OWNER(_val)     /* proc_ops has no .owner field */
#define BM_PROC_OPEN     .proc_open
#define BM_PROC_READ     .proc_read
#define BM_PROC_WRITE    .proc_write
#define BM_PROC_LLSEEK   .proc_lseek
#define BM_PROC_RELEASE  .proc_release
#define BM_PROC_FILE_OPS  proc_ops
#else
#define BM_PROC_OWNER(_val)     .owner = _val,
#define BM_PROC_OPEN     .open
#define BM_PROC_READ     .read
#define BM_PROC_WRITE    .write
#define BM_PROC_LLSEEK   .llseek
#define BM_PROC_RELEASE  .release
#define BM_PROC_FILE_OPS file_operations
#endif

#endif
