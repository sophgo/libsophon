#ifndef __84X6_MBOX_H__
#define __84X6_MBOX_H__

#include "bm_common.h"
#include "84x6_task.h"
#include <linux/types.h>
#include <linux/seq_file.h>
#include <linux/mutex.h>

#define MBOX_CORE_NUM 4
#define MBOX_Q 64

/* Consecutive timed-out jobs after which the transport is degraded. */
#define MBOX_FAIL_THRESHOLD 16

struct mbox_job {
	u32 seq[MBOX_CORE_NUM];
	u32 phy_offset;
	u32 block_num;
	u8 start;
	u8 ncores;
	u8 group_idx;
	u8 group_num;
	u8 finished;
	u8 started;
	u8 win_lo;
	u8 win_hi;
	pid_t tid;
	unsigned long posted;
};

/* Per-chip mailbox state.  One instance per struct bm_device_info, stored in
 * bmdi->bm84x6_mbox so that every 84x6 chip has its own thread, IRQ, queues
 * and round-robin cursor.  The PCIe transport fields (INTC line, start and
 * degrade state) live here as well so SoC and PCIe share the same design. */
struct bm84x6_mbox_ctx {
	struct task_struct *thread;
	struct mutex start_lock;	/* serializes start/retry */
	int irq;			/* SoC virq */
	int submodule_irq;		/* PCIe INTC bit, -1 when unused */
	int started;
	int degraded;
	int deferred;			/* a start attempt bailed out early */
	unsigned int fails;		/* consecutive timed-out jobs */
	unsigned int irqs;		/* PCIe INTC dispatches */
	struct bm_device_info *bmdi;
	spinlock_t lock;
	struct mbox_job q[NUM_HWQS][MBOX_Q];
	unsigned int h[NUM_HWQS];
	unsigned int t[NUM_HWQS];
	unsigned int n[NUM_HWQS];
	unsigned int rr;
};

int bmdev_mbox_ready(struct bm_device_info *bmdi);
int bmdev_mbox_submit(struct bm_device_info *bmdi, int hwq_idx, u32 phy_offset,
		      u32 block_num, u32 group_num, int core_start, int core_num,
		      pid_t tid, u64 *info_out);
void bmdev_mbox_start(struct bm_device_info *bmdi);
void bmdev_mbox_stop(struct bm_device_info *bmdi);
void bmdev_mbox_show(struct seq_file *s, struct bm_device_info *bmdi);

#endif
