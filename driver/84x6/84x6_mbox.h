#ifndef __84X6_MBOX_H__
#define __84X6_MBOX_H__

#include "bm_common.h"
#include <linux/types.h>

int bmdev_mbox_ready(void);
int bmdev_mbox_submit(struct bm_device_info *bmdi, int hwq_idx, u32 phy_offset,
		      u32 block_num, u32 group_num, int core_start, int core_num,
		      u64 *info_out);
void bmdev_mbox_start(struct bm_device_info *bmdi);
void bmdev_mbox_stop(void);

#endif
