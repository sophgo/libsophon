// ============================================================================
// BM1688 bmruntime 双 context 动态 shape 回填 bug 复现 demo
// 【复现版：LM context 先创建】—— 预期 step3 VM 输出 shape 被错误回填
//
// 时序：LM ctx 创建 → VM ctx 创建 → VM 推理(312) → LM 真实 prefill(32 层) →
//       VM 推理(1008) ← 污染观察点
//
// 对照版 repro_vm_first.cpp 与本文件唯一差异：main() 中两个 ctx 创建顺序互换。
//
// 用法：./repro_lm_first <lm.bmodel> <vm.bmodel> <inputs_dir_312> <inputs_dir_1008>
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <chrono>
#include <vector>
#include <string>
#include "bmruntime_interface.h"

// ---------- 通用工具 ----------
static int load_file(const char *path, void **buf, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    *buf = malloc(*len ? *len : 1);
    if (fread(*buf, 1, *len, f) != *len) { fclose(f); free(*buf); return -1; }
    fclose(f);
    return 0;
}

// stage 内存包装成 tensor（本 demo 所有网络 IO 均用 bmruntime 加载时预分配的
// stages[0].input_mems/output_mems）
static void tensor_of(bm_tensor_t &t, const bm_net_info_t *net, int i, int is_in)
{
    if (is_in)
        bmrt_tensor_with_device(&t, net->stages[0].input_mems[i],
                                net->input_dtypes[i], net->stages[0].input_shapes[i]);
    else
        bmrt_tensor_with_device(&t, net->stages[0].output_mems[i],
                                net->output_dtypes[i], net->stages[0].output_shapes[i]);
}

// ---------- Context ----------
struct Ctx {
    bm_handle_t handle = nullptr;
    void *bmrt = nullptr;                     // 每个 Ctx 一个 bmruntime context
    const bm_net_info_t *net = nullptr;       // VM: 唯一网络
};

static int ctx_load(Ctx &c, const char *bmodel)
{
    c.bmrt = bmrt_create(c.handle);
    if (!c.bmrt) return -1;
    bmrt_set_flags(c.bmrt, BM_RUNTIME_SHARE_MEM);
    if (!bmrt_load_bmodel(c.bmrt, bmodel)) return -1;
    return 0;
}

// ---------- VM 推理（动态 shape 网络，污染观察点） ----------
struct VmRun {
    std::vector<int> out_shape;   // launch 后输出 tensor 的 shape 回填值
    std::vector<float> feat;      // 按回填 shape 拷回的输出
    double launch_ms = 0;
};

// 10 个输入文件按固定序装载（i32×5 + fp32×5）；split_hws 输入吃 mesh_pos_ids.bin
struct VmInputs {
    std::vector<std::vector<int32_t>> i32;
    std::vector<std::vector<float>>   f32;
};

static VmInputs vm_load_inputs(const std::string &dir)
{
    VmInputs v;
    struct ND { const char *file; int is_i32; } files[] = {
        {"input",0},{"mesh_pos_ids",1},
        {"pos_interp_idx0",1},{"pos_interp_idx1",1},{"pos_interp_idx2",1},{"pos_interp_idx3",1},
        {"pos_interp_wt0",0},{"pos_interp_wt1",0},{"pos_interp_wt2",0},{"pos_interp_wt3",0},
    };
    for (auto &nd : files) {
        void *b = nullptr; size_t l = 0;
        if (load_file((dir + "/" + nd.file + ".bin").c_str(), &b, &l) != 0) {
            fprintf(stderr, "load %s failed\n", nd.file); exit(1);
        }
        if (nd.is_i32) v.i32.push_back({(int32_t*)b, (int32_t*)b + l/4});
        else           v.f32.push_back({(float*)b, (float*)b + l/4});
        free(b);
    }
    return v;
}

static int vm_run(Ctx &vm, const VmInputs &inp, int num_patch, VmRun &run)
{
    const bm_net_info_t *net = vm.net;
    std::vector<bm_tensor_t> in_t(net->input_num);
    for (int i = 0; i < net->input_num; i++) {
        bm_shape_t sh = net->stages[0].input_shapes[i];
        // 动态维 = 维值最大的维（编译期 max=3840），运行时改写为 num_patch
        int dyn = 0;
        for (int d = 1; d < sh.num_dims; d++)
            if (sh.dims[d] > sh.dims[dyn]) dyn = d;
        if (sh.dims[dyn] >= num_patch) sh.dims[dyn] = num_patch;
        bmrt_tensor_with_device(&in_t[i], net->stages[0].input_mems[i],
                                net->input_dtypes[i], sh);
        uint64_t cnt = bmrt_shape_count(&sh);
        // 按输入名取 host 缓冲
        const char *nm = net->input_names[i];
        const void *src = nullptr;
        if      (!strcmp(nm, "input"))     src = inp.f32[0].data();
        else if (!strcmp(nm, "split_hws")) src = inp.i32[0].data();
        else for (int k = 0; k < 4 && !src; k++) {
            char buf[32];
            snprintf(buf, sizeof(buf), "pos_interp_idx%d", k);
            if (!strcmp(nm, buf)) { src = inp.i32[1+k].data(); break; }
            snprintf(buf, sizeof(buf), "pos_interp_wt%d", k);
            if (!strcmp(nm, buf)) { src = inp.f32[1+k].data(); break; }
        }
        if (!src) { fprintf(stderr, "no buf for %s\n", nm); return -1; }
        bm_memcpy_s2d_partial(vm.handle, in_t[i].device_mem, (void*)src, (unsigned)(cnt*4));
    }
    std::vector<bm_tensor_t> out_t(net->output_num);
    for (int i = 0; i < net->output_num; i++)
        bmrt_tensor_with_device(&out_t[i], net->stages[0].output_mems[i],
                                net->output_dtypes[i], net->stages[0].output_shapes[i]);

    auto t0 = std::chrono::steady_clock::now();
    int core_list[2] = {0, 0};
    bool ok = bmrt_launch_tensor_multi_cores(vm.bmrt, net->name,
                                             in_t.data(), net->input_num,
                                             out_t.data(), net->output_num,
                                             true, false, core_list, 1);
    if (!ok) { fprintf(stderr, "[VM] launch failed\n"); return -1; }
    bm_thread_sync_from_core(vm.handle, 0);
    run.launch_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();

    // === 污染观察点：输出 shape 回填值 ===
    run.out_shape.clear();
    for (int d = 0; d < out_t[0].shape.num_dims; d++)
        run.out_shape.push_back(out_t[0].shape.dims[d]);
    uint64_t cnt = bmrt_shape_count(&out_t[0].shape);
    run.feat.resize(cnt);
    bm_memcpy_d2s_partial(vm.handle, run.feat.data(), out_t[0].device_mem, (unsigned)(cnt*4));
    return 0;
}

static void vm_report(const char *tag, const VmRun &run)
{
    printf("%s: launch_ms=%.1f out_shape=", tag, run.launch_ms);
    for (int d : run.out_shape) printf("%d,", d);
    printf(" feat[0..3]=");
    for (int k = 0; k < 4 && k < (int)run.feat.size(); k++) printf(" %.4f", run.feat[k]);
    printf("\n");
}

// ---------- LM 真实 prefill（embedding → 32 层 block launch + KV 拷贝 → 首 token） ----------
struct LmFull {
    Ctx *lm = nullptr;
    const bm_net_info_t *net_embed = nullptr;
    const bm_net_info_t *net_lm = nullptr;       // lm_head
    const bm_net_info_t *net_greedy = nullptr;
    std::vector<const bm_net_info_t*> blocks;      // block_0..31（动态）
    std::vector<const bm_net_info_t*> blocks_cache;// block_cache_0..31
    int hidden = 2560;
    int token_length = 0;
    uint16_t mask_value = 0xC61C;   // bf16(-9984)
};

static int lm_init(LmFull &F, Ctx &lm)
{
    F.lm = &lm;
    F.net_embed = bmrt_get_network_info(lm.bmrt, "embedding");
    F.net_lm    = bmrt_get_network_info(lm.bmrt, "lm_head");
    F.net_greedy= bmrt_get_network_info(lm.bmrt, "greedy_head");
    if (!F.net_embed || !F.net_lm) return -1;
    for (int i = 0; i < 64; i++) {
        char b[32], c[32];
        snprintf(b, sizeof(b), "block_%d", i);
        snprintf(c, sizeof(c), "block_cache_%d", i);
        const bm_net_info_t *nb = bmrt_get_network_info(lm.bmrt, b);
        const bm_net_info_t *nc = bmrt_get_network_info(lm.bmrt, c);
        if (!nb || !nc) break;
        F.blocks.push_back(nb); F.blocks_cache.push_back(nc);
    }
    if (F.blocks.empty()) return -1;
    F.hidden = F.net_lm->stages[0].input_shapes[0].dims[1];
    // past_key/value 清零（cache 层输入是未初始化显存，prefill 只写前 token_length 槽）
    for (size_t i = 0; i < F.blocks_cache.size(); i++) {
        const bm_net_info_t *bc = F.blocks_cache[i];
        const bool fa = (bc->input_num >= 5 && bc->input_dtypes[1] == BM_INT32);
        int v = 0;
        if (fa) {
            bm_memset_device_ext(lm.handle, &v, 1, bc->stages[0].input_mems[3]);
            bm_memset_device_ext(lm.handle, &v, 1, bc->stages[0].input_mems[4]);
        } else {
            bm_memset_device_ext(lm.handle, &v, 1, bc->stages[0].input_mems[1]);
            bm_memset_device_ext(lm.handle, &v, 1, bc->stages[0].input_mems[2]);
        }
    }
    return 0;
}

// LM prefill 输入用固定 token 序列（污染观察不依赖 LM 数值正确性，
// 但 launch 链路必须真实：embedding → 逐层 block launch → KV 拷贝）
static int lm_forward_embed(LmFull &F, const std::vector<int> &tokens)
{
    bm_handle_t h = F.lm->handle;
    const bm_net_info_t *net = F.net_embed;
    std::vector<bm_tensor_t> in_t(net->input_num), out_t(net->output_num);
    for (int i = 0; i < net->input_num; i++) tensor_of(in_t[i], net, i, 1);
    for (int i = 0; i < net->output_num; i++) tensor_of(out_t[i], net, i, 0);
    F.token_length = (int)tokens.size();
    int v = 0; bm_memset_device_ext(h, &v, 1, in_t[0].device_mem);   // 清零整个输入
    bm_memcpy_s2d_partial(h, in_t[0].device_mem, (void*)tokens.data(),
                          (unsigned)(tokens.size() * sizeof(int)));
    bool ok = bmrt_launch_tensor_ex(F.lm->bmrt, net->name,
                                    in_t.data(), net->input_num,
                                    out_t.data(), net->output_num, true, false);
    if (!ok) return -1;
    bm_thread_sync(h);
    return 0;
}

// 32 层 block prefill：block launch + KV 写入 cache 层（生产 forward_first 链路）
static int lm_forward_first(LmFull &F, bm_device_mem_t dev_buffer)
{
    bm_handle_t h = F.lm->handle;
    const int tok_len = F.token_length;
    const int hidden = F.hidden;
    std::vector<int> pos_ids(tok_len * 3);
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < tok_len; i++) pos_ids[(size_t)j * tok_len + i] = i;
    // 首块输入清零
    {
        const bm_net_info_t *b0 = F.blocks[0];
        int v = 0;
        for (int i = 0; i < b0->input_num; i++) bm_memset_device_ext(h, &v, 1, b0->stages[0].input_mems[i]);
        for (int i = 0; i < b0->output_num; i++) bm_memset_device_ext(h, &v, 1, b0->stages[0].output_mems[i]);
    }
    for (size_t idx = 0; idx < F.blocks.size(); idx++) {
        const bm_net_info_t *blk = F.blocks[idx];
        std::vector<bm_tensor_t> bin_t(blk->input_num), bout_t(blk->output_num);
        for (int i = 0; i < blk->input_num; i++) tensor_of(bin_t[i], blk, i, 1);
        for (int i = 0; i < blk->output_num; i++) tensor_of(bout_t[i], blk, i, 0);
        bout_t[0].device_mem = dev_buffer;   // 链式 hidden
        bm_memcpy_d2d_byte(h, bin_t[0].device_mem, 0, dev_buffer, 0,
                           (size_t)tok_len * hidden * sizeof(uint16_t));
        // FA prefill 层 in=2（input_states+position_ids int32），无 mask 槽
        const bool is_fa = (blk->input_num >= 2 && blk->input_dtypes[1] == BM_INT32);
        if (is_fa) {
            bm_memcpy_s2d_partial(h, bin_t[1].device_mem, pos_ids.data(),
                                  (unsigned)(tok_len * 3 * sizeof(int)));
            bin_t[0].shape.dims[1] = tok_len;
            bin_t[1].shape.dims[1] = tok_len;
        } else {
            bin_t[0].shape.dims[1] = tok_len;
            int v = 0; bm_memset_device_ext(h, &v, 1, bin_t[1].device_mem);
        }
        bool ok = bmrt_launch_tensor_ex(F.lm->bmrt, blk->name,
                                        bin_t.data(), blk->input_num,
                                        bout_t.data(), blk->output_num, true, false);
        if (!ok) return -1;
        bm_thread_sync(h);
        // KV 拷贝到 cache 层
        const bm_net_info_t *bc = F.blocks_cache[idx];
        if (is_fa && blk->output_num >= 3) {
            const size_t kv_per_tok = bm_mem_get_device_size(bc->stages[0].output_mems[1]);
            bm_memcpy_d2d_byte(h, bc->stages[0].input_mems[3], 0,
                               blk->stages[0].output_mems[1], 0, kv_per_tok * tok_len);
            bm_memcpy_d2d_byte(h, bc->stages[0].input_mems[4], 0,
                               blk->stages[0].output_mems[2], 0, kv_per_tok * tok_len);
        } else if (!is_fa && blk->output_num >= 2) {
            bm_memcpy_d2d_byte(h, bc->stages[0].input_mems[1], 0,
                               blk->stages[0].output_mems[1], 0,
                               bm_mem_get_device_size(blk->stages[0].output_mems[1]));
            bm_memcpy_d2d_byte(h, bc->stages[0].input_mems[2], 0,
                               blk->stages[0].input_mems[1], 0,
                               bm_mem_get_device_size(blk->stages[0].input_mems[1]));
        }
    }
    return 0;
}

// 首 token：lm_head 切片 + greedy
static int lm_first_token(LmFull &F, bm_device_mem_t dev_buffer, int *token_out)
{
    bm_handle_t h = F.lm->handle;
    const int tok_len = F.token_length, hidden = F.hidden;
    const bm_net_info_t *net = F.net_lm;
    std::vector<bm_tensor_t> lin_t(net->input_num), lout_t(net->output_num);
    for (int i = 0; i < net->input_num; i++) tensor_of(lin_t[i], net, i, 1);
    for (int i = 0; i < net->output_num; i++) tensor_of(lout_t[i], net, i, 0);
    int bytes = hidden * sizeof(uint16_t);
    lin_t[0].device_mem = bm_mem_from_device(
        dev_buffer.u.device.device_addr + (uint64_t)(tok_len - 1) * bytes, bytes);
    bool ok = bmrt_launch_tensor_ex(F.lm->bmrt, net->name,
                                    lin_t.data(), net->input_num,
                                    lout_t.data(), net->output_num, true, false);
    if (!ok) return -1;
    bm_thread_sync(h);
    int token = 0;
    if (F.net_greedy) {
        const bm_net_info_t *ng = F.net_greedy;
        std::vector<bm_tensor_t> gin_t(ng->input_num), gout_t(ng->output_num);
        for (int i = 0; i < ng->input_num; i++) tensor_of(gin_t[i], ng, i, 1);
        for (int i = 0; i < ng->output_num; i++) tensor_of(gout_t[i], ng, i, 0);
        gin_t[0].device_mem = lout_t[0].device_mem;
        bool okg = bmrt_launch_tensor_ex(F.lm->bmrt, ng->name,
                                        gin_t.data(), ng->input_num,
                                        gout_t.data(), ng->output_num, true, false);
        if (!okg) return -1;
        bm_thread_sync(h);
        bm_memcpy_d2s(h, (void*)&token, gout_t[0].device_mem);
    }
    if (token_out) *token_out = token;
    return 0;
}

// ============================================================================
int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "用法: %s <lm.bmodel> <vm.bmodel> <inputs312_dir> <inputs1008_dir>\n", argv[0]);
        return 1;
    }
    const char *lm_path = argv[1];
    const char *vm_path = argv[2];
    VmInputs inp1 = vm_load_inputs(argv[3]);
    VmInputs inp2 = vm_load_inputs(argv[4]);

    Ctx lm, vm;
    if (bm_dev_request(&lm.handle, 0) != BM_SUCCESS) return 1;
    vm.handle = lm.handle;   // 双 context 共用同一设备句柄

    // ★ 唯一时序开关：LM context 先创建（复现）；repro_vm_first 中此两行互换
    if (ctx_load(lm, lm_path) != 0) { fprintf(stderr, "load LM failed\n"); return 1; }
    if (ctx_load(vm, vm_path) != 0) { fprintf(stderr, "load VM failed\n"); return 1; }

    const char **names = nullptr;
    bmrt_get_network_names(vm.bmrt, &names);
    vm.net = bmrt_get_network_info(vm.bmrt, names[0]);
    if (!vm.net || !vm.net->is_dynamic) { fprintf(stderr, "VM net not dynamic\n"); return 1; }
    printf("VM net: %s (in=%d out=%d)\n", vm.net->name, vm.net->input_num, vm.net->output_num);

    LmFull F;
    if (lm_init(F, lm) != 0) { fprintf(stderr, "lm_init failed\n"); return 1; }
    printf("LM: %zu blocks, hidden=%d\n", F.blocks.size(), F.hidden);

    // dev_buffer：embedding 输出 stage mem 同尺寸的工作 buffer（链式 hidden）
    bm_device_mem_t dev_buffer;
    size_t buf_size = bm_mem_get_device_size(F.net_embed->stages[0].output_mems[0]);
    if (bm_malloc_device_byte(lm.handle, &dev_buffer, (unsigned long long)buf_size) != BM_SUCCESS)
        return 1;

    // ① VM 推理 shape#1（312 patch）—— LM prefill 之前，预期正常
    printf("[step1] vm run shape312...\n"); fflush(stdout);
    VmRun r1;
    if (vm_run(vm, inp1, 312, r1) != 0) return 1;
    vm_report("[run#1 shape312 BEFORE LM prefill]", r1);

    // ② LM 真实 prefill：embedding → 32 层 block → 首 token（污染注入源）
    printf("[step2] lm prefill...\n"); fflush(stdout);
    std::vector<int> tokens(149, 100);            // 固定 token 序列即可
    if (lm_forward_embed(F, tokens) != 0) return 1;
    bm_memcpy_d2d_byte(lm.handle, dev_buffer, 0,
                       F.net_embed->stages[0].output_mems[0], 0,
                       tokens.size() * (size_t)F.hidden * sizeof(uint16_t));
    if (lm_forward_first(F, dev_buffer) != 0) return 1;
    int token0 = -1;
    if (lm_first_token(F, dev_buffer, &token0) != 0) return 1;
    printf("[step2] lm prefill done, first token=%d\n", token0);

    // ③ VM 推理 shape#2（1008 patch）—— 污染观察点
    printf("[step3] vm run shape1008...\n"); fflush(stdout);
    VmRun r2;
    if (vm_run(vm, inp2, 1008, r2) != 0) return 1;
    vm_report("[run#2 shape1008 AFTER LM prefill]", r2);
    fflush(stdout);
    _exit(0);   // 避免 bmruntime 静态析构顺序问题（BM1688 板已知坑）
    return 0;
}
