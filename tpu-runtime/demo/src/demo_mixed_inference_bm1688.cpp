#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <unistd.h>

#include "bmlib_runtime.h"
#include "bmruntime_interface.h"
#include "tpuDNNInterface.h"
#include "tpu_defs.h"          // device-side data_type_t (DT_FP32/DT_BFP16/...)
#include "kernel_module_data.h"

#if defined(USING_CMODEL)
#include <dlfcn.h>
#endif

#define DEMO_TAG "[mixed-inference]"

// sg_data_type_t (SG_DTYPE_FP32/FP16/INT8/BFP16) comes from tpuDNNInterface.h.

// tpu_kernel gemm api parameter, field-compatible with
// tpu_kernel_api_gemm_t in demo/SDKs/tpu-kernel-tpulv6_v3.1.7/samples/
// include/tpu_api_protocol.h (device side: samples/device/tpu_device_gemm.c; the
// dtype fields carry device-side data_type_t values from tpu_defs.h; the
// current device entry reads the first ten fields only, core_id/core_num/
// msg_id stay zeroed by the memset in gemm_setup).
typedef struct __attribute__((packed)) {
  unsigned long long L_addr;
  unsigned long long R_addr;
  unsigned long long Y_addr;
  int L_row_num;
  int L_col_num;
  int R_col_num;
  int transpose;
  int L_dtype;
  int R_dtype;
  int Y_dtype;
  int core_id;
  int core_num;
  int msg_id;
} demo_gemm_api_t;

// tpu_binary api parameter, verbatim replication of the packed struct the
// firmware operator expects (source of truth:
// demo/SDKs/tpu-kernel-tpulv6_v3.1.7/samples/include/tpu_api_protocol.h,
// device side: samples/device/tpu_device_binary.c).
typedef enum {
  DEMO_BIN_ADD = 0,
  DEMO_BIN_SUB = 1,
  DEMO_BIN_MUL = 2,
} demo_binary_op_t;

typedef struct __attribute__((packed)) {
  unsigned long long input0_addr;
  unsigned long long input1_addr;
  unsigned long long output_addr;
  unsigned long long length;
  demo_binary_op_t op;
  int dtype;  // data_type_t value; 11 = DT_BFP16 (samples include/common.h)
  int core_idx;
  int core_num;
  int base_mesg_id;
} demo_binary_api_t;

struct DemoArgs {
  // workload selection: each source runs its own thread pool, 0 disables it
  std::vector<std::string> bmodels;
  int bmodel_threads = 1;
  bool bmodel_threads_set = false;
  int gemm_threads = 1;
  int binary_threads = 0;
  // tpu-kernel task shaping, independent per operator, applied per thread
  int gemm_tasks = 8;
  int gemm_interval_ms = 10;
  int binary_tasks = 8;
  int binary_interval_ms = 10;
  // gemm shape and dtype
  int m = 64, k = 64, n = 64;
  int dtype = SG_DTYPE_INT8;
  // binary shape and mode
  char binary_mode = 'a';
  unsigned long long binary_length = 1024;
  demo_binary_op_t binary_op = DEMO_BIN_ADD;
  // common
  int loops = 1;
  int devid = 0;
  int core_id = 0;
  int bmodel_core_id = 0;
  bool check = true;
  bool yield = true;
};

struct KernelStat {
  std::vector<double> lat_ms;
  bool ok = true;
};

struct BmodelStat {
  std::vector<double> iter_ms;
  bool ok = true;
};

static std::atomic<bool> g_run_fail{false};

// Launch the tpu-kernel function on the requested physical core.
static bm_status_t launch_kernel_on_core(bm_handle_t handle,
                                         tpu_kernel_function_t func,
                                         void *args, size_t size, int core_id) {
  return tpu_kernel_launch_from_core(handle, func, args, size, core_id);
}

static double now_ms() {
  auto t = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration<double, std::milli>(t).count();
}

static void percentile(std::vector<double>& v, double& p50, double& p99) {
  if (v.empty()) {
    p50 = p99 = 0;
    return;
  }
  std::vector<double> s = v;
  std::sort(s.begin(), s.end());
  p50 = s[(s.size() - 1) / 2];
  p99 = s[(s.size() - 1) * 99 / 100];
}

static void print_stat(const char* tag, const std::vector<double>& v) {
  if (v.empty()) {
    printf("%s %s: no samples\n", DEMO_TAG, tag);
    return;
  }
  double sum = 0, mn = v[0], mx = v[0], p50, p99;
  for (double x : v) {
    sum += x;
    mn = std::min(mn, x);
    mx = std::max(mx, x);
  }
  std::vector<double> s = v;
  percentile(s, p50, p99);
  printf("%s %s: n=%zu avg=%.3f min=%.3f p50=%.3f p99=%.3f max=%.3f (ms)\n",
         DEMO_TAG, tag, v.size(), sum / v.size(), mn, p50, p99, mx);
}

static void usage(const char* prog) {
  printf("Usage: %s [options]\n"
         "Mix any subset of the three workload sources (bmodel / gemm / binary),\n"
         "each enabled source runs its own thread pool.\n"
         "Workload selection:\n"
         "  --bmodel <path[:loops]> bmodel file, repeatable; every file is run by\n"
         "                        --bmodel-threads threads, each with its own bmrt\n"
         "                        context and net copy; device memory bounds the\n"
         "                        thread count (board carveout ~75MB fits one\n"
         "                        yolov5s_bf16 copy)\n"
         "  --bmodel-threads <n>   bmodel threads per file, 0 disables bmodel, default 1\n"
         "  --loops <n>            bmodel loops per thread, default 1; a path:loops\n"
         "                        suffix overrides --loops for that file\n"
         "  --gemm-threads <n>     gemm (tpu-kernel) threads, 0 disables gemm, default 1\n"
         "  --binary-threads <n>   tpu_binary (tpu-kernel) threads, 0 disables binary,\n"
         "                        default 0\n"
         "TPU-KERNEL task shaping (independent per operator, per thread):\n"
         "  --gemm-tasks <n>       gemm tasks per thread, default 8\n"
         "  --gemm-interval-ms <n> gap between gemm tasks, default 10\n"
         "  --binary-tasks <n>     binary tasks per thread, default 8\n"
         "  --binary-interval-ms <n> gap between binary tasks, default 10\n"
         "Gemm shape and dtype:\n"
         "  --m/--k/--n <num>      gemm dims, default 64\n"
         "  --dtype <int8|bfp16|fp32> gemm dtype (int8 in, int32 out), default int8\n"
         "                          note: supported dtypes depend on chip/firmware\n"
         "Binary shape and mode:\n"
         "  --binary-mode <a|b|c>  a: plain tpu_kernel_launch_from_core (PIO), default a\n"
         "                          b: instr-cache graph capture + device replay (tpudnn)\n"
         "                          c: instr-cache direct call (tpudnn)\n"
         "  --binary-length <n>    tpu_binary element count, default 1024\n"
         "  --binary-op <add|sub|mul> tpu_binary operation, default add\n"
         "Common:\n"
         "  --devid <n>            device id, default 0\n"
         "  --core-id <n>          tpu-kernel target core for gemm / binary mode a,\n"
         "                         default 0 (mode b/c replay is not core-pinned)\n"
         "  --bmodel-core-id <n>   bmodel target core, default 0\n"
         "  --no-check             skip gemm/binary result check\n"
         "  --no-yield             disable yield-to-kernel-task flag for comparison\n"
         "  env                    mode b/c: TPU_KERNEL_MODULE_PATH + TPU_CACHE_BACKEND\n",
         prog);
}

static bool parse_args(DemoArgs& args, int argc, char* argv[]) {
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--bmodel") && i + 1 < argc) {
      args.bmodels.push_back(argv[++i]);
    } else if (!strcmp(argv[i], "--bmodel-threads") && i + 1 < argc) {
      args.bmodel_threads = atoi(argv[++i]);
      args.bmodel_threads_set = true;
    } else if (!strcmp(argv[i], "--m") && i + 1 < argc) {
      args.m = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--k") && i + 1 < argc) {
      args.k = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--n") && i + 1 < argc) {
      args.n = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--dtype") && i + 1 < argc) {
      const char* dt = argv[++i];
      if (!strcmp(dt, "fp32")) {
        args.dtype = (int)SG_DTYPE_FP32;
      } else if (!strcmp(dt, "int8")) {
        args.dtype = (int)SG_DTYPE_INT8;
      } else {
        args.dtype = (int)SG_DTYPE_BFP16;
      }
    } else if (!strcmp(argv[i], "--gemm-threads") && i + 1 < argc) {
      args.gemm_threads = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--gemm-tasks") && i + 1 < argc) {
      args.gemm_tasks = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--gemm-interval-ms") && i + 1 < argc) {
      args.gemm_interval_ms = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--binary-threads") && i + 1 < argc) {
      args.binary_threads = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--binary-tasks") && i + 1 < argc) {
      args.binary_tasks = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--binary-interval-ms") && i + 1 < argc) {
      args.binary_interval_ms = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--binary-mode") && i + 1 < argc) {
      const char* s = argv[++i];
      if (strlen(s) != 1 || (s[0] != 'a' && s[0] != 'b' && s[0] != 'c')) {
        printf("%s invalid --binary-mode %s (expect a|b|c)\n", DEMO_TAG, s);
        usage(argv[0]);
        return false;
      }
      args.binary_mode = s[0];
    } else if (!strcmp(argv[i], "--binary-length") && i + 1 < argc) {
      args.binary_length = strtoull(argv[++i], NULL, 10);
    } else if (!strcmp(argv[i], "--binary-op") && i + 1 < argc) {
      const char* s = argv[++i];
      if (!strcmp(s, "add")) {
        args.binary_op = DEMO_BIN_ADD;
      } else if (!strcmp(s, "sub")) {
        args.binary_op = DEMO_BIN_SUB;
      } else if (!strcmp(s, "mul")) {
        args.binary_op = DEMO_BIN_MUL;
      } else {
        printf("%s invalid --binary-op %s (expect add|sub|mul)\n", DEMO_TAG, s);
        usage(argv[0]);
        return false;
      }
    } else if (!strcmp(argv[i], "--loops") && i + 1 < argc) {
      args.loops = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--devid") && i + 1 < argc) {
      args.devid = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--core-id") && i + 1 < argc) {
      args.core_id = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--bmodel-core-id") && i + 1 < argc) {
      args.bmodel_core_id = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--no-check")) {
      args.check = false;
    } else if (!strcmp(argv[i], "--no-yield")) {
      args.yield = false;
    } else {
      usage(argv[0]);
      return false;
    }
  }
  if (args.bmodel_threads < 0 || args.gemm_threads < 0 || args.binary_threads < 0) {
    printf("%s thread counts must be >= 0\n", DEMO_TAG);
    return false;
  }
  if (args.gemm_threads > 0 && args.gemm_tasks < 1) {
    printf("%s --gemm-tasks must be >= 1 when gemm is enabled\n", DEMO_TAG);
    return false;
  }
  if (args.binary_threads > 0 && args.binary_tasks < 1) {
    printf("%s --binary-tasks must be >= 1 when binary is enabled\n", DEMO_TAG);
    return false;
  }
  if (args.core_id < 0 || args.core_id > 1) {
    printf("%s --core-id must be 0 or 1 on bm1688\n", DEMO_TAG);
    return false;
  }
  if (args.bmodel_core_id < 0 || args.bmodel_core_id > 1) {
    printf("%s --bmodel-core-id must be 0 or 1 on bm1688\n", DEMO_TAG);
    return false;
  }
  if (args.gemm_interval_ms < 0 || args.binary_interval_ms < 0) {
    printf("%s task intervals must be >= 0\n", DEMO_TAG);
    return false;
  }
  return true;
}

struct GemmCtx {
  bm_handle_t handle;
  tpu_kernel_function_t func_id;
  demo_gemm_api_t api;
  bm_device_mem_t l_mem, r_mem, y_mem;
  std::vector<float> l_h, r_h;
  int m, k, n;
  int dtype;
  int core_id = 0;
};

static bool gemm_setup(GemmCtx& g, bm_handle_t handle, tpu_kernel_module_t module,
                       const DemoArgs& args) {
  g.handle = handle;
  g.m = args.m;
  g.k = args.k;
  g.n = args.n;
  g.dtype = args.dtype;


  size_t l_size = (size_t)g.m * g.k * sizeof(float);
  size_t r_size = (size_t)g.k * g.n * sizeof(float);
  size_t y_size = (size_t)g.m * g.n * sizeof(float);
  if (g.dtype == SG_DTYPE_BFP16) {
    l_size /= 2;
    r_size /= 2;
  } else if (g.dtype == SG_DTYPE_INT8) {
    // int8 x int8 accumulates to int32 on the device
    l_size = (size_t)g.m * g.k;
    r_size = (size_t)g.k * g.n;
  }

  g.l_h.resize((size_t)g.m * g.k);
  g.r_h.resize((size_t)g.k * g.n);
  if (g.dtype == SG_DTYPE_INT8) {
    // small values keep the int32 accumulation exact
    for (size_t i = 0; i < g.l_h.size(); i++) {
      g.l_h[i] = (float)((int)(i % 13) - 6);
    }
    for (size_t i = 0; i < g.r_h.size(); i++) {
      g.r_h[i] = (float)((int)(i % 11) - 5);
    }
  } else {
    for (size_t i = 0; i < g.l_h.size(); i++) {
      g.l_h[i] = (float)((int)(i % 97) - 48) * 0.01f;
    }
    for (size_t i = 0; i < g.r_h.size(); i++) {
      g.r_h[i] = (float)((int)(i % 89) - 44) * 0.01f;
    }
  }

  if (bm_malloc_device_byte(handle, &g.l_mem, l_size) != BM_SUCCESS ||
      bm_malloc_device_byte(handle, &g.r_mem, r_size) != BM_SUCCESS ||
      bm_malloc_device_byte(handle, &g.y_mem, y_size) != BM_SUCCESS) {
    printf("%s malloc gemm device mem failed\n", DEMO_TAG);
    return false;
  }
  if (g.dtype == SG_DTYPE_BFP16) {
    std::vector<uint16_t> l_bf(g.l_h.size()), r_bf(g.r_h.size());
    for (size_t i = 0; i < g.l_h.size(); i++) {
      uint32_t bits;
      std::memcpy(&bits, &g.l_h[i], 4);
      l_bf[i] = (uint16_t)(bits >> 16);
    }
    for (size_t i = 0; i < g.r_h.size(); i++) {
      uint32_t bits;
      std::memcpy(&bits, &g.r_h[i], 4);
      r_bf[i] = (uint16_t)(bits >> 16);
    }
    bm_memcpy_s2d(handle, g.l_mem, l_bf.data());
    bm_memcpy_s2d(handle, g.r_mem, r_bf.data());
  } else if (g.dtype == SG_DTYPE_INT8) {
    std::vector<int8_t> l_q(g.l_h.size()), r_q(g.r_h.size());
    for (size_t i = 0; i < g.l_h.size(); i++) l_q[i] = (int8_t)g.l_h[i];
    for (size_t i = 0; i < g.r_h.size(); i++) r_q[i] = (int8_t)g.r_h[i];
    bm_memcpy_s2d(handle, g.l_mem, l_q.data());
    bm_memcpy_s2d(handle, g.r_mem, r_q.data());
  } else {
    bm_memcpy_s2d(handle, g.l_mem, g.l_h.data());
    bm_memcpy_s2d(handle, g.r_mem, g.r_h.data());
  }

  g.func_id = tpu_kernel_get_function_from_core(handle, module,
                                               "tpu_kernel_api_gemm", args.core_id);
  if (g.func_id < 0) {
    printf("%s get function tpu_kernel_api_gemm failed\n", DEMO_TAG);
    return false;
  }

  memset(&g.api, 0, sizeof(g.api));
  g.api.L_addr = bm_mem_get_device_addr(g.l_mem);
  g.api.R_addr = bm_mem_get_device_addr(g.r_mem);
  g.api.Y_addr = bm_mem_get_device_addr(g.y_mem);
  g.api.L_row_num = g.m;
  g.api.L_col_num = g.k;
  g.api.R_col_num = g.n;
  g.api.transpose = 0;
  if (g.dtype == SG_DTYPE_BFP16) {
    g.api.L_dtype = DT_BFP16;
    g.api.R_dtype = DT_BFP16;
    g.api.Y_dtype = DT_FP32;
  } else if (g.dtype == SG_DTYPE_INT8) {
    g.api.L_dtype = DT_INT8;
    g.api.R_dtype = DT_INT8;
    g.api.Y_dtype = DT_INT32;
  } else {
    g.api.L_dtype = DT_FP32;
    g.api.R_dtype = DT_FP32;
    g.api.Y_dtype = DT_FP32;
  }
  // The tpulv6 device entry calls tpu_core_context_setup(api->core_id,
  // api->core_num, api->msg_id) and splits rows by tpu_core_num(), so a zeroed
  // core_num divides by zero inside the firmware (SIGFPE in cmodel). The
  // samples host program passes per-core values through its own per-core launch
  // loop; this demo runs the gemm on a single core instead.
  g.core_id = args.core_id;
  // The device API takes a group-local index (0..core_num-1), not the physical
  // core id. msg_id is the physical-core mask, as in samples/host/tpu_gemm.cpp.
  g.api.core_id = 0;
  g.api.core_num = 1;
  g.api.msg_id = 1 << args.core_id;
  return true;
}

static bool gemm_check(GemmCtx& g) {
  // int8 path: device accumulates into int32 and the small-value inputs make
  // the reference exact, so compare bit-strict integers
  if (g.dtype == SG_DTYPE_INT8) {
    std::vector<int32_t> y_q((size_t)g.m * g.n);
    bm_memcpy_d2s(g.handle, y_q.data(), g.y_mem);
    int bad = 0;
    for (int i = 0; i < g.m && bad < 5; i++) {
      for (int j = 0; j < g.n && bad < 5; j++) {
        int32_t ref = 0;
        for (int kk = 0; kk < g.k; kk++) {
          ref += (int32_t)g.l_h[(size_t)i * g.k + kk] * (int32_t)g.r_h[(size_t)kk * g.n + j];
        }
        int32_t got = y_q[(size_t)i * g.n + j];
        if (ref != got) {
          if (bad == 0) {
            printf("%s gemm mismatch at [%d][%d] ref=%d got=%d\n", DEMO_TAG, i, j, ref, got);
          }
          bad++;
        }
      }
    }
    if (bad > 0) {
      printf("%s gemm check FAILED, %d mismatches (first shown)\n", DEMO_TAG, bad);
      return false;
    }
    printf("%s gemm check passed (m=%d k=%d n=%d dtype=int8)\n", DEMO_TAG, g.m, g.k, g.n);
    return true;
  }
  std::vector<float> y_h((size_t)g.m * g.n);
  bm_memcpy_d2s(g.handle, y_h.data(), g.y_mem);
  double tol_rel = (g.dtype == SG_DTYPE_BFP16) ? 0.03 : 0.0001;
  double tol_abs = (g.dtype == SG_DTYPE_BFP16) ? 0.05 : 0.001;
  int bad = 0;
  for (int i = 0; i < g.m && bad < 5; i++) {
    for (int j = 0; j < g.n && bad < 5; j++) {
      float ref = 0;
      for (int kk = 0; kk < g.k; kk++) {
        ref += g.l_h[(size_t)i * g.k + kk] * g.r_h[(size_t)kk * g.n + j];
      }
      float got = y_h[(size_t)i * g.n + j];
      if (std::fabs(ref - got) > tol_abs + tol_rel * std::fabs(ref)) {
        if (bad == 0) {
          printf("%s gemm mismatch at [%d][%d] ref=%f got=%f\n", DEMO_TAG, i, j, ref, got);
        }
        bad++;
      }
    }
  }
  if (bad > 0) {
    printf("%s gemm check FAILED, %d mismatches (first shown)\n", DEMO_TAG, bad);
    return false;
  }
  printf("%s gemm check passed (m=%d k=%d n=%d dtype=%d)\n", DEMO_TAG, g.m, g.k, g.n, g.dtype);
  return true;
}

static void gemm_teardown(GemmCtx& g) {
  bm_free_device(g.handle, g.l_mem);
  bm_free_device(g.handle, g.r_mem);
  bm_free_device(g.handle, g.y_mem);
}

// ---------------------------------------------------------------------------
// tpu_binary task source (three TPU-KERNEL programming modes)
// mode a: plain tpu_kernel_launch_from_core, same style as the gemm task above
// mode b: tpudnn graph capture (per-thread graph), tpudnnGraphLaunch loop
// mode c: tpudnn direct call loop with FIELD_OFFSETS (instr-cache desc path
//         when TPU_CACHE_BACKEND is set; cmodel falls back to PIO batch)
// ---------------------------------------------------------------------------

#if defined(USING_CMODEL)
// In-process command-recording hooks, replicating the proven recipe from
// TPU1686/tpuDNN/tests/testTpudnnActive.cpp (use_cache=1 on cmodel) and
// tpuDNN/tests/testUtil.h CmodelInterface. Storage is static because the
// firmware keeps the raw pointers.
class DemoCmodelHooks {
 public:
  void* (*create_cmd_id_node)() = nullptr;
  void (*set_total_id_ptr)(unsigned int*, unsigned int*, void*, void*, void*, int*) = nullptr;
  void (*set_cmd_buffer_ptr)(void*, void*) = nullptr;

  DemoCmodelHooks() {
    const char* path = getenv("TPUKERNEL_FIRMWARE_PATH");
    path = path ? path : "libcmodel.so";
    void* h = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
      printf("%s cmodel hooks: dlopen %s failed\n", DEMO_TAG, path);
      return;
    }
    create_cmd_id_node = reinterpret_cast<void* (*)()>(dlsym(h, "create_cmd_id_node"));
    set_total_id_ptr = reinterpret_cast<void (*)(unsigned int*, unsigned int*, void*, void*, void*, int*)>(
        dlsym(h, "set_total_id_ptr"));
    set_cmd_buffer_ptr = reinterpret_cast<void (*)(void*, void*)>(dlsym(h, "set_cmd_buffer_ptr"));
  }

  operator bool() const {
    return create_cmd_id_node && set_total_id_ptr && set_cmd_buffer_ptr;
  }
};

static void wire_cmodel_capture_hooks(char binary_mode) {
  if (binary_mode != 'b' && binary_mode != 'c') {
    return;
  }
  if (getenv("TPU_CACHE_BACKEND") != nullptr) {
    printf("%s TPU_CACHE_BACKEND set, desc backend takes precedence (no cmodel hooks)\n",
           DEMO_TAG);
    return;
  }
  DemoCmodelHooks cmodel;
  if (!cmodel) {
    printf("%s cmodel hooks unavailable, capture modes run with PIO fallback\n", DEMO_TAG);
    return;
  }
  static unsigned int count[2];
  static std::vector<unsigned int> group[2];
  static std::vector<unsigned int> output[2];
  int group_num;
  void* id_node = cmodel.create_cmd_id_node();
  cmodel.set_total_id_ptr(&count[0], &count[1], id_node, &group[0], &group[1], &group_num);
  cmodel.set_cmd_buffer_ptr(&output[0], &output[1]);
  printf("%s cmodel capture hooks wired (in-process cmd recording)\n", DEMO_TAG);
}
#endif  // USING_CMODEL

struct BinaryCtx {
  bm_handle_t handle = NULL;
  int mode = 'a';
  int core_id = 0;
  demo_binary_op_t op = DEMO_BIN_ADD;
  unsigned long long length = 1024;
  std::vector<unsigned short> in0_bf, in1_bf;
  std::vector<float> ref;
  // mode b: buffers and graph are prepared by the main thread before workers
  // start, because tpudnn capture uses process-global command-recording state
  // and must not race with any concurrent engine use (gemm/bmodel threads).
  struct BGraph {
    void* virt[3] = {nullptr, nullptr, nullptr};
    unsigned long long phys[3] = {0, 0, 0};
    tpudnnGraph_t graph = nullptr;
    tpudnnGraphExec_t exec = nullptr;
  };
  std::vector<BGraph> graphs;
};

static float bf16_bits_to_fp32(unsigned short v) {
  unsigned int bits = (unsigned int)v << 16;
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

static unsigned short fp32_to_bf16_bits(float v) {
  unsigned int bits;
  std::memcpy(&bits, &v, 4);
  return (unsigned short)(bits >> 16);
}

static bool binary_setup(BinaryCtx& c, bm_handle_t handle, tpu_kernel_module_t module,
                         const DemoArgs& args) {
  c.handle = handle;
  c.mode = args.binary_mode;
  c.core_id = args.core_id;
  c.op = args.binary_op;
  c.length = args.binary_length;

  // modes b/c resolve the symbol inside tpudnn through the same borrowed
  // handle/module; probe it here anyway so a missing operator fails early.
  tpu_kernel_function_t func =
      tpu_kernel_get_function_from_core(handle, module,
                                        "tpu_kernel_binary_entry", args.core_id);
  if (func < 0) {
    printf("%s get function tpu_kernel_binary_entry failed\n", DEMO_TAG);
    return false;
  }

  c.in0_bf.resize(c.length);
  c.in1_bf.resize(c.length);
  c.ref.resize(c.length);
  for (unsigned long long i = 0; i < c.length; i++) {
    float a = (float)((int)(i % 97) - 48) * 0.01f;
    float b = (float)((int)(i % 89) - 44) * 0.01f;
    unsigned short a_bf = fp32_to_bf16_bits(a);
    unsigned short b_bf = fp32_to_bf16_bits(b);
    c.in0_bf[i] = a_bf;
    c.in1_bf[i] = b_bf;
    float av = bf16_bits_to_fp32(a_bf);
    float bv = bf16_bits_to_fp32(b_bf);
    if (c.op == DEMO_BIN_ADD) {
      c.ref[i] = av + bv;
    } else if (c.op == DEMO_BIN_SUB) {
      c.ref[i] = av - bv;
    } else {
      c.ref[i] = av * bv;
    }
  }
  return true;
}

static bool binary_check_output(BinaryCtx& c, const std::vector<unsigned short>& out_bf) {
  int bad = 0;
  for (unsigned long long i = 0; i < c.length && bad < 5; i++) {
    float got = bf16_bits_to_fp32(out_bf[i]);
    float ref = c.ref[i];
    if (std::fabs(ref - got) > 0.05 + 0.03 * std::fabs(ref)) {
      if (bad == 0) {
        printf("%s binary mismatch at [%llu] ref=%f got=%f\n", DEMO_TAG, i, ref, got);
      }
      bad++;
    }
  }
  if (bad > 0) {
    printf("%s binary check FAILED, %d mismatches (first shown)\n", DEMO_TAG, bad);
    return false;
  }
  printf("%s binary check passed (length=%llu op=%d)\n", DEMO_TAG, c.length, (int)c.op);
  return true;
}

// tpudnn binary operator wrapper, replicating samples/host/tpu_binary.cpp
// tpudnnBinary(): local allocator (auto flush/sync at destruction), device
// virtual addresses map to phys with zero copy, FIELD_OFFSETS marks the
// address fields so the desc/instr-cache path can patch them.
static tpudnnStatus_t demo_tpudnn_binary(tpudnnHandle_t tpd, void* in0_virt, void* in1_virt,
                                         void* out_virt, unsigned long long length,
                                         demo_binary_op_t op, size_t nbytes) {
  auto pimpl = static_cast<TPUDNNInterface*>(tpd);
  auto allocator = pimpl->createAllocator();
  demo_binary_api_t api;
  std::memset(&api, 0, sizeof(api));
  api.input0_addr = allocator->mapInputToDevicePhysAddr(in0_virt, nbytes, SG_DTYPE_BFP16);
  api.input1_addr = allocator->mapInputToDevicePhysAddr(in1_virt, nbytes, SG_DTYPE_BFP16);
  api.output_addr = allocator->mapOutputToDevicePhysAddr(out_virt, nbytes, SG_DTYPE_BFP16);
  api.length = length;
  api.op = op;
  api.dtype = 11;  // DT_BFP16
  api.core_num = 1;
  api.base_mesg_id = 1;
  pimpl->launchKernel("tpu_kernel_binary_entry", &api, sizeof(api),
                      FIELD_OFFSETS(api, input0_addr, input1_addr, output_addr));
  return TPUDNN_STATUS_SUCCESS;
}

static void binary_worker_a(BinaryCtx& c, tpu_kernel_function_t func, int tasks, int interval_ms,
                            bool check_first, KernelStat& stat) {
  size_t nbytes = (size_t)c.length * 2;
  bm_device_mem_t in0_mem, in1_mem, out_mem;
  if (bm_malloc_device_byte(c.handle, &in0_mem, nbytes) != BM_SUCCESS ||
      bm_malloc_device_byte(c.handle, &in1_mem, nbytes) != BM_SUCCESS ||
      bm_malloc_device_byte(c.handle, &out_mem, nbytes) != BM_SUCCESS) {
    printf("%s binary worker malloc device mem failed\n", DEMO_TAG);
    stat.ok = false;
    g_run_fail = true;
    return;
  }
  bm_memcpy_s2d(c.handle, in0_mem, c.in0_bf.data());
  bm_memcpy_s2d(c.handle, in1_mem, c.in1_bf.data());

  demo_binary_api_t api;
  std::memset(&api, 0, sizeof(api));
  api.input0_addr = bm_mem_get_device_addr(in0_mem);
  api.input1_addr = bm_mem_get_device_addr(in1_mem);
  api.output_addr = bm_mem_get_device_addr(out_mem);
  api.length = c.length;
  api.op = c.op;
  api.dtype = 11;
  // group-local index + physical-core mask, matching samples/host/tpu_binary.cpp
  api.core_idx = 0;
  api.core_num = 1;
  api.base_mesg_id = 1 << c.core_id;

  std::vector<unsigned short> out_bf(c.length);
  for (int i = 0; i < tasks; i++) {
    if (i > 0 && interval_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
    double t0 = now_ms();
    bm_tpu_kernel_task_begin(c.handle);
    bm_status_t st = launch_kernel_on_core(c.handle, func, &api, sizeof(api),
                                           c.core_id);
    bm_thread_sync(c.handle);
    bm_tpu_kernel_task_end(c.handle);
    double t1 = now_ms();
    if (st != BM_SUCCESS) {
      printf("%s binary task launch failed, status %d\n", DEMO_TAG, st);
      stat.ok = false;
      g_run_fail = true;
      break;
    }
    stat.lat_ms.push_back(t1 - t0);
    if (i == 0 && check_first) {
      bm_memcpy_d2s(c.handle, out_bf.data(), out_mem);
      if (!binary_check_output(c, out_bf)) {
        stat.ok = false;
        g_run_fail = true;
        break;
      }
    }
  }
  bm_free_device(c.handle, in0_mem);
  bm_free_device(c.handle, in1_mem);
  bm_free_device(c.handle, out_mem);
}

struct TpdnnBuffers {
  TPUDNNInterface* pimpl;
  tpudnnHandle_t tpd;
  void* virt[3] = {nullptr, nullptr, nullptr};
  unsigned long long phys[3] = {0, 0, 0};

  bool alloc(unsigned long long length, size_t nbytes) {
    for (int i = 0; i < 3; i++) {
      virt[i] = pimpl->malloc(nbytes);
      if (!virt[i]) {
        return false;
      }
      phys[i] = pimpl->virtToPhys(virt[i]);
    }
    (void)length;
    return true;
  }

  void h2d(const void* in0, const void* in1, size_t nbytes) {
    tpudnnMemcpyHostToDevice(tpd, phys[0], const_cast<void*>(in0), nbytes);
    tpudnnMemcpyHostToDevice(tpd, phys[1], const_cast<void*>(in1), nbytes);
  }

  void free_all() {
    for (int i = 0; i < 3; i++) {
      if (phys[i]) {
        pimpl->free(phys[i]);
      }
    }
  }
};

static bool binary_prepare_graphs(BinaryCtx& c, tpudnnHandle_t tpd, int threads) {
  auto pimpl = static_cast<TPUDNNInterface*>(tpd);
  size_t nbytes = (size_t)c.length * 2;
  c.graphs.resize(threads);
  for (int i = 0; i < threads; i++) {
    BinaryCtx::BGraph& g = c.graphs[i];
    for (int k = 0; k < 3; k++) {
      g.virt[k] = pimpl->malloc(nbytes);
      if (!g.virt[k]) {
        printf("%s binary graph buffer alloc failed\n", DEMO_TAG);
        return false;
      }
      g.phys[k] = pimpl->virtToPhys(g.virt[k]);
    }
    tpudnnMemcpyHostToDevice(tpd, g.phys[0], c.in0_bf.data(), nbytes);
    tpudnnMemcpyHostToDevice(tpd, g.phys[1], c.in1_bf.data(), nbytes);
    if (tpudnnStreamBeginCapture(tpd) != TPUDNN_STATUS_SUCCESS ||
        demo_tpudnn_binary(tpd, pimpl->physToVirt(g.phys[0]), pimpl->physToVirt(g.phys[1]),
                           pimpl->physToVirt(g.phys[2]), c.length, c.op, nbytes) !=
               TPUDNN_STATUS_SUCCESS ||
        tpudnnStreamEndCapture(tpd, &g.graph) != TPUDNN_STATUS_SUCCESS ||
        tpudnnGraphInstantiate(&g.exec, g.graph, NULL) != TPUDNN_STATUS_SUCCESS) {
      printf("%s binary graph capture/instantiate failed\n", DEMO_TAG);
      return false;
    }
  }
  printf("%s binary graphs prepared: %d (captured sequentially in main thread)\n", DEMO_TAG,
         threads);
  return true;
}

static void binary_release_graphs(BinaryCtx& c, tpudnnHandle_t tpd) {
  auto pimpl = static_cast<TPUDNNInterface*>(tpd);
  for (auto& g : c.graphs) {
    if (g.exec) {
      tpudnnGraphExecDestroy(g.exec);
    }
    if (g.graph) {
      tpudnnGraphDestroy(g.graph);
    }
    for (int k = 0; k < 3; k++) {
      if (g.phys[k]) {
        pimpl->free(g.phys[k]);
      }
    }
  }
  c.graphs.clear();
}

static void binary_worker_b(BinaryCtx& c, tpudnnHandle_t tpd, int thread_idx, int tasks,
                            int interval_ms, bool check_first, KernelStat& stat) {
  BinaryCtx::BGraph& g = c.graphs[thread_idx];
  size_t nbytes = (size_t)c.length * 2;
  // tpudnnGraphLaunch touches shared batch-launch state on the borrowed
  // handle outside its internal lock, so concurrent graph replays crash;
  // serialize at task granularity (the single-core engine runs them in
  // order anyway and the begin/end yield window stays truthful).
  static std::mutex launch_mtx;
  std::vector<unsigned short> out_bf(c.length);
  for (int i = 0; i < tasks; i++) {
    if (i > 0 && interval_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
    double t0 = now_ms();
    bm_tpu_kernel_task_begin(c.handle);
    tpudnnStatus_t st;
    {
      std::lock_guard<std::mutex> lk(launch_mtx);
      st = tpudnnGraphLaunch(g.exec, tpd);
      if (st == TPUDNN_STATUS_SUCCESS) {
        st = tpudnnSync(tpd);
      }
    }
    bm_tpu_kernel_task_end(c.handle);
    double t1 = now_ms();
    if (st != TPUDNN_STATUS_SUCCESS) {
      printf("%s binary task (mode b) failed, status %d\n", DEMO_TAG, (int)st);
      stat.ok = false;
      g_run_fail = true;
      break;
    }
    stat.lat_ms.push_back(t1 - t0);
    if (i == 0 && check_first) {
      tpudnnMemcpyDeviceToHost(tpd, out_bf.data(), g.phys[2], nbytes);
      if (!binary_check_output(c, out_bf)) {
        stat.ok = false;
        g_run_fail = true;
        break;
      }
    }
  }
}

static void binary_worker_c(BinaryCtx& c, tpudnnHandle_t tpd, int tasks, int interval_ms,
                            bool check_first, KernelStat& stat) {
  size_t nbytes = (size_t)c.length * 2;
  TpdnnBuffers buf;
  buf.pimpl = static_cast<TPUDNNInterface*>(tpd);
  buf.tpd = tpd;
  if (!buf.alloc(c.length, nbytes)) {
    printf("%s binary worker tpudnn malloc failed\n", DEMO_TAG);
    stat.ok = false;
    g_run_fail = true;
    return;
  }
  buf.h2d(c.in0_bf.data(), c.in1_bf.data(), nbytes);

  std::vector<unsigned short> out_bf(c.length);
  for (int i = 0; i < tasks; i++) {
    if (i > 0 && interval_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
    double t0 = now_ms();
    bm_tpu_kernel_task_begin(c.handle);
    tpudnnStatus_t st = demo_tpudnn_binary(tpd, buf.pimpl->physToVirt(buf.phys[0]),
                                           buf.pimpl->physToVirt(buf.phys[1]),
                                           buf.pimpl->physToVirt(buf.phys[2]), c.length, c.op,
                                           nbytes);
    if (st == TPUDNN_STATUS_SUCCESS) {
      st = tpudnnSync(tpd);
    }
    bm_tpu_kernel_task_end(c.handle);
    double t1 = now_ms();
    if (st != TPUDNN_STATUS_SUCCESS) {
      printf("%s binary task (mode c) failed, status %d\n", DEMO_TAG, (int)st);
      stat.ok = false;
      g_run_fail = true;
      break;
    }
    stat.lat_ms.push_back(t1 - t0);
    if (i == 0 && check_first) {
      tpudnnMemcpyDeviceToHost(tpd, out_bf.data(), buf.phys[2], nbytes);
      if (!binary_check_output(c, out_bf)) {
        stat.ok = false;
        g_run_fail = true;
        break;
      }
    }
  }
  buf.free_all();
}

static void kernel_worker(GemmCtx& g, int tasks, int interval_ms, bool check_first,
                          KernelStat& stat) {
  for (int i = 0; i < tasks; i++) {
    if (i > 0 && interval_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
    double t0 = now_ms();
    bm_tpu_kernel_task_begin(g.handle);
    bm_status_t st = launch_kernel_on_core(g.handle, g.func_id, &g.api,
                                           sizeof(g.api), g.core_id);
    bm_thread_sync(g.handle);
    bm_tpu_kernel_task_end(g.handle);
    double t1 = now_ms();
    if (st != BM_SUCCESS) {
      printf("%s gemm task launch failed, status %d\n", DEMO_TAG, st);
      stat.ok = false;
      g_run_fail = true;
      return;
    }
    stat.lat_ms.push_back(t1 - t0);
    if (i == 0 && check_first) {
      if (!gemm_check(g)) {
        stat.ok = false;
        g_run_fail = true;
        return;
      }
    }
  }
}

struct NetCtx {
  std::string bmodel;
  std::string net_name;
  int loops = 0;
  int core_id = 0;
  bm_tensor_t* in_tensors = nullptr;
  bm_tensor_t* out_tensors = nullptr;
  int in_num = 0, out_num = 0;
  std::vector<float> in_fill;
};

static bool net_setup(bm_handle_t handle, void* p_bmrt, NetCtx& nc) {
  if (!bmrt_load_bmodel(p_bmrt, nc.bmodel.c_str())) {
    printf("%s load bmodel %s failed\n", DEMO_TAG, nc.bmodel.c_str());
    return false;
  }
  const char* name = bmrt_get_network_name(p_bmrt, 0);
  if (name == nullptr) {
    printf("%s no network in %s\n", DEMO_TAG, nc.bmodel.c_str());
    return false;
  }
  nc.net_name = name;
  const bm_net_info_t* info = bmrt_get_network_info(p_bmrt, nc.net_name.c_str());
  if (info == nullptr) {
    printf("%s get network info of %s failed\n", DEMO_TAG, nc.net_name.c_str());
    return false;
  }
  nc.in_num = info->input_num;
  nc.out_num = info->output_num;
  nc.in_tensors = new bm_tensor_t[nc.in_num];
  nc.out_tensors = new bm_tensor_t[nc.out_num];
  for (int i = 0; i < nc.in_num; i++) {
    if (!bmrt_tensor_ex(&nc.in_tensors[i], p_bmrt, 0, info->input_dtypes[i],
                        info->stages[0].input_shapes[i])) {
      printf("%s alloc input tensor %d failed\n", DEMO_TAG, i);
      return false;
    }
    size_t cnt = bmrt_shape_count(&info->stages[0].input_shapes[i]);
    std::vector<float> fill(cnt);
    for (size_t j = 0; j < cnt; j++) {
      fill[j] = (float)((int)(j % 113) - 56) * 0.005f;
    }
    bm_memcpy_s2d(handle, nc.in_tensors[i].device_mem, fill.data());
  }
  for (int i = 0; i < nc.out_num; i++) {
    if (!bmrt_tensor_ex(&nc.out_tensors[i], p_bmrt, 0, info->output_dtypes[i],
                        info->stages[0].output_shapes[i])) {
      printf("%s alloc output tensor %d failed\n", DEMO_TAG, i);
      return false;
    }
  }
  printf("%s bmodel %s net %s loaded, %d stages, core_num %d, addr_mode %d\n",
         DEMO_TAG, nc.bmodel.c_str(), nc.net_name.c_str(), info->stage_num,
         info->core_num, info->addr_mode);
  return true;
}

static void net_teardown(bm_handle_t handle, NetCtx& nc) {
  for (int i = 0; i < nc.in_num; i++) {
    if (nc.in_tensors) bm_free_device(handle, nc.in_tensors[i].device_mem);
  }
  for (int i = 0; i < nc.out_num; i++) {
    if (nc.out_tensors) bm_free_device(handle, nc.out_tensors[i].device_mem);
  }
  delete[] nc.in_tensors;
  delete[] nc.out_tensors;
}

static void bmodel_worker(bm_handle_t handle, void* p_bmrt, NetCtx& nc, int loops,
                          BmodelStat& stat) {
  for (int i = 0; i < loops; i++) {
    double t0 = now_ms();
    int core_list[1] = {nc.core_id};
    bool ok = bmrt_launch_tensor_multi_cores(
        p_bmrt, nc.net_name.c_str(), nc.in_tensors, nc.in_num,
        nc.out_tensors, nc.out_num, true, true, core_list, 1);
    for (int ci = 0; ci < 1; ci++) {
      bm_thread_sync_from_core(handle, core_list[ci]);
    }
    double t1 = now_ms();
    if (!ok) {
      printf("%s bmodel %s launch failed at loop %d\n", DEMO_TAG, nc.bmodel.c_str(), i);
      stat.ok = false;
      g_run_fail = true;
      return;
    }
    stat.iter_ms.push_back(t1 - t0);
  }
}

int main(int argc, char* argv[]) {
  DemoArgs args;
  if (!parse_args(args, argc, argv)) {
    return 1;
  }

  const bool gemm_on = args.gemm_threads > 0;
  const bool binary_on = args.binary_threads > 0;
  const bool bmodel_on = !args.bmodels.empty() && args.bmodel_threads > 0;
  if (!bmodel_on && !gemm_on && !binary_on) {
    printf("%s no workload enabled (bmodel/gemm/binary all disabled), nothing to do\n",
           DEMO_TAG);
    return 0;
  }
  if (!args.bmodels.empty() && args.bmodel_threads == 0) {
    printf("%s note: %zu --bmodel file(s) given but --bmodel-threads 0, bmodel disabled\n",
           DEMO_TAG, args.bmodels.size());
  }
  if (args.bmodels.empty() && args.bmodel_threads_set && args.bmodel_threads > 0) {
    printf("%s note: --bmodel-threads %d ignored, no --bmodel given\n", DEMO_TAG,
           args.bmodel_threads);
  }
  {
    char bm[64], gm[64], bn[96];
    if (bmodel_on) {
      snprintf(bm, sizeof(bm), "%zu file(s) x %d thread(s)", args.bmodels.size(),
               args.bmodel_threads);
    } else {
      snprintf(bm, sizeof(bm), "off");
    }
    if (gemm_on) {
      snprintf(gm, sizeof(gm), "%d thread(s) x %d task(s) / %dms", args.gemm_threads,
               args.gemm_tasks, args.gemm_interval_ms);
    } else {
      snprintf(gm, sizeof(gm), "off");
    }
    if (binary_on) {
      snprintf(bn, sizeof(bn), "%d thread(s) x %d task(s) / %dms (mode %c)",
               args.binary_threads, args.binary_tasks, args.binary_interval_ms,
               args.binary_mode);
    } else {
      snprintf(bn, sizeof(bn), "off");
    }
    printf("%s workload mix: bmodel: %s, gemm: %s, binary: %s\n", DEMO_TAG, bm, gm, bn);
  }

  bm_handle_t handle = NULL;
  bm_status_t st = bm_dev_request(&handle, args.devid);
  if (st != BM_SUCCESS) {
    printf("%s bm_dev_request failed, status %d\n", DEMO_TAG, st);
    return 1;
  }

  // tpu_kernel_launch_from_core() needs a module and function id on the same
  // core. bm1688 has two cores; load the samples module on each one and choose
  // modules[args.core_id] for gemm / binary mode a. tpudnn replay uses core 0.
  tpu_kernel_module_t modules[2] = {NULL, NULL};
  if (gemm_on || binary_on) {
    const char* module_path = getenv("TPU_KERNEL_MODULE_PATH");
    for (int core = 0; core < 2; core++) {
      if (module_path != NULL && module_path[0] != '\0') {
        modules[core] = tpu_kernel_load_module_file_to_core(handle, module_path, core);
        if (modules[core] == NULL) {
          printf("%s load kernel module %s on core %d failed\n", DEMO_TAG,
                 module_path, core);
          return 1;
        }
        printf("%s kernel module loaded on core %d: %s\n", DEMO_TAG, core, module_path);
      } else {
        modules[core] = tpu_kernel_load_module_to_core(
            handle, (const char*)kernel_module_data, sizeof(kernel_module_data), core);
        if (modules[core] == NULL) {
          printf("%s load kernel module from embedded kernel_module_data on core %d failed\n",
                 DEMO_TAG, core);
          return 1;
        }
        printf("%s kernel module loaded on core %d from embedded data (%zu bytes)\n",
               DEMO_TAG, core, sizeof(kernel_module_data));
      }
    }
  }


#if defined(USING_CMODEL)
  if (binary_on) {
    wire_cmodel_capture_hooks(args.binary_mode);
  }
#endif

  // one slot per (bmodel file, thread): each slot loads its own bmrt context
  // and its own net copy, so M bmodel threads are M independent clients,
  // matching the gemm/binary thread pools. Known device-memory boundary: the
  // board carveout (~75MB) fits a single yolov5s_bf16 copy; more threads fail
  // allocation with a clean error and exit 1.
  struct BmodelSlot {
    void* p_bmrt;
    NetCtx nc;
  };
  std::vector<BmodelSlot> slots;
  if (bmodel_on) {
    if (args.yield) {
      printf("%s yield-to-kernel-task enabled\n", DEMO_TAG);
    } else {
      printf("%s yield-to-kernel-task disabled (--no-yield)\n", DEMO_TAG);
    }
    slots.reserve(args.bmodels.size() * args.bmodel_threads);
    for (size_t i = 0; i < args.bmodels.size(); i++) {
      const std::string& raw = args.bmodels[i];
      size_t pos = raw.rfind(':');
      int loops = args.loops;
      std::string path = raw;
      if (pos != std::string::npos && raw.find_first_not_of("0123456789", pos + 1) == std::string::npos &&
          pos + 1 < raw.size()) {
        loops = atoi(raw.c_str() + pos + 1);
        path = raw.substr(0, pos);
      }
      for (int t = 0; t < args.bmodel_threads; t++) {
        BmodelSlot s;
        s.p_bmrt = bmrt_create(handle);
        if (s.p_bmrt == nullptr) {
          printf("%s bmrt_create failed\n", DEMO_TAG);
          return 1;
        }
        if (args.yield) {
          bmrt_set_flags(s.p_bmrt, BM_RUNTIME_YIELD_TO_KERNEL_TASK);
        }
        s.nc.bmodel = path;
        s.nc.loops = loops;
        s.nc.core_id = args.bmodel_core_id;
        if (!net_setup(handle, s.p_bmrt, s.nc)) {
          return 1;
        }
        slots.push_back(std::move(s));
      }
    }
  }

  // one gemm context per thread: own buffers, own first-task result check
  std::vector<GemmCtx> gemms;
  if (gemm_on) {
    gemms.resize(args.gemm_threads);
    for (int i = 0; i < args.gemm_threads; i++) {
      if (!gemm_setup(gemms[i], handle, modules[args.core_id], args)) {
        return 1;
      }
    }
  }

  BinaryCtx bctx;
  tpu_kernel_function_t binary_func = -1;
  tpudnnHandle_t tpd = nullptr;
  if (binary_on) {
    if (!binary_setup(bctx, handle, modules[args.core_id], args)) {
      return 1;
    }
    binary_func = tpu_kernel_get_function_from_core(
        handle, modules[args.core_id], "tpu_kernel_binary_entry", args.core_id);
    if (args.binary_mode != 'a') {
      // Device replay is the default; host replay is an explicit A/B option.
      // borrowed handle: tpudnnDestroy will not unload module nor free handle
      tpd = tpudnnHandleFromStream(args.devid, (void*)handle, (void*)modules[0]);
      if (tpd == nullptr) {
        printf("%s tpudnnHandleFromStream failed\n", DEMO_TAG);
        return 1;
      }
      printf("%s tpudnn handle borrowed from bm_handle (module %s)\n", DEMO_TAG,
             modules[0] ? "loaded" : "firmware");
      if (args.binary_mode == 'b') {
        const char *hostReplayEnv = getenv("TPU_GRAPH_HOST_REPLAY");
        const bool hostReplay = hostReplayEnv && hostReplayEnv[0] &&
                                strcmp(hostReplayEnv, "0") != 0;
        printf("%s mode b: %s graph replay\n", DEMO_TAG,
               hostReplay ? "host" : "device");
      }
      if (args.binary_mode == 'b' &&
          !binary_prepare_graphs(bctx, tpd, args.binary_threads)) {
        return 1;
      }
    }
  }

  std::vector<KernelStat> kstats(args.gemm_threads);
  std::vector<KernelStat> bstats(args.binary_threads);
  std::vector<BmodelStat> net_stats(slots.size());
  std::vector<std::thread> threads;
  for (int i = 0; i < args.gemm_threads; i++) {
    threads.emplace_back(kernel_worker, std::ref(gemms[i]), args.gemm_tasks,
                         args.gemm_interval_ms, args.check, std::ref(kstats[i]));
  }
  for (int i = 0; i < args.binary_threads; i++) {
    if (args.binary_mode == 'a') {
      threads.emplace_back(binary_worker_a, std::ref(bctx), binary_func, args.binary_tasks,
                           args.binary_interval_ms, args.check, std::ref(bstats[i]));
    } else if (args.binary_mode == 'b') {
      threads.emplace_back(binary_worker_b, std::ref(bctx), tpd, i, args.binary_tasks,
                           args.binary_interval_ms, args.check, std::ref(bstats[i]));
    } else {
      threads.emplace_back(binary_worker_c, std::ref(bctx), tpd, args.binary_tasks,
                           args.binary_interval_ms, args.check, std::ref(bstats[i]));
    }
  }
  for (size_t i = 0; i < slots.size(); i++) {
    threads.emplace_back(bmodel_worker, handle, slots[i].p_bmrt, std::ref(slots[i].nc),
                         slots[i].nc.loops, std::ref(net_stats[i]));
  }
  for (auto& t : threads) {
    t.join();
  }

  printf("\n========== result (yield %s) ==========\n", args.yield ? "enabled" : "disabled");
  for (size_t i = 0; i < kstats.size(); i++) {
    char tag[64];
    snprintf(tag, sizeof(tag), "gemm-task lat t%zu", i);
    print_stat(tag, kstats[i].lat_ms);
  }
  for (size_t i = 0; i < bstats.size(); i++) {
    char tag[64];
    snprintf(tag, sizeof(tag), "binary-task lat t%zu [mode %c]", i, args.binary_mode);
    print_stat(tag, bstats[i].lat_ms);
  }
  for (size_t i = 0; i < net_stats.size(); i++) {
    char tag[96];
    if (net_stats.size() == 1) {
      snprintf(tag, sizeof(tag), "bmodel iter %s", slots[i].nc.net_name.c_str());
    } else {
      snprintf(tag, sizeof(tag), "bmodel iter %s w%zu", slots[i].nc.net_name.c_str(), i);
    }
    print_stat(tag, net_stats[i].iter_ms);
  }

  bool pass = !g_run_fail;
  for (auto& s : kstats) pass = pass && s.ok;
  for (auto& s : bstats) pass = pass && s.ok;
  for (auto& s : net_stats) pass = pass && s.ok;
  printf("%s == %s\n", DEMO_TAG, pass ? "PASS" : "FAIL");

  for (auto& s : slots) {
    net_teardown(handle, s.nc);
    bmrt_destroy(s.p_bmrt);
  }
  for (auto& g : gemms) {
    gemm_teardown(g);
  }
  if (tpd != nullptr) {
    if (args.binary_mode == 'b') {
      binary_release_graphs(bctx, tpd);
    }
    tpudnnDestroy(tpd);
  }
#if defined(DEMO_CMODEL_BUILD)
  // bm1688 cmodel + tpudnn: bmlib's teardown writes a quit message to core 1,
  // whose chip state the tpudnn codegen backend has already dropped, and the
  // cmodel engine faults on that write. Skip process teardown (all device
  // memory dies with the process anyway) until the backend teardown order is
  // fixed upstream; the real exit code is preserved.
  fflush(stdout);
  _exit(pass ? 0 : 1);
#else
  bm_dev_free(handle);
  return pass ? 0 : 1;
#endif
}
