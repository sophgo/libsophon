#include "backend/launcher.hpp"
#include "bmlib_runtime.h"
#include "bmruntime.h"
#include <iostream>
#include "string.h"

namespace bmruntime {
extern "C" bm_status_t tpu_kernel_launch_from_multi_cores(
  bm_handle_t handle,
  tpu_kernel_function_t function,
  void *args,
  size_t size,
  int group_num,
  int block_num) BMRT_WEAK;

#ifdef _WIN32
// Windows/MSVC has no weak symbols: provide a stub so linking succeeds.
// Behaves like the "feature not available" fallback used on Linux.
extern "C" bm_status_t tpu_kernel_launch_from_multi_cores(
  bm_handle_t, tpu_kernel_function_t, void *, size_t, int, int) {
  return BM_ERR_NOFEATURE;
}
#endif

void Launcher_CV84X6::fill_api_info(const tpu_net_info_t &net_info,
                                      api_info_t &api_info) {
  BMRT_ASSERT_INFO(net_info.neuron_start_addr.size() == 1,
                   "only support one neuron addr");
  const std::vector<tpu_tensor_info_t> &input_info = net_info.input_info;
  const std::vector<tpu_tensor_info_t> &output_info = net_info.output_info;
  // A/B 开关：只有走核心绑定路径的包才会多写一个 neuron_size word，因此同一份
  // libbmrt.so 与板上的原厂固件（legacy 布局）也能兼容。
  // 这里按每次 launch 决定：单子网 stage 走核心绑定；多子网 stage 每个 host
  // 线程租一块 neuron，必须保持 legacy 布局。
  const bool core_fixed = net_info.core_fixed_neuron;
  api_info.api_data.resize(net_info.core_commands.size());

  // Check kernel_func_ids for dynamic loading support
  bool use_dynamic_loading = (net_info.kernel_func_ids.size() > 0);
  if (use_dynamic_loading) {
    BMRT_ASSERT_INFO(net_info.core_list.size() == net_info.kernel_func_ids.size(),
                     "core_num=%d, kernel_func_ids.size()=%d",
                     net_info.core_list.size(), net_info.kernel_func_ids.size());
  }
  for (size_t core_idx = 0; core_idx < net_info.core_list.size(); core_idx++) {
    const std::vector<tpu_cmd_info_t> &cmd_info =
        net_info.core_commands[core_idx].cmd_info;

    u32 api_buffer_size =
        sizeof(int) +                                            // input numbers
        (input_info.size() * (sizeof(u64) * 2 + sizeof(u32))) +  // in_numbers * (input ddr + middle ddr + tensor_size)
        sizeof(int) +                                            // output numbers
        (output_info.size() * (sizeof(u64) * 2 + sizeof(u32))) + // out_numbers * (output ddr + middle ddr + tensor_size)
        sizeof(u64) * 2 +                                        // bdc_cmd_addr + gdma_cmd_addr
        sizeof(int) +                                            // cmd_group_nums (cmd_info.size())
        (sizeof(int) * 2 + sizeof(u32) * 2) * cmd_info.size() +  // (bdc_cmd_num+gdma_cmd_num + bdc_cmd_byte_size + gdma_cmd_byte_size) * cmd_group_nums
        (core_fixed ? 5 : 4) * sizeof(u64) +                     // coeff + neuron [+ neuron_size] + io_start + io_mem_offset
        sizeof(u32) +                                            // cdma_port_num
        2 * 12;                                                  // 2 cdma descs, 12B each (packed sg_api_cmd_descriptor: u32 num @0 + u64 addr @4), MAX_CDMA_NUM=2
    // Use dynamic kernel function ID if available, otherwise fallback to static API ID
    if (use_dynamic_loading) {
      api_info.api_id.push_back(net_info.kernel_func_ids[core_idx]);
    } else {
      api_info.api_id.push_back(BM_API_ID_MULTI_FULLNET);
    }

    api_info.api_data[core_idx].assign(api_buffer_size, 0);
    api_info.input_addr_offset.assign(input_info.size(), 0);
    api_info.output_addr_offset.assign(output_info.size(), 0);

    const auto &tag = m_addr_layout.tag;
    void *p_api = api_info.api_data[core_idx].data();
    // input global offset process
    *(int *)p_api = input_info.size();
    p_api = (int *)p_api + 1;
    for (size_t i = 0; i < input_info.size(); ++i) {
      const auto &info = input_info.at(i);
      api_info.input_addr_offset.at(i) =
          (uint8_t *)p_api - (uint8_t *)(api_info.api_data.data());
      *(u64 *)p_api = info.user_global_addr;
      p_api = (u64 *)p_api + 1;
      if (core_idx > 0 && ((info.compiled_global_addr >> tag.start) & tag.mask) == 0) {
        /// If the bmodel use multi core, we only move the user's input data to
        /// compiled ddr once.
        *(u64 *)p_api = info.user_global_addr;
      } else {
        *(u64 *)p_api = info.compiled_global_addr;
      }
      p_api = (u64 *)p_api + 1;
      *(u32 *)p_api = bmrt_data_type_size((bm_data_type_t)info.dtype) *
                      (info.n * info.c * info.h * info.w);
      p_api = (u32 *)p_api + 1;
    }

    // output global offset process
    *(int *)p_api = output_info.size();
    p_api = (int *)p_api + 1;
    for (size_t i = 0; i < output_info.size(); ++i) {
      const auto &info = output_info.at(i);
      api_info.output_addr_offset.at(i) =
          (uint8_t *)p_api - (uint8_t *)(api_info.api_data.data());
      *(u64 *)p_api = info.user_global_addr;
      p_api = (u64 *)p_api + 1;
      if (core_idx > 0 && ((info.compiled_global_addr >> tag.start) & tag.mask) == 0) {
        /// If the bmodel use multi core, we only move the user's input data to
        /// compiled ddr once.
        *(u64 *)p_api = info.user_global_addr;
      } else {
        *(u64 *)p_api = info.compiled_global_addr;
      }
      p_api = (u64 *)p_api + 1;
      *(u32 *)p_api = bmrt_data_type_size((bm_data_type_t)info.dtype) *
                      (info.n * info.c * info.h * info.w);
      p_api = (u32 *)p_api + 1;
    }

    // memcpy cmd offset and num
    *(u64 *)p_api = net_info.core_commands[core_idx].bdc_cmd_addr;
    p_api = (u64 *)p_api + 1;
    *(u64 *)p_api = net_info.core_commands[core_idx].gdma_cmd_addr;
    p_api = (u64 *)p_api + 1;
    *(int *)p_api = cmd_info.size();
    p_api = (int *)p_api + 1;
    for (size_t i = 0; i < cmd_info.size(); i++) {
      const tpu_cmd_info_t info = cmd_info.at(i);
      *(int *)p_api = info.bdc_cmd_num;
      p_api = (int *)p_api + 1;
      *(int *)p_api = info.gdma_cmd_num;
      p_api = (int *)p_api + 1;
      *(u32 *)p_api = info.bdc_cmd_byte_size;
      p_api = (u32 *)p_api + 1;
      *(u32 *)p_api = info.gdma_cmd_byte_size;
      p_api = (u32 *)p_api + 1;
    }

    *((u64 *)p_api) = net_info.coeff_start_addr;
    p_api = ((u64 *)p_api) + 1;
    *((u64 *)p_api) = net_info.neuron_start_addr[0];
    p_api = ((u64 *)p_api) + 1;
    // 核心绑定：这里只传“一个槽”的大小；固件自己算
    // base + 槽号 * neuron_size（槽号 = CORE_ID / 起始核），不需要每核地址数组。
    if (core_fixed) {
      *((u64 *)p_api) = net_info.neuron_size.empty() ? 0 : net_info.neuron_size[0];
      p_api = ((u64 *)p_api) + 1;
    }
    *(u64 *)p_api = net_info.io_start_addr;
    p_api = (u64 *)p_api + 1;
    *(u64 *)p_api = net_info.io_mem_offset;
    p_api = (u64 *)p_api + 1;

    u32 cdma_port_num = 0;
    for (int i = 0; i < 2; ++i) {
      if (net_info.core_commands[core_idx].cdma_cmd_addrs[i] != 0) {
        cdma_port_num++;
      }
    }
    *(u32 *)p_api = cdma_port_num;
    p_api = (u8 *)p_api + 4;
    for (int i = 0; i < 2; ++i) {
      u32 num = net_info.core_commands[core_idx].cdma_cmd_nums[i];
      u64 addr = net_info.core_commands[core_idx].cdma_cmd_addrs[i];
      *(u32 *)p_api = num;
      p_api = (u8 *)p_api + 4;
      *(u64 *)p_api = addr;
      p_api = (u8 *)p_api + 8;
    }
  }

  BMRT_LOG_RUN(DEBUG, {
    for (size_t i = 0; i < input_info.size(); ++i) {
      const auto &info = input_info.at(i);
      auto byte_size = bmrt_data_type_size((bm_data_type_t)info.dtype) *
                       (info.n * info.c * info.h * info.w);
      BMRT_LOG(DEBUG,
               "in[%d] user_addr=0x%llx, cmd_addr=0x%llx, shape=[%d, %d, %d, "
               "%d], dtype=%s, byte_size=%d",
               i, info.user_global_addr, info.compiled_global_addr, info.n,
               info.c, info.h, info.w,
               dtype_to_string((bm_data_type_t)info.dtype), byte_size);
    }
    for (size_t i = 0; i < output_info.size(); ++i) {
      const auto &info = output_info.at(i);
      auto byte_size = bmrt_data_type_size((bm_data_type_t)info.dtype) *
                       (info.n * info.c * info.h * info.w);
      BMRT_LOG(DEBUG,
               "out[%d] user_addr=0x%llx, cmd_addr=0x%llx, shape=[%d, %d, %d, "
               "%d], dtype=%s, byte_size=%d",
               i, info.user_global_addr, info.compiled_global_addr, info.n,
               info.c, info.h, info.w,
               dtype_to_string((bm_data_type_t)info.dtype), byte_size);
    }
    for (size_t core_idx = 0; core_idx < net_info.core_list.size();
         core_idx++) {
      BMRT_LOG(DEBUG, "core[%d], tiu_cmd_addr=0x%llx, gdma_cmd_addr=0x%llx",
               core_idx, net_info.core_commands[core_idx].bdc_cmd_addr,
               net_info.core_commands[core_idx].gdma_cmd_addr);
    }
    BMRT_LOG(DEBUG,
             "coeff_addr=0x%llx, neuron_addr=0x%llx",
             net_info.coeff_start_addr, net_info.neuron_start_addr[0]);
  });
}


bm_status_t Launcher_CV84X6::static_subnet(
    bm_handle_t handle, const tpu_net_info_t &net_info) {
  BMRT_ASSERT_INFO(handle, "handle shouldn't be NULL\n");

  api_info_t api_info;
  fill_api_info(net_info, api_info);

  size_t block_num = net_info.core_list.size();
  size_t total_size = 0;
  std::vector<u32> block_sizes(block_num);

  for (size_t core_idx = 0; core_idx < block_num; core_idx++) {
    block_sizes[core_idx] = (u32)api_info.api_data[core_idx].size();
    total_size += block_sizes[core_idx];
  }

  // unit test for multi-group
  const char *enable_dp = getenv("BMRT_DP_NUM");
  int dp_num = 1;
  if (enable_dp) {
    dp_num = std::stoi(enable_dp);
  }

  std::vector<u8> merged_api_data(total_size * dp_num, 0);
  u8* p_merged = merged_api_data.data();

  for (size_t core_idx = 0; core_idx < block_num; core_idx++) {
    memcpy(p_merged, api_info.api_data[core_idx].data(), block_sizes[core_idx]);
    p_merged += block_sizes[core_idx];
  }

  if (enable_dp) {
    auto fix_io = [&net_info](std::vector<tpu_tensor_info_t> &io_infos,
                              tpu_net_info_t &group_net) {
      for (size_t k = 0; k < io_infos.size(); k++) {
        auto &info = io_infos.at(k);
        if (((info.compiled_global_addr >> 40) & 0x1f) == 0) {
          uint64_t offset =
              info.compiled_global_addr - net_info.neuron_start_addr[0];
          info.compiled_global_addr = group_net.neuron_start_addr[0] + offset;
        }
      }
    };

    uint64_t neuron_size_per_dp = net_info.neuron_size[0] / dp_num;
    for (int i = 1; i < dp_num; i++) {
      api_info_t group_api;
      tpu_net_info_t group_net = net_info;
      // fix neuron addr
      group_net.neuron_start_addr[0] =
          net_info.neuron_start_addr[0] + i * neuron_size_per_dp;
      // fix io addr
      fix_io(group_net.input_info, group_net);
      fix_io(group_net.output_info, group_net);
      fill_api_info(group_net, group_api);
      for (size_t core_idx = 0; core_idx < block_num; core_idx++) {
        memcpy(p_merged, group_api.api_data[core_idx].data(),
               group_api.api_data[core_idx].size());
        p_merged += group_api.api_data[core_idx].size();
      }
    }
  }

  int group_num = dp_num;
  bm_status_t status;
  if (tpu_kernel_launch_from_multi_cores) {
    status = tpu_kernel_launch_from_multi_cores(
        handle,
        (bm_api_id_t)api_info.api_id[0],
        merged_api_data.data(),
        merged_api_data.size(),
        group_num,
        (int)block_num);
  } else {
    status = BM_ERR_NOFEATURE;
    BMRT_LOG(WRONG, "tpu_kernel_launch_from_multi_cores not found, api id:%d, status:%d",
             api_info.api_id[0], status);
  }
  if (BM_SUCCESS != status) {
    BMRT_LOG(WRONG, "tpu_kernel_launch_from_multi_cores failed, api id:%d, status:%d",
             api_info.api_id[0], status);
  }

  return status;
}

bm_status_t Launcher_CV84X6::dynamic_subnet(
    bm_handle_t handle, const tpu_dynamic_net_info_t &net_info)
{
  const auto &inputs = net_info.inputs;
  const auto &outputs = net_info.outputs;
  const bool get_output_shape = true;
  BMRT_ASSERT_INFO(handle, "handle shouldn't be NULL\n");
  BMRT_ASSERT_INFO(net_info.ctx_mem_borders.size() == net_info.ctx_mem_offsets.size(),
                   "ctx borders and offset should have same size");

  size_t ctx_num = net_info.ctx_mem_borders.size();
  u32 api_buffer_size =
      sizeof(u64) + sizeof(u32) + // compiled_ir addr, length
                                  // input num
      sizeof(u32) +
      //           input_addr    dtype_dims        dim_shape elem_num
      inputs.size() * (sizeof(u64) + sizeof(int) + sizeof(int) * BM_MAX_DIMS_NUM +
                   sizeof(int)) +
      // output num
      sizeof(u32) +
      //           output_addr
      outputs.size() * sizeof(u64) +
      // get_output_shape, global_shape_mem_addr, apd_ctx_start, (ctx_num,
      // apd_ctx_mem_borders, apd_ctx_mem_offset),
      sizeof(u32) + sizeof(u64) + sizeof(u64) +
      (sizeof(u32) + sizeof(u64) * ctx_num * 2) +
      // apd_coeff_mem_offset, apd_io_start, apd_io_mem_offset
      sizeof(u64) + sizeof(u64) + sizeof(u64);

  if (api_buffer_size > MAX_API_MSG_SIZE) {
    // decrease the api buffer size
    for (u32 i = 0; i < inputs.size(); ++i) {
      u32 cur_dim = inputs[i].dim;
      api_buffer_size -= (BM_MAX_DIMS_NUM - cur_dim) * sizeof(int);
    }
  }

  u8 *api_buffer = new u8[api_buffer_size]();

  void *p_api = api_buffer;
  // compiled ir information
  *(u64 *)p_api = net_info.ir_addr;
  p_api = (u64 *)p_api + 1;
  *(u32 *)p_api = net_info.ir_word_num;
  p_api = (u32 *)p_api + 1;

  // input information
  *(u32 *)p_api = inputs.size();
  p_api = (u32 *)p_api + 1;

  for (u32 i = 0; i < inputs.size(); ++i) {
    *(u64 *)p_api = inputs[i].addr;
    p_api = (u64 *)p_api + 1;

    *(u32 *)p_api = inputs[i].packed;
    p_api = (u32 *)p_api + 1;
    u32 cur_dim = inputs[i].dim;
    for (u32 j = 0; j < cur_dim; j++) {
      *(u32 *)p_api = inputs[i].shape[j];
      p_api = (u32 *)p_api + 1;
    }
    *(u32 *)p_api = inputs[i].elem_num;
    p_api = (u32 *)p_api + 1;
  }
  // output information
  *(u32 *)p_api = outputs.size();
  p_api = (u32 *)p_api + 1;

  for (u32 i = 0; i < outputs.size(); ++i) {
    *(u64 *)p_api = outputs[i].addr;
    p_api = (u64 *)p_api + 1;
  }
  // output shape info related
  *(u32 *)p_api = (u32)get_output_shape;
  p_api = (u32 *)p_api + 1;
  *(u64 *)p_api = net_info.output_shape_addr;
  p_api = (u64 *)p_api + 1;

  // The memory address in cmd gdma need to be offset when append context,here
  // is the offset value.
  *(u64 *)p_api = net_info.ctx_start_addr;
  p_api = (u64 *)p_api + 1;

  *(u32 *)p_api = ctx_num;
  p_api = (u32 *)p_api + 1;

  for (size_t i = 0; i < ctx_num; ++i) {
    *(u64 *)p_api = net_info.ctx_mem_borders[i];
    p_api = (u64 *)p_api + 1;
  }
  for (size_t i = 0; i < ctx_num; ++i) {
    *(u64 *)p_api = net_info.ctx_mem_offsets[i];
    p_api = (u64 *)p_api + 1;
  }

  *(u64 *)p_api = net_info.coeff_offset_addr;
  p_api = (u64 *)p_api + 1;

  *(u64 *)p_api = net_info.io_start_addr;
  p_api = (u64 *)p_api + 1;
  *(u64 *)p_api = net_info.io_mem_offset;
  p_api = (u64 *)p_api + 1;

  // merge api data for tpu_kernel_launch_from_multi_cores (single core/group for dynamic)
  size_t block_num = net_info.core_ids.size();
  int group_num = 1;
  std::vector<u8> merged_api_data(api_buffer_size * block_num, 0);
  u8 *p_merged = merged_api_data.data();
  for (size_t core_idx = 0; core_idx < block_num; core_idx++) {
    memcpy(p_merged, api_buffer, api_buffer_size);
    p_merged += api_buffer_size;
  }

  bm_api_id_t api_id = (bm_api_id_t)net_info.kernel_func_ids[0];

  bm_status_t status;
  if (tpu_kernel_launch_from_multi_cores) {
    status = tpu_kernel_launch_from_multi_cores(
        handle,
        api_id,
        merged_api_data.data(),
        merged_api_data.size(),
        group_num,
        (int)block_num);
    if (BM_SUCCESS != status) {
      BMRT_LOG(WRONG, "tpu_kernel_launch_from_multi_cores failed, api id:%d, status:%d",
               api_id, status);
    }
  } else {
    status = BM_ERR_NOFEATURE;
    BMRT_LOG(WRONG, "tpu_kernel_launch_from_multi_cores not found, api id:%d, status:%d",
             api_id, status);
  }

  delete[] api_buffer;
  return status;
}

bm_status_t
Launcher_CV84X6::_bmdnn_set_profile_enable_(bm_handle_t handle,
                                              tpu_kernel_function_t func_id,
                                              unsigned int enable_bits) {
  BMRT_ASSERT_INFO(handle, "handle shouldn't be NULL\n");
  // Broadcast once to all 4 cores via tpu_kernel_launch_from_multi_cores
  // (mirrors tpuv7 setProfile: tpuRtKernelLaunchAsync(...,1,mCoreNum,...)).
  u32 profile_enable = enable_bits;
  bm_status_t status = tpu_kernel_launch_from_multi_cores(
      handle, func_id, (u8 *)&profile_enable, sizeof(u32), 1, 4);
  if (BM_SUCCESS != status) {
    BMRT_LOG(WRONG, "launch kernel failed: func id:%d, status:%d",
             func_id, status);
  }
  return status;
}

bm_status_t Launcher_CV84X6::_bmdnn_get_profile_data_(
    bm_handle_t handle, int core, tpu_kernel_function_t func_id,
    unsigned long long output_global_addr, unsigned int output_max_size,
    unsigned int byte_offset,
    unsigned int data_category // 0: profile time records, 1: extra data
) {
  // On 84x6 tpu_kernel_launch_async_from_core hardcodes a 1,4 broadcast
  // (ignores `core`), so all 4 cores run sg_api_get_profile_data.  The firmware
  // self-indexes by CORE_ID (each core writes to output + CORE_ID*output_size),
  // so one broadcast collects all cores' slices.  Sync every physical core.
  (void)core; // ignored on 84x6; kept for ABI compatibility
  BMRT_ASSERT_INFO(handle, "handle shouldn't be NULL\n");
#pragma pack(1)
  struct {
    u64 arm_reserved_addr;
    u64 output_global_addr;
    u32 output_size;
    u32 byte_offset;
    u32 data_category; // 0: profile_data, 1: profile extra data
  } api_data;
#pragma pack()

  const u32 api_buffer_size = sizeof(api_data);

  api_data.arm_reserved_addr = -1;
  api_data.output_global_addr = output_global_addr;
  api_data.output_size = output_max_size;
  api_data.byte_offset = byte_offset;
  api_data.data_category = data_category;

  bm_status_t status = tpu_kernel_launch_from_multi_cores(
      handle, func_id, (u8 *)&api_data, api_buffer_size, 1, 4);
  if (BM_SUCCESS != status) {
    BMRT_LOG(WRONG,
             "tpu_kernel_launch_from_multi_cores failed, api id:%d, status:%d",
             func_id, status);
    return status;
  }
  unsigned int core_num = 0;
  bm_get_tpu_core_num(handle, &core_num);
  for (unsigned int i = 0; i < core_num; i++) {
    status = bm_thread_sync_from_core(handle, i);
    if (BM_SUCCESS != status) {
      BMRT_LOG(WRONG, "bm_thread_sync_from_core failed, core_id:%d, api id:%d, "
               "status:%d", i, func_id, status);
      return status;
    }
  }
  return status;
}

bm_status_t Launcher_CV84X6::_bmdnn_set_engine_profile_param_(
    bm_handle_t handle, tpu_kernel_function_t func_id,
    const void* args, size_t size) {
  // Pass through the whole packed vParams buffer; broadcast once to all 4
  // cores (mirrors tpuv7 setPmuParam: tpuRtKernelLaunchAsync(...,1,mCoreNum)).
  return tpu_kernel_launch_from_multi_cores(
      handle, func_id, (void*)args, size, 1, 4);
}

} // namespace bmruntime
