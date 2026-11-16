#ifndef __84X6_DEBUG_H__
#define __84X6_DEBUG_H__
#include "bm_common.h"
#include <linux/types.h>

#define TPU_USING_FLAG 0xa5a5

void bmdev_test_proc_exit(struct bm_device_info *bmdi);

int bmdev_test_proc_init(struct bm_device_info *bmdi);

void bmdev_set_scaler_log_low(struct bm_device_info *bmdi);
int bmdev_scaler_log_init(struct bm_device_info *bmdi);

void bmdev_scaler_log_deinit(struct bm_device_info *bmdi);

#define MBOX_DEPTH 16
#define SHM_VERSION_BUFFER_SIZE 128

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

struct shared_scaler_info *bmdev_scaler_info(int core_id);

u32 bmdev_get_scaler_using_flag(int core_id);

void bmdev_kernel_fifo_record(struct bm_device_info *bmdi, u32 api_id, u32 api_seq,
                              int hwq_idx, u32 hwq_packet, u64 outbox_packet,
                              bool is_outbox);

#endif
