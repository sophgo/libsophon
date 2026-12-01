#ifndef __84X6_DEBUG_H__
#define __84X6_DEBUG_H__
#include "bm_common.h"
#include <linux/types.h>
#include <linux/mutex.h>

#define TPU_USING_FLAG 0xa5a5

void bmdev_test_proc_exit(struct bm_device_info *bmdi);

int bmdev_test_proc_init(struct bm_device_info *bmdi);

void bmdev_set_scaler_log_low(struct bm_device_info *bmdi);
int bmdev_scaler_log_init(struct bm_device_info *bmdi);

void bmdev_scaler_log_deinit(struct bm_device_info *bmdi);

#define MBOX_DEPTH 16
#define SHM_VERSION_BUFFER_SIZE 128
#define NUM_CORES 4
#define KERNEL_FIFO_RECORD_COUNT 64

struct shared_scaler_info {
	volatile uint32_t log_enable;
	volatile uint32_t write_index;
	volatile uint32_t read_index;
	volatile uint32_t buffer_size;
	volatile uint32_t core_id;
	volatile uint32_t recvmsg_cnt;
	volatile uint32_t procmsg_cnt;
	volatile uint32_t running_flag;
	volatile uint32_t using_flag;
	volatile uint32_t debug_run_cnt;
	volatile uint32_t cur_api_id;
	volatile uint32_t cur_packet_addr;
	volatile uint32_t cur_group_idx;
	volatile uint32_t cur_start_core_idx;
	volatile uint32_t cur_group_num;
	volatile uint32_t cur_block_num;
	volatile uint32_t cur_api_result;
	volatile uint64_t timestamp;
	volatile uint32_t seq_num;
	volatile uint32_t dropped_logs;
	volatile uint32_t mbox_seq;
	volatile uint32_t mbox_ack;
	volatile uint32_t mbox_rsvd0;
	volatile uint32_t mbox_rsvd1;
	volatile uint64_t mbox_info;
	volatile uint64_t mbox_slot[MBOX_DEPTH];
	char version_buffer[SHM_VERSION_BUFFER_SIZE];
	char buffer[0];
};

struct task_struct;

struct shared_scaler_info *bmdev_scaler_info_for(struct bm_device_info *bmdi,
						 int core_id);

struct core_log_reader {
	struct shared_scaler_info *buffer;
	void __iomem *vaddr;
	struct task_struct *thread;
	bool active;
	uint32_t last_read_idx;
	uint32_t total_logs;
	uint32_t dropped_logs;
	char thread_name[32];
	uint64_t last_timestamp;
	struct bm_device_info *bmdi;
	int core_id;
};

struct global_thread_info {
	struct task_struct *thread;
	bool running;
	unsigned long wakeup_count;
	struct bm_device_info *bmdi;
};

struct kernel_fifo_record {
	u64 jiffies;
	u32 seq;
	u32 api_id;
	u32 api_seq;
	u8 hwq_idx;
	u8 is_outbox;
	u8 tsh_mode;
	u8 reserved;
	u32 packet_addr;
	u32 group_num;
	u32 block_num;
	u32 group_idx;
	u32 start_core_idx;
	u32 send_core_num;
	u32 phase;
	u32 hwq_packet;
	u64 outbox_packet;
};

/* Per-chip debug state: scaler log readers, global-test thread, kernel FIFO
 * history and shmpacket offset.  One instance per struct bm_device_info. */
struct bm84x6_debug_ctx {
	struct core_log_reader cores[NUM_CORES];
	struct global_thread_info test_thread;
	struct mutex thread_mutex;
	struct kernel_fifo_record fifo_ring[KERNEL_FIFO_RECORD_COUNT];
	u32 fifo_head;
	u32 fifo_total;
	spinlock_t fifo_lock;
	int shmpacket_offset;
	u32 global_log_count;
};

struct shared_scaler_info *bmdev_scaler_info(struct bm_device_info *bmdi,
					     int core_id);

u32 bmdev_get_scaler_using_flag(struct bm_device_info *bmdi, int core_id);

/* PCIe boot handshake: reset the per-core C906 mailbox state (running flag
 * and mbox queue) through the BAR1 scaler window.  Called before
 * bm84x6_tpufifo_enable() releases the firmware and again before each core
 * is released from reset, so a value left over from the previous firmware
 * load cannot be mistaken for a ready app.  No-op on SoC, where the host
 * ioremaps its own scaler buffers and keeps the old behaviour. */
void bm84x6_scaler_info_reset_mbox(struct bm_device_info *bmdi, int core_id);

void bmdev_kernel_fifo_record(struct bm_device_info *bmdi, u32 api_id, u32 api_seq,
                              int hwq_idx, u32 hwq_packet, u64 outbox_packet,
                              bool is_outbox);

#endif
