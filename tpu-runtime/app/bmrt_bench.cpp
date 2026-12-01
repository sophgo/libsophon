// bmrt_bench：单线程/多线程 bmodel 推理吞吐率测试（bm1684x / bm1688 / cv84x6 通用）。
//
// 用途：每个线程独享一组 io buffer，按 slot 绑定 core_list，循环 launch+sync，
//       统计吞吐率（inf/s）与每轮延迟分布；默认纯性能模式（不做 d2s/比对）。
//
// 吞吐率核心参数：
// | 参数 | 说明 |
// |---|---|
// | --bmodel PATH | bmodel 文件（必填） |
// | --net NAME | 选择 net（默认第一个） |
// | --loopnum N | 每线程推理轮数（默认 20） |
// | --thread_num N | 并发线程数（默认 = slot 数） |
// | --slots auto|N | slot 数（auto：按 bmodel core_num 把芯片核分组） |
// | --warmup N | 预热轮数（默认 1；--check 时自动 >=1） |
// | --check [N] | 每 N 轮做一次 d2s+比对（默认 0 = 纯 perf） |
// | --csv FILE | 输出每线程每轮耗时 |
// | --strict | thread_num > slots 时报错退出（共享 slot 会串行，吞吐率无意义） |
// | --dev N | 设备号 |
//
// 诊断参数（与吞吐率无关，排查正确性/可见性时使用）：
// | 参数 | 说明 |
// |---|---|
// | --bind 0:1:2:3 | 显式槽位分组（":" 分组、"," 组内核心；cv84x6 物理核由驱动决定，仅逻辑分区） |
// | --allow-multi-slots | 允许 2core bmodel 生成多个 slot（仅 2core bmodel 有意义；旧固件会 hang） |
// | --instances N | N 个独立 bmrt 实例（各自 neuron），全部绑定同一 core 组 |
// | --distinct-input | 线程 t 的输入填 t+1（暴露跨线程 neuron 串写） |
// | --input-byte N | 所有输入填字节 N |
// | --fill-out N | 运行前把输出 buffer 填字节 N |
// | --dump-io DIR | join 后把输出写到 DIR/t{t}_o{i}.bin |
// | --post-sleep-ms N | join 后等待 N ms 再做最终 d2s（可见性诊断） |
// | --deferred-check | 先串行 golden，再并发跑（运行期不 d2s），join 后统一比对 |
//
// 输出：RESULT 行包含 throughput=inf/s、p50/p99/max 延迟、fail/mismatch；
//       VERDICT PASS/FAIL（正确性检查失败时退出码非 0）。

#include "bmruntime_interface.h"
#include "bmlib_runtime.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <mutex>
#include <thread>
#include <vector>
#include <chrono>

namespace {

// Atomic slot ownership guard. Used only when several threads share one neuron
// (threads > slots); with a 1:1 mapping no guard is constructed at all.
struct SlotGuard {
  std::atomic<bool> *flag = nullptr;
  SlotGuard(std::atomic<bool> &f, bool use) {
    if (use) {
      flag = &f;
      // yield a few times, then back off to a short sleep: with many threads on
      // few slots a pure spin burns CPU that the TPU feed path needs.
      int spins = 0;
      while (flag->exchange(true, std::memory_order_acquire)) {
        if (++spins < 64) std::this_thread::yield();
        else std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
    }
  }
  ~SlotGuard() { if (flag) flag->store(false, std::memory_order_release); }
  SlotGuard(const SlotGuard &) = delete;
  SlotGuard &operator=(const SlotGuard &) = delete;
};

struct Config {
  std::string bmodel;
  std::string net_name;
  int loopnum = 20;
  int threads = 0;          // 0 = slots count
  int slots = 0;            // 0 = auto by bmodel core_num
  std::string bind;         // explicit core_list spec, debug only
  int check_every = 0;      // 0 = perf mode (no d2s)
  int warmup = 1;
  int dev = 0;
  std::string csv;
  bool strict = false;      // reject threads > slots
  bool allow_multi_slots = false;  // allow >1 slot for multi-core bmodels
  int instances = 0;        // >1: independent bmrt instances (each loads the bmodel)
  bool distinct_input = false;  // fill each thread's input with a different value
  bool deferred = false;        // no d2s/compare while kernels overlap; check after join
  int input_byte = -1;          // >=0: force every input byte to this value
  std::string dump_dir;         // if set, write every thread's final outputs here
  int post_sleep_ms = 0;        // wait before post-run d2s (sync-completeness probe)
  int fill_out = -1;            // >=0: fill every output buffer with this byte before run
};

// A slot owns ONLY the compute (neuron) resource. IO tensors live per thread,
// so two threads never share input/output memory.
struct Slot {
  void *p_bmrt = nullptr;      // bmrt instance owning this slot's neuron
  bm_handle_t handle = nullptr;// per-instance handle (independent inflight)
  std::vector<int> core_list;
  uint32_t core_mask = 0;
  uint64_t neuron_addr = 0;
  uint64_t neuron_size = 0;
  // Only used when threads > slots (several threads share one neuron). No mutex:
  // a plain atomic flag serializes the "kernel is running on this neuron" window.
  std::atomic<bool> busy{false};
};

// Per-thread device IO: one input/output set per worker thread.
struct ThreadCtx {
  int slot_id = 0;
  std::vector<bm_tensor_t> in;
  std::vector<bm_tensor_t> out;
  std::vector<size_t> out_bytes;
  std::vector<std::vector<char>> ref;      // first-round output for compare
  std::vector<std::vector<char>> host;     // d2s staging
};

const char *chip_name(unsigned int chipid) {
  switch (chipid) {
    case 0x1684: return "bm1684";
    case 0x1686: return "bm1686";
    case 0x1688: case 0x16880000: case 0x1686a200: return "bm1688";
    case 0x1694: case 0x16940000: case 0x16862: return "cv84x6";
    default: return "unknown";
  }
}

void usage() {
  printf(
      "usage: bmrt_bench --bmodel X.bmodel [--loopnum N] [other options]\n"
      "\n"
      "吞吐率核心参数：\n"
      "  --bmodel PATH        bmodel 文件（必填）\n"
      "  --net NAME           选择 net（默认第一个）\n"
      "  --loopnum N          每线程推理轮数（默认 20）\n"
      "  --thread_num N       并发线程数（默认 = slot 数）\n"
      "  --slots auto|N       slot 数（auto：按 bmodel core_num 把芯片核分组）\n"
      "  --warmup N           预热轮数（默认 1；--check 时自动 >=1）\n"
      "  --check [N]          每 N 轮做一次 d2s+比对（默认 0 = 纯 perf）\n"
      "  --csv FILE           输出每线程每轮耗时\n"
      "  --strict             thread_num > slots 时报错退出（共享 slot 会串行）\n"
      "  --dev N              设备号\n"
      "\n"
      "诊断参数（与吞吐率无关，排查正确性/可见性时使用）：\n"
      "  --bind 0:1:2:3       显式槽位分组（\":\" 分组、\",\" 组内核心；cv84x6 物理核由驱动决定）\n"
      "  --allow-multi-slots  允许 2core bmodel 生成多个 slot（仅 2core 有意义；旧固件会 hang）\n"
      "  --instances N        N 个独立 bmrt 实例（各自 neuron），全部绑定同一 core 组\n"
      "  --distinct-input     线程 t 的输入填 t+1（暴露跨线程 neuron 串写）\n"
      "  --input-byte N       所有输入填字节 N\n"
      "  --fill-out N         运行前把输出 buffer 填字节 N\n"
      "  --dump-io DIR        join 后把输出写到 DIR/t{t}_o{i}.bin\n"
      "  --post-sleep-ms N    join 后等待 N ms 再做最终 d2s\n"
      "  --deferred-check     先串行 golden，再并发跑（运行期不 d2s），join 后统一比对\n"
      "\n"
      "示例：\n"
      "  # 1core 模型：单线程 / 4 线程吞吐率\n"
      "  bmrt_bench --bmodel r18.bmodel --loopnum 200 --thread_num 1\n"
      "  bmrt_bench --bmodel r18.bmodel --loopnum 200 --thread_num 4\n"
      "  # 4core 模型：整卡单线程\n"
      "  bmrt_bench --bmodel n2.bmodel --loopnum 100 --thread_num 1\n"
      "  # 指定 4 个单核槽\n"
      "  bmrt_bench --bmodel r18.bmodel --loopnum 200 --bind 0:1:2:3\n"
      "  # 每 10 轮做一次正确性比对（默认纯性能模式）\n"
      "  bmrt_bench --bmodel r18.bmodel --loopnum 500 --thread_num 4 --check 10\n");
}

bool parse_int(const char *s, int *v) {
  if (!s || !*s) return false;
  char *end = nullptr;
  long x = strtol(s, &end, 10);
  if (end == s) return false;
  *v = (int)x;
  return true;
}

// "0:1:2:3" -> four single-core groups; "0,1:2,3" -> two 2-core groups
std::vector<std::vector<int>> parse_groups(const std::string &s) {
  std::vector<std::vector<int>> groups;
  std::string g;
  auto flush = [&]() {
    std::vector<int> one;
    std::string c;
    for (size_t j = 0; j <= g.size(); j++) {
      if (j == g.size() || g[j] == ',') {
        if (!c.empty()) { one.push_back(atoi(c.c_str())); c.clear(); }
      } else {
        c += g[j];
      }
    }
    if (!one.empty()) groups.push_back(one);
    g.clear();
  };
  for (size_t i = 0; i <= s.size(); i++) {
    if (i == s.size() || s[i] == ':') flush();
    else g += s[i];
  }
  return groups;
}

// default slots: consecutive groups of bmodel_core_num, e.g.
//   1-core bmodel on 4-core chip -> {0},{1},{2},{3}
//   2-core bmodel on 4-core chip -> {0,1},{2,3}
//   4-core bmodel on 4-core chip -> {0,1,2,3}
std::vector<std::vector<int>> auto_slots(int bmodel_core_num, unsigned int chip_core_num) {
  std::vector<std::vector<int>> slots;
  if (bmodel_core_num <= 0) bmodel_core_num = 1;
  for (unsigned int base = 0; base + (unsigned)bmodel_core_num <= chip_core_num;
       base += (unsigned)bmodel_core_num) {
    std::vector<int> one;
    for (int k = 0; k < bmodel_core_num; k++) one.push_back((int)base + k);
    slots.push_back(one);
  }
  if (slots.empty()) slots.push_back({0});
  return slots;
}

// Multi-core bmodels: on current cv84x6 firmware two concurrent slots of a 2core
// bmodel ({0,1}+{2,3}) hang the TPU (msg-slot conflict). Keep a single slot unless
// the user explicitly asks for more.
int clamp_multicore_slots(std::vector<std::vector<int>> &slots, int bmodel_core_num,
                          bool allow) {
  if (!allow && bmodel_core_num > 1 && slots.size() > 1) {
    size_t kept = slots.size();
    slots.resize(1);
    return (int)(kept - 1);
  }
  return 0;
}

uint32_t mask_of(const std::vector<int> &cl) {
  uint32_t m = 0;
  for (int c : cl) m |= (1u << c);
  return m;
}

double now_s() {
  using namespace std::chrono;
  return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
}

double percentile(std::vector<double> v, double p) {
  if (v.empty()) return 0.0;
  std::sort(v.begin(), v.end());
  size_t idx = (size_t)(p * (v.size() - 1) + 0.5);
  if (idx >= v.size()) idx = v.size() - 1;
  return v[idx];
}

}  // namespace

int main(int argc, char **argv) {
  Config cfg;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--bmodel" && i + 1 < argc) cfg.bmodel = argv[++i];
    else if (a == "--net" && i + 1 < argc) cfg.net_name = argv[++i];
    else if (a == "--loopnum" && i + 1 < argc) parse_int(argv[++i], &cfg.loopnum);
    else if (a == "--thread_num" && i + 1 < argc) parse_int(argv[++i], &cfg.threads);
    else if (a == "--slots" && i + 1 < argc) {
      std::string v = argv[++i];
      if (v != "auto") parse_int(v.c_str(), &cfg.slots);
    } else if (a == "--bind" && i + 1 < argc) cfg.bind = argv[++i];
    else if (a == "--check") {
      cfg.check_every = 1;
      if (i + 1 < argc && argv[i + 1][0] != '-') parse_int(argv[++i], &cfg.check_every);
    } else if (a == "--warmup" && i + 1 < argc) parse_int(argv[++i], &cfg.warmup);
    else if (a == "--csv" && i + 1 < argc) cfg.csv = argv[++i];
    else if (a == "--strict") cfg.strict = true;
    else if (a == "--allow-multi-slots") cfg.allow_multi_slots = true;
    else if (a == "--instances" && i + 1 < argc) parse_int(argv[++i], &cfg.instances);
    else if (a == "--distinct-input") cfg.distinct_input = true;
    else if (a == "--deferred-check") cfg.deferred = true;
    else if (a == "--input-byte" && i + 1 < argc) parse_int(argv[++i], &cfg.input_byte);
    else if (a == "--dump-io" && i + 1 < argc) cfg.dump_dir = argv[++i];
    else if (a == "--post-sleep-ms" && i + 1 < argc) parse_int(argv[++i], &cfg.post_sleep_ms);
    else if (a == "--fill-out" && i + 1 < argc) parse_int(argv[++i], &cfg.fill_out);
    else if (a == "--dev" && i + 1 < argc) parse_int(argv[++i], &cfg.dev);
    else if (a == "-h" || a == "--help") { usage(); return 0; }
  }
  if (cfg.bmodel.empty() || cfg.loopnum <= 0) { usage(); return 2; }
  // deferred check needs the host staging buffers that --check allocates; the
  // actual in-loop comparison is suppressed by cfg.deferred later.
  if (cfg.deferred && cfg.check_every == 0) cfg.check_every = 1;
  if (cfg.check_every > 0 && cfg.warmup == 0) {
    // first launch after load can differ from steady state (kernel/const staging);
    // compare against a warmed-up round instead of the very first one.
    cfg.warmup = 1;
    printf("[BENCH] NOTE --check forces warmup>=1 so the reference is a steady-state round\n");
  }

  bm_handle_t handle = nullptr;
  if (bm_dev_request(&handle, cfg.dev) != BM_SUCCESS) {
    printf("[BENCH] ERR bm_dev_request dev=%d\n", cfg.dev);
    return 1;
  }
  unsigned int chipid = 0;
  bm_get_chipid(handle, &chipid);
  unsigned int chip_core_num = 1;
  if (bm_get_tpu_scalar_num(handle, &chip_core_num) != BM_SUCCESS || chip_core_num == 0)
    chip_core_num = 1;

  int ninst = cfg.instances > 1 ? cfg.instances : 1;
  std::vector<void *> bmrt_v(ninst, nullptr);
  std::vector<bm_handle_t> handle_v(ninst, nullptr);
  double t_load0 = now_s();
  for (int i = 0; i < ninst; i++) {
    // A separate handle per instance gives an independent driver-side inflight
    // counter; sharing one handle serializes every sync() across instances.
    if (i > 0 && bm_dev_request(&handle_v[i], cfg.dev) != BM_SUCCESS) {
      printf("[BENCH] ERR bm_dev_request inst=%d\n", i);
      return 1;
    } else if (i == 0) {
      handle_v[i] = handle;
    }
    bmrt_v[i] = bmrt_create(handle_v[i]);
    if (!bmrt_v[i]) { printf("[BENCH] ERR bmrt_create inst=%d\n", i); return 1; }
    if (!bmrt_load_bmodel(bmrt_v[i], cfg.bmodel.c_str())) {
      printf("[BENCH] ERR load bmodel %s (inst=%d)\n", cfg.bmodel.c_str(), i);
      return 1;
    }
  }
  double load_s = now_s() - t_load0;
  void *p_bmrt = bmrt_v[0];

  const char *net = cfg.net_name.empty() ? bmrt_get_network_name(p_bmrt, 0)
                                         : cfg.net_name.c_str();
  const bm_net_info_t *ni = bmrt_get_network_info(p_bmrt, net);
  if (!ni) { printf("[BENCH] ERR net info %s\n", net); return 1; }

  int in_n = ni->input_num, out_n = ni->output_num;
  int bmodel_core_num = ni->core_num > 0 ? ni->core_num : 1;

  std::vector<std::vector<int>> slot_cores;
  int clamped = 0;
  if (!cfg.bind.empty()) slot_cores = parse_groups(cfg.bind);
  else {
    slot_cores = auto_slots(bmodel_core_num, chip_core_num);
    clamped = clamp_multicore_slots(slot_cores, bmodel_core_num, cfg.allow_multi_slots);
  }
  if (cfg.slots > 0 && (size_t)cfg.slots < slot_cores.size())
    slot_cores.resize(cfg.slots);

  if (ninst > 1) {
    if ((int)slot_cores.size() == ninst) {
      // --bind already provides one core group per instance (distinct cores)
    } else {
      // one slot per instance, all bound to the same core group (bind[0] or auto[0])
      std::vector<int> cl = slot_cores.empty() ? std::vector<int>{0} : slot_cores[0];
      slot_cores.assign(ninst, cl);
    }
    printf("[BENCH] NOTE --instances %d: per-instance core_list =", ninst);
    for (int s = 0; s < (int)slot_cores.size(); s++) {
      printf(" [");
      for (size_t k = 0; k < slot_cores[s].size(); k++)
        printf("%s%d", k ? "," : "", slot_cores[s][k]);
      printf("]");
    }
    printf("\n");
  }
  int nslots = (int)slot_cores.size();
  int threads = cfg.threads > 0 ? cfg.threads : nslots;
  if (threads > nslots) {
    printf("[BENCH] WARN thread_num=%d > slots=%d: %d thread(s) will share slots and serialize\n",
           threads, nslots, threads - nslots);
    if (cfg.strict) { printf("[BENCH] ERR --strict\n"); return 2; }
  }

  printf("[BENCH] bmodel=%s net=%s chip=0x%x(%s) chip_core_num=%u bmodel_core_num=%d "
         "dynamic=%d stage_num=%d in=%d out=%d\n",
         cfg.bmodel.c_str(), net, chipid, chip_name(chipid), chip_core_num, bmodel_core_num,
         (int)ni->is_dynamic, ni->stage_num, in_n, out_n);
  if (clamped > 0)
    printf("[BENCH] NOTE %d additional slot(s) for %d-core bmodel suppressed: two concurrent "
           "multi-core slots may hang older cv84x6 firmware; use --allow-multi-slots to "
           "override\n",
           clamped, bmodel_core_num);
  printf("[BENCH] mode=%s check_every=%d loopnum=%d warmup=%d threads=%d slots=%d load=%.2fs\n",
         cfg.check_every > 0 ? "check" : "perf", cfg.check_every, cfg.loopnum, cfg.warmup,
         threads, nslots, load_s);

  // ---- build slots (neuron only) ----
  std::vector<Slot> slots(nslots);
  for (int s = 0; s < nslots; s++) {
    Slot &sl = slots[s];
    sl.p_bmrt = bmrt_v[s % ninst];
    sl.handle = handle_v[s % ninst];
    sl.core_list = slot_cores[s];
    sl.core_mask = mask_of(sl.core_list);
    if (!bmrt_pre_alloc_neuron_multi_cores(sl.p_bmrt, net, 0, sl.core_list.data(),
                                           (int)sl.core_list.size()))
      printf("[BENCH] WARN slot[%d] pre_alloc failed\n", s);
    bm_device_mem_t nm = bmrt_get_neuron_memory(sl.p_bmrt, net, 0, sl.core_list.data(),
                                                (int)sl.core_list.size());
    sl.neuron_addr = bm_mem_get_device_addr(nm);
    sl.neuron_size = bm_mem_get_device_size(nm);
    printf("[BENCH] slot[%d] core_list=", s);
    for (size_t k = 0; k < sl.core_list.size(); k++)
      printf("%s%d", k ? "," : "", sl.core_list[k]);
    printf(" mask=0x%x neuron=0x%llx size=%.2fMB\n", sl.core_mask,
           (unsigned long long)sl.neuron_addr, sl.neuron_size / 1048576.0);
  }

  // ---- per-thread IO: every thread gets its own input/output device tensors ----
  std::vector<ThreadCtx> tctx(threads);
  for (int t = 0; t < threads; t++) {
    ThreadCtx &tc = tctx[t];
    tc.slot_id = t % nslots;
    void *tp_bmrt = slots[tc.slot_id].p_bmrt;
    bm_handle_t thd_handle = slots[tc.slot_id].handle;
    tc.in.resize(in_n);
    tc.out.resize(out_n);
    tc.out_bytes.resize(out_n);
    for (int i = 0; i < in_n; i++) {
      if (!bmrt_tensor(&tc.in[i], tp_bmrt, ni->input_dtypes[i], ni->stages[0].input_shapes[i])) {
        printf("[BENCH] ERR thread[%d] alloc input %d\n", t, i);
        return 1;
      }
      size_t bytes = ni->max_input_bytes[i] ? ni->max_input_bytes[i] : 1;
      // Distinct input per thread: if two kernels clobber a shared neuron the
      // result no longer matches this thread's own reference.
      char fill_byte = cfg.input_byte >= 0 ? (char)cfg.input_byte
                                           : (cfg.distinct_input ? (char)(t + 1) : 0);
      std::vector<char> fill(bytes, fill_byte);
      bm_memcpy_s2d(thd_handle, tc.in[i].device_mem, fill.data());
    }
    for (int i = 0; i < out_n; i++) {
      if (!bmrt_tensor(&tc.out[i], tp_bmrt, ni->output_dtypes[i], ni->stages[0].output_shapes[i])) {
        printf("[BENCH] ERR thread[%d] alloc output %d\n", t, i);
        return 1;
      }
      tc.out_bytes[i] = ni->max_output_bytes[i] ? ni->max_output_bytes[i] : 1;
    }
    if (cfg.check_every > 0) {
      tc.ref.resize(out_n);
      tc.host.resize(out_n);
      for (int i = 0; i < out_n; i++) {
        tc.ref[i].resize(tc.out_bytes[i]);
        tc.host[i].resize(tc.out_bytes[i]);
      }
    }
  }
  if (cfg.fill_out >= 0) {
    for (int t = 0; t < threads; t++) {
      for (int i = 0; i < out_n; i++) {
        std::vector<char> buf(tctx[t].out_bytes[i], (char)cfg.fill_out);
        bm_memcpy_s2d(slots[tctx[t].slot_id].handle, tctx[t].out[i].device_mem, buf.data());
      }
    }
    printf("[BENCH] filled all output buffers with 0x%02x before run\n", cfg.fill_out & 0xff);
  }
  if (getenv("BENCH_DUMP_IO")) {
    for (int i = 0; i < out_n; i++) {
      const bm_shape_t &sh = ni->stages[0].output_shapes[i];
      printf("[BENCH] out[%d] name=%s shape=[", i,
             ni->output_names[i] ? ni->output_names[i] : "?");
      for (int d = 0; d < sh.num_dims; d++) printf("%s%d", d ? "," : "", sh.dims[d]);
      printf("] bytes=%zu dtype=%d\n", (size_t)ni->max_output_bytes[i],
             (int)ni->output_dtypes[i]);
    }
    for (int t = 0; t < threads; t++) {
      printf("[BENCH] io thread[%d] slot=%d:", t, tctx[t].slot_id);
      for (int i = 0; i < in_n; i++)
        printf(" in%d=0x%llx", i,
               (unsigned long long)bm_mem_get_device_addr(tctx[t].in[i].device_mem));
      for (int i = 0; i < out_n; i++)
        printf(" out%d=0x%llx", i,
               (unsigned long long)bm_mem_get_device_addr(tctx[t].out[i].device_mem));
      printf("\n");
    }
  }

  // ---- serial golden phase (optional) ----
  // Runs one thread at a time, so the reference cannot be corrupted by a
  // concurrent kernel. Used by --deferred-check to separate "the kernels race"
  // from "the check path races".
  std::vector<std::vector<std::vector<char>>> golden;
  if (cfg.deferred) {
    golden.resize(threads);
    for (int t = 0; t < threads; t++) {
      ThreadCtx &tc = tctx[t];
      Slot &sl = slots[tc.slot_id];
      golden[t].resize(out_n);
      for (int i = 0; i < out_n; i++) golden[t][i].resize(tc.out_bytes[i]);
      bool ok = bmrt_launch_tensor_multi_cores(
          sl.p_bmrt, net, tc.in.data(), in_n, tc.out.data(), out_n, true, false,
          sl.core_list.data(), (int)sl.core_list.size());
      for (size_t c = 0; ok && c < sl.core_list.size(); c++)
        ok = bm_thread_sync_from_core(sl.handle, sl.core_list[c]) == BM_SUCCESS;
      if (!ok) { printf("[BENCH] ERR golden thread=%d\n", t); return 1; }
      for (int i = 0; i < out_n; i++)
        bm_memcpy_d2s(sl.handle, golden[t][i].data(), tc.out[i].device_mem);
      int gi = out_n > 15 ? 15 : out_n - 1;
      printf("[BENCH] golden thread=%d out%d=", t, gi);
      for (size_t b = 0; b < 8 && b < golden[t][gi].size(); b++)
        printf("%02x", (unsigned char)golden[t][gi][b]);
      printf("\n");
    }
  }

  // ---- run ----
  std::atomic<int> fail{0};
  std::atomic<int> mismatch{0};
  std::vector<std::vector<double>> per_thread_ms(threads);
  std::vector<double> run_window_s(threads, 0.0);   // warmup excluded, per thread
  std::vector<double> run_start_s(threads, 0.0);
  std::vector<double> run_end_s(threads, 0.0);
  double t0 = now_s();
  std::vector<std::thread> th;
  for (int t = 0; t < threads; t++) {
    th.emplace_back([&, t]() {
      ThreadCtx &tc = tctx[t];
      Slot &sl = slots[tc.slot_id];
      // 1:1 thread-to-slot mapping => this thread owns the neuron exclusively, so
      // no synchronization is involved at all. Only when threads > slots (several
      // threads share one neuron) do we need to serialize the "kernel running on
      // this neuron" window; that is done with a plain atomic flag + yield.
      const bool shared_slot = threads > nslots;
      per_thread_ms[t].reserve(cfg.loopnum);
      int total = cfg.warmup + cfg.loopnum;
      double run_start = 0.0;
      for (int l = 0; l < total; l++) {
        if (l == cfg.warmup) run_start = now_s();
        double a = now_s();
        SlotGuard sg(sl.busy, shared_slot);
        bool ok = bmrt_launch_tensor_multi_cores(
            sl.p_bmrt, net, tc.in.data(), in_n, tc.out.data(), out_n, true, false,
            sl.core_list.data(), (int)sl.core_list.size());
        if (ok) {
          for (size_t c = 0; c < sl.core_list.size(); c++) {
            if (bm_thread_sync_from_core(sl.handle, sl.core_list[c]) != BM_SUCCESS) {
              printf("[BENCH] ERR sync thread=%d core=%d loop=%d\n", t,
                     sl.core_list[c], l);
              ok = false;
              break;
            }
          }
        } else {
          printf("[BENCH] ERR launch thread=%d loop=%d\n", t, l);
        }
        if (!ok) { fail++; break; }

        if (cfg.check_every > 0 && !cfg.deferred && (l % cfg.check_every == 0)) {
          for (int i = 0; i < out_n; i++)
            bm_memcpy_d2s(sl.handle, tc.host[i].data(), tc.out[i].device_mem);
          if (l < cfg.warmup) {
            // warmup round: copy out but do not compare (ref not established yet)
          } else if (l == cfg.warmup) {
            for (int i = 0; i < out_n; i++) tc.ref[i] = tc.host[i];
          } else {
            for (int i = 0; i < out_n; i++) {
              if (memcmp(tc.ref[i].data(), tc.host[i].data(), tc.out_bytes[i]) != 0) {
                mismatch++;
                unsigned long long da =
                    (unsigned long long)bm_mem_get_device_addr(tc.out[i].device_mem);
                ssize_t first = -1;
                for (size_t b = 0; b < tc.out_bytes[i]; b++) {
                  if (tc.ref[i][b] != tc.host[i][b]) { first = (ssize_t)b; break; }
                }
                printf("[BENCH] MISMATCH thread=%d loop=%d out=%d addr=0x%llx bytes=%zu first=%zd",
                       t, l, i, da, tc.out_bytes[i], first);
                if (first >= 0) {
                  printf(" ref=");
                  for (size_t b = first; b < tc.out_bytes[i] && b < (size_t)first + 8; b++)
                    printf("%02x", (unsigned char)tc.ref[i][b]);
                  printf(" cur=");
                  for (size_t b = first; b < tc.out_bytes[i] && b < (size_t)first + 8; b++)
                    printf("%02x", (unsigned char)tc.host[i][b]);
                }
                printf("\n");
                break;
              }
            }
          }
        }
        double dt = now_s() - a;
        if (l >= cfg.warmup) per_thread_ms[t].push_back(dt * 1000.0);
      }
      double run_end = now_s();
      run_window_s[t] = run_start > 0.0 ? (run_end - run_start) : 0.0;
      run_start_s[t] = run_start;
      run_end_s[t] = run_end;
    });
  }
  for (auto &x : th) x.join();
  if (cfg.post_sleep_ms > 0) {
    printf("[BENCH] post-run sleep %d ms before d2s\n", cfg.post_sleep_ms);
    std::this_thread::sleep_for(std::chrono::milliseconds(cfg.post_sleep_ms));
  }
  int deferred_mismatch = 0;
  if (cfg.deferred) {
    for (int t = 0; t < threads; t++) {
      ThreadCtx &tc = tctx[t];
      Slot &sl = slots[tc.slot_id];
      for (int i = 0; i < out_n; i++)
        bm_memcpy_d2s(sl.handle, tc.host[i].data(), tc.out[i].device_mem);
      for (int i = 0; i < out_n; i++) {
        int gi = i;
        if (memcmp(golden[t][i].data(), tc.host[i].data(), tc.out_bytes[i]) != 0) {
          deferred_mismatch++;
          printf("[BENCH] DEFERRED-MISMATCH thread=%d out=%d", t, gi);
          ssize_t first = -1;
          for (size_t b = 0; b < tc.out_bytes[i]; b++)
            if (golden[t][i][b] != tc.host[i][b]) { first = (ssize_t)b; break; }
          printf(" first=%zd ref=", first);
          for (size_t b = (first < 0 ? 0 : (size_t)first);
               b < tc.out_bytes[i] && b < (size_t)(first + 8); b++)
            printf("%02x", (unsigned char)golden[t][i][b]);
          printf(" cur=");
          for (size_t b = (first < 0 ? 0 : (size_t)first);
               b < tc.out_bytes[i] && b < (size_t)(first + 8); b++)
            printf("%02x", (unsigned char)tc.host[i][b]);
          printf("\n");
        }
      }
      int gi = out_n > 15 ? 15 : out_n - 1;
      printf("[BENCH] final thread=%d out%d=", t, gi);
      for (size_t b = 0; b < 8 && b < tc.host[gi].size(); b++)
        printf("%02x", (unsigned char)tc.host[gi][b]);
      printf("\n");
    }
    printf("[BENCH] DEFERRED total_mismatch=%d\n", deferred_mismatch);
  }
  if (!cfg.dump_dir.empty()) {
    for (int t = 0; t < threads; t++) {
      ThreadCtx &tc = tctx[t];
      Slot &sl = slots[tc.slot_id];
      for (int i = 0; i < out_n; i++) {
        std::vector<char> buf(tc.out_bytes[i]);
        bm_memcpy_d2s(sl.handle, buf.data(), tc.out[i].device_mem);
        char fn[512];
        snprintf(fn, sizeof(fn), "%s/t%d_o%d.bin", cfg.dump_dir.c_str(), t, i);
        FILE *fp = fopen(fn, "wb");
        if (fp) { fwrite(buf.data(), 1, buf.size(), fp); fclose(fp); }
      }
    }
  }
  double wall = now_s() - t0;
  // Effective wall must cover the whole non-warmup interval. Using the slowest
  // single-thread window would over-report throughput when threads share a slot.
  // Folded after join, so no shared clock state is touched by workers.
  double span_begin = 1e18, span_end = 0.0;
  for (int t = 0; t < threads; t++) {
    if (run_start_s[t] <= 0.0) continue;
    span_begin = std::min(span_begin, run_start_s[t]);
    span_end = std::max(span_end, run_end_s[t]);
  }
  double eff_wall = (span_end > span_begin) ? (span_end - span_begin) : 0.0;
  if (eff_wall <= 0.0)
    for (double v : run_window_s) eff_wall = std::max(eff_wall, v);

  // ---- stats ----
  std::vector<double> all;
  for (auto &v : per_thread_ms) all.insert(all.end(), v.begin(), v.end());
  double done = (double)all.size();
  double throughput = eff_wall > 0 ? done / eff_wall : 0.0;

  printf("[BENCH] RESULT wall=%.3fs eff_wall=%.3fs done=%.0f loops=%d threads=%d slots=%d "
         "throughput=%.3f inf/s p50=%.1fms p99=%.1fms max=%.1fms fail=%d mismatch=%d\n",
         wall, eff_wall, done, cfg.loopnum, threads, nslots, throughput, percentile(all, 0.50),
         percentile(all, 0.99), all.empty() ? 0.0 : *std::max_element(all.begin(), all.end()),
         fail.load(), mismatch.load());

  if (!cfg.csv.empty()) {
    std::ofstream f(cfg.csv);
    f << "thread,loop,ms\n";
    for (int t = 0; t < threads; t++)
      for (size_t i = 0; i < per_thread_ms[t].size(); i++)
        f << t << "," << i << "," << per_thread_ms[t][i] << "\n";
  }

  int rc = (fail.load() > 0 || mismatch.load() > 0 || deferred_mismatch > 0) ? 1 : 0;
  printf("[BENCH] VERDICT %s\n", rc == 0 ? "PASS" : "FAIL");
  return rc;
}
