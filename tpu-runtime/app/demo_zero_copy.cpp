/*
 * demo_zero_copy: io_alone (addr_mode=1) host-side zero-copy inference demo.
 *
 * Loads a bmodel, binds input/output tensors directly onto the compiled
 * IO device addresses (net_info->stages[0].input_mems/output_mems) and
 * launches with user_mem=true. When user_global_addr == compiled_global_addr
 * the firmware skips the user->compiled GDMA copy of each tensor.
 *
 * Assertions printed (exit code 0 only if all pass):
 *   1. bound tensor addresses equal the compiled IO addresses
 *   2. zero-copy output is byte-identical to the standard-alloc path
 *   3. compiled IO addresses stay stable across launches / model loads
 *
 * Usage: demo_zero_copy <io_alone.bmodel> [second.bmodel]
 *   second.bmodel (optional, must contain a DIFFERENT net name) is loaded
 *   afterwards to demonstrate IO address stability and addr_mode contrast.
 * Run on cmodel: TPUKERNEL_FIRMWARE_PATH=<...>/libcmodel_bm1684x.so \
 *                ./demo_zero_copy a.bmodel b.bmodel
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "bmruntime_interface.h"
#include "bmlib_runtime.h"

static uint64_t addr_of(bm_device_mem_t m) { return bm_mem_get_device_addr(m); }

static void fill_pattern(std::vector<char>& buf) {
  for (size_t i = 0; i < buf.size(); i++) buf[i] = (char)(i & 0xff);
}

static void print_io_addrs(const char* tag, const bm_net_info_t* info) {
  printf("[%s] net=%s addr_mode=%d stage0:", tag, info->name, info->addr_mode);
  for (int i = 0; i < info->input_num; i++)
    printf(" in[%d]=0x%llx", i,
           (unsigned long long)addr_of(info->stages[0].input_mems[i]));
  for (int i = 0; i < info->output_num; i++)
    printf(" out[%d]=0x%llx", i,
           (unsigned long long)addr_of(info->stages[0].output_mems[i]));
  printf("\n");
}

static bool launch_and_compare(bm_handle_t handle, void* p_bmrt,
                               const bm_net_info_t* info, const char* net_name) {
  int in_num = info->input_num;
  int out_num = info->output_num;
  std::vector<bm_tensor_t> in_zc(in_num), out_zc(out_num);
  std::vector<bm_tensor_t> in_std(in_num);
  std::vector<bm_tensor_t> out_std(out_num);

  // zero-copy path: bind onto compiled IO addresses (io_alone only)
  bool bind_ok = true;
  for (int i = 0; i < in_num; i++) {
    bmrt_tensor_with_device(&in_zc[i], info->stages[0].input_mems[i],
                            info->input_dtypes[i],
                            info->stages[0].input_shapes[i]);
    bind_ok &= addr_of(in_zc[i].device_mem) ==
               addr_of(info->stages[0].input_mems[i]);
  }
  for (int i = 0; i < out_num; i++) {
    bmrt_tensor_with_device(&out_zc[i], info->stages[0].output_mems[i],
                            info->output_dtypes[i],
                            info->stages[0].output_shapes[i]);
    bind_ok &= addr_of(out_zc[i].device_mem) ==
               addr_of(info->stages[0].output_mems[i]);
  }
  printf("bind check: user addr == compiled addr ? %s\n", bind_ok ? "YES" : "NO");

  std::vector<std::vector<char>> host_ins(in_num);
  for (int i = 0; i < in_num; i++) {
    host_ins[i].resize(bmrt_tensor_bytesize(&in_zc[i]));
    fill_pattern(host_ins[i]);
    bm_memcpy_s2d_partial(handle, in_zc[i].device_mem, host_ins[i].data(),
                          host_ins[i].size());
  }
  if (!bmrt_launch_tensor_ex(p_bmrt, net_name, in_zc.data(), in_num,
                             out_zc.data(), out_num, true, false)) {
    printf("FAIL: zero-copy launch failed\n");
    return false;
  }
  bm_thread_sync(handle);
  // ownership: in_zc/out_zc alias the runtime-owned io_alone block;
  // freeing them would release runtime memory -> double free later
  std::vector<std::vector<char>> zc_outputs;
  for (int i = 0; i < out_num; i++) {
    std::vector<char> zc(bmrt_tensor_bytesize(&out_zc[i]));
    bm_memcpy_d2s_partial(handle, zc.data(), out_zc[i].device_mem, zc.size());
    zc_outputs.push_back(zc);
  }

  // standard path: independent buffers, runtime allocs outputs (user_mem=false)
  for (int i = 0; i < in_num; i++) {
    bmrt_tensor(&in_std[i], p_bmrt, info->input_dtypes[i],
                info->stages[0].input_shapes[i]);
    bm_memcpy_s2d_partial(handle, in_std[i].device_mem, host_ins[i].data(),
                          host_ins[i].size());
  }
  if (!bmrt_launch_tensor_ex(p_bmrt, net_name, in_std.data(), in_num,
                             out_std.data(), out_num, false, false)) {
    printf("FAIL: standard launch failed\n");
    return false;
  }
  bm_thread_sync(handle);
  bool all_equal = bind_ok;
  for (int i = 0; i < out_num; i++) {
    std::vector<char> ref(bmrt_tensor_bytesize(&out_std[i]));
    bm_memcpy_d2s_partial(handle, ref.data(), out_std[i].device_mem, ref.size());
    bool eq = ref.size() == zc_outputs[i].size() &&
              memcmp(ref.data(), zc_outputs[i].data(), ref.size()) == 0;
    printf("output[%d] compare (%zu bytes): %s\n", i, ref.size(),
           eq ? "identical" : "MISMATCH");
    all_equal &= eq;
  }
  for (int i = 0; i < in_num; i++) bm_free_device(handle, in_std[i].device_mem);
  for (int i = 0; i < out_num; i++)
    bm_free_device(handle, out_std[i].device_mem);
  return all_equal;
}

int main(int argc, char* argv[]) {
  if (argc < 2 || argc > 3) {
    printf("usage: %s <io_alone.bmodel> [second.bmodel]\n", argv[0]);
    return 1;
  }
  bm_handle_t handle;
  if (bm_dev_request(&handle, 0) != BM_SUCCESS) {
    printf("FAIL: bm_dev_request\n");
    return 1;
  }
  void* p_bmrt = bmrt_create(handle);
  if (!bmrt_load_bmodel(p_bmrt, argv[1])) {
    printf("FAIL: load %s\n", argv[1]);
    return 1;
  }
  const char** names = NULL;
  bmrt_get_network_names(p_bmrt, &names);
  const bm_net_info_t* info = bmrt_get_network_info(p_bmrt, names[0]);
  printf("== net[%s] inputs=%d outputs=%d stages=%d\n", names[0],
         info->input_num, info->output_num, info->stage_num);
  print_io_addrs("after load", info);
  if (info->addr_mode != 1)
    printf("warning: addr_mode != IO_ALONE, bound addresses may drift\n");

  bool pass = launch_and_compare(handle, p_bmrt, info, names[0]);
  uint64_t in_addr0 = addr_of(info->stages[0].input_mems[0]);

  // stability: two more launches on the zero-copy path
  for (int r = 0; r < 2; r++) {
    bm_tensor_t in_zc, out_zc;
    bmrt_tensor_with_device(&in_zc, info->stages[0].input_mems[0],
                            info->input_dtypes[0],
                            info->stages[0].input_shapes[0]);
    bmrt_tensor_with_device(&out_zc, info->stages[0].output_mems[0],
                            info->output_dtypes[0],
                            info->stages[0].output_shapes[0]);
    bmrt_launch_tensor_ex(p_bmrt, names[0], &in_zc, 1, &out_zc, 1, true, false);
    bm_thread_sync(handle);
  }
  info = bmrt_get_network_info(p_bmrt, names[0]);
  print_io_addrs("after 3 launches", info);
  pass &= addr_of(info->stages[0].input_mems[0]) == in_addr0;
  printf("io addr stable: %s\n",
         addr_of(info->stages[0].input_mems[0]) == in_addr0 ? "YES" : "NO");

  if (argc == 3) {
    int before = bmrt_get_network_number(p_bmrt);
    bmrt_load_bmodel(p_bmrt, argv[2]);
    int after = bmrt_get_network_number(p_bmrt);
    free(names);
    names = NULL;
    bmrt_get_network_names(p_bmrt, &names);
    if (after <= before) {
      printf("second bmodel net skipped (duplicate net name?), load returned true anyway\n");
    } else {
      const bm_net_info_t* info2 = bmrt_get_network_info(p_bmrt, names[before]);
      print_io_addrs("second bmodel", info2);
      const bm_net_info_t* info1 = bmrt_get_network_info(p_bmrt, names[0]);
      print_io_addrs("first net now", info1);
      pass &= addr_of(info1->stages[0].input_mems[0]) == in_addr0;
    }
  }

  free(names);
  bmrt_destroy(p_bmrt);
  bm_dev_free(handle);
  printf("== %s\n", pass ? "PASS" : "FAIL");
  return pass ? 0 : 2;
}
