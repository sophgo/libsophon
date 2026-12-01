#ifndef _BM_CARD_H_
#define _BM_CARD_H_
#include <linux/types.h>

struct proc_dir_entry;

#ifndef SOC_MODE
#define BM_MAX_CARD_NUM	                32
#define BM_MAX_CHIP_NUM_PER_CARD	8
#define BM_MAX_CHIP_NUM                 128
#else
#define BM_MAX_CARD_NUM	                1
#define BM_MAX_CHIP_NUM_PER_CARD	1
#define BM_MAX_CHIP_NUM                 1
#endif
#define BM_MAX_CORE_NUM			2
#define BM_MAX_HWQ_NUM			8



struct bm_card {
	int card_index;
	int chip_num;
	int running_chip_num;
	int dev_start_index;
	int board_power;
	int fan_speed;
	int atx12v_curr;
	int board_max_power;
	int cdma_max_payload;
	char sn[18];
	u8 chip0_hw_version;	/* occupies the padding before vfs_db */
	void *vfs_db;
	struct bm_device_info *sc5p_mcu_bmdi;
	struct bm_device_info *card_bmdi[BM_MAX_CHIP_NUM_PER_CARD];
	struct bm_device_info *first_probe_bmdi;
	struct proc_dir_entry *card_proc_dir;
};

int bmdrv_card_init(struct bm_device_info *bmdi);
int bmdrv_card_deinit(struct bm_device_info *bmdi);
int bmdrv_card_live_chip_num(struct bm_card *bmcd);
void bmdrv_card_proc_deinit(struct bm_card *bmcd);
int bm_get_available_card_index(void);
int bm_get_card_num_from_system(void);
int bm_get_chip_num_from_system(void);
int bm_get_card_info(struct bm_card *bmcd);
struct bm_card *bmdrv_card_get_bm_card(struct bm_device_info *bmdi);
struct bm_device_info *bmdrv_get_bmdi_by_devid(int dev_index);
#endif
