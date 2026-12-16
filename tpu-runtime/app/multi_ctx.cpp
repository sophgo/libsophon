// multi_ctx：多 bmodel / 多线程并发推理正确性测试工具（单子网 + 多子网模型可混合）。
//
// 功能与参数一览：
// | 功能 | 参数 / 用法 | 说明 |
// |---|---|---|
// | 单模型多线程 | <bmodel> --thread_num N | 同一 net 的 N 个实例并发（各自独立 io buffer） |
// | 多模型并发 | <bmodel1> <bmodel2> ... | 默认每个 bmodel 一个独立 Context |
// | 共享 Context | ... --share-ctx | 所有 bmodel 载入同一 Context（net 名必须唯一） |
// | 每线程固定网络 | ... --bind | 线程 t 只跑第 t%K 个 net（1:1 并发，多模型对照最干净） |
// | 交替输入 A/B | ... --alt-input | 每轮 A/B 交替；输出等于另一套参考时统计为“读旧值” |
// | 随机抽样对比 | ... --random-check V | V 整数=轮数；小数=百分比（0.05=5%）；0=不对比 |
// | 串行基线抽样 | ... --serial-samples N | 长跑时串行基线只跑 N 轮再外推（0=跳过） |
// | 轮数与线程数 | --iter N / --thread_num M | 每（线程,网络）组合轮数 / 并发线程数 |
//
// 诊断环境变量（只在排查问题时使用）：
// | 变量 | 作用 |
// |---|---|
// | MULTI_CTX_MANUAL_SYNC=N | 改为 Forward(false) + 显式 sync N 次，区分 sync 与数据可见性 |
// | MULTI_CTX_COPY_DELAY_US=N | Forward 返回后、取输出前延时 N us，检测“读得太早” |
// | MULTI_CTX_WARMUP=N | 预热 N 轮（不计数、不对比） |
//
// 正确性判定：主线程先串行为每个（线程,网络）组合生成参考输出，再让 M 个线程并发跑，
// 每次输出必须与自己的参考逐字节一致。单子网模型用 load 时的固定 neuron 槽（cv84x6
// 默认 core-fixed），多子网模型用 launch 时的每线程 neuron 租约（线程各自向
// runtime 借一块 neuron，本次推理的 subnet 共用，不绑核）；本工具用于验证两类
// 模型在同一进程内并发时互不干扰。
//
// 示例：
//   # 单子网模型 4 线程
//   multi_ctx resnet18_n0.bmodel --iter 2000 --thread_num 4 --alt-input
//   # 单子网 + 多子网混合，7 线程，随机 5% 对比
//   multi_ctx a.bmodel b.bmodel --iter 10000 --thread_num 7 --random-check 0.05
//   # 两个模型各占一个线程（1:1 对照）
//   multi_ctx a.bmodel b.bmodel --iter 2000 --thread_num 2 --bind --alt-input
//
// 退出码：0 = 全部一致，2 = 有 mismatch，1 = 搭建失败

#include <bmruntime_cpp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

// 程序返回码
static const int kExitOk = 0;
static const int kExitSetup = 1;
static const int kExitMismatch = 2;

using Bytes = std::vector<unsigned char>;

// 出错即退出：搭建阶段的任何失败都直接终止（退出码 1）
static void Check(bm_status_t status, const char *what) {
  if (status != BM_SUCCESS) {
    std::fprintf(stderr, "%s 失败，状态码 %d\n", what, static_cast<int>(status));
    std::exit(kExitSetup);
  }
}

// FNV-1a 64 位哈希，仅用于打印诊断信息
static uint64_t Hash(const Bytes &data) {
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : data) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h;
}

// 一个待测网络（来自某个 bmodel 的某个 net）
struct NetRef {
  const char *name = nullptr; // net 名（由 Context 内部持有，生命周期同 Context）
  int ctx_idx = 0;            // 所属 Context 下标
  int model_idx = 0;          // 所属 bmodel 下标
  std::string model_path;     // bmodel 路径（打印用）
};

// 每线程每网络的一份实例：独立的 Network 对象（独立输入输出缓冲）和参考输出
struct Combo {
  std::unique_ptr<bmruntime::Network> net;
  bm_handle_t handle = nullptr;
  Bytes input;    // 输入 A
  Bytes input_b;  // 输入 B（交替输入模式用）
  Bytes ref;      // 输入 A 的参考输出
  Bytes ref_b;    // 输入 B 的参考输出
  size_t bad = 0;     // 该组合的 mismatch 次数
  size_t stale = 0;   // 其中"输出等于另一套输入的结果"（读到上一轮/旧数据）的次数
};

// 按输入 tensor 的 dtype 生成有区分度的测试数据：
//   FLOAT32/FLOAT16 用小的合法浮点值（纯字节随机填充会产生 NaN，导致输出全相同）
//   整型直接用字节图案
static void FillInput(Bytes &buf, uint32_t dtype, int t, int net_idx,
                      int variant) {
  const uint32_t seed =
      static_cast<uint32_t>(t * 29 + net_idx * 37 + 7 + variant * 7919);
  if (dtype == 0 /*BM_FLOAT32*/) {
    float *p = reinterpret_cast<float *>(buf.data());
    const size_t n = buf.size() / sizeof(float);
    for (size_t i = 0; i < n; ++i) {
      p[i] = static_cast<float>((i * 13u + seed) % 1000u) * 0.001f;
    }
  } else if (dtype == 1 /*BM_FLOAT16*/) {
    uint16_t *p = reinterpret_cast<uint16_t *>(buf.data());
    const size_t n = buf.size() / sizeof(uint16_t);
    for (size_t i = 0; i < n; ++i) {
      // 0x0000~0x03FF 都是很小的正数，保证是合法 f16 而非 NaN/Inf
      p[i] = static_cast<uint16_t>((i * 13u + seed) % 1024u);
    }
  } else {
    for (size_t b = 0; b < buf.size(); ++b) {
      buf[b] = static_cast<unsigned char>(
          (b * (31u + 8u * static_cast<size_t>(t)) + seed + 13u * net_idx) & 0xffu);
    }
  }
}

// 一次推理：拷入输入 -> Forward -> 拷出输出
static void RunOnce(bmruntime::Network &net, const Bytes &in, Bytes &out,
                    bm_handle_t handle) {
  auto *tensor = net.Inputs()[0];
  if (in.size() != tensor->ByteSize()) {
    std::fprintf(stderr, "输入字节数不匹配：%zu 与 %zu\n", in.size(),
                 static_cast<size_t>(tensor->ByteSize()));
    std::exit(kExitSetup);
  }
  Check(tensor->CopyFrom(in.data(), in.size()), "CopyFrom");
  // 诊断用：MULTI_CTX_MANUAL_SYNC=N 时改为异步 launch 再显式 sync N 次，
  // 用于区分“Forward(true) 的 sync 没等够”与“kernel 数据本身回写有问题”。
  static const int manual_sync = [] {
    const char *s = getenv("MULTI_CTX_MANUAL_SYNC");
    return s ? atoi(s) : 0;
  }();
  if (manual_sync > 0) {
    Check(net.Forward(false), "Forward(false)");
    for (int i = 0; i < manual_sync; ++i) {
      Check(bm_thread_sync_from_core(handle, 0), "sync");
    }
  } else {
    Check(net.Forward(true), "Forward");
  }
  // 诊断用：Forward 返回后、取输出前人为延时。若加延时后 mismatch 消失，
  // 说明是“sync 提前返回（读得太早）”，而不是 neuron 数据被别的 kernel 踩坏。
  static const unsigned copy_delay_us = [] {
    const char *s = getenv("MULTI_CTX_COPY_DELAY_US");
    return s ? static_cast<unsigned>(atoi(s)) : 0u;
  }();
  if (copy_delay_us) usleep(copy_delay_us);
  out.clear();
  for (const auto *out_tensor : net.Outputs()) {
    const size_t n = out_tensor->ByteSize();
    const size_t offset = out.size();
    out.resize(offset + n);
    Check(out_tensor->CopyTo(out.data() + offset, n), "CopyTo");
  }
}

// 用默认 stage_id 创建的 Network 在第一次 launch 前必须先 Reshape 一次，
// 即使形状没有变化
static void PrepareNet(bmruntime::Network &net) {
  for (auto *t : net.Inputs()) {
    const bm_shape_t shape = t->tensor()->shape;
    Check(t->Reshape(shape), "Reshape");
  }
}

// 打印完整用法：功能表 + 诊断环境变量 + 示例
static void usage(const char *prog) {
  std::printf(
      "用法: %s <bmodel1> [<bmodel2> ...] [--iter N] [--thread_num M] [--share-ctx]\n"
      "          [--bind] [--alt-input] [--random-check V] [--serial-samples N]\n"
      "\n"
      "功能与参数：\n"
      "  单模型多线程      <bmodel> --thread_num N  同一 net 的 N 个实例并发\n"
      "  多模型并发        <bmodel1> <bmodel2> ...  默认每个 bmodel 一个独立 Context\n"
      "  共享 Context      --share-ctx              所有 bmodel 载入同一 Context\n"
      "  每线程固定网络    --bind                   线程 t 只跑第 t%%K 个 net\n"
      "  交替输入 A/B      --alt-input              每轮 A/B 交替，统计“读旧值”\n"
      "  随机抽样对比      --random-check V         V 整数=轮数；小数=百分比；0=不对比\n"
      "  串行基线抽样      --serial-samples N       串行基线只跑 N 轮再外推（0=跳过）\n"
      "  轮数 / 线程数     --iter N / --thread_num M\n"
      "\n"
      "诊断环境变量：\n"
      "  MULTI_CTX_MANUAL_SYNC=N      Forward(false) + 显式 sync N 次\n"
      "  MULTI_CTX_COPY_DELAY_US=N    Forward 后、取输出前延时 N us\n"
      "  MULTI_CTX_WARMUP=N           预热 N 轮（不计数、不对比）\n"
      "\n"
      "示例：\n"
      "  # 单子网模型 4 线程\n"
      "  %s resnet18_n0.bmodel --iter 2000 --thread_num 4 --alt-input\n"
      "  # 单子网 + 多子网混合，7 线程，随机 5%% 对比\n"
      "  %s a.bmodel b.bmodel --iter 10000 --thread_num 7 --random-check 0.05\n"
      "  # 两个模型各占一个线程（1:1 对照）\n"
      "  %s a.bmodel b.bmodel --iter 2000 --thread_num 2 --bind --alt-input\n"
      "  # 共用 Context（net 名必须唯一）\n"
      "  %s a.bmodel b.bmodel --iter 1000 --thread_num 4 --share-ctx\n",
      prog, prog, prog, prog, prog);
}

int main(int argc, char **argv) {
  std::vector<std::string> models;
  int iterations = 10;
  int threads = 4;
  int serial_samples = -1; // -1 表示按 min(iterations,100) 自动取
  // 随机对比：random_check_set 为 false 时每轮都对比；否则按轮数或百分比随机抽取
  bool random_check_set = false;
  int random_check_rounds = -1;                  // >=0 表示按轮数
  double random_check_ratio = 0.0;               // 小数表示百分比（0~1）
  bool share_ctx = false;
  bool bind_mode = false;
  bool alt_input = false;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--iter" && i + 1 < argc) {
      iterations = std::atoi(argv[++i]);
    } else if (arg == "--thread_num" && i + 1 < argc) {
      threads = std::atoi(argv[++i]);
    } else if (arg == "--serial-samples" && i + 1 < argc) {
      serial_samples = std::atoi(argv[++i]);
    } else if (arg == "--random-check" && i + 1 < argc) {
      const std::string v = argv[++i];
      random_check_set = true;
      if (v.find('.') != std::string::npos) {
        random_check_ratio = std::atof(v.c_str());
        if (random_check_ratio < 0.0 || random_check_ratio > 1.0) {
          std::fprintf(stderr, "百分比必须在 0 到 1 之间（如 0.05 表示 5%%）\n");
          return kExitSetup;
        }
      } else {
        random_check_rounds = std::atoi(v.c_str());
        if (random_check_rounds < 0) {
          std::fprintf(stderr, "随机对比轮数不能为负数\n");
          return kExitSetup;
        }
      }
    } else if (arg == "--share-ctx") {
      share_ctx = true;
    } else if (arg == "--bind") {
      bind_mode = true;
    } else if (arg == "--alt-input") {
      alt_input = true;
    } else if (arg == "--help" || arg == "-h") {
      usage(argv[0]);
      return kExitOk;
    } else if (!arg.empty() && arg[0] == '-') {
      std::fprintf(stderr, "未知选项：%s\n\n", arg.c_str());
      usage(argv[0]);
      return kExitSetup;
    } else {
      models.push_back(arg);
    }
  }
  if (models.empty()) {
    usage(argv[0]);
    return kExitSetup;
  }
  if (iterations <= 0 || threads <= 0) {
    std::fprintf(stderr, "迭代轮数和线程数必须为正数\n");
    return kExitSetup;
  }
  if (serial_samples < 0) serial_samples = iterations < 100 ? iterations : 100;
  if (serial_samples > iterations) serial_samples = iterations;

  // 计算实际要对比的轮数：
  //   未指定 --random-check → 所有轮都对比（默认行为）
  //   整数 K → min(K, 轮数)（轮数不足要求时全部轮次都对比）
  //   小数 p → round(轮数 * p)，0 表示完全不对比
  size_t compare_rounds = static_cast<size_t>(iterations);
  if (random_check_set) {
    if (random_check_rounds >= 0) {
      compare_rounds = static_cast<size_t>(random_check_rounds);
      if (compare_rounds > static_cast<size_t>(iterations))
        compare_rounds = static_cast<size_t>(iterations);
    } else {
      compare_rounds = static_cast<size_t>(std::llround(
          static_cast<double>(iterations) * random_check_ratio));
      if (compare_rounds > static_cast<size_t>(iterations))
        compare_rounds = static_cast<size_t>(iterations);
    }
  }

  // 1) 加载 bmodel：默认每个 bmodel 一个独立 Context（不同 bmodel 的 net 名可能
  //    相同），--share-ctx 时全部塞进同一个 Context（要求 net 名唯一）
  std::vector<std::unique_ptr<bmruntime::Context>> ctxs;
  std::vector<std::vector<NetRef>> nets_by_model;
  if (share_ctx) ctxs.emplace_back(new bmruntime::Context(0));
  for (size_t m = 0; m < models.size(); ++m) {
    if (!share_ctx) ctxs.emplace_back(new bmruntime::Context(0));
    const int ctx_idx = share_ctx ? 0 : static_cast<int>(ctxs.size()) - 1;

    // 记录加载前的 net 数量，加载后取新增的部分（--share-ctx 时会累积）
    std::vector<const char *> before;
    ctxs[ctx_idx]->get_network_names(&before);
    Check(ctxs[ctx_idx]->load_bmodel(models[m].c_str()), "加载 bmodel");

    std::vector<const char *> after;
    ctxs[ctx_idx]->get_network_names(&after);
    std::vector<NetRef> refs;
    for (size_t k = before.size(); k < after.size(); ++k) {
      NetRef ref;
      ref.name = after[k];
      ref.ctx_idx = ctx_idx;
      ref.model_idx = static_cast<int>(m);
      ref.model_path = models[m];
      refs.push_back(ref);
    }
    if (refs.empty()) {
      if (share_ctx) {
        // bmrt 加载同名的 net 时会静默跳过，所以这里能区分出"名字冲突"
        std::fprintf(stderr,
                     "bmodel[%s] 加载后没有新增 net：--share-ctx 下 net 名重复会被"
                     "丢弃（同一 Context 里按名字只能取到第一个 net）。"
                     "请改用默认的每个 bmodel 一个 Context。\n",
                     models[m].c_str());
      } else {
        std::fprintf(stderr, "bmodel[%s] 里没有 net\n", models[m].c_str());
      }
      return kExitSetup;
    }
    nets_by_model.push_back(std::move(refs));
  }

  // 把所有 net 摊平成一个列表，并检查 --share-ctx 下的重名（重名会让按名字取 net
  // 只能拿到第一个）
  std::vector<NetRef> nets;
  for (auto &v : nets_by_model)
    for (auto &r : v) nets.push_back(r);
  const int net_num = static_cast<int>(nets.size());
  if (share_ctx) {
    for (int a = 0; a < net_num; ++a) {
      for (int b = a + 1; b < net_num; ++b) {
        if (std::strcmp(nets[a].name, nets[b].name) == 0) {
          std::fprintf(stderr,
                       "--share-ctx 要求所有 bmodel 的 net 名唯一，但 net[%s] 重复"
                       "（bmodel: %s 与 %s）。请改用默认的每 bmodel 一个 Context。\n",
                       nets[a].name, nets[a].model_path.c_str(),
                       nets[b].model_path.c_str());
          return kExitSetup;
        }
      }
    }
  }

  unsigned int chipid = 0;
  if (bm_get_chipid(ctxs[0]->handle(), &chipid) == BM_SUCCESS)
    std::printf("chipid=0x%x\n", chipid);
  std::printf("bmodel 数=%zu 网络数=%d 线程数=%d 轮数=%d %s%s\n", models.size(),
              net_num, threads, iterations, share_ctx ? "share-ctx " : "",
              bind_mode ? "bind " : "");
  for (int m = 0; m < static_cast<int>(nets_by_model.size()); ++m) {
    for (const auto &r : nets_by_model[m]) {
      std::printf("  [bmodel %d] %s -> net=%s (context=%d)\n", m,
                  r.model_path.c_str(), r.name, r.ctx_idx);
    }
  }

  // 2) 每个线程要跑哪些网络：默认遍历全部，--bind 时固定一个
  std::vector<std::vector<int>> thread_nets(threads);
  for (int t = 0; t < threads; ++t) {
    if (bind_mode) {
      thread_nets[t].push_back(t % net_num);
    } else {
      for (int k = 0; k < net_num; ++k) thread_nets[t].push_back(k);
    }
  }

  // 3) 为每个（线程, 网络）组合创建独立的 Network 和输入数据
  std::vector<std::vector<Combo>> combos(threads);
  for (int t = 0; t < threads; ++t) {
    combos[t].resize(thread_nets[t].size());
    for (size_t j = 0; j < thread_nets[t].size(); ++j) {
      const NetRef &ref = nets[thread_nets[t][j]];
      Combo &c = combos[t][j];
      c.handle = ctxs[ref.ctx_idx]->handle();
      c.net.reset(
          new bmruntime::Network(*ctxs[ref.ctx_idx], ref.name));
      PrepareNet(*c.net);
      const size_t input_bytes = c.net->Inputs()[0]->ByteSize();
      c.input.resize(input_bytes);
      // 每个组合用不同图案，一旦 neuron/输入被别的推理踩了就会体现为错值
      FillInput(c.input, c.net->Inputs()[0]->tensor()->dtype, t,
                thread_nets[t][j], 0);
      if (alt_input) {
        c.input_b.resize(input_bytes);
        FillInput(c.input_b, c.net->Inputs()[0]->tensor()->dtype, t,
                  thread_nets[t][j], 1);
      }
    }
  }

  // 4) 主线程串行生成参考输出（交替输入模式下两套输入各生成一份）
  for (int t = 0; t < threads; ++t) {
    for (auto &c : combos[t]) {
      RunOnce(*c.net, c.input, c.ref, c.handle);
      if (alt_input) RunOnce(*c.net, c.input_b, c.ref_b, c.handle);
    }
  }
  // 参考输出最好彼此不同；某些模型（如检测类）对随机输入不敏感，输出可能相同，
  // 这时只提示一次，测试继续，但该模型的并发校验区分度受限
  std::vector<char> ref_warned(net_num, 0);
  for (int t = 0; t < threads; ++t) {
    for (size_t j = 0; j < combos[t].size(); ++j) {
      const int k = thread_nets[t][j];
      for (int t2 = 0; t2 < threads; ++t2) {
        for (size_t j2 = 0; j2 < combos[t2].size(); ++j2) {
          if (t == t2 && j == j2) continue;
          if (thread_nets[t2][j2] == k && combos[t][j].ref == combos[t2][j2].ref &&
              !ref_warned[k]) {
            ref_warned[k] = 1;
            std::fprintf(stderr,
                         "警告：net[%s] 上线程 %d 与线程 %d 的参考输出相同（模型对测试"
                         "输入不敏感），该模型的并发校验区分度受限\n",
                         nets[k].name, t, t2);
          }
        }
      }
    }
  }

  // 4.5) 随机对比：每线程独立抽取要校验的轮次（线程之间互不共享，覆盖更均匀）
  std::vector<std::vector<char>> do_compare(threads);
  {
    const uint64_t seed = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    for (int t = 0; t < threads; ++t) {
      do_compare[t].assign(iterations, 0);
      if (compare_rounds == 0) continue;
      if (compare_rounds >= static_cast<size_t>(iterations)) {
        std::fill(do_compare[t].begin(), do_compare[t].end(), 1);
        continue;
      }
      std::vector<int> idx(iterations);
      std::iota(idx.begin(), idx.end(), 0);
      std::mt19937_64 rng(seed + static_cast<uint64_t>(t) * 0x9E3779B97F4A7C15ull);
      std::shuffle(idx.begin(), idx.end(), rng);
      for (size_t k = 0; k < compare_rounds; ++k) do_compare[t][idx[k]] = 1;
    }
  }

  // 5) 串行基线：主线程依次跑 serial_samples 轮，再按轮数外推到全部轮数
  auto now = [] { return std::chrono::steady_clock::now(); };
  double t_serial = 0.0;
  if (serial_samples > 0) {
    const auto t0 = now();
    for (int r = 0; r < serial_samples; ++r) {
      for (int t = 0; t < threads; ++t) {
        for (size_t j = 0; j < combos[t].size(); ++j) {
          Bytes out;
          Combo &c = combos[t][j];
          const bool use_b = alt_input && (r % 2 == 1);
          RunOnce(*c.net, use_b ? c.input_b : c.input, out, c.handle);
        }
      }
    }
    t_serial = std::chrono::duration<double>(now() - t0).count() * iterations /
               serial_samples;
  }

  // 并发预热：部分平台首次多线程/多模型并发存在初始化竞争，可用环境变量
  // MULTI_CTX_WARMUP 指定预热轮数（预热轮不参与计数与对比）
  const int warmup = [] {
    const char *s = getenv("MULTI_CTX_WARMUP");
    return s ? atoi(s) : 0;
  }();

  // 6) 并发阶段：线程 t 第 r 轮按错开/顺序的方式挑选自己的网络
  std::vector<size_t> compared_by_thread(threads, 0);
  std::vector<std::thread> workers;
  const auto t1 = now();
  for (int t = 0; t < threads; ++t) {
    workers.emplace_back([&, t] {
      Bytes out;
      for (int w = 0; w < warmup; ++w) {
        for (size_t j = 0; j < combos[t].size(); ++j) {
          RunOnce(*combos[t][j].net, combos[t][j].input, out, combos[t][j].handle);
        }
      }
      for (int r = 0; r < iterations; ++r) {
        const bool check_this_round = do_compare[t][r] != 0;
        const size_t cnt = combos[t].size();
        for (size_t step = 0; step < cnt; ++step) {
          // 默认错开起点（rr），让同一时刻不同线程压在不同网络上，
          // 既能测同网络多线程，也能测跨网络并发
          size_t j = bind_mode ? 0 : (step + static_cast<size_t>(r + t)) % cnt;
          Combo &c = combos[t][j];
          // 交替输入：偶数轮用 A、奇数轮用 B，每轮期望的输出不同；
          // 若输出等于另一套输入的参考，说明读到的是上一轮（旧数据）
          const bool use_b = alt_input && (r % 2 == 1);
          RunOnce(*c.net, use_b ? c.input_b : c.input, out, c.handle);
          if (!check_this_round) continue;
          ++compared_by_thread[t];
          const Bytes &expect = use_b ? c.ref_b : c.ref;
          if (out != expect) {
            if (alt_input && out == (use_b ? c.ref : c.ref_b)) {
              if (c.stale == 0) {
                std::printf(
                    "  线程%d net[%s] 第%d轮：输出等于上一轮输入的结果（读旧值），"
                    "输入=%s\n",
                    t, nets[thread_nets[t][j]].name, r, use_b ? "B" : "A");
              }
              ++c.stale;
            }
          }
          if (out != expect) {
            if (c.bad == 0) {
              size_t first = 0, ndiff = 0;
              const size_t n = out.size() < c.ref.size() ? out.size() : c.ref.size();
              for (size_t b = 0; b < n; ++b) {
                if (out[b] != c.ref[b]) {
                  if (ndiff == 0) first = b;
                  ++ndiff;
                }
              }
              std::printf(
                  "  线程%d net[%s] 第%d轮：%zu/%zu 字节不同，首个差异在 %zu "
                  "(参考 hash=%016llx 实际 hash=%016llx)\n",
                  t, nets[thread_nets[t][j]].name, r, ndiff, n, first,
                  static_cast<unsigned long long>(Hash(c.ref)),
                  static_cast<unsigned long long>(Hash(out)));
            }
            ++c.bad;
          }
        }
      }
    });
  }
  for (auto &w : workers) w.join();
  const double t_parallel = std::chrono::duration<double>(now() - t1).count();

  // 7) 汇总：按 bmodel/net 统计 mismatch，并给出随机对比的正确率
  size_t total_bad = 0;
  std::vector<size_t> bad_by_net(net_num, 0);
  for (int t = 0; t < threads; ++t) {
    for (size_t j = 0; j < combos[t].size(); ++j) {
      bad_by_net[thread_nets[t][j]] += combos[t][j].bad;
      total_bad += combos[t][j].bad;
    }
  }
  size_t total_stale = 0;
  for (int t = 0; t < threads; ++t) {
    for (auto &c : combos[t]) total_stale += c.stale;
  }
  for (int k = 0; k < net_num; ++k) {
    std::printf("  net[%s]（%s）: mismatch %zu\n", nets[k].name,
                nets[k].model_path.c_str(), bad_by_net[k]);
  }
  if (alt_input) {
    std::printf("交替输入：开（A/B 交替），其中输出等于上一轮结果（读旧值）%zu 次\n",
                total_stale);
  }
  if (serial_samples > 0) {
    std::printf("耗时：串行 %.1f ms（%d 轮样本外推），并发 %.1f ms（%.2fx）\n",
                t_serial * 1e3, serial_samples, t_parallel * 1e3,
                t_parallel / t_serial);
  } else {
    std::printf("耗时：并发 %.1f ms（串行计时已跳过）\n", t_parallel * 1e3);
  }
  int total_runs = 0;
  for (int t = 0; t < threads; ++t) {
    total_runs += iterations * static_cast<int>(combos[t].size());
  }
  size_t total_compared = 0;
  for (int t = 0; t < threads; ++t) total_compared += compared_by_thread[t];
  if (compare_rounds == 0) {
    std::printf("随机对比：不对比（--random-check 0），本次只跑不校验\n");
  } else if (compare_rounds >= static_cast<size_t>(iterations)) {
    std::printf("随机对比：全轮对比（每线程 %d 轮），共对比 %zu 次\n",
                iterations, total_compared);
  } else {
    std::printf("随机对比：每线程随机 %zu / %d 轮（%.2f%%），共对比 %zu 次\n",
                compare_rounds, iterations,
                100.0 * static_cast<double>(compare_rounds) /
                    static_cast<double>(iterations),
                total_compared);
  }
  if (total_compared > 0) {
    std::printf("随机对比正确率：%.4f%%（一致 %zu / 对比 %zu）\n",
                100.0 * static_cast<double>(total_compared - total_bad) /
                    static_cast<double>(total_compared),
                total_compared - total_bad, total_compared);
  }
  std::printf("MULTI: %zu / %d 次推理与各自的串行参考不一致\n", total_bad,
              total_runs);
  return total_bad ? kExitMismatch : kExitOk;
}
