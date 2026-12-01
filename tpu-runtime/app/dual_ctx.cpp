// 在同一设备上加载同一个 bmodel，先串行跑再并发跑，检查并发结果是否仍然等于
// 串行参考输出。
//
//   用法: dual_ctx <model.bmodel> [iterations] [mode]
//
//   mode:
//     two-ctx      （默认）两个 bmruntime::Context(0)，即两个 bm_handle_t、
//                  两个独立的 Bmruntime 实例
//     shared-hdl   两个 bmruntime::Context(handle) 共用一个 bm_handle_t
//                  （一次 bm_dev_request），即两个 Bmruntime 实例共享句柄
//     one-ctx      一个 bmruntime::Context(0) 加同一 net 的两个 Network 对象，
//                  即一个 Bmruntime 实例、共享 net 上下文
//     same-input   two-ctx，但两个线程喂同一份输入（用于区分“缓冲互相踩”
//                  与“读得太早”）
//     locked       two-ctx，但用应用层互斥锁把 Forward() 串行化
//                  （对照组：证明线程本身没问题）
//     single       只用一份 context / 一个 net；每次运行都与第一次的结果比较
//                  （用于多进程并发跑的场景）
//
//   环境变量: DUAL_CTX_ALT_INPUT=1 启用“交替输入”模式 —— 每个实例准备两套不同的
//   随机输入，推理时交替使用（偶数轮 A、奇数轮 B），每轮与对应参考比较；若某轮输出
//   恰好等于另一套输入的参考，说明读到的是上一轮（旧数据），会单独统计“读旧值”。
//   该模式用于验证 Forward 返回后输出数据是否还没完全可见。
//
//   退出码: 0 = 输出完全一致，2 = 复现了数据错乱，1 = 搭建失败
//
// 只使用 bmruntime 的公开 C++ API，因此同一个可执行文件可以分别链接
// 修复前 / 修复后的 libbmrt.so 运行。
#include <bmruntime_cpp.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

static void Check(bm_status_t status, const char *what) {
  if (status != BM_SUCCESS) {
    std::fprintf(stderr, "%s failed: %d\n", what, static_cast<int>(status));
    std::exit(1);
  }
}

using Bytes = std::vector<unsigned char>;

static uint64_t Hash(const Bytes &data) {  // FNV-1a, 64 bit
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : data) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h;
}

static void RunOnce(bmruntime::Network &net, const Bytes &in, Bytes &out) {
  auto *tensor = net.Inputs()[0];
  if (in.size() != tensor->ByteSize()) {
    std::fprintf(stderr, "input byte size mismatch: %zu vs %zu\n", in.size(),
                 static_cast<size_t>(tensor->ByteSize()));
    std::exit(1);
  }
  Check(tensor->CopyFrom(in.data(), in.size()), "CopyFrom");
  Check(net.Forward(true), "Forward");
  // 诊断用：把 d2s 拷贝延迟到远大于 kernel 执行时间。如果加延迟后结果变稳定，
  // 说明 mismatch 是“读得太早”（sync 在 kernel 跑完前就返回了），而不是算错了。
  static const unsigned copy_delay_us = [] {
    const char *s = getenv("DUAL_CTX_COPY_DELAY_US");
    return s ? (unsigned)atoi(s) : 0u;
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

static size_t OutputBytes(bmruntime::Network &net) {
  size_t total = 0;
  for (const auto *t : net.Outputs()) total += t->ByteSize();
  return total;
}

// 用默认 stage_id 创建的 Network 在第一次 launch 前必须先 Reshape 一次，
// 即使形状没有变化。
static void PrepareNet(bmruntime::Network &net) {
  for (auto *t : net.Inputs()) {
    const bm_shape_t shape = t->tensor()->shape;
    Check(t->Reshape(shape), "Reshape");
  }
}

// 首个输入 tensor 的设备地址：用来观察两个实例在设备上用的是同一块还是
// 不同块的缓冲区
static uint64_t InputAddr(bmruntime::Network &net) {
  const bm_tensor_t *t = net.Inputs()[0]->tensor();
  return bm_mem_get_device_addr(t->device_mem);
}

static void PrintMismatch(const char *who, int iter, const Bytes &got,
                          const Bytes &ref) {
  size_t first = 0, ndiff = 0;
  const size_t n = got.size() < ref.size() ? got.size() : ref.size();
  for (size_t i = 0; i < n; ++i) {
    if (got[i] != ref[i]) {
      if (ndiff == 0) first = i;
      ++ndiff;
    }
  }
  std::printf("  %s iter=%d: %zu/%zu bytes differ, first at %zu\n", who, iter,
              ndiff, n, first);
  std::printf("    ref[%zu..+8)=%02x%02x%02x%02x %02x%02x%02x%02x", first,
              ref.size() > first + 4 ? ref[first] : 0,
              ref.size() > first + 5 ? ref[first + 1] : 0,
              ref.size() > first + 6 ? ref[first + 2] : 0,
              ref.size() > first + 7 ? ref[first + 3] : 0,
              ref.size() > first + 8 ? ref[first + 4] : 0,
              ref.size() > first + 9 ? ref[first + 5] : 0,
              ref.size() > first + 10 ? ref[first + 6] : 0,
              ref.size() > first + 11 ? ref[first + 7] : 0);
  std::printf("  hash_ref=%016llx hash_got=%016llx\n",
              static_cast<unsigned long long>(Hash(ref)),
              static_cast<unsigned long long>(Hash(got)));
}

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "usage: %s <model.bmodel> [iterations] [mode]\n"
                 "  mode: two-ctx (default) | shared-hdl | one-ctx | locked | "
                 "single | same-input\n",
                 argv[0]);
    return 1;
  }
  const char *model = argv[1];
  const int iterations = argc > 2 ? std::atoi(argv[2]) : 10;
  const std::string mode = argc > 3 ? argv[3] : "two-ctx";
  const bool shared_handle = mode == "shared-hdl";
  const bool one_ctx = mode == "one-ctx";
  const bool locked = mode == "locked";
  const bool single = mode == "single";
  const bool same_input = mode == "same-input";
  bool alt_input = getenv("DUAL_CTX_ALT_INPUT") != nullptr;
  if (alt_input && same_input) {
    std::printf("提示：same-input 模式下两套输入相同，交替输入无意义，已禁用\n");
    alt_input = false;
  }
  if (!shared_handle && !one_ctx && !locked && !single && !same_input &&
      mode != "two-ctx") {
    std::fprintf(stderr, "unknown mode: %s\n", mode.c_str());
    return 1;
  }

  // 两个独立 bm_handle_t，或一个共享句柄，或只用一份 context
  std::unique_ptr<bmruntime::Context> ctx_a, ctx_b;
  bm_handle_t shared = NULL;
  if (shared_handle) {
    Check(bm_dev_request(&shared, 0), "bm_dev_request");
    ctx_a.reset(new bmruntime::Context(shared));
    ctx_b.reset(new bmruntime::Context(shared));
  } else {
    ctx_a.reset(new bmruntime::Context(0));
    if (one_ctx || single) {
      ctx_b.reset();  // net_b is created on ctx_a
    } else {
      ctx_b.reset(new bmruntime::Context(0));
    }
  }
  bmruntime::Context &ctx_for_b = (one_ctx || single) ? *ctx_a : *ctx_b;

  unsigned int chipid = 0;
  if (bm_get_chipid(ctx_a->handle(), &chipid) == BM_SUCCESS)
    std::printf("chipid=0x%x\n", chipid);
  Check(ctx_a->load_bmodel(model), "load_bmodel A");
  if (!one_ctx && !single) Check(ctx_b->load_bmodel(model), "load_bmodel B");

  std::vector<const char *> names;
  ctx_a->get_network_names(&names);
  if (names.empty()) {
    std::fprintf(stderr, "no network in bmodel\n");
    return 1;
  }
  std::printf("mode=%s net=%s networks=%zu\n", mode.c_str(), names[0],
              names.size());

  bmruntime::Network net_a(*ctx_a, names[0]);
  bmruntime::Network net_b(ctx_for_b, names[0]);
  PrepareNet(net_a);
  PrepareNet(net_b);
  std::printf(
      "input_mem: a=0x%llx b=0x%llx (same=%s)\n",
      static_cast<unsigned long long>(InputAddr(net_a)),
      static_cast<unsigned long long>(InputAddr(net_b)),
      InputAddr(net_a) == InputAddr(net_b) ? "yes" : "no");

  Bytes input_a(net_a.Inputs()[0]->ByteSize());
  Bytes input_b(input_a.size());
  // 交替输入模式下每个实例的第二套输入（A2/B2）
  Bytes input_a2(input_a.size());
  Bytes input_b2(input_a.size());
  for (size_t i = 0; i < input_a.size(); ++i) {
    input_a[i] = static_cast<unsigned char>((i * 31u + 7u) & 0xffu);
    input_b[i] = static_cast<unsigned char>((i * 17u + 101u) & 0xffu);
    input_a2[i] = static_cast<unsigned char>((i * 53u + 23u) & 0xffu);
    input_b2[i] = static_cast<unsigned char>((i * 71u + 59u) & 0xffu);
  }
  if (same_input) input_b = input_a;
  std::printf("input=%zu bytes, output=%zu bytes\n", input_a.size(),
              OutputBytes(net_a));

  // 串行参考：每份 context 用自己的输入。串行执行时即使 neuron 缓冲区是共用的
  // 也无害，所以这里两者都必须对得上。
  Bytes ref_a, ref_b, tmp;
  Bytes ref_a2, ref_b2, tmp2;
  RunOnce(net_a, input_a, ref_a);
  RunOnce(net_b, input_b, ref_b);
  RunOnce(net_b, input_a, tmp);
  if (ref_a != tmp || (!same_input && ref_a == ref_b)) {
    std::printf("SERIAL-FAIL: contexts disagree or inputs are indistinguishable\n");
    return 1;
  }
  if (alt_input) {
    // 第二套输入的参考，并检查两份 context 一致、两套输入可区分
    RunOnce(net_a, input_a2, ref_a2);
    RunOnce(net_b, input_b2, ref_b2);
    RunOnce(net_b, input_a2, tmp2);
    if (ref_a2 != tmp2 || ref_a == ref_a2) {
      std::printf("SERIAL-FAIL: contexts disagree or the two input sets are "
                  "indistinguishable\n");
      return 1;
    }
    std::printf("交替输入已启用：input A/B hash_a=%016llx ref B hash=%016llx\n",
                static_cast<unsigned long long>(Hash(input_a)),
                static_cast<unsigned long long>(Hash(ref_a2)));
  } else {
    ref_a2 = ref_a;
    ref_b2 = ref_b;
  }
  std::printf("serial ref: hash_a=%016llx hash_b=%016llx\n",
              static_cast<unsigned long long>(Hash(ref_a)),
              static_cast<unsigned long long>(Hash(ref_b)));

  if (single) {
    // 完全没有第二个实例：每次运行都必须复现自己的参考结果。
    // 交替输入模式下偶数轮用 A、奇数轮用 B，各自与对应参考比较。
    Bytes cur;
    size_t bad = 0, stale = 0;
    for (int i = 0; i < iterations; ++i) {
      const bool use_b = alt_input && (i % 2 == 1);
      RunOnce(net_a, use_b ? input_a2 : input_a, cur);
      const Bytes &expect = use_b ? ref_a2 : ref_a;
      if (cur != expect) {
        if (alt_input && cur == (use_b ? ref_a : ref_a2)) {
          ++stale;
        } else if (bad == 0) {
          PrintMismatch("single", i, cur, expect);
        }
        ++bad;
      }
    }
    std::printf("SINGLE: %zu of %d runs differ from their serial reference",
                bad, iterations);
    if (alt_input) std::printf("（其中读旧值 %zu 次）", stale);
    std::printf("\n");
    return bad ? 2 : 0;
  }

  static std::mutex s_launch_mutex;
  // in_a/in_b 与 ref_a/ref_b 是两套输入及其参考；未启用交替输入时
  // in_b/ref_b 等于 in_a/ref_a，行为与原来一致
  auto worker = [&](bmruntime::Network *net, const Bytes &in_a,
                    const Bytes &in_b, const Bytes &ref_a,
                    const Bytes &ref_b, const char *who, size_t *stale_out) {
    size_t bad = 0, stale = 0;
    Bytes out;
    for (int i = 0; i < iterations; ++i) {
      const bool use_b = alt_input && (i % 2 == 1);
      const Bytes &in = use_b ? in_b : in_a;
      const Bytes &expect = use_b ? ref_b : ref_a;
      if (locked) {
        std::lock_guard<std::mutex> g(s_launch_mutex);
        RunOnce(*net, in, out);
      } else {
        RunOnce(*net, in, out);
      }
      if (out != expect) {
        if (alt_input && out == (use_b ? ref_a : ref_b)) {
          ++stale;  // 输出等于另一套输入的结果：读到上一轮数据
        } else if (bad == 0) {
          PrintMismatch(who, i, out, expect);
        }
        ++bad;
      }
    }
    *stale_out = stale;
    return bad;
  };

  // 先预热再计时：串行和并发做的工作量相同。
  Bytes out;
  RunOnce(net_a, input_a, out);
  RunOnce(net_b, input_b, out);

  auto now = [] { return std::chrono::steady_clock::now(); };
  const auto t0 = now();
  for (int i = 0; i < iterations; ++i) {
    const bool use_b = alt_input && (i % 2 == 1);
    RunOnce(net_a, use_b ? input_a2 : input_a, out);
    RunOnce(net_b, use_b ? input_b2 : input_b, out);
  }
  const auto t_serial = std::chrono::duration<double>(now() - t0).count();

  const Bytes &in_a2 = alt_input ? input_a2 : input_a;
  const Bytes &in_b2 = alt_input ? input_b2 : input_b;
  const Bytes &rf_a2 = alt_input ? ref_a2 : ref_a;
  const Bytes &rf_b2 = alt_input ? ref_b2 : ref_b;
  const auto t1 = now();
  size_t stale_a = 0, stale_b = 0;
  auto future_a = std::async(std::launch::async, worker, &net_a, input_a, in_a2,
                             ref_a, rf_a2, "A", &stale_a);
  auto future_b = std::async(std::launch::async, worker, &net_b, input_b, in_b2,
                             ref_b, rf_b2, "B", &stale_b);
  const size_t bad = future_a.get() + future_b.get();
  const auto t_parallel = std::chrono::duration<double>(now() - t1).count();

  std::printf("timing: serial=%.1f ms, parallel=%.1f ms (%.2fx)\n",
              t_serial * 1e3, t_parallel * 1e3, t_parallel / t_serial);
  if (alt_input) {
    std::printf("交替输入：开（A/B 交替），读旧值 a=%zu b=%zu\n", stale_a,
                stale_b);
  }
  std::printf("PARALLEL: %zu of %d runs differ from their serial reference\n",
              bad, iterations * 2);
  return bad ? 2 : 0;
}
