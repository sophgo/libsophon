#ifdef __linux__
#include <dlfcn.h>
#else
#include <windows.h>
#endif
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef __linux__
#include <unistd.h>
#include <atomic>
#endif
#include <string.h>
#include <stdlib.h>
#include <fstream>
#include <cmath>
#include <map>
#include <numeric>
// #include <sys/syscall.h>  // debug only: syscall(SYS_gettid) for the disabled per-thread trace logs below
#include "bmlib_runtime.h"
#include "bmruntime_common.h"
#include "bmruntime_context.hpp"

void* bmrt_load_lib(const char* libname, int flags) {
  void* handle=nullptr;
  #ifdef __linux__
  handle = dlopen(libname, flags);
  #else
  (void)flags;
  handle = (void*)LoadLibrary(libname);
  #endif
  return handle;
}

void* bmrt_find_sym(void* libhandle, const char* symname) {
  void* sym=nullptr;
#ifdef __linux__
  sym = (void*)dlsym(libhandle, symname);
#else
  sym = (void*)GetProcAddress((HMODULE)libhandle, symname);
#endif
  return sym;
}

void bmrt_unload_lib(void* libhandle) {
#ifdef __linux__
  (void) dlclose(libhandle);
#else
  (void) FreeLibrary((HMODULE)libhandle);
#endif
}

const char* bmrt_lib_error() {
#ifdef __linux__
  return dlerror();
#else
  static char buf[64];
  auto dw = GetLastError();
  snprintf(buf, sizeof(buf), "Error Code is %d", dw);
  return buf;
#endif
}

#ifdef _WIN32
#define BILLION (1E9)
static BOOL g_first_time = 1;
static LARGE_INTEGER g_counts_per_sec;

int bmrt_clock_gettime(int dummy, struct timespec* ct)
{
  LARGE_INTEGER count;

  if (g_first_time) {
    g_first_time = 0;

    if (0 == QueryPerformanceFrequency(&g_counts_per_sec)) {
      g_counts_per_sec.QuadPart = 0;
    }
  }

  if ((NULL == ct) || (g_counts_per_sec.QuadPart <= 0) || (0 == QueryPerformanceCounter(&count))) {
    return -1;
  }

  ct->tv_sec = count.QuadPart / g_counts_per_sec.QuadPart;
  ct->tv_nsec =
      ((count.QuadPart % g_counts_per_sec.QuadPart) * BILLION) / g_counts_per_sec.QuadPart;

  return 0;
}
#endif

BMRT_LogLevel BMRT_LOG_LEVEL_THRESHOLD = BMRT_LogLevel::WRONG; //wrong level, default output wrong and fatal print

namespace {
struct LogLevel {
    LogLevel() {
        const char *env_str = nullptr;
        if ((env_str = getenv("BMRT_LOG_VERSION")) != nullptr)
            BMRT_LOG_LEVEL_THRESHOLD = (BMRT_LogLevel)atoi(env_str);
    }
};
static LogLevel log_level_init;
}

#ifdef _MSC_VER
#define DLLEXPORT __declspec(dllexport)
#else
#define DLLEXPORT __attribute__((visibility("default")))
#endif

#include "bmrt_version.h"
static const char* version_string = "libbmrt_version:1.0.0, branch:" BRANCH_NAME ",commit:" COMMIT_HASH " ,compiled on " COMPILE_TIME ".";
extern "C" {
  const char* libbmrt_version() {
    return version_string;
  }

  BMRT_LogLevel bmrt_get_current_log_level() {
    return BMRT_LOG_LEVEL_THRESHOLD;
  }

  void bmrt_set_current_log_level(BMRT_LogLevel level) {
    BMRT_LOG_LEVEL_THRESHOLD = level;
  }
}

const char* _bmrt_version() {
  return version_string;
}
#ifdef _WIN32
const char *_libsophon_version()
{
    return "";
}
#else
#define DRIVER_PATH "/proc/bmsophon/driver_version"
const char* _libsophon_version() {
  static char data[64] = {0};
  if (data[0] == 0 && access(DRIVER_PATH, F_OK) == 0) {
    FILE *fp = NULL;
    fp = popen("cat " DRIVER_PATH, "r");
    if (fp == NULL) {
      BMRT_LOG(WARNING, "cannot open " DRIVER_PATH);
      return data;
    }
    auto result = fgets(data, sizeof(data), fp);
    if(result == NULL){
      BMRT_LOG(WARNING, "cannot read " DRIVER_PATH);
    }
    pclose(fp);
  }
  return data;
}
#endif

#ifndef __linux__
#include <stdarg.h>
#include "bmruntime_common.h"
static void bmrt_log_default_callback(int level, const char* fmt, va_list args)
{
  vprintf(fmt, args);
  printf("\n");
  if (level == FATAL)
    throw std::runtime_error("BMRuntime internal error.");
}

static void (*bmrt_log_callback)(int, const char*, va_list) = bmrt_log_default_callback;

extern void BMRT_LOG(int level, const char* fmt, ...)
{
  void (*log_callback)(int, const char*, va_list) = bmrt_log_callback;
  va_list args;

  if (log_callback) {
    va_start(args, fmt);
    log_callback(level, fmt, args);
    va_end(args);
  }
}
#endif

#include "bmruntime.h"

static void dump_tensor(bm_handle_t bm_handle, bm_tensor_t &tensor) {
  auto shape = tensor.shape;
  int size = 1;
  for (int i = 0; i < shape.num_dims; ++i){
    size *= shape.dims[i];
  }
  std::vector<float> data(size);
  bm_memcpy_d2s(bm_handle, data.data(), tensor.device_mem);
  // std::cout<< data[0] << "\t" << data[data.size()-1] << std::endl;
  auto ptr = data.data();
  ptr[0] = ptr[0];
}


#define SWAP(a, b)   \
  do {               \
    (a) = (a) + (b); \
    (b) = (a) - (b); \
    (a) = (a) - (b); \
  } while (0)

std::map<std::string, void*> arch_map;
namespace bmruntime {

map<vector<u8>, std::unique_ptr<uint8_t[]>> Bmruntime::m_global_cpu_const_map;
std::mutex Bmruntime::m_global_cpu_const_mutex;

static void _reorder_bd_ins(uint8_t *cmdbuf)
{
  int total_bits = 112 * 8;

  for (int i = 0; i < total_bits; i += 128)
    cmdbuf[(i + 128 - 8) / 8] |= (i / 128) << 4;

  u8 tmp[128 / 8];
  u8 *last = &cmdbuf[(total_bits - 128) / 8];
  memcpy(tmp, last, sizeof(tmp));
  memcpy(last, cmdbuf, sizeof(tmp));
  memcpy(cmdbuf, tmp, sizeof(tmp));
}

typedef struct bm_device_mem_ext {
    bm_device_mem_t mem;
    Bmruntime *rt;
    uint32_t devid;
    bm_device_mem_ext(bm_device_mem_t mem, Bmruntime *rt, uint32_t devid) {
        this->mem = mem;
        this->rt = rt;
        this->devid = devid;
    }
    ~bm_device_mem_ext() {
        rt->free_device_mem(devid, mem);
    }
} bm_device_mem_ext_t;

#ifdef _WIN32
static unsigned int bm_init_done = 0;
#else
static volatile std::atomic_flag bm_init_done = ATOMIC_FLAG_INIT;
#endif
static int bmruntime_lock(int sleep_us)
{
    struct timespec req = {0, sleep_us*1000};
#ifdef _WIN32
    while (InterlockedCompareExchange(&bm_init_done, 1, 0))
    {
        Sleep(1);
    }

#else
    while (std::atomic_flag_test_and_set((&bm_init_done)))
    {
        int ret = nanosleep(&req, NULL);
        if (ret < 0) /* interrupted by a signal handler */
        {
            std::atomic_flag_clear(&bm_init_done);
            return -1;
        }
    }
#endif
    return 0;
}
static void bmruntime_unlock()
{
#ifdef _WIN32
    InterlockedExchange(&bm_init_done, 0);
#else
    std::atomic_flag_clear(&bm_init_done);
#endif
}

void Bmruntime::init_flags()
{
  m_flags = 0;
  if (backend_->core_num() == 1) {
    // if only one core, we can share neuron memory as default
    m_flags |= BM_RUNTIME_SHARE_MEM;
  }
  if (backend_->name() == "CV84X6") {
    // cv84x6 默认走"线程级共享 neuron"（方案 D）：同一 Bmruntime 内、同一
    // launch 线程的所有 net/stage 共用一块，按线程分桶隔离并发。
    // 只要应用随后通过 bmrt_set_flags 设置 SHARE_MEM / SHARE_DYNMEM，
    // use_thread_share_dynmem() 就会让位给原有的共享语义（见该函数）。
    m_flags |= BM_RUNTIME_THREAD_SHARE_DYNMEM;
  }
}

bool Bmruntime::use_thread_share_dynmem() const {
  return backend_->name() == "CV84X6" &&
         (m_flags & BM_RUNTIME_THREAD_SHARE_DYNMEM) &&
         !(m_flags & (BM_RUNTIME_SHARE_MEM | BM_RUNTIME_SHARE_DYNMEM));
}

std::shared_ptr<DevMem> Bmruntime::acquire_thread_neuron(int devid,
                                                         uint64_t size) {
  const auto tid = std::this_thread::get_id();
  size = ALIGN(size, (uint64_t)4096);
  std::unique_lock<std::mutex> lk(m_thread_neuron_mutex);
  auto &bucket = m_thread_neuron_buckets[tid];
  bucket.device_id = devid;
  if (bucket.dirty) {
    // 本线程上一次 launch 可能还在读/写这块（launch_static 是异步的），
    // 复用前必须排空。84x6 上 bm_thread_sync_from_core 等待的是"当前 host
    // 线程的 api_inflight == 0"，与 core_id 无关，因此传 0 即可覆盖全部核。
    lk.unlock();
    bm_thread_sync_from_core(m_handles[devid], 0);
    lk.lock();
    bucket.dirty = false;
  }
  if (!bucket.mem) {
    bucket.mem = DevMem::CreateAutoManaged(m_handles[devid], size, true);
    bucket.size = size;
  } else if (size > bucket.size) {
    // 已先排空本线程在飞 API，Resize（free+malloc）不会让旧块在被使用时释放。
    bucket.mem->Resize(size);
    bucket.size = size;
  }
  BMRT_LOG(DEBUG, "thread neuron bucket dev=%d size=0x%lx addr=0x%lx", devid,
           (unsigned long)bucket.size, (unsigned long)bucket.mem->Addr());
  return bucket.mem;
}

void Bmruntime::mark_thread_neuron_dirty() {
  if (!use_thread_share_dynmem()) return;
  std::lock_guard<std::mutex> lk(m_thread_neuron_mutex);
  m_thread_neuron_buckets[std::this_thread::get_id()].dirty = true;
}

void Bmruntime::release_thread_neuron_buckets() {
  std::unique_lock<std::mutex> lk(m_thread_neuron_mutex);
  for (auto &kv : m_thread_neuron_buckets) {
    auto &bucket = kv.second;
    if (bucket.dirty && bucket.mem) {
      lk.unlock();
      bm_thread_sync_from_core(m_handles[bucket.device_id], 0);
      lk.lock();
      bucket.dirty = false;
    }
  }
  // DevMem 析构负责 bm_free_device_u64；桶属于本 Bmruntime 实例，
  // 在 handle 仍有效时释放（~Bmruntime 里于 free_bm_handle 之前调用）。
  m_thread_neuron_buckets.clear();
}

void Bmruntime::init()
{
  // init mem
  alloc_mem = true;
  m_device_mem_vec.clear();
  m_net_ctx_v.clear();
  // pre alloc mem to avoid mem reallocation for multi-threads case
  m_net_ctx_v.reserve(1024);
  m_net_cascade_v.reserve(1024);
  using_map = true;

  // read cascade filter dev id from env
  {
    const char* env_str = getenv("BMRT_CASCADE_FILTER_DEV_ID");
    if (env_str != nullptr) {
      int val = atoi(env_str);
      if (val >= 0) {
        m_cascade_filter_dev_id = val;
      }
    }
  }
  if (backend_->name_verify("BM1688")) {
    uint32_t core_num = 1;
    bm_get_tpu_core_num(m_handles[0], &core_num);
    backend_->set_core_num(core_num);
  }

  bmcpu_setup();
  bmtpu_setup();
  if (bmcpu_init_ != NULL) {
    bmcpu_handle_ = bmcpu_init_();
  }
  if (customcpu_init_ != NULL) {
    customcpu_handle_ = customcpu_init_();
  }
  m_subnet_time_print = false;
#ifdef SOC_MODE
  b_enable_mmap = true;
#else
  b_enable_mmap = false;
#endif

  for (int i = 0; i < m_device_num;i++) {
    m_devids[i] = bm_get_devid(m_handles[i]);
  }

  // middle buffer
  for (int i = 0; i < m_device_num; i++) {
    bm_set_device_mem(&max_middle_buffer[i], 0, 0);
    max_middle_buffer_size[i] = 0;
    middle_buffer_num[i] = 0;
    bm_set_device_mem(&max_hidden_buffer[i], 0, 0);
    max_hidden_buffer_size[i] = 0;
    hidden_buffer_num[i] = 0;
  }
  // set default flags
  init_flags();
  if (backend_->name() != "BM1684" && backend_->name() != "BM1682") {
    // if not 1684/1682, we can share bdc as default
    m_bdc_fixed = true;
  } else {
    m_bdc_fixed = false;
  }

  auto neuron_heap_mask_env = std::getenv("BMRUNTIME_NEURON_HEAP_MASK");
  if (neuron_heap_mask_env)
  {
    try {
      m_neuron_heap_mask = std::stoi(neuron_heap_mask_env);
    } catch (std::invalid_argument &) {
      BMRT_LOG(FATAL, "invalid BMRUNTIME_NEURON_HEAP_MASK\"%s\"", neuron_heap_mask_env);
    }
  } else {
    m_neuron_heap_mask = 7;
  }
  m_profile = std::make_shared<BMProfile>(this);
  if (m_device_num > 1) {
    for (int i = 0; i < m_device_num; i++) {
      m_cascade_thread_v.push_back(
          std::make_shared<CascadeThread>(this, m_handles[i]));
    }
  }
  temp_filename_ = "/tmp/lib_tmp_cpuop.so-XXXXXX";
}


/* using user parameter bm_handle */
Bmruntime::Bmruntime(bm_handle_t * bm_handle, bool user_initlized, uint32_t chipip)
{
  backend_ = register_backend(chipip);

  if (user_initlized == true)
    using_internal_bm_handle = false;
  else {
    bm_dev_request(bm_handle, 0);
    BMRT_ASSERT_INFO(bm_handle,"bm_handle shouldn't be NULL\n");
    using_internal_bm_handle = true;
  }
  m_handles[0] = *bm_handle;
  m_device_num = 1;
  init();
}

Bmruntime::Bmruntime(bm_handle_t *bm_handles, int num_handles,
                     bool using_internal_hiddens, uint32_t chipip) {
  BMRT_ASSERT_INFO(num_handles > 0 && num_handles <= MAX_DEVICE_NUM,
                   "num_handles should > 0 and <= %d", MAX_DEVICE_NUM);
  backend_ = register_backend(chipip);
  using_internal_bm_handle = false;
  using_internal_hidden_tensors = using_internal_hiddens;
  m_device_num = num_handles;
  std::copy(bm_handles, bm_handles + num_handles, m_handles);
  init();
  struct bm_misc_info misc_info;
  bm_get_misc_info(bm_handles[0], &misc_info);
  u8 board_type = (u8)((misc_info.board_version >> 8) & 0xff);
  if (board_type == 0x21) {
    card_chip_num = 8;
  } else if (board_type == 0x23) {
    card_chip_num = 6;
  } else {
  // BMRT_ASSERT_INFO(0, "CascadeNet can not run on this board.");
  }
}

/* using internal initilized bm_handle ,with specific dev_id */
Bmruntime::Bmruntime(uint32_t chipip, int devid)
{
  backend_ = register_backend(chipip);

  bm_dev_request(&m_handles[0], devid);
  BMRT_ASSERT_INFO(m_handles[0],"m_handle shouldn't be NULL\n");
  using_internal_bm_handle = true;
  m_device_num = 1;
  init();
}

/* free bmcpu_handle_ & customcpu_handle_ */
void Bmruntime::uninit_cpu_handles() {
  if (bmcpu_uninit_ != NULL) {
    bmcpu_uninit_(bmcpu_handle_);
  }
  if (customcpu_handle_ != NULL && customcpu_uninit_ != NULL) {
    customcpu_uninit_(customcpu_handle_);
  }
}

/* free device memory */
void Bmruntime::free_device_memory() {
  for (size_t i = 0; i < m_device_mem_vec.size(); i++) {
    auto &dev_mem = m_device_mem_vec[i];
    auto id = m_device_mem_ids[i];
    BMRT_DEBUG("Free device memory, byte size %d\n", bm_mem_get_device_size(dev_mem));
    must_free_device_mem(id, dev_mem);
  }

  for (size_t i = 0; i < m_sg_device_mem_vec.size(); i++) {
    auto &dev_mem = m_sg_device_mem_vec[i];
    auto id = m_sg_device_mem_ids[i];
    BMRT_DEBUG("Free device memory, byte size %d\n", bm_mem_get_device_size_u64(dev_mem));
    must_free_device_mem_u64(id, dev_mem);
  }
}

void Bmruntime::free_net_memory(const net_ctx_t *net_ctx) {
  auto dev_id = net_ctx->device_id;
  auto mem = MemoryManager::Instance(m_handles[dev_id])->computeMemory();
  if (m_flags & BM_RUNTIME_SHARE_DYNMEM) {
    // if share mem, only free the first stage neuron mem
    mem->Destroy(net_ctx->net_name + "_" + std::to_string((uint64_t)this),
                 net_ctx->stage_v[0]->neuron_size[0]);
    return;
  }
  for (auto &stage : net_ctx->stage_v) {
    mem->Destroy(net_ctx->net_name + "_" + std::to_string((uint64_t)this),
                 stage->neuron_size[0]);
  }
}

/* free subnet & dynamic neuron & net info & net_cascade */
void Bmruntime::free_network_contexts_and_cascades() {
  for (auto net_ctx : m_net_ctx_v) {
    subnet_clear(net_ctx);
    free_net_memory(net_ctx);
    free_net_info(net_ctx);
    delete []net_ctx->stage_v[0];
    delete net_ctx;
  }
  for (auto net_cascade : m_net_cascade_v) {
    cascade_free_net_info(&net_cascade);
  }
}

/* free coeff mem */
void Bmruntime::free_coeff_mem() {
  for (auto &ctx : m_net_ctx_v) {
    auto devid = ctx->device_id;
    auto &coeff_mem = MemoryManager::Instance(m_handles[devid])->coeffMemory();
    for (auto i = 0; i < ctx->stage_v.size(); ++i) {
      coeff_mem->Destroy(ctx->net_name + "_" + std::to_string((uint64_t)this));
    }
  }
}

/* free m_handles & cpu_handle */
void Bmruntime::free_bm_handle_and_custom_cpu_handles() {
  if (using_internal_bm_handle) {
    bm_dev_free(m_handles[0]);
  }
#ifdef __linux__
  if (customcpu_handle_ != NULL && tmpcpuso_handle_ != NULL) {
    unlink(&temp_filename_[0]);
    dlclose(tmpcpuso_handle_);
    remove(&temp_filename_[0]);
  }
#endif
}

void Bmruntime::destory_without_coeff()
{
  // step1: uninit cpu handles
  uninit_cpu_handles();

  // 排空并释放本实例的线程共享 neuron 桶（handle 仍有效）。
  release_thread_neuron_buckets();

  // step2: free device memory
  free_device_memory();

  // step3: free subnet & dynamic neuron & net info & net_cascade
  free_network_contexts_and_cascades();

  // step4: free coeff mem
  // free_coeff_mem();

  // step5: free bm handle & cpu handle
  free_bm_handle_and_custom_cpu_handles();
}

Bmruntime::~Bmruntime()
{
  // step1: uninit cpu handles
  uninit_cpu_handles();

  // 先排空并释放本实例的线程共享 neuron 桶（此时 handle 仍有效）。
  release_thread_neuron_buckets();

  // step2: free device memory
  free_device_memory();

  // step3: free coeff mem
  free_coeff_mem();

  // step4: free subnet & dynamic neuron & net info & net_cascade
  free_network_contexts_and_cascades();

  // step5: free bm handle & cpu handle
  free_bm_handle_and_custom_cpu_handles();
}

static bool is_cmodel_mode(){
     return bmrt_find_sym(nullptr, "set_tpu_entry") != nullptr;
}

typedef void (*set_tpu_entry_t)(void*, void*, void*);
typedef bm_status_t (*firmware_load_func_t)(bm_handle_t handle, const char *firmware_tcm, const char *firmware_ddr);

void Bmruntime::bmtpu_setup()
{
    auto firmware_path_c = getenv("BMRUNTIME_FIRMWARE_PATH");
    if(!firmware_path_c) return;
    BMRT_LOG(INFO, "Loading firmare from %s", firmware_path_c);
    string firmware_path = firmware_path_c;
    if(is_cmodel_mode()){
        // load *.so for cmodel weak symbol
        set_tpu_entry_t set_entry = (set_tpu_entry_t)bmrt_find_sym(nullptr, "set_tpu_entry");
        string firmware_name = firmware_path + "/firmware.so";
        auto fw_handle = bmrt_load_lib(firmware_name.c_str(), RTLD_NOW | RTLD_GLOBAL);
        if(!fw_handle){
            BMRT_LOG(WARNING, "fail to open %s: %s", firmware_name.c_str(), bmrt_lib_error());
        }
        auto shape_ptr = bmrt_find_sym(fw_handle, "tpu_shape_infer_entry");
        auto local_ptr = bmrt_find_sym(fw_handle, "tpu_local_calculate_entry");
        auto global_ptr = bmrt_find_sym(fw_handle, "tpu_global_calculate_entry");
        if(!shape_ptr || !local_ptr || !global_ptr){
            BMRT_LOG(WARNING, "fail to load entry function from", firmware_name.c_str());
            bmrt_unload_lib(fw_handle);
        }
        set_entry(shape_ptr, global_ptr, local_ptr);
    } else {
        string tcm_firmware = firmware_path + "/firmware_tcm.bin";
        string ddr_firmware = firmware_path + "/firmware_ddr.bin";
        auto load_func = (firmware_load_func_t)bmrt_find_sym(nullptr, "bmkernel_load_firmware");
        if(!load_func){
            BMRT_LOG(WARNING, "cannot find bmkernel_load_firmware function");
        } else {
          for (int i = 0; i < m_device_num; i++) {
            if(load_func(m_handles[i], tcm_firmware.c_str(), ddr_firmware.c_str()) != BM_SUCCESS){
              BMRT_LOG(WARNING, "fail to load firmware: %s", tcm_firmware.c_str());
            }
          }
        }
    }
}


void Bmruntime::bmcpu_setup()
{
  bmcpu_init_ = (t_bmcpu_init)bmrt_find_sym(NULL, "bmcpu_init");
  bmcpu_uninit_ = (t_bmcpu_uninit)bmrt_find_sym(NULL, "bmcpu_uninit");
  bmcpu_process_ = (t_bmcpu_process)bmrt_find_sym(NULL, "bmcpu_process");

  if (bmcpu_process_ == NULL) {
  #ifdef __linux__
    std::vector<const char*> cpu_libs = {
      "libbmcpu.so",
      "libcpuop.so"
    };
  #else
    std::vector<const char*> cpu_libs = {
      "libbmcpu.dll",
      "libcpuop.dll"
    };
  #endif
    void* cpu_so_handle_ = nullptr;
    for(auto cpu_lib: cpu_libs){
      cpu_so_handle_ = bmrt_load_lib(cpu_lib, RTLD_LAZY);
      if(cpu_so_handle_) {
        BMRT_LOG(INFO, "cpu_lib '%s' is loaded.", cpu_lib);
        break;
      }
    }
    if (!cpu_so_handle_) {
      BMRT_LOG(WARNING, "Not able to open %s", "cpu.so");
      return;
    }
    bmcpu_init_ = (t_bmcpu_init)bmrt_find_sym(cpu_so_handle_, "bmcpu_init");
    bmcpu_uninit_ = (t_bmcpu_uninit)bmrt_find_sym(cpu_so_handle_, "bmcpu_uninit");
    bmcpu_process_ = (t_bmcpu_process)bmrt_find_sym(cpu_so_handle_, "bmcpu_process");
  } else {
    BMRT_LOG(INFO, "cpu lib already exist, don't load again");
  }

  #ifdef __linux__
    const char* cpu_lib = "libcustomcpuop.so";
  #else
    const char* cpu_lib = "libcustomcpuop.dll";
  #endif

  if (customcpu_process_ == NULL) {
    void* customcpu_so_handle_ = nullptr;
    customcpu_so_handle_ = bmrt_load_lib(cpu_lib, RTLD_LAZY);
    if(customcpu_so_handle_) {
      BMRT_LOG(INFO, "customcpu_lib '%s' is loaded.", cpu_lib);
    }
    if (!customcpu_so_handle_) {
      BMRT_LOG(INFO, "Not able to open %s", "libcustomcpuop.so");
    }
    customcpu_init_ = (t_bmcpu_init)bmrt_find_sym(customcpu_so_handle_, "bmcpu_init");
    customcpu_uninit_ = (t_bmcpu_uninit)bmrt_find_sym(customcpu_so_handle_, "bmcpu_uninit");
    customcpu_process_ = (t_bmcpu_process)bmrt_find_sym(customcpu_so_handle_, "customcpu_process");
  } else {
    BMRT_LOG(INFO, "%s already exist, don't load again", cpu_lib);
  }
}

bool Bmruntime::launch(int net_idx, const int input_num, const bm_device_mem_t* input_mems,
                       int* input_shapes, int* input_dims, int* in_stmode, int output_num,
                       const bm_device_mem_t* output_mems, int* out_stmode, bm_shape_t * output_shapes)
{
  // check parameters
    if (input_mems == NULL) {
        BMRT_LOG(WRONG, "input_mems is NULL");
        return false;
    }
    if (output_mems == NULL) {
        BMRT_LOG(WRONG, "output_mems is NULL");
        return false;
    }
    if (input_num != (int)m_net_ctx_v[net_idx]->input_name_v.size()) {
        BMRT_LOG(WRONG, "input_num is incorrect.");
        return false;
    }
    if (output_num == (int)m_net_ctx_v[net_idx]->output_name_v.size()) {
        BMRT_LOG(WRONG, "output_num is incorrect.");
        return false;
    }

  auto net_ctx = m_net_ctx_v[net_idx];
  auto devid = net_ctx->device_id;
  #ifdef __linux__
  bm_tensor_t input_tensors[input_num];
  #else
  std::shared_ptr<bm_tensor_t> input_tensors_(new bm_tensor_t[input_num],
                                              std::default_delete<bm_tensor_t[]>());
  bm_tensor_t* input_tensors = input_tensors_.get();
  #endif
  bool use_input_shape = (input_shapes != NULL && input_dims != NULL);
  for (int idx = 0, next_idx = 0; idx < input_num; idx++) {
    auto& user_input = input_tensors[idx];
    user_input.dtype = net_ctx->input_type_v[idx];
    user_input.st_mode = (in_stmode == NULL ? BM_STORE_1N : (bm_store_mode_t)in_stmode[idx]);
    user_input.device_mem = input_mems[idx];
    if (use_input_shape) {
      bmrt_shape(&user_input.shape, input_shapes + next_idx, input_dims[idx]);
      next_idx += input_dims[idx];
    } else {
      // only use stage 0
      user_input.shape = net_ctx->stage_v[0]->input_v[idx].shape;
    }
  }
  #ifdef __linux__
  bm_tensor_t output_tensors[output_num];
  #else
  std::shared_ptr<bm_tensor_t> output_tensors_(new bm_tensor_t[output_num],
                                               std::default_delete<bm_tensor_t[]>());
  bm_tensor_t* output_tensors = output_tensors_.get();
  #endif
  for (int idx = 0; idx < output_num; idx++) {
    output_tensors[idx].device_mem = output_mems[idx];
  }
  bool user_stmode = false;
  if (out_stmode != NULL) {
    user_stmode = true;
    for (int idx = 0; idx < output_num; idx++) {
      output_tensors[idx].st_mode = (bm_store_mode_t)(out_stmode[idx]);
    }
  }
  bool ret = launch(net_idx, input_tensors, input_num, output_tensors, output_num, true, user_stmode);
  // sync is needed for profile save data
  if (ret == true && m_profile->is_enabled()){
    ret = (BM_SUCCESS == bm_thread_sync(m_handles[devid]));
  }
  if (!ret) {
    BMRT_LOG(WRONG, "launch net[%d] failed", net_idx);
    return false;
  }
  if (output_shapes != NULL) {
    for (int idx = 0; idx < output_num; idx++) {
      output_shapes[idx] = output_tensors[idx].shape;
    }
  }
  return true;
}

void Bmruntime::sync_cores(bm_handle_t handle, const std::vector<int32_t>& core_list)
{
  for (int core_idx=0; core_idx<core_list.size(); core_idx++) {
      bm_status_t status = bm_thread_sync_from_core(handle, core_list[core_idx]);
      if (BM_SUCCESS != status) {
        BMRT_LOG(WRONG, "launch failed, status:%d", status);
        trace();
      }
    }
}

void Bmruntime::fill_dynamic_tensor_info(
    vector<tpu_dynamic_tensor_t> &tensor_info,
    const bm_tensor_t *user_tensors,
    const std::vector<tensor_attr_t> *compiled_tensors,
    const std::map<std::string, tensor_ext_t> *subnet_tensors,
    const std::vector<std::string> &tensor_names,
    const std::vector<bm_device_mem_t> &buffer_mems, // what is this?
    const int* elem_num,
    int num,
    tensor_io_type_t io_type,
    bool is_input) {
  tensor_info.resize(num);
  for (int idx = 0; idx < num; idx++) {
    size_t size = bmrt_tensor_bytesize(&user_tensors[idx]);
    BMRT_ASSERT_INFO(
        ALIGN(user_tensors[idx].device_mem.size, 4096) >= size,
        "the size of device memory is not enough, required %zu, got %zu", size,
        user_tensors[idx].device_mem.size);

    auto &info = tensor_info[idx];
    memset(&info, 0, sizeof(info));
    info.addr = bm_mem_get_device_addr(user_tensors[idx].device_mem);
    memcpy(info.shape, user_tensors[idx].shape.dims, sizeof(info.shape));
    info.dim = user_tensors[idx].shape.num_dims;
    info.dtype = user_tensors[idx].dtype;
    if (backend_->name() == "BM1682" || backend_->name() == "BM1684") {
      if (user_tensors[idx].dtype == BM_FLOAT32) {
        info.dtype = 0; // DSIZE_FP32
      } else if (user_tensors[idx].dtype == BM_INT32) {
        info.dtype = 3; // DSIZE_INT32
      } else if (user_tensors[idx].dtype == BM_INT8 ||
                 user_tensors[idx].dtype == BM_UINT8) {
        info.dtype = 2; // DSIZE_8
      } else if (user_tensors[idx].dtype == BM_INT16 ||
                 user_tensors[idx].dtype == BM_UINT16) {
        info.dtype = 1; // DSIZE_16
      }
    }

    if (backend_->support_stmode()) {
      // process storage conversion
      int io_idx = idx;
      if (subnet_tensors) {
        auto &sub_tensor = subnet_tensors->find(tensor_names[idx])->second;
        io_idx = sub_tensor.io_index;
        if (!(sub_tensor.io_type & io_type)) {
          BMRT_DEBUG("subnet tensor %s doesn't need buffer",
                     tensor_names[idx].c_str());
          info.buffer_addr = 0;
          continue;
        }
      }

      uint64_t buffer_addr = 0;
      if (buffer_mems.size() > io_idx) {
        buffer_addr = bm_mem_get_device_addr(buffer_mems[io_idx]);
      }
      bm_store_mode_t user_stmode = user_tensors[idx].st_mode;
      bm_store_mode_t compiled_stmode = compiled_tensors->at(io_idx).st_mode;
      if (buffer_addr == 0 || user_stmode == compiled_stmode) {
        info.buffer_addr = 0;
        info.stmode_conveter = ST_NO_CHANGE;
        continue;
      }

      info.stmode_conveter =
          get_stmode_flag(compiled_stmode, user_stmode, is_input);
      info.buffer_addr = buffer_addr;
      info.buffer_used = true;
    }
  }
}

bool Bmruntime::launch_ir(net_ctx_t* net_ctx, net_stage_t* stage,
                          const bm_tensor_t* input_tensors, int input_num,
                          bm_tensor_t* output_tensors, int output_num,
                          const std::vector<int32_t> &real_core_list, const size_t dyn_core_mask)
{
  bm_status_t status;
  auto devid = net_ctx->device_id;

  // for multi-stage ir
  bm_device_mem_t output_shape_mem;
  // u64 output_shape_global_addr =  must_alloc_device_mem(devid, &output_shape_mem, output_num*sizeof(bm_shape_ex_t));
  std::string suffix = (m_flags & BM_RUNTIME_SHARE_MEM) ? "" : "_" + std::to_string(dyn_core_mask);
  u64 output_shape_global_addr = alloc_device_mem(devid, output_shape_mem, output_num*sizeof(bm_shape_ex_t), "dynamic_out"+suffix, 1, false);

  #ifdef __linux__
  int input_elem_num[input_num];
  #else
  std::shared_ptr<int> input_elem_num_(new int[input_num], std::default_delete<int[]>());
  int* input_elem_num = input_elem_num_.get();
  #endif
  memset(input_elem_num, 0, sizeof(int) * input_num); //setting to 0 means that does not need to count elem_num
  // auto core_list = get_core_list_from_core_mask(dyn_core_mask);
  // if (core_list.size() > 1) {
  //   core_list.resize(1);
  // }

  std::vector<int> core_list = real_core_list;
  if (stage->core_num < real_core_list.size()) {
    core_list.resize(stage->core_num);
  }

  std::vector<tpu_dynamic_tensor_t> inputs;
  std::vector<tpu_dynamic_tensor_t> outputs;
  fill_dynamic_tensor_info(inputs, input_tensors, &stage->input_v, nullptr,
      {}, net_ctx->middlebuff_input,
      input_elem_num, input_num, TENSOR_TYPE_NET_INPUT, true);
  fill_dynamic_tensor_info(outputs, output_tensors, &stage->output_v, nullptr,
      {}, net_ctx->middlebuff_output,
      input_elem_num, output_num, TENSOR_TYPE_NET_OUTPUT, false);

  tpu_dynamic_net_info_t net_info = {0};
  net_info.inputs = std::move(inputs);
  net_info.outputs = std::move(outputs);
  net_info.ir_addr = stage->core_commands[0].ir_mem.addr;
  net_info.ir_word_num = stage->core_commands[0].ir_mem.dword_len;
  net_info.output_shape_addr = output_shape_global_addr;
  net_info.coeff_offset_addr = stage->dynamic_coeff_offset;
  net_info.io_start_addr = stage->io_start;
  net_info.io_mem_offset = stage->io_offset;
  net_info.ctx_start_addr = stage->dynamic_ctx_start;
  net_info.ctx_mem_borders = {stage->ctx_borders.begin(), stage->ctx_borders.end()};
  net_info.ctx_mem_offsets = {stage->dynamic_ctx_offset.begin(), stage->dynamic_ctx_offset.end()};
  if (backend_->support_dynamic_loading()) {
    net_info.kernel_func_ids = net_ctx->kernel_module_->get_dynamic_fullnet_func_id(core_list);
  }
  net_info.core_ids = core_list;
  net_info.all_reduce_param = net_ctx->do_allreduce ? &(net_ctx->allreduce_param) : nullptr;

  if (m_flags & BM_RUNTIME_YIELD_TO_KERNEL_TASK) {
#ifdef BMRT_NO_TPU_KERNEL_WAIT_DONE
    BMRT_LOG(WARNING, "BM_RUNTIME_YIELD_TO_KERNEL_TASK is not supported by this "
                      "bmlib version, ignored");
#else
    bm_status_t yield_st = bm_tpu_kernel_task_wait_done(m_handles[devid]);
    if (BM_SUCCESS != yield_st) {
      BMRT_LOG(WRONG, "bm_tpu_kernel_task_wait_done failed in launch_ir, status:%d", yield_st);
    }
#endif
  }
  status = backend_->launcher()->dynamic_subnet(m_handles[devid], net_info);

  if (status == BM_SUCCESS) {
    sync_cores(m_handles[devid], core_list);
  }

  if (BM_SUCCESS == status) {
    // update output shape
    #ifdef __linux__
    bm_shape_ex_t output_shape_v[output_num];
    #else
    std::shared_ptr<bm_shape_ex_t> output_shape_v_(new bm_shape_ex_t[output_num], std::default_delete<bm_shape_ex_t[]>());
    bm_shape_ex_t* output_shape_v = output_shape_v_.get();
    #endif
    status = bm_memcpy_d2s(m_handles[devid], output_shape_v, output_shape_mem);
    CHECK_status(status);
    for (int idx = 0; idx < output_num; idx++) {
      output_tensors[idx].shape = output_shape_v[idx].shape;
    }
  }
  if (alloc_mem) {
    free_device_mem(devid, output_shape_mem);
  }

  return BM_SUCCESS == status;
}

api_info_t
Bmruntime::get_api_info(int net_idx, const bm_tensor_t *input_tensors,
                              int input_num, bm_tensor_t *output_tensors,
                              int output_num, bool user_mem, bool user_stmode,
                              uint32_t *core_ids) {
  api_info_t api_info;
  auto net_ctx = m_net_ctx_v[net_idx];
  int stage_idx = get_stage_idx(net_ctx, input_tensors);
  if (stage_idx == -1) {
    BMRT_LOG(WRONG, "Shapes of the input tensors are not supported");
    return api_info;
  }
  auto &stage = net_ctx->stage_v[stage_idx];

  // multi core info, compatible with old bmodel
  auto core_num = stage->core_num;
  std::vector<int32_t> core_list;
  for (size_t idx = 0; idx < core_num; ++idx) {
    core_list.emplace_back(core_ids[idx]);
  }

  // init output tensors
  init_output_tensors(net_ctx, stage, output_tensors, user_mem, user_stmode);

  BMRT_ASSERT(!net_ctx->is_dynamic && stage->subnet_num == 1);

  uint32_t core_mask = get_dyn_core_mask(stage_idx, core_list);
  update_net_context(net_ctx, stage, core_mask);

  tpu_net_info_t net_info;
  fill_tpu_net_info(net_ctx, stage, input_tensors, input_num, output_tensors,
                    output_num, core_list, net_info, core_mask);
  backend_->launcher()->fill_api_info(net_info, api_info);
  return api_info;
}

template <typename T_stage>
void Bmruntime::fill_tpu_tensor_info(
    std::vector<tpu_tensor_info_t> &tensor_info, const T_stage* stage,
    const bm_tensor_t *user_tensors, bool is_input) {
  auto ref_tensors = is_input ? stage->input_v : stage->output_v;
  return fill_tpu_tensor_info(tensor_info, ref_tensors, user_tensors, is_input);
}

void
Bmruntime::fill_tpu_net_info(net_ctx_t *net_ctx, net_stage_t *stage,
                             const bm_tensor_t *input_tensors, int input_num,
                             bm_tensor_t *output_tensors, int output_num,
                             const std::vector<int32_t> &core_list,
                             tpu_net_info_t &net_info,
                             const size_t dyn_core_mask) {
  std::vector<tpu_tensor_info_t> input_info;
  std::vector<tpu_tensor_info_t> output_info;

  fill_tpu_tensor_info(input_info, stage, input_tensors, true);
  fill_tpu_tensor_info(output_info, stage, output_tensors, false);
  std::vector<u64> reloc_base_addrs;
  if (net_ctx->addr_mode == ADDR_MODE_IO_RELOC) {
    fix_io_tensor_info_for_io_reloc(input_info);
    fix_io_tensor_info_for_io_reloc(output_info);
    update_base_addrs_for_io_reloc(&reloc_base_addrs, input_tensors, input_num, output_tensors, output_num);
  }

  std::vector<tpu_single_core_cmd_t> core_command(core_list.size());
  for (size_t core_idx = 0; core_idx < core_list.size(); core_idx++) {
    std::vector<tpu_cmd_info_t> cmd_info;
    fill_tpu_cmd_info(cmd_info, stage->core_commands, core_idx);
    core_command[core_idx].cmd_info = std::move(cmd_info);
    core_command[core_idx].bdc_cmd_addr =
        stage->core_commands[core_idx].bdc_mem.addr;
    core_command[core_idx].gdma_cmd_addr =
        stage->core_commands[core_idx].gdma_mem.addr;
    memset(core_command[core_idx].cdma_cmd_addrs, 0,
           sizeof(core_command[core_idx].cdma_cmd_addrs));
    memset(core_command[core_idx].cdma_cmd_nums, 0,
           sizeof(core_command[core_idx].cdma_cmd_nums));
    for (size_t i = 0; i < stage->core_commands[core_idx].cdma_mem.size() &&
                      i < 2; i++) {
      core_command[core_idx].cdma_cmd_addrs[i] =
          stage->core_commands[core_idx].cdma_mem[i].addr;
      core_command[core_idx].cdma_cmd_nums[i] =
          stage->core_commands[core_idx].cdma_mem[i].dword_len;
    }
    core_command[core_idx].hau_cmd_addr =
        stage->core_commands[core_idx].hau_mem.addr;
    core_command[core_idx].sdma_cmd_addr =
        stage->core_commands[core_idx].sdma_mem.addr;
    // use reloc entries in subnet-0
    core_command[core_idx].gdma_reloc_entries =
        stage->subnet_v[0]->tpu_info.core_commands[core_idx].gdma_reloc_entries;
  }

  memset(&net_info, 0x0, sizeof(tpu_net_info_t));
  net_info.input_info = std::move(input_info);
  net_info.output_info = std::move(output_info);
  net_info.reloc_base_addrs = reloc_base_addrs;   // io-reloc base addrs, empty in non-io-reloc mode.
  net_info.core_commands = std::move(core_command);
  net_info.core_list = core_list;
  net_info.coeff_start_addr = stage->coeff_offset;
  net_info.io_start_addr = stage->io_start;
  net_info.io_mem_offset = stage->io_offset;
  net_info.neuron_start_addr.assign(stage->ctx_offset.begin(),
                                    stage->ctx_offset.end());
  net_info.neuron_size.assign(stage->neuron_size.begin(),
                              stage->neuron_size.end());

  if (backend_->support_dynamic_loading()) {
    net_info.kernel_func_ids = net_ctx->kernel_module_->get_multi_fullnet_func_id(core_list);
  }
  net_info.do_allreduce = net_ctx->do_allreduce;
  if (backend_->name() == "BM1684X" && net_ctx->do_allreduce == 1) {
    net_info.allreduce_param = net_ctx->allreduce_param;
  }
  net_info.addr_mode = net_ctx->addr_mode;
}
bool Bmruntime::launch_static(net_ctx_t* net_ctx, net_stage_t* stage,
                              const bm_tensor_t* input_tensors, int input_num,
                              bm_tensor_t* output_tensors, int output_num,
                              const std::vector<int32_t> &core_list,
                              const size_t dyn_core_mask)
{
  auto devid = net_ctx->device_id;

  tpu_net_info_t net_info;
  fill_tpu_net_info(net_ctx, stage, input_tensors, input_num, output_tensors,
                    output_num, core_list, net_info, dyn_core_mask);
  if (m_profile->is_enabled()) {
    for(size_t core_idx=0; core_idx < core_list.size(); core_idx++){
      const size_t group_num = stage->core_commands[core_idx].bdc_id.size();
      auto cmd_num = m_profile->record_subnet_cmd_info(core_list[core_idx],
          stage->core_commands[core_idx].gdma_mem.addr, 0,
          stage->core_commands[core_idx].bdc_mem.addr, 0,
          group_num);
      for (size_t i = 0; i < group_num; i++) {
        cmd_num[i].bdc = net_info.core_commands[core_idx].cmd_info.at(i).bdc_cmd_num;
        cmd_num[i].gdma = net_info.core_commands[core_idx].cmd_info.at(i).gdma_cmd_num;
      }

    }
  }
  if (m_flags & BM_RUNTIME_YIELD_TO_KERNEL_TASK) {
#ifdef BMRT_NO_TPU_KERNEL_WAIT_DONE
    BMRT_LOG(WARNING, "BM_RUNTIME_YIELD_TO_KERNEL_TASK is not supported by this "
                      "bmlib version, ignored");
#else
    bm_status_t yield_st = bm_tpu_kernel_task_wait_done(m_handles[devid]);
    if (BM_SUCCESS != yield_st) {
      BMRT_LOG(WRONG, "bm_tpu_kernel_task_wait_done failed in launch_static, status:%d", yield_st);
    }
#endif
  }
  bm_status_t status = backend_->launcher()->static_subnet(m_handles[devid], net_info);
  if (BM_SUCCESS != status) {
    BMRT_LOG(WRONG, "launch failed, status:%d", status);
    trace();
  }

  return BM_SUCCESS == status;
}

static bool check_launch_params(net_ctx_t* net_ctx, const net_stage_t* stage, const bm_tensor_t* input_tensors, int input_num,
                                bm_tensor_t* output_tensors, int output_num, bool user_stmode)
{
  if (input_tensors == NULL) {
    BMRT_LOG(WRONG, "input_tensors is NULL");
    return false;
  }
  if (input_num != (int)net_ctx->input_name_v.size()) {
    BMRT_LOG(WRONG, "input num should be:%ld, not %d", static_cast<long>(net_ctx->input_name_v.size()), input_num);
    return false;
  }
  if (output_tensors == NULL) {
    BMRT_LOG(WRONG, "output_tensors is NULL");
    return false;
  }
  if (output_num != (int)net_ctx->output_name_v.size()) {
    BMRT_LOG(WRONG, "output num should be:%ld, not %d", static_cast<long>(net_ctx->output_name_v.size()),output_num);
    return false;
  }
  for (int idx = 0; idx < input_num; idx++) {
    auto& tensor = input_tensors[idx];
    size_t tensor_size = bmrt_tensor_bytesize(&tensor);
    size_t tensor_device_size = bmrt_tensor_device_size(&tensor);
    if (tensor_device_size < tensor_size ) {
      BMRT_LOG(WRONG, "input tensor[%d] may not initialized, tensor_size:%d is larger than tensor_device_size:%d", idx, tensor_size, tensor_device_size);
      return false;
    }
    else if(tensor_size == 0) {
      BMRT_LOG(WRONG, "input tensor[%d] may not initialized, tensor_size:%d is 0", idx, tensor_size);
      return false;
    }
    else if(tensor.shape.num_dims > BM_MAX_DIMS_NUM){
      BMRT_LOG(WRONG, "input tensor[%d] may not initialized, tensor.shape.num_dims:%d is larger than BM_MAX_DIMS_NUM:8", idx, tensor.shape.num_dims);
      return false;
    }
    if (tensor.dtype != net_ctx->input_type_v[idx]) {
      BMRT_LOG(WRONG, "input_tensors[%d] dtype:%d is not equal to net_ctx->input_type_v[idx]:%d", idx,tensor.dtype,net_ctx->input_type_v[idx]);
      return false;
    }
    // check input store mode
    bm_store_mode_t user_st_mode = tensor.st_mode;
    bm_store_mode_t in_st_mode = stage->input_v[idx].st_mode;
    if (in_st_mode == BM_STORE_1N && user_st_mode != BM_STORE_1N) {
      BMRT_LOG(WRONG, "input[%d] store mode must be 1N\n", idx);
      return false;
    }
  }
  if (user_stmode) {
    for (int idx = 0; idx < output_num; idx++) {
      bm_store_mode_t user_st_mode = output_tensors[idx].st_mode;
      bm_store_mode_t out_st_mode = stage->output_v[idx].st_mode;
      if (out_st_mode == BM_STORE_1N && user_st_mode != BM_STORE_1N) {
        BMRT_LOG(WRONG, "output[%d] store mode must be 1N\n", idx);
        return false;
      }
    }
  }
  return true;
}

static inline void saveData(bm_handle_t handle, const std::string &file,
                            const bm_tensor_t *tensors, int num) {
    std::ofstream f(file, std::ios::out | std::ios::binary);
    if (f.fail()) {
        BMRT_LOG(FATAL, "Failed to write %s", file.c_str());
    }
    for (int i = 0; i < num; ++i) {
        auto t = tensors[i];
        auto size = bmrt_tensor_bytesize(&t);
        auto m = malloc(size);
        bm_memcpy_d2s_partial(handle, m, t.device_mem, size);
        f.write(reinterpret_cast<char *>(m), static_cast<long>(size));
        free(m);
    }
    f.close();
}

static inline void saveDataExt(bm_handle_t handle, const std::string &prefix,
                               const bm_tensor_t *tensors, int num) {
    auto bin_filename = prefix+".dat";
    saveData(handle, bin_filename, tensors, num);
    auto info_filename = prefix+".txt";
    std::ofstream f(info_filename, std::ios::out);
    if (f.fail()) {
        BMRT_LOG(FATAL, "Failed to write %s", info_filename.c_str());
    }
    for (int i = 0; i < num; ++i) {
        auto t = tensors[i];
        f<<"#"<<i<<":";
        f<<"addr=0x"<<std::hex<<bm_mem_get_device_addr(t.device_mem)<<",";
        f<<"size="<<std::dec<<bm_mem_get_device_size(t.device_mem)<<",";
        f<<"dtype="<<std::dec<<t.dtype<<",";

        f<<"shape=[";
        for(int s = 0; s<t.shape.num_dims-1; s++){
          f<<t.shape.dims[s]<<",";
        }
        if(t.shape.num_dims>0){
          f<<t.shape.dims[t.shape.num_dims-1];
        }
        f<<"]";

        f<<std::endl;
        auto size = bmrt_tensor_bytesize(&t);
    }
    f.close();
}

void Bmruntime::init_output_tensors(net_ctx_t* net_ctx, net_stage_t* stage,
                                    bm_tensor_t* output_tensors, bool user_mem, bool user_stmode)
{
  auto devid = net_ctx->device_id;
  for (u32 idx = 0; idx < stage->output_v.size(); idx++) {
    auto& output = output_tensors[idx];
    output.shape = stage->output_v[idx].shape;
    output.dtype = net_ctx->output_type_v[idx];

    if (user_stmode == false) {  // if not set, set to BM_STORE_1N as default
      output.st_mode = BM_STORE_1N;
    } else {
      if (output.st_mode == BM_STORE_4N && output.dtype != BM_UINT8 && output.dtype != BM_INT8) {
        BMRT_LOG(WRONG, "output store mode : only INT8/UINT8 support 4N");
      }
    }
    if (user_mem == false) {
      unsigned int mem_size = 0;
      if (output.st_mode == BM_STORE_4N) {
        bm_shape_t shape = output.shape;
        shape.dims[0] = ceiling_func(shape.dims[0], 4) * 4;
        mem_size = bmrt_shape_count(&shape);
      } else {
        mem_size = bmrt_tensor_bytesize(&output);
      }
      alloc_device_mem(devid, output.device_mem, mem_size, "io_mem", 1, !alloc_mem);
    }
  }
}

bool Bmruntime::launch(int net_idx, const bm_tensor_t *input_tensors,
                       int input_num, bm_tensor_t *output_tensors,
                       int output_num, bool user_mem, bool user_stmode) {
  auto net_ctx = m_net_ctx_v[net_idx];
  int stage_idx = get_stage_idx(net_ctx, input_tensors);
  if (stage_idx == -1) {
    BMRT_LOG(WRONG, "Shapes of the input tensors are not supported");
    return false;
  }
  auto &stage = net_ctx->stage_v[stage_idx];
  // multi core info
  auto core_num = stage->core_num;
  std::vector<int32_t> core_list(core_num);
  std::iota(core_list.begin(), core_list.end(), 0);

  return launch_multi_cores(net_idx, input_tensors, input_num, output_tensors,
                            output_num, 0, core_list, user_mem, user_stmode);
}

std::vector<int32_t>
Bmruntime::refine_core_list(const net_stage_t *stage,
                            const std::vector<int32_t> &core_list,
                            bm_handle_t handle) {
  // check valid core_list
  uint32_t arch_core_num;
  bm_get_tpu_scalar_num(handle, &arch_core_num);
  for (auto &core_idx : core_list) {
    if (core_idx >= arch_core_num || core_idx < 0) {
      BMRT_LOG(FATAL, "invalid core_id:%d, arch max core id:%d\n", core_idx, arch_core_num-1);
    }
  }

  // use  core_num to generate core_list
  std::vector<int32_t> full_core_list(backend_->core_num());
  std::iota(full_core_list.begin(), full_core_list.end(), 0);
  auto bmodel_core_num = stage->core_num;
  if (bmodel_core_num > full_core_list.size()) {
    BMRT_LOG(FATAL,
            "(%d) the bmodel is not compatible with the current target.\n",
             full_core_list.size() * 14);
    return {};
  }
  std::vector<int32_t> final_core_list;
  for (auto core_id : core_list) {
    if (core_id < backend_->core_num() &&
        std::find(final_core_list.begin(), final_core_list.end(), core_id) ==
            final_core_list.end())
      final_core_list.emplace_back(core_id);
  }
  if (final_core_list.size() > bmodel_core_num) {
    final_core_list.resize(bmodel_core_num);
  } else if (final_core_list.size() < bmodel_core_num) {
    for (auto core_id : full_core_list) {
      if (std::find(final_core_list.begin(), final_core_list.end(), core_id) ==
          final_core_list.end())
        final_core_list.emplace_back(core_id);
      if (final_core_list.size() == bmodel_core_num)
        break;
    }
  }

  BMRT_LOG_RUN(DEBUG, {
    std::string core_list_str = vector_to_string(final_core_list);
    BMRT_LOG(DEBUG, "Launch on cores: %s", core_list_str.c_str());
  });

  return std::move(final_core_list);
}

/*
  dyn_core_mask record the unique core-mession, combine with core_list
  for exp: max_arch_core_num = 8, core_list = 0,1       core_mask = 00000011
           max_arch_core_num = 8, core_list = 1         core_mask = 00000010
*/
uint32_t Bmruntime::get_dyn_core_mask(int stage_idx, const std::vector<int32_t> core_list) {
  uint32_t core_mask = 0;
  for (auto &core_idx : core_list) {
    core_mask |= (1 << core_idx);
  }
  return core_mask;
}

std::vector<int> Bmruntime::get_core_list_from_core_mask(uint32_t dyn_core_mask) {
  std::vector<int> core_list;
  // use core_num to generate mask and get core_list
  for (size_t i = 0; i < backend_->core_num(); ++i) {
    if (dyn_core_mask & 0x1) {
      core_list.emplace_back(i);
    }
    dyn_core_mask >>= 1;
  }
  if (core_list.empty()) core_list = {0};
  return core_list;
}

void Bmruntime::malloc_net_memory(const net_ctx_t *net_ctx, net_stage_t *stage,
                                  uint32_t core_mask) {
  if (use_thread_share_dynmem()) {
    // 线程共享池：load 期不按 (net, core_mask) 分配，launch 时由
    // update_net_context 从本线程的桶里取（占位以满足 size()==1 的结构假设）。
    stage->neuron_mem = {bm_mem_from_device_u64(0, 0)};
    return;
  }
  auto dev_id = net_ctx->device_id;
  // malloc compute memory
  // unit test for data parallel, inference with multiple cores with same bmodel
  const char *enable_dp = getenv("BMRT_DP_NUM");
  int dp_num = 1;
  if (enable_dp) {
    dp_num = std::stoi(enable_dp);
    BMRT_ASSERT_INFO(
        dp_num * stage->core_num <= backend_->core_num(),
        "Inference cores number [%d] is larger than the number of cores [%d]",
        dp_num * stage->core_num, backend_->core_num());
    if (stage->neuron_mem.empty()) {
      stage->neuron_size[0] = ALIGN(stage->neuron_size[0], 4096) * dp_num;
    }
  }

  BMRT_ASSERT_INFO(stage->neuron_size.size() == 1,
                   "Error: only support one neuron memory for now");
  auto mem = MemoryManager::Instance(m_handles[dev_id])->computeMemory();
  // fixA(MLIR-976): restore conditional reuse, BM1684X only. The unconditional
  // form (3056716) lets distinct multi-subnet (dynamic) models share one neuron
  // block; a later bigger model triggers an in-place Resize() that relocates the
  // shared block while earlier models still hold its old address -> freed block
  // is handed to coeff -> dangling write corrupts coeff. Do not reuse for
  // multi-subnet models unless SHARE_DYNMEM is requested. Chip-filtered to
  // BM1684X; every other chip keeps the 3056716 unconditional behavior.
  bool mem_reused = !backend_->instruct_converted();
  if (backend_->name() == "BM1684X") {
    bool multi_subnet = stage->subnet_num > 1;
    mem_reused = mem_reused && (!multi_subnet || (m_flags & BM_RUNTIME_SHARE_DYNMEM));
  }
  std::string name = net_ctx->net_name + "_" + std::to_string((uint64_t)this);
  auto compute_context =
      mem->Create(name, stage->neuron_size[0], core_mask, mem_reused);
  stage->neuron_mem = {compute_context->Mem()};
}

void Bmruntime::update_net_context(const net_ctx_t *net_ctx, net_stage_t *stage,
                                   uint32_t core_mask) {
  if (use_thread_share_dynmem()) {
    // 线程共享池：本 launch 线程的桶即为本 stage 的 neuron（同一线程的所有
    // net/stage 共用一块），基址以池当前值为准（Resize 后可能已搬移）。
    const int dev_id = net_ctx->device_id;
    const u64 need = stage->neuron_size.empty() ? 0 : stage->neuron_size[0];
    auto memory = acquire_thread_neuron(dev_id, need);
    stage->neuron_mem = {memory->Mem()};
    const uint64_t ctx_start = stage->ctx_start & backend_->addr_layout().offset.mask;
    const uint64_t dynamic_ctx_start =
        stage->dynamic_ctx_start & backend_->addr_layout().offset.mask;
    const uint64_t base = memory->Addr();
    for (size_t i = 0; i < stage->ctx_offset.size(); ++i) {
      uint64_t off = 0, dyn_off = 0;
      if (need > 0) {
        off = base - ctx_start;
        dyn_off = base - dynamic_ctx_start;
        if (i > 0) {
          off -= stage->ctx_borders[i - 1];
          dyn_off -= stage->ctx_borders[i - 1];
        }
      }
      stage->ctx_offset[i] = off;
      stage->dynamic_ctx_offset[i] = dyn_off;
    }
  } else {
  // compute memory also named as neuron memory, maybe changed with dynamic
  // malloc
  if (stage->neuron_mem.empty()
#ifdef BMRT_A2_RELEASE_HK_v18_1027_BRANCH
      ) {
    // Hikvision a2_release_hk_v18_1027 branch: load_bmodel may skip alloc when
    // bit7 (LOAD_BMODEL) is 0, so always backfill here when empty.
    malloc_net_memory(net_ctx, stage, core_mask);
  }
#else
      && (m_flags & BM_RUNTIME_NEURON_MEM_IN_PRE_ALLOC)) {
    // on-demand alloc: neuron_mem not allocated in load stage, allocate now.
    // Unchanged for every other branch: only backfill under PRE_ALLOC.
    malloc_net_memory(net_ctx, stage, core_mask);
  }
#endif
  BMRT_ASSERT_INFO(stage->neuron_mem.size() == 1,
                   "only support one compute memory");
#if 0  // debug trace: shared-stage address state on entry (before this core overwrites it)
  {
    uint64_t old_addr = stage->neuron_mem.empty() ? 0 :
        stage->neuron_mem[0].u.device.device_addr;
    uint64_t old_ctxoff = stage->ctx_offset.empty() ? 0 : stage->ctx_offset[0];
    BMRT_LOG(INFO,
      "[dbg][upd-in ] tid=%ld stage=%p core_mask=0x%x flags=0x%x "
      "addr_mode=%d io_size=%lu subnet_num=%d old_neuron[0]=0x%lx old_ctxoff[0]=0x%lx",
      (long)syscall(SYS_gettid), (void*)stage, core_mask, m_flags,
      net_ctx->addr_mode, (unsigned long)stage->io_size, stage->subnet_num,
      (unsigned long)old_addr, (unsigned long)old_ctxoff);
  }
#endif
  if (m_flags & BM_RUNTIME_SHARE_DYNMEM) {
    core_mask = 1; // share memory between cores, so set core_mask to 0 when malloc and launch
  }
  // fixA(MLIR-976): restore conditional reuse, BM1684X only (see malloc_net_memory).
  bool mem_reused = !backend_->instruct_converted();
  if (backend_->name() == "BM1684X") {
    mem_reused = mem_reused && (stage->subnet_num <= 1 || (m_flags & BM_RUNTIME_SHARE_DYNMEM));
  }
  auto dev_id = net_ctx->device_id;
  std::string net_name = net_ctx->net_name + "_" + std::to_string((uint64_t)this);
  const auto context = MemoryManager::Instance(m_handles[dev_id])->computeMemory();
  auto memory =
      context->Get(net_name, stage->neuron_size[0], core_mask, mem_reused);
  if (stage->neuron_mem[0].u.device.device_addr != memory->Addr()) {
    BMRT_ASSERT_INFO(memory->Size() >= stage->neuron_size[0],
                     "compute memory size is not enough");
    stage->neuron_mem[0] = memory->Mem();
  }

  // static net context, maybe changed after bmodel combined
  uint64_t ctx_start = stage->ctx_start & backend_->addr_layout().offset.mask;
  // dynamic net context, fixed
  uint64_t dynamic_ctx_start =
      stage->dynamic_ctx_start & backend_->addr_layout().offset.mask;
  for (size_t i = 0; i < stage->neuron_mem.size(); ++i) {
    uint64_t ctx_addr = bm_mem_get_device_addr_u64(stage->neuron_mem[i]);
    stage->ctx_offset[i] = ctx_addr - ctx_start;
    stage->dynamic_ctx_offset[i] = ctx_addr - dynamic_ctx_start;
    if (i > 0) {
      stage->ctx_offset[i] -= stage->ctx_borders[i - 1];
      stage->dynamic_ctx_offset[i] -= stage->ctx_borders[i - 1];
    }
  }
  }

  // update inputs and outputs memory
  const auto &addr_trait = backend_->addr_layout();
  if (stage->io_size == 0) {
    auto update_iomem = [&addr_trait](std::vector<tensor_attr_t> &tensors,
                                      const net_stage_t *stage) {
      for (auto i = 0; i < tensors.size(); ++i) {
        uint64_t cmd_addr = tensors[i].cmd_addr;
        uint64_t addr = cmd_addr;
        uint32_t tag = (cmd_addr >> addr_trait.tag.start) & addr_trait.tag.mask;
        if (tag <= kTagActivation) {
          addr += stage->ctx_offset[get_mem_index(stage->ctx_borders,
                                                  stage->ctx_start, cmd_addr)];
          addr &= addr_trait.offset.mask;
        }
        tensors[i].dev_mem = bm_mem_from_device(addr, tensors[i].dev_mem.size);
      }
    };

    update_iomem(stage->input_v, stage);
    update_iomem(stage->output_v, stage);
  }

  // update subnet's io memory
  for (auto &subnet : stage->subnet_tensor_v) {
    if ((subnet.second.mem_type & MEM_TYPE_TPU) &&
        subnet.second.cmd_addr >= stage->ctx_start) {
      uint64_t cmd_addr = subnet.second.cmd_addr;
      uint64_t addr = cmd_addr;
      uint32_t tag = (cmd_addr >> addr_trait.tag.start) & addr_trait.tag.mask;
      if (tag <= kTagActivation) {
        addr += stage->ctx_offset[get_mem_index(stage->ctx_borders,
                                                stage->ctx_start, cmd_addr)];
        addr &= backend_->addr_layout().offset.mask;
      }
      subnet.second.tensor_info.device_mem =
          bm_mem_from_device(addr, subnet.second.tensor_info.device_mem.size);
    }
  }
#if 0  // debug trace: shared-stage address state after this core's write
  BMRT_LOG(INFO,
    "[dbg][upd-out] tid=%ld stage=%p core_mask=0x%x new_neuron[0]=0x%lx new_ctxoff[0]=0x%lx",
    (long)syscall(SYS_gettid), (void*)stage, core_mask,
    (unsigned long)stage->neuron_mem[0].u.device.device_addr,
    (unsigned long)(stage->ctx_offset.empty() ? 0 : stage->ctx_offset[0]));
#endif
}

void Bmruntime::update_base_addrs_for_io_reloc(std::vector<u64>* user_io_addrs,
    const bm_tensor_t* input_tensors, int input_num, const bm_tensor_t* output_tensors, int output_num) const {
  /// user io addrs are used as reloc base addrs.
  BMRT_ASSERT(user_io_addrs != nullptr);
  user_io_addrs->resize(input_num + output_num);
  for (int i = 0; i < input_num; ++i) {
    user_io_addrs->at(i) = bm_mem_get_device_addr(input_tensors[i].device_mem);
  }
  for (int i = 0; i < output_num; ++i) {
    user_io_addrs->at(i + input_num) = bm_mem_get_device_addr(output_tensors[i].device_mem);
  }
}

void Bmruntime::update_subnet_tensor_addrs_for_io_reloc(std::map<string, tensor_ext_t>* subnet_tensor_v,
    const std::vector<u64>* user_io_addrs, int input_num, int output_num) const {
  BMRT_ASSERT(subnet_tensor_v != nullptr);
  BMRT_ASSERT(user_io_addrs != nullptr);
  for (auto &subnet_tensor : *subnet_tensor_v) {
    auto &tensor_ext = subnet_tensor.second;
    switch (tensor_ext.io_type) {
      case TENSOR_TYPE_IMM_IO:
        // do nothing.
        break;
      case TENSOR_TYPE_NET_INPUT:
        tensor_ext.tensor_info.device_mem = bm_mem_from_device(
            user_io_addrs->at(tensor_ext.io_index), tensor_ext.tensor_info.device_mem.size);
        break;
      case TENSOR_TYPE_NET_OUTPUT:
        tensor_ext.tensor_info.device_mem = bm_mem_from_device(
            user_io_addrs->at(tensor_ext.io_index + input_num), tensor_ext.tensor_info.device_mem.size);
        break;
      case TENSOR_TYPE_IMM_RELOC:
        tensor_ext.tensor_info.device_mem = bm_mem_from_device(
            user_io_addrs->at(tensor_ext.reloc_info[0]) + tensor_ext.reloc_info[1],
            tensor_ext.tensor_info.device_mem.size);
        break;
    }
  }
}

void Bmruntime::fix_io_tensor_info_for_io_reloc(std::vector<tpu_tensor_info_t>& tensor_infos) const {
  for (auto &info : tensor_infos) {
    info.compiled_global_addr = info.user_global_addr;
  }
}

void Bmruntime::pre_alloc_neuron_multi_cores(
    int net_idx, int stage_idx, const std::vector<int> &core_list) {
  if (use_thread_share_dynmem()) return;  // 桶在 launch 时按线程获取，无需预分配
  auto net_ctx = m_net_ctx_v[net_idx];
  auto &stage = net_ctx->stage_v[stage_idx];
  auto final_core_list =
      refine_core_list(stage, core_list, m_handles[net_ctx->device_id]);
  uint32_t core_mask = get_dyn_core_mask(stage_idx, final_core_list);
  if (m_flags & BM_RUNTIME_SHARE_DYNMEM) {
    core_mask = 1;
  }
  malloc_net_memory(net_ctx, stage, core_mask);
  update_net_context(net_ctx, stage, core_mask);
}

void Bmruntime::pre_alloc_neuron(int net_idx) {
  if (use_thread_share_dynmem()) return;
  auto net_ctx = m_net_ctx_v[net_idx];
  for (auto &stage : net_ctx->stage_v) {
    uint32_t core_mask = 0;
    for (int i = 0; i < stage->core_num; ++i) {
      core_mask |= (1 << i);
    }
    malloc_net_memory(net_ctx, stage, core_mask);
    update_net_context(net_ctx, stage, core_mask);
  }
}
void Bmruntime::free_pre_alloc_neuron(int net_idx) {
  auto net_ctx = m_net_ctx_v[net_idx];
  free_net_memory(net_ctx);
}

void Bmruntime::pre_alloc_neuron_multi_thread(uint64_t thread_idx, const mem_info_t* mem_info) {
  // TODO
  if (m_flags & BM_RUNTIME_SHARE_MEM) {
    return;
  }
  // thread_idx is same with core_idx, use core-mask
  // keep same the usage in `launch_multi_cores`
  uint32_t core_mask = (1 << thread_idx);
  std::string suffix = "_" + std::to_string(core_mask);
  for (int i = 0; i < m_net_ctx_v.size(); ++i) {
    clear_device_mem("neuron_mem" + suffix);
    clear_device_mem("middle_buffer" + suffix);
    clear_device_mem("dynamic_out" + suffix);
    clear_device_mem("io_mem" + suffix);
    auto iter = find(dmem_info.begin(), dmem_info.end(), "neuron_mem" + suffix);
    dmem_info.erase(iter);
    uint64_t offset = 0;
    int64_t base_addr = mem_info->neuron_mem.addr;
    auto dynamic_out_size = m_net_ctx_v[i]->mem_info_dict["dynamic_output_mem"];
    BMRT_ASSERT_INFO(offset + dynamic_out_size <= mem_info->neuron_mem.size, "");
    fill_dmem_info(base_addr + offset, dynamic_out_size, "dynamic_out" + suffix);
    offset += ALIGN(dynamic_out_size, 128);
    auto neuron_mem_size = m_net_ctx_v[i]->mem_info_dict["neuron_mem"];
    BMRT_ASSERT_INFO(offset + neuron_mem_size <= mem_info->neuron_mem.size, "");
    fill_dmem_info(base_addr, neuron_mem_size, "neuron_mem" + suffix);
    offset += ALIGN(neuron_mem_size, 128);
    auto middle_buffer_size = m_net_ctx_v[i]->mem_info_dict["middle_buffer"];
    BMRT_ASSERT_INFO(offset + middle_buffer_size <= mem_info->neuron_mem.size, "");
    fill_dmem_info(base_addr + offset, middle_buffer_size, "middle_buffer" + suffix);
    fill_dmem_info(mem_info->io_mem.addr, mem_info->io_mem.size, "io_mem" + suffix);

    // net_ctx_alloc_dyn_neuron(m_net_ctx_v[i], core_mask, nullptr, false);
  }
}

bool Bmruntime::launch_multi_cores(int net_idx,
                                   const bm_tensor_t *input_tensors,
                                   int input_num, bm_tensor_t *output_tensors,
                                   int output_num, uint64_t thread_idx,
                                   const std::vector<int> &core_list,
                                   bool user_mem, bool user_stmode, bool using_thread) {
  auto net_ctx = m_net_ctx_v[net_idx];
  auto devid = net_ctx->device_id;
  bool save_io = false;
  char *nt = getenv("BMRT_SAVE_IO_TENSORS");
  if (nt != nullptr)
      save_io = static_cast<bool>(atoi(nt));
  if (save_io)
      saveData(m_handles[devid], "input_ref_data.dat.bmrt", input_tensors, input_num);

  static int save_count = 0;
  BMRT_LOG_RUN(DUMP, {
      std::string filename = std::string("tensor_dev")+std::to_string(devid) + "_" +std::to_string(save_count) + "_in";
      saveDataExt(m_handles[devid], filename, input_tensors, input_num);
  });

  // check parameters
  int stage_idx = get_stage_idx(net_ctx, input_tensors);
  if (stage_idx == -1) {
      BMRT_LOG(WRONG, "Shapes of the input tensors are not supported");
    return false;
  }
  auto& stage = net_ctx->stage_v[stage_idx];

  // process core list
  auto final_core_list = refine_core_list(stage, core_list, m_handles[devid]);

  if (false == check_launch_params(net_ctx, stage, input_tensors, input_num, output_tensors, output_num, user_stmode)) {
    return false;
  }

  bool use_multi_subnet = stage->subnet_num > 1 ||
                          (stage->subnet_num == 1 && stage->subnet_v[0]->subnet_mode == SUBNET_MODE_CPU);

  uint64_t core_mask = get_dyn_core_mask(stage_idx, final_core_list);
  // Stages are shared between threads and cores, but each core has its own
  // separate neuron memory for the same stage. Lock per core_mask instead of a
  // single lock for the whole net: different cores (e.g. 0x1 vs 0x2) take
  // different mutexes and run in parallel, while two threads on the same core
  // take the same mutex and serialize (they share the same per-core neuron
  // buffer). Access to the mutex map is guarded by neuron_mutex_map_guard.
  std::unique_ptr<std::lock_guard<std::mutex>> lock;
  // fixA-tc2(MLIR-976): the condition below only fires on multi-core chips when
  // a model uses a subset of cores. On single-core BM1684X core_num()==
  // stage->core_num==1, so no lock was taken; two threads sharing one p_bmrt
  // then launch concurrently and clobber the per-core neuron/cmd buffer that
  // ComputeMemory shares by (net_name, core_mask) -> coeff corruption (tc2
  // crashed at loop ~87). Serialize per-core launches for BM1684X too. The TPU
  // is single-core so no real parallelism is lost. Chip-filtered by name so
  // multi-core (BM1688/BM1690...) scheduling is left completely untouched.
  bool need_single_core_lock = (backend_->name() == "BM1684X");
  // 线程共享池下，不同 launch 线程各有独立 neuron 桶，同 core_mask 的两个
  // 线程不再共享 neuron，因此不需要再按 core_mask 串行化 host 侧 launch。
  if (!use_thread_share_dynmem() &&
      (backend_->core_num() != stage->core_num || need_single_core_lock)) {
    std::mutex *core_lock = nullptr;
    {
      std::lock_guard<std::mutex> g(net_ctx->neuron_mutex_map_guard);
      core_lock = &net_ctx->neuron_mutex_by_core[(uint32_t)core_mask];
    }
    lock = std::make_unique<std::lock_guard<std::mutex>>(*core_lock);
  }

  // Run this launch on a private copy of the stage so that update_net_context's
  // per-core writes (neuron_mem[0]/ctx_offset/subnet_tensor_v/input_v/output_v)
  // never race a concurrent launch on another core. Heavy read-only members
  // (subnet_v pointers, net_profile/net_stat) are cheap to copy relative to the
  // execution time. The compute-memory pool is keyed by (net_name, core_mask)
  // and internally locked, so the real per-core buffer is still resolved
  // correctly inside update_net_context.
  net_stage_t local_stage = *stage;
  net_stage_t *exec_stage = &local_stage;

  update_net_context(net_ctx, exec_stage, core_mask);

  // init output tensors
  init_output_tensors(net_ctx, exec_stage, output_tensors, user_mem, user_stmode);

  bool ret = true;
  m_profile->init(net_ctx->net_name, exec_stage->net_profile, exec_stage->net_stat, final_core_list);

  if (use_multi_subnet) {
        ret = launch_multi_subnet(net_ctx, exec_stage, input_tensors, input_num, output_tensors,
                                     output_num, final_core_list, core_mask);
  } else {
      m_profile->begin_subnet(net_ctx, 0, 0, SUBNET_MODE_TPU);
      m_profile->set_extra_data(net_ctx->is_dynamic);
      if(net_ctx->is_dynamic) {
          // launch_ir calls bm_thread_sync internally
          ret = launch_ir(net_ctx, exec_stage, input_tensors, input_num, output_tensors, output_num, final_core_list, core_mask);
      } else {
          // launch_static does not call bm_thread_sync internally
          ret = launch_static(net_ctx, exec_stage, input_tensors, input_num, output_tensors, output_num, final_core_list, core_mask);
          // so sync at some cases
          if(m_profile->is_enabled() || save_io){
            sync_cores(m_handles[devid], final_core_list);
          }
      }
      m_profile->end_subnet(net_ctx);
  }

  m_profile->deinit();

  if (save_io)
      saveData(m_handles[devid], "output_ref_data.dat.bmrt", output_tensors, output_num);

  BMRT_LOG_RUN(DUMP, {
      sync_cores(m_handles[devid], final_core_list);
      std::string filename = std::string("tensor_dev")+std::to_string(devid) + "_" +std::to_string(save_count) + "_out";
      saveDataExt(m_handles[devid], filename, output_tensors, output_num);
      save_count++;
  });

  // free output mem if failed
  if (ret == false && user_mem == false) {
    for (int idx = 0; idx < output_num; idx++) {
      free_device_mem(devid, output_tensors[idx].device_mem);
    }
  }
#if 0  // debug trace: total lock-hold duration (~ launch_multi_cores body time)
  BMRT_LOG(INFO,
    "[dbg][lock-rel] tid=%ld core_mask=0x%x",
    (long)syscall(SYS_gettid), (unsigned)core_mask);
#endif
  // 本线程这次 launch 可能仍在使用它的 neuron 桶；下次 acquire 时先排空。
  mark_thread_neuron_dirty();
  return ret;
}
static mem_cascade_t *
get_tensor(std::vector<mem_cascade_t> *tensors, const std::string &name) {
  for (auto &t : *tensors) {
    if (t.name == name) {
      return &t;
    }
  }
  return nullptr;
}

static mem_cascade_t *
get_tensor(std::vector<mem_cascade_t> *tensors, const std::string &name,
           int32_t devid) {
  for (auto &t : *tensors) {
    if (t.name == name && t.device_id == devid) {
      return &t;
    }
  }
  return nullptr;
}

// std::atomic<long> comm_time{0};
// std::atomic<int> comm_count{0};

bm_tensor_t *
Bmruntime::cascade_prepare_input(const std::string &name,
                                 int32_t devid,
                                 std::vector<mem_cascade_t> *src,
                                 std::vector<mem_cascade_t> *dst) {
  auto from = get_tensor(dst, name, devid);
  if (!from) {
    from = get_tensor(dst, name);
    if (!from) {
      // No net loaded in this process produces this hidden tensor: it is
      // produced on another device which is filtered out of this process, and
      // the data is transfered into the tensor memory of this device by cdma,
      // so use the local buffer directly.
      if (m_cascade_filter_dev_id >= 0) {
        auto local = get_tensor(src, name, devid);
        if (local) {
          return &local->tensor;
        }
      }
      return nullptr;
    }
  }
  if (from->device_id == devid) {
    return &from->tensor;
  }

  auto to = get_tensor(src, name, devid);
  if (!to) {
    return nullptr;
  }

//  #ifdef __linux__
//  struct timeval t1, t2;
//  gettimeofday(&t1, NULL);
//  #else
//  struct timespec t1, t2;
//  bmrt_clock_gettime(0, &t1);
//  #endif

  bm_tensor_t from_tensor, to_tensor;
  bmrt_tensor_with_device(&from_tensor, from->tensor.device_mem,
                          from->tensor.dtype, from->tensor.shape);
  bmrt_tensor_with_device(&to_tensor, to->tensor.device_mem,
                          to->tensor.dtype, from->tensor.shape);
  bm_memcpy_p2p(m_handles[from->device_id], from->tensor.device_mem,
                m_handles[devid], to->tensor.device_mem);
  // when net is dynamic, input_shape need to be changed to its real shape
  to->tensor.shape = from->tensor.shape;

//  #ifdef __linux__
//  gettimeofday(&t2, NULL);
//  long use1 = (t2.tv_sec - t1.tv_sec) * 1000000 + t2.tv_usec - t1.tv_usec;
//  #else
//  bmrt_clock_gettime(0, &t2);
//  long use1 = (t2.tv_sec - t1.tv_sec) * 1000000 + (t2.tv_nsec - t1.tv_nsec)/1000;
//  #endif
//
//  comm_time += use1;
//  comm_count += 1;

  return &to->tensor;
}

bm_tensor_t *
Bmruntime::cascade_prepare_output(const std::string &name, uint32_t devid,
                                  std::vector<mem_cascade_t> *dst) {
  auto from = get_tensor(dst, name, devid);
  if (!from) {
    return nullptr;
  }
  return &from->tensor;
}

static bool update_tensor_shape(std::vector<mem_cascade_t> *tensors,
                                const std::string &name, int32_t devid,
                                const bm_tensor_t &ref) {
  for (auto &t : *tensors) {
    if (t.name == name && t.device_id == devid) {
      t.tensor.shape = ref.shape;
      return true;
    }
  }
  return false;
}

bool Bmruntime::cascade_update_output_shape(net_ctx_t *net_ctx,
                                            std::vector<mem_cascade_t> *dst,
                                            std::vector<bm_tensor_t> out_tensors) {
  int out_num = net_ctx->output_name_v.size();
  bool ret = false;
  for (int i = 0; i < out_num; i++) {
    ret = update_tensor_shape(dst, net_ctx->output_name_v[i],
                              net_ctx->device_id, out_tensors[i]);
    if (!ret) {
      return false;
    }
  }
  return true;
}

bool Bmruntime::cascade_thread_step(int net_idx,
                                    vector<mem_cascade_t> *src,
                                    vector<mem_cascade_t> *dst,
                                    bm_handle_t m_handle) {
  auto ctx = m_net_ctx_v[net_idx];
  int in_num = ctx->input_name_v.size();
  int out_num = ctx->output_name_v.size();
  std::vector<bm_tensor_t> in_tensors(in_num);
  std::vector<bm_tensor_t> out_tensors(out_num);
  for (int i = 0; i < in_num; i++) {
    auto in = cascade_prepare_input(ctx->input_name_v[i],
                                    ctx->device_id, src, dst);
    if (in == nullptr) {
      BMRT_LOG(WRONG, "input tensor[%s] are not in %d",
               ctx->input_name_v[i].c_str(), ctx->device_id);
      return false;
    }
    in_tensors[i] = *in;
  }
  for (int i = 0; i < out_num; i++) {
    auto out =
        cascade_prepare_output(ctx->output_name_v[i], ctx->device_id, dst);
    if (out == nullptr) {
      BMRT_LOG(WRONG, "output tensor[%s] are not in %d",
               ctx->output_name_v[i].c_str(), ctx->device_id);
      return false;
    }
    out_tensors[i] = *out;
  }

  auto ret = launch(net_idx, in_tensors.data(), in_num, out_tensors.data(),
                    out_num, true, false);

  if (ctx->is_dynamic) {
    ret = cascade_update_output_shape(ctx, dst, out_tensors);
  }

  if (!ret) {
    BMRT_LOG(WRONG, "launch %d is not correct", net_idx);
    return false;
  }
  return true;
}

bool Bmruntime::cascade_thread_global_move_data(
    int devid, bm_handle_t handle,
    std::vector<tpu_kernel_global_move_1684x_t> *param) {
  std::vector<int> core_list{0};
  auto func_id = kernel_modules[devid]->get_global_move_1684x_func_id(core_list)[0];
  int tensor_num = param->size();
  for (int i = 0; i < tensor_num; i++) {
    auto status = tpu_kernel_launch_async(handle, func_id, &(param->at(i)), sizeof(tpu_kernel_global_move_1684x_t));
    if (BM_SUCCESS != status) {
      BMRT_LOG(WRONG, "global_move_1684x launch failed! dev_id=%d, func_id=%d, tensor_index=%d/%d",
          devid, func_id, i, tensor_num);
      return false;
    }
  }
  auto status = bm_thread_sync(handle);
  if (BM_SUCCESS != status) {
      BMRT_LOG(WRONG, "global_move_1684x sync failed! dev_id=%d, func_id=%d", devid, func_id);
      return false;
  }
  return true;
}

bool Bmruntime::launch(const net_cascade_t *net_c,
                       const bm_tensor_t *input_tensors, int input_num,
                       bm_tensor_t *output_tensors, int output_num) {
  // run step by step
  if ((size_t)input_num != net_c->input_names.size() ||
      (size_t)output_num != net_c->output_names.size()) {
    BMRT_LOG(WRONG, "launch parameter is not correct");
    return false;
  }
  // prepare all inputs and outputs
  std::vector<mem_cascade_t> src(net_c->hidden_inputs);
  std::vector<mem_cascade_t> dst(net_c->hidden_outputs);
  for (size_t i = 0; i < input_num; i++) {
    int devid = net_c->net_info.input_loc_devices[i];
    dst.emplace_back(mem_cascade_t{net_c->input_names[i], devid, input_tensors[i]});
  }
  for (size_t i = 0; i < output_num; i++) {
    int devid = net_c->net_info.output_loc_devices[i];
    dst.emplace_back(mem_cascade_t{net_c->output_names[i], devid, output_tensors[i]});
  }

  // only 8-chips cards support using_fast_allreduce
  // 3/6-chips cards or multi-cards allreduce use bm_memcpy_p2p
  // set using_fast_allreduce = false
  unsigned int card_id = 0;
  unsigned int chip_num = 0;
  unsigned int card_start_devid = 0;
  const char *allreduce_env_str = nullptr;
  bm_get_card_id(m_handles[0], &card_id);
  bm_get_chip_num_from_card(card_id, &chip_num, &card_start_devid);
  if (chip_num != 8) {
    using_fast_allreduce = false;
  } else if ((allreduce_env_str = getenv("BMRT_ENABLE_ALLREDUCE")) != nullptr) {
    using_fast_allreduce = (bool)atoi(allreduce_env_str);
  }

  for (size_t s = 0; s < net_c->step_ids.size(); s++) {
    if (using_fast_allreduce &&
        net_c->step_ids[0].size() == m_device_num &&
        net_c->step_ids.size() > 1 &&
        (m_device_num == 4 || m_device_num == 6 || m_device_num == 8)) {
      bool skip = (m_device_num == 8 && (s == 1 || s == 2 || s == 3 || s == 5 || s == 6 || s == 7)) ||
                  (m_device_num == 6 && (s == 1 || s == 2 || s == 3 || s == 5 || s == 6 || s == 7)) ||
                  (m_device_num == 4 && (s == 1 || s == 2 || s == 4 || s == 5)) ||
                  (m_device_num == 2 && (s == 1 || s == 3));
      if (skip) {
        if (net_c->is_dynamic) {
          for (int devid = 0; devid < net_c->step_ids[s].size(); devid++) {
            auto &net_ctx = m_net_ctx_v[net_c->step_ids[s][devid]];
            for (int idx = 0; idx < net_ctx->output_name_v.size(); idx++) {
              auto out_name = net_ctx->output_name_v[idx];
              for (auto &t : dst) {
                if (t.name == out_name && t.device_id == devid) {
                  t.tensor.shape.dims[1] = input_tensors[0].shape.dims[1];
                }
              }
            }
          }
        }
        continue;
      }

      // set all-reduce param
      if ((m_device_num == 8 && (s == 0 || s == 4)) ||
          (m_device_num == 6 && (s == 0 || s == 4)) ||
          (m_device_num == 4 && (s == 0 || s == 3)) ||
          (m_device_num == 2 && (s == 0 || s == 2))) {
        // use step 0 output addr as all-reduce input addr
        // use step 1 input addr as all-reduce buffer addr
        // use step 3 output addr as all-reduce output addr
        // if do all-reduce twice, use second all-reduce input addr as first all-reduce output addr
        int cur_s = s;
        int next_s = s + 1;
        int last_s = s + 3;
        if (m_device_num == 4) last_s = s + 2;
        if (m_device_num == 2) last_s = s + 1;

        std::vector<tpu_kernel_allreduce_1684x_t> params(net_c->step_ids[next_s].size());

        for (int devid = 0; devid < net_c->step_ids[next_s].size(); devid++) {
          bm_tensor_t in_tensor, in1_tensor, out_tensor;
          auto cur_net_idx = net_c->step_ids[cur_s];
          auto cur_ctx = m_net_ctx_v[cur_net_idx[devid]];
          auto next_net_idx = net_c->step_ids[next_s];
          auto next_ctx = m_net_ctx_v[next_net_idx[devid]];
          auto next_in_name_v = next_ctx->input_name_v;

          // find input and buffer tensor by step 1 input names
          std::string in_name = "";
          std::string in1_name = next_in_name_v[1];
          for (int idx = 0; idx < cur_ctx->output_name_v.size(); idx++) {
            auto name = cur_ctx->output_name_v[idx];
            if (std::find(next_in_name_v.begin(), next_in_name_v.end(), name) != next_in_name_v.end()) {
              in_name = name;
              break;
            }
          }
          assert(in_name != "");
          in_tensor = get_tensor(&dst, in_name, devid)->tensor;
          in1_tensor = get_tensor(&src, in1_name, devid)->tensor;

          auto last_net_idx = net_c->step_ids[last_s];
          auto last_ctx = m_net_ctx_v[last_net_idx[devid]];
          auto last_out_name_v = last_ctx->output_name_v;
          std::string out_name = "";
          // if do second all-reduce, use second all-reduce step 0 input addr
          if ((m_device_num == 8 && net_c->step_ids.size() == 8 && cur_s == 0) ||
              (m_device_num == 6 && net_c->step_ids.size() == 8 && cur_s == 0) ||
              (m_device_num == 4 && net_c->step_ids.size() == 6 && cur_s == 0) ||
              (m_device_num == 2 && net_c->step_ids.size() == 4 && cur_s == 0)) {
            auto new_net_idx = net_c->step_ids[last_s+1];
            auto new_ctx = m_net_ctx_v[new_net_idx[devid]];
            for (int idx = 0; idx < new_ctx->input_name_v.size(); idx++) {
              auto name = new_ctx->input_name_v[idx];
              if (std::find(last_out_name_v.begin(), last_out_name_v.end(), name) != last_out_name_v.end()) {
                out_name = name;
                break;
              }
            }
          } else {
            auto out_name_v = net_c->output_names;
            for (int idx = 0; idx < last_out_name_v.size(); idx++) {
              auto name = last_out_name_v[idx];
              if (std::find(out_name_v.begin(), out_name_v.end(), name) != out_name_v.end()) {
                out_name = name;
                break;
              }
            }
          }
          assert(out_name != "");
          out_tensor = get_tensor(&dst, out_name, devid)->tensor;

          // size should be aligned to 4096 for allreduce
          bm_data_type_t bm_dtype = in_tensor.dtype;
          size_t type_size = bmrt_data_type_size(bm_dtype);
          uint64_t real_count = bmrt_shape_count(&in_tensor.shape);
          uint64_t aligned_count = ALIGN(type_size * real_count, 4096) / type_size;

          int dtype = 0;
          if (bm_dtype == BM_FLOAT32) {
            dtype = (2 << 1) | 1;
          } else if (bm_dtype == BM_FLOAT16) {
            dtype = (1 << 1) | 1;
          } else if (bm_dtype == BM_BFLOAT16) {
            dtype = (5 << 1) | 1;
          } else {
            BMRT_LOG(WRONG, "Allreduce only support float32/float16/bfloat16 now");
          }

          tpu_kernel_allreduce_1684x_t param;
          memset(&param, 0, sizeof(param));
          param.count = aligned_count;
          param.dtype = dtype;
          param.reduce_method = 1;
          for(int i=0; i<sizeof(param.group)/sizeof(param.group[0]); i++) {
            if(i < m_device_num) param.group[i] = m_devids[i] - card_start_devid;
            else param.group[i] = 0;
          }
          param.rank = m_devids[devid] - card_start_devid;
          param.chip_num = chip_num; // card_chip_num,
          param.group_size = m_device_num;

          // clear addr high 6 bits because tpu-train use those bits as device id
          // TODO: move the logic to tpu-train
          param.i_global_addr[devid] = (in_tensor.device_mem.u.device.device_addr << 6) >> 6;
          param.i_global_addr_1[devid] = (in1_tensor.device_mem.u.device.device_addr << 6) >> 6;
          param.o_global_addr[devid] = (out_tensor.device_mem.u.device.device_addr << 6) >> 6;
          params[devid] = param;
        }

        for (int i = 0; i < net_c->step_ids[next_s].size(); i++) {
          for (int j = 0; j < net_c->step_ids[next_s].size(); j++) {
            params[i].i_global_addr[j] = params[j].i_global_addr[j];
            params[i].i_global_addr_1[j] = params[j].i_global_addr_1[j];
            params[i].o_global_addr[j] = params[j].o_global_addr[j];
          }
        }

        for (int devid = 0; devid < net_c->step_ids[cur_s].size(); devid++) {
          auto net_idx = net_c->step_ids[cur_s];
          auto net_ctx = m_net_ctx_v[net_idx[devid]];
          net_ctx->do_allreduce = 1;
          net_ctx->allreduce_param = params[devid];
        }

      }
    }

    std::set<int> devices;
    if (net_c->step_ids[s].size() > 1 &&
        net_c->num_device > 1 &&
        m_device_num > 1) {
      for (auto net_idx : net_c->step_ids[s]) {
        auto devid = m_net_ctx_v[net_idx]->device_id;
        if (devices.find(devid) != devices.end()) {
          m_cascade_thread_v[devid]->sync();
        }
        devices.insert(devid);
        m_cascade_thread_v[devid]->run(net_idx, &src, &dst);
      }
      for (auto d: devices) {
        if (false == m_cascade_thread_v[d]->sync()){
          return false;
        }
      }
    } else {
      // single device
      for (auto net_idx : net_c->step_ids[s]) {
        int devid = m_net_ctx_v[net_idx]->device_id;
        devices.insert(devid);
        if (false == cascade_thread_step(net_idx, &src, &dst, m_handles[devid])) {
          return false;
        }
      }
      for (auto d : devices) {
        bm_handle_sync(m_handles[d]);
      }
    }
  }

  if (net_c->is_dynamic) {
    for (int i = 0; i < output_num; i++) {
      int devid = net_c->net_info.output_loc_devices[i];
      std::string name = net_c->output_names[i];
      auto out = get_tensor(&dst, name, devid);
      output_tensors[i].shape = out->tensor.shape;
    }
  }
  return true;
}

bool Bmruntime::memcpy_s2d_parallel(bm_tensor_t tensors[],
                                    void * datas[],
                                    int tensor_num[],
                                    int device_num) {
  if (m_cascade_thread_v.size() == 0 && device_num == 1) {
    auto status = bm_memcpy_s2d(m_handles[0], tensors[0].device_mem, datas[0]);
    return BM_SUCCESS == status;
  }

  if (m_cascade_thread_v.size() < device_num) {
    BMRT_LOG(WRONG, "It doesn't support s2d parallel because device_num %d is larger than cascade_net thread_num %d.",
             device_num, m_cascade_thread_v.size());
  }
  int offset = 0;
  for (int d = 0; d < device_num; ++d) {
    m_cascade_thread_v[d]->s2d(tensors+offset, datas+offset, tensor_num[d]);
    offset += tensor_num[d];
  }

  for (int d = 0; d < device_num; ++d) {
    bool ret = m_cascade_thread_v[d]->sync();
    if (!ret) {
      return ret;
    }
  }
  return true;
}

bool Bmruntime::memcpy_d2s_parallel(void *datas[],
                                    bm_tensor_t tensors[],
                                    int tensor_num[],
                                    int device_num) {
  if (m_cascade_thread_v.size() == 0 && device_num == 1) {
    auto status = bm_memcpy_d2s(m_handles[0], datas[0], tensors[0].device_mem);
    return BM_SUCCESS == status;
  }

  if (m_cascade_thread_v.size() < device_num) {
    BMRT_LOG(WRONG, "It doesn't support d2s parallel because device_num %d is larger than cascade_net thread_num %d.",
             device_num, m_cascade_thread_v.size());
  }
  int offset = 0;
  for (int d = 0; d < device_num; ++d) {
    m_cascade_thread_v[d]->d2s(datas+offset, tensors+offset, tensor_num[d]);
    offset += tensor_num[d];
  }

  for (int d = 0; d < device_num; ++d) {
    bool ret = m_cascade_thread_v[d]->sync();
    if (!ret) {
      return ret;
    }
  }

  return true;
}

bool Bmruntime::memcpy_d2d_byte_parallel(bm_tensor_t dst_tensors[],
                                         size_t dst_offsets[],
                                         bm_tensor_t src_tensors[],
                                         size_t src_offsets[],
                                         size_t sizes[],
                                         int tensor_num[],
                                         int device_num) {
  if (m_cascade_thread_v.size() == 0 && device_num == 1) {
    auto status = bm_memcpy_d2d_byte(m_handles[0], dst_tensors[0].device_mem, dst_offsets[0],
                                    src_tensors[0].device_mem, src_offsets[0], sizes[0]);
    return BM_SUCCESS == status;
  }

  if (m_cascade_thread_v.size() < device_num) {
    BMRT_LOG(WRONG, "It doesn't support d2d parallel because device_num %d is larger than cascade_net thread_num %d.",
             device_num, m_cascade_thread_v.size());
  }

  int offset = 0;
  for (int d = 0; d < device_num; ++d) {
    m_cascade_thread_v[d]->d2d(dst_tensors + offset, dst_offsets + offset,
                              src_tensors + offset, src_offsets + offset,
                              sizes + offset, tensor_num[d]);
    offset += tensor_num[d];
  }

  for (int d = 0; d < device_num; ++d) {
    bool ret = m_cascade_thread_v[d]->sync();
    if (!ret) {
      return ret;
    }
  }

  return true;
}

bool Bmruntime::memcpy_d2d_stride_ex_parallel(bm_tensor_t dst_tensors[],
                                              size_t dst_offsets[],
                                              bm_shape_t dst_strides[],
                                              bm_tensor_t src_tensors[],
                                              size_t src_offsets[],
                                              bm_shape_t src_strides[],
                                              bm_shape_t shapes[],
                                              int tensor_num[],
                                              int device_num) {
  BMRT_ASSERT(backend_->name() == "BM1684X");
  std::vector<std::vector<tpu_kernel_global_move_1684x_t>> params(device_num);
  int processed_num = 0;
  for (int i = 0; i < device_num; ++i) {
    params[i].resize(tensor_num[i]);
    auto dst_tens = dst_tensors + processed_num;
    auto dst_offs = dst_offsets + processed_num;
    auto dst_strs = dst_strides + processed_num;
    auto src_tens = src_tensors + processed_num;
    auto src_offs = src_offsets + processed_num;
    auto src_strs = src_strides + processed_num;
    auto p_shape = shapes + processed_num;
    for (int j = 0; j < tensor_num[i]; ++j) {
      params[i][j].num_dims = p_shape[j].num_dims;
      if (params[i][j].num_dims > 4) {
        BMRT_LOG(WRONG, "Only support shape/stride num_dims <= 4, but num_dims passed is %d", params[i][j].num_dims);
      }
      for (int k = 0; k < p_shape[j].num_dims; ++k) {
        params[i][j].dst_stride[k] = dst_strs[j].dims[k];
        params[i][j].src_stride[k] = src_strs[j].dims[k];
        params[i][j].shape[k] = p_shape[j].dims[k];
      }
      params[i][j].dst_global_addr = bm_mem_get_device_addr(dst_tens[j].device_mem) + dst_offs[j];
      params[i][j].src_global_addr = bm_mem_get_device_addr(src_tens[j].device_mem) + src_offs[j];
      params[i][j].type_size = bmrt_data_type_size(src_tens[j].dtype);
      int dst_type_size = bmrt_data_type_size(dst_tens[j].dtype);
      if (params[i][j].type_size != dst_type_size) {
        BMRT_LOG(WRONG, "dst_type_size should be the same as src_type_size", dst_type_size, params[i][j].type_size);
      }
    }
    processed_num += tensor_num[i];
  }

  // 1 device
  if (m_cascade_thread_v.size() == 0 && device_num == 1) {
    auto ret = cascade_thread_global_move_data(0, m_handles[0], &params[0]);
    return ret;
  }

  if (m_cascade_thread_v.size() < device_num) {
    BMRT_LOG(WRONG, "It doesn't support d2d_stride_ex parallel because device_num %d is larger than cascade_net thread_num %d.",
             device_num, m_cascade_thread_v.size());
  }

  // multi devices
  for (int d = 0; d < device_num; ++d) {
    m_cascade_thread_v[d]->d2d_stride_ex(d, &params[d]);
  }

  for (int d = 0; d < device_num; ++d) {
    bool ret = m_cascade_thread_v[d]->sync();
    if (!ret) {
      return ret;
    }
  }
  return true;
}

static bool check_launch_params(net_ctx_t* net_ctx, void* const input_datas[],
                                const bm_shape_t input_shapes[], int input_num,
                                void* output_datas[], bm_shape_t output_shapes[], int output_num,
                                bool user_mem)
{
  if (input_datas == NULL || input_shapes == NULL || input_num <= 0 || output_datas == NULL ||
      output_shapes == NULL || output_num <= 0) {
    BMRT_LOG(WRONG, "launch parameter is not correct");
    return false;
  }
  if (net_ctx->input_name_v.size() != (u32)input_num) {
    BMRT_LOG(WRONG, "input num [%d] is not supported", input_num);
    return false;
  }
  if (net_ctx->output_name_v.size() != (u32)output_num) {
    BMRT_LOG(WRONG, "output num [%d] is not supported", output_num);
    return false;
  }
  for (int i = 0; i < input_num; i++) {
    if (input_datas[i] == NULL) {
      BMRT_LOG(WRONG, "input[%d] is NULL", i);
      return false;
    }
  }

  if (user_mem) {
    for (int i = 0; i < output_num; i++) {
      if (output_datas[i] == NULL) {
        BMRT_LOG(WRONG, "output[%d] is NULL", i);
        return false;
      }
    }
  }
  return true;
}

bool Bmruntime::launch_multi_cores(int net_idx, void* const input_datas[], const bm_shape_t input_shapes[],
                       int input_num, void* output_datas[], bm_shape_t output_shapes[], int output_num,
                       uint64_t thread_idx, bool user_mem, const std::vector<int>& core_list, bool using_thread)
{
  auto net_ctx = m_net_ctx_v[net_idx];
  auto devid = net_ctx->device_id;
  // check parameters
  if (false == check_launch_params(net_ctx, input_datas, input_shapes, input_num, output_datas,
                                   output_shapes, output_num, user_mem)) {
    return false;
  }
  // prepare input and output tensors
  std::vector<bm_tensor_t> input_tensors(input_num);
  std::vector<bm_tensor_t> output_tensors(output_num);

  for (int i = 0; i < input_num; i++) {
    bmrt_tensor(&input_tensors[i], this, net_ctx->input_type_v[i], input_shapes[i]);
    bm_memcpy_s2d(m_handles[devid], input_tensors[i].device_mem, (void*)input_datas[i]);
  }

  // launch may not call sync internally
  bool ret = launch_multi_cores(net_idx, input_tensors.data(), input_num, output_tensors.data(), output_num, thread_idx, core_list, false, false, using_thread);

  // sync is needed for the following d2s to fetch output data
  if (ret){
    ret = (BM_SUCCESS == bm_thread_sync(m_handles[devid]));
  }
  if (!ret) {
    BMRT_LOG(WRONG, "launch net[%s] failed", net_ctx->net_name.c_str());
  } else {
    if (false == user_mem) {
      for (int i = 0; i < output_num; i++) {
        output_datas[i] = malloc(bmrt_tensor_bytesize(&output_tensors[i]));
      }
    }
    for (int i = 0; i < output_num; i++) {
      bm_memcpy_d2s_partial(m_handles[devid], output_datas[i], output_tensors[i].device_mem,
                            bmrt_tensor_bytesize(&output_tensors[i]));
      free_device_mem(devid, output_tensors[i].device_mem);
      output_shapes[i] = output_tensors[i].shape;
    }
  }
  for (int i = 0; i < input_num; i++) {
    free_device_mem(devid, input_tensors[i].device_mem);
  }
  return ret;
}

const vector<string>* Bmruntime::get_input_tensor(int net_idx) const
{
  return &m_net_ctx_v[net_idx]->input_name_v;
}

const vector<string>* Bmruntime::get_output_tensor(int net_idx) const
{
  return &m_net_ctx_v[net_idx]->output_name_v;
}

const vector<u8>* Bmruntime::get_net_profile(int net_idx, int stage_idx)
{
  return &m_net_ctx_v[net_idx]->stage_v[stage_idx]->net_profile;
}

/* C-style Interface */
bool Bmruntime::get_input_tensor(int net_idx, int* input_num, const char*** input_names) const
{
  int i = 0;
  const vector<string>& tensor_names = m_net_ctx_v[net_idx]->input_name_v;
  if (input_num)
    *input_num = tensor_names.size();
  /* user need free input_names */
  *input_names = (const char**)malloc(tensor_names.size() * sizeof(char*));
  for (vector<string>::const_iterator iter = tensor_names.begin(); iter != tensor_names.end();
       ++iter, i++)
    (*input_names)[i] = (*iter).c_str();
  return true;
}

bool Bmruntime::get_output_tensor(int net_idx, int* output_num, const char*** output_names) const
{
  int i = 0;
  const vector<string>& tensor_names = m_net_ctx_v[net_idx]->output_name_v;
  if (output_num)
    *output_num = tensor_names.size();
  /* Caller need free output_names */
  *output_names = (const char**)malloc(tensor_names.size() * sizeof(char*));
  for (vector<string>::const_iterator iter = tensor_names.begin(); iter != tensor_names.end();
       ++iter, i++)
    (*output_names)[i] = (*iter).c_str();
  return true;
}

static std::string shape_to_str(const bm_shape_t& shape) {
  std::string str ="[ ";
  for(int i=0; i<shape.num_dims; i++){
    str += std::to_string(shape.dims[i]) + " ";
  }
  str += "]";
  return str;
}

static void show_net_info(const bm_net_info_t* netinfo, int index) {
  const char* dtypeMap[] = {
    "FLOAT32",
    "FLOAT16",
    "INT8",
    "UINT8",
    "INT16",
    "UINT16",
    "INT32",
    "UINT32",
    "BFLOAT16",
    "INT4",
    "UINT4"
  };
  BMRT_LOG(INFO, " ########################");
  // string version = netinfo;
  if (index < 0) {
    BMRT_LOG(INFO, " NetName: %s, Cascade", netinfo->name);
  } else {
    BMRT_LOG(INFO, " NetName: %s, Index=%d, CoreNum=%d", netinfo->name, index, netinfo->core_num);
  }
  for(int s=0; s<netinfo->stage_num; s++){
    BMRT_LOG(INFO, " ---- stage %d ----", s);
    for(int i=0; i<netinfo->input_num; i++){
      auto shapeStr = shape_to_str(netinfo->stages[s].input_shapes[i]);
      BMRT_LOG(INFO, "   Input %d) '%s' shape=%s dtype=%s scale=%g zero_point=%d device_id=%d",
          i,
          netinfo->input_names[i],
          shapeStr.c_str(),
          dtypeMap[netinfo->input_dtypes[i]],
          netinfo->input_scales[i],
          netinfo->input_zero_point[i],
          netinfo->input_loc_devices[i]);
    }
    for(int i=0; i<netinfo->output_num; i++){
      auto shapeStr = shape_to_str(netinfo->stages[s].output_shapes[i]);
      BMRT_LOG(INFO, "   Output %d) '%s' shape=%s dtype=%s scale=%g zero_point=%d device_id=%d",
          i,
          netinfo->output_names[i],
          shapeStr.c_str(),
          dtypeMap[netinfo->output_dtypes[i]],
          netinfo->output_scales[i],
          netinfo->output_zero_point[i],
          netinfo->output_loc_devices[i]);
    }
  }
  BMRT_LOG(INFO, " ########################");
}

void Bmruntime::show_neuron_network()
{
  int size = m_net_ctx_v.size();
  for (int idx = 0; idx < size; idx++) {
    if (!m_net_ctx_v[idx]->in_cascade) {
      auto net_info = get_net_info(idx);
      show_net_info(net_info, idx);
    }
  }
  for (auto &v : m_net_cascade_v) {
    show_net_info(&v.net_info, -1);
  }
}

int Bmruntime::get_net_idx(const string& net_name)
{
  int size = m_net_ctx_v.size();
  for (int idx = 0; idx < size; idx++) {
    if (m_net_ctx_v[idx]->net_name == net_name) {
      return idx;
    }
  }
  BMRT_LOG(WRONG, "Can't find network name:%s", net_name.c_str());
  return -1;
}

int Bmruntime::get_stage_size(const string& net_name) {
  int size = m_net_ctx_v.size();
  for (int idx = 0; idx < size; idx++) {
    if (m_net_ctx_v[idx]->net_name == net_name) {
      return m_net_ctx_v[idx]->net_info.stage_num;
    }
  }
  BMRT_LOG(WRONG, "Can't find network name:%s", net_name.c_str());
  return -1;
}

const net_cascade_t *Bmruntime::get_net_cascade(const string &net_name) {
  for (auto &v : m_net_cascade_v) {
    if (v.main_name == net_name) {
      return &v;
    }
  }
  return nullptr;
}

bool Bmruntime::can_batch_size_change(int net_idx) {
    return m_net_ctx_v[net_idx]->is_dynamic ? m_net_ctx_v[net_idx]->n_can_change == 1 : false;
}

bool Bmruntime::can_height_and_width_change(int net_idx) {
    return m_net_ctx_v[net_idx]->is_dynamic ? m_net_ctx_v[net_idx]->h_w_can_change == 1 : false;
}

// get input and output index by name
int Bmruntime::get_input_index(const string &tensor_name, int net_idx) {
    auto &v = m_net_ctx_v[net_idx]->input_name_v;
    auto it = std::find(v.begin(), v.end(), tensor_name);
    if (it == v.end()) {
        BMRT_LOG(WRONG, "Wrong input tensor name [%s]",  tensor_name.c_str());
        return -1;
    }
    return it - v.begin();
}

int Bmruntime::get_output_index(const string &tensor_name, int net_idx) {
    auto &v = m_net_ctx_v[net_idx]->output_name_v;
    auto it = std::find(v.begin(), v.end(), tensor_name);
    if (it == v.end()) {
        BMRT_LOG(WRONG, "Wrong output tensor name [%s]",  tensor_name.c_str());
        return -1;
    }
    return it - v.begin();
}

const bm_shape_t *Bmruntime::get_input_max_shape(int net_idx, int input_idx) {
    bm_shape_t *res = nullptr;
    u64 max_count = 0;
    for (auto &it : m_net_ctx_v[net_idx]->stage_v) {
        auto cur = &it->input_v[input_idx].shape;
        u64 count = bmrt_shape_count(cur);
        if (count > max_count) {
            max_count = count;
            res = cur;
        }
    }
    return res;
}

const bm_shape_t *Bmruntime::get_output_max_shape(int net_idx, int output_idx) {
    bm_shape_t *res = nullptr;
    u64 max_count = 0;
    for (auto &it : m_net_ctx_v[net_idx]->stage_v) {
        auto cur = &it->output_v[output_idx].shape;
        u64 count = bmrt_shape_count(cur);
        if (count > max_count) {
            max_count = count;
            res = cur;
        }
    }
    return res;
}

void Bmruntime::get_network_names(vector<const char *> *names) {
    if (names != nullptr) {
        names->clear();
        for (auto net_ctx : m_net_ctx_v) {
          if (!net_ctx->in_cascade) {
            names->push_back(net_ctx->net_name.c_str());
          }
        }
        for (auto &net_cascade : m_net_cascade_v) {
          names->push_back(net_cascade.main_name.c_str());
        }
    }
}

int Bmruntime::get_input_blob_max_shape(const string &tensor_name, int net_idx, int *shape) {
    auto pos = get_input_index(tensor_name, net_idx);
    if (pos < 0)
        return -1;
    auto max_shape = get_input_max_shape(net_idx, pos);
    std::copy_n(max_shape->dims, max_shape->num_dims, shape);
    return max_shape->num_dims;
}

int Bmruntime::get_output_blob_max_shape(const string &tensor_name, int net_idx, int *shape) {
    auto pos = get_output_index(tensor_name, net_idx);
    if (pos < 0)
        return -1;
    auto max_shape = get_output_max_shape(net_idx, pos);
    std::copy_n(max_shape->dims, max_shape->num_dims, shape);
    return max_shape->num_dims;
}

int Bmruntime::get_input_data_type(const string &tensor_name, int net_idx) {
    auto &v = m_net_ctx_v[net_idx]->input_name_v;
    auto it = std::find(v.begin(), v.end(), tensor_name);
    if (it == v.end()) {
        BMRT_LOG(WRONG, "Wrong input tensor name [%s]",  tensor_name.c_str());
        return -1;
    }
    return m_net_ctx_v[net_idx]->input_type_v[it - v.begin()];
}

int Bmruntime::get_output_data_type(const string &tensor_name, int net_idx) {
    auto &v = m_net_ctx_v[net_idx]->output_name_v;
    auto it = std::find(v.begin(), v.end(), tensor_name);
    if (it == v.end()) {
        BMRT_LOG(WRONG, "Wrong output tensor name [%s]",  tensor_name.c_str());
        return -1;
    }
    return m_net_ctx_v[net_idx]->output_type_v[it - v.begin()];
}

int Bmruntime::get_input_gmem_stmode(const string &tensor_name, int net_idx) {
    auto &v = m_net_ctx_v[net_idx]->input_name_v;
    auto it = std::find(v.begin(), v.end(), tensor_name);
    if (it == v.end()) {
        BMRT_LOG(WARNING, "Wrong input tensor name [%s]",  tensor_name.c_str());
        return BM_STORE_1N;  // default 1N
    }
    return m_net_ctx_v[net_idx]->stage_v[0]->input_v[it - v.begin()].st_mode;
}

int Bmruntime::get_output_gmem_stmode(const string& tensor_name, int net_idx) {
    auto &v = m_net_ctx_v[net_idx]->output_name_v;
    auto it = std::find(v.begin(), v.end(), tensor_name);
    if (it == v.end()) {
        BMRT_LOG(WARNING, "Wrong output tensor name [%s]",  tensor_name.c_str());
        return BM_STORE_1N;  // default 1N
    }
    return m_net_ctx_v[net_idx]->stage_v[0]->output_v[it - v.begin()].st_mode;
}

int Bmruntime::get_stage_idx(const char* net_name, const bm_tensor_t* input_tensors)
{
  int net_idx = get_net_idx(net_name);
  return get_stage_idx(m_net_ctx_v[net_idx], input_tensors);
}

int Bmruntime::get_stage_idx(const net_ctx_t* net_ctx, const bm_tensor_t* input_tensors)
{
  return net_ctx->is_dynamic ? get_dynamic_stage_idx(net_ctx, input_tensors)
                             :          get_static_stage_idx(net_ctx, input_tensors);
}

/* for static net */
int Bmruntime::get_static_stage_idx(const net_ctx_t* net_ctx, const bm_tensor_t* input_tensors)
{
  for (u32 stage_idx = 0; stage_idx < net_ctx->stage_v.size(); stage_idx++) {
    auto& input_v = net_ctx->stage_v[stage_idx]->input_v;
    u32 input_idx;
    for (input_idx = 0; input_idx < input_v.size(); input_idx++) {
      if (false == bmrt_shape_is_same(&input_tensors[input_idx].shape, &input_v[input_idx].shape)) {
        break;
      }
    }
    if (input_idx == input_v.size()) {
      return stage_idx;
    }
  }
  /* if only one stage, count number is same also ok, these would make api
   * stronger adaptability*/
  if (net_ctx->stage_v.size() == 1) {
    auto &input_v = net_ctx->stage_v[0]->input_v;
    u32 input_idx;
    for (input_idx = 0; input_idx < input_v.size(); input_idx++) {
      if (bmrt_shape_count(&input_tensors[input_idx].shape) !=
          bmrt_shape_count(&input_v[input_idx].shape)) {
        break;
      }
    }
    if (input_idx == input_v.size()) {
      return 0;
    }
  }
  return -1;
}

/* for dynamic net */
int Bmruntime::get_dynamic_stage_idx(const net_ctx_t* net_ctx, const bm_tensor_t* input_tensors)
{
  // TODO(pengchao.hu): only check input 0, need to check multi-input in future
  auto& user_shape = input_tensors[0].shape;
  uint64_t diff_sum = (uint64_t)(-1);
  int stage_idx = -1;
  for (u32 idx = 0; idx < net_ctx->stage_v.size(); idx++) {
    /* get stage idx, which (h, w) belongs to */
    uint64_t sum = 0;
    int num_dims = user_shape.num_dims;
    auto& stage = net_ctx->stage_v[idx];
    auto& stage_shape = stage->input_v[0].shape;
    if (stage->input_v[0].shape.num_dims != user_shape.num_dims) {
      continue;
    }
    // use is_dynamic instead of n_can_change to allow variable n outside
    if (0 == net_ctx->is_dynamic) {
      if (user_shape.dims[0] != stage_shape.dims[0]) {
        continue;
      }
    } else {
      if (user_shape.dims[0] > stage_shape.dims[0]) {
        continue;
      }
      if (stage_shape.dims[0] != user_shape.dims[0]) {
        if (sum == 0) {
          sum = 1;
        }
        sum *= (stage_shape.dims[0] - user_shape.dims[0]);
      }
    }
    int dim_idx = 1;
    for (; dim_idx < num_dims; dim_idx++) {
        // use is_dynamic instead of h_w_can_change to allow variable h/w outside
      if (0 == net_ctx->is_dynamic) {
        if (stage_shape.dims[dim_idx] != user_shape.dims[dim_idx]) {
          break;
        }
      } else {
        if (stage_shape.dims[dim_idx] < user_shape.dims[dim_idx]) {
          break;
        }
        if (stage_shape.dims[dim_idx] != user_shape.dims[dim_idx]) {
          if (sum == 0) {
            sum = 1;
          }
          sum *= (stage_shape.dims[dim_idx] - user_shape.dims[dim_idx]);
        }
      }
    }
    if (dim_idx < num_dims) {
      continue;
    }

    if (sum == 0) {
      return idx;
    } else if (sum < diff_sum) {
      stage_idx = idx;
      diff_sum = sum;
    }
  }
  return stage_idx;
}

// 按当前 neuron 块基址重算 basic 网络（io_size==0）的对外 io 地址，而不是沿用
// load 期记录的基址。后续加载的更大模型可能复用并 Resize() 该块（整块搬迁），
// 而这条路径不会更新 bm_net_info_t 快照，因此在取 net_info 时重新计算。
// 公式与 update_net_context 中的 update_iomem 一致，区别只在于基址取自
// ComputeMemory::PeekAddr 的当前值而非 stage 里保存的 neuron_mem。
// 保持为文件内静态函数，避免新增成员声明、也就不需要改 bmruntime.h。
//
// 该逻辑最初只为 BM1688 + SHARE_MEM 引入（MLIR-982），但形成机制与芯片无关：
// 所有芯片的 neuron 都通过 ComputeMemory 分配，任何在 net 之间共享的块都可能
// 被后续模型加载搬迁；因此只要块被共享（SHARE_MEM / SHARE_DYNMEM，或未设标志
// 时被 ComputeMemory::Create 选中的 Reuse() 块），所有芯片都会遇到同样的
// bm_net_info_t 快照过期问题。查块 key 的 core_mask 规则与 load 期分配保持一致：
//   - SHARE_DYNMEM 把 key 折叠为 core_mask = 1（所有 net 共用一块）；
//   - 否则 malloc_net_memory() 使用 mask 的低 stage->core_num 位。
static void refresh_basic_io_snapshot(net_ctx_t *nc, ComputeMemory *cm,
                                      uint64_t ctx_this, const addr_t &trait,
                                      uint32_t flags) {
  std::string key = nc->net_name + "_" + std::to_string(ctx_this);
  // 只有确认所有 stage 都由同一块支撑时才刷新。非 SHARE_DYNMEM 下，多 stage
  // 的 net 可能每个 stage 各有一块；每 net 的 map 表项只记录最后一次分配的块，
  // 单个 PeekAddr 得到的基址无法解析所有 stage，不能套用到全部 stage 上。
  uint64_t first_addr = 0;
  bool have_first = false;
  for (auto *st : nc->stage_v) {
    if (st->neuron_mem.empty()) return; // load 期未分配（PRE_ALLOC/线程池）
    uint64_t a = bm_mem_get_device_addr_u64(st->neuron_mem[0]);
    if (!have_first) {
      first_addr = a;
      have_first = true;
    } else if (a != first_addr) {
      return;
    }
  }
  auto &ni = nc->net_info;
  for (int i = 0; i < ni.stage_num && i < (int)nc->stage_v.size(); i++) {
    auto st = nc->stage_v[i];
    if (st->io_size != 0) continue; // 仅处理 basic；io_alone 的 io 在独立块中
    uint32_t stage_mask = 1;
    uint32_t core_n = st->core_num ? st->core_num : 1;
    if (core_n < 32) stage_mask = (1u << core_n) - 1u;
    else stage_mask = 0xffffffffu;
    uint32_t core_mask =
        (flags & BM_RUNTIME_SHARE_DYNMEM) ? 1u : stage_mask;
    uint64_t cur_base = cm->PeekAddr(key, core_mask);
    if (cur_base == 0 && core_mask != stage_mask) {
      // 标志可能是在该 net load 之后才设置的（load 时用的是按 stage core 数
      // 推导出的 mask），这里回退到 load 期的 key。
      cur_base = cm->PeekAddr(key, stage_mask);
    }
    if (cur_base == 0) continue; // 查不到块（非共享路径等）则保持原值
    uint64_t ctx_start = st->ctx_start & trait.offset.mask;
    auto resolve = [&](const tensor_attr_t &t) -> bm_device_mem_t {
      uint64_t a = t.cmd_addr; // 编译期的相对地址
      uint32_t tag = (a >> trait.tag.start) & trait.tag.mask;
      if (tag <= kTagActivation) { // coeff/activation 段（basic io 为 tag2）
        int idx = get_mem_index(st->ctx_borders, st->ctx_start, a);
        uint64_t off = cur_base - ctx_start - (idx > 0 ? st->ctx_borders[idx - 1] : 0);
        a = (a + off) & trait.offset.mask;
      }
      return bm_mem_from_device(a, t.dev_mem.size);
    };
    for (int j = 0; j < ni.input_num && j < (int)st->input_v.size(); j++)
      ni.stages[i].input_mems[j] = resolve(st->input_v[j]);
    for (int j = 0; j < ni.output_num && j < (int)st->output_v.size(); j++)
      ni.stages[i].output_mems[j] = resolve(st->output_v[j]);
  }
}

const bm_net_info_t* Bmruntime::get_net_info(int net_idx)
{
  int size = m_net_ctx_v.size();
  if (net_idx < 0 || net_idx >= size) {
    return NULL;
  }
  auto nc = m_net_ctx_v[net_idx];
  refresh_basic_io_snapshot(
      nc, MemoryManager::Instance(m_handles[nc->device_id])->computeMemory().get(),
      (uint64_t)this, backend_->addr_layout(), m_flags);
  return &nc->net_info;
}

const bm_net_info_t*  Bmruntime::get_net_info(const string& net_name)
{
  for (auto &v:m_net_cascade_v) {
    if (v.main_name == net_name) {
      return &v.net_info;
    }
  }
  for (auto v:m_net_ctx_v) {
    if (v->net_name == net_name) {
      refresh_basic_io_snapshot(
          v, MemoryManager::Instance(m_handles[v->device_id])->computeMemory().get(),
          (uint64_t)this, backend_->addr_layout(), m_flags);
      return &v->net_info;
    }
  }
  return NULL;
}

const bm_coeff_info_t *Bmruntime::get_coeff_info(const string &net_name, int stage, int *coeff_num) {
  for (auto v : m_net_ctx_v) {
    if (v->net_name == net_name) {
      if (stage < 0 || stage >= (int)v->stage_v.size()) {
        BMRT_LOG(WRONG, "stage %d is invalid for net %s", stage, net_name.c_str());
        return NULL;
      }
      *coeff_num = v->stage_v[stage]->coeff_info_v.size();
      return v->stage_v[stage]->coeff_info_v.data();
    }
  }
  return NULL;
}

void Bmruntime::set_bmrt_mmap(bool enable)
{
#ifndef SOC_MODE
    BMRT_LOG(WARNING, "Only support mmap in soc mode");
    return;
#endif
  b_enable_mmap = enable;
}

void Bmruntime::subnet_time_print(bool enable)
{
  m_subnet_time_print = enable;
}

const std::vector<bm_device_mem_u64_t> &Bmruntime::get_neuron_mem(int net_idx)
{
  return m_net_ctx_v[net_idx]->stage_v[0]->neuron_mem;
}

void Bmruntime::set_debug_mode(int mode)
{
  for (int i = 0; i < m_device_num; i++) {
    bm_set_debug_mode(m_handles[i] , mode);
  }
}

u64 Bmruntime::must_alloc_device_mem(uint32_t devid, bm_device_mem_t *mem, u64 size, const std::string &desc, int type_len)
{
  if (size == 0) {
    *mem = bm_mem_from_device(backend_->ctx_start_addr(), 0);
  } else {
    bm_status_t status = bm_malloc_device_byte_heap_mask(m_handles[devid], mem, m_neuron_heap_mask, size*type_len);
    if (BM_SUCCESS != status) {
      BMRT_LOG(FATAL, "device mem alloc failed: size=%llu[0x%x] type_len=%d status=%d desc=%s",
              size, size, type_len, status, desc.c_str());
    }
  }
  BMRT_LOG_RUN(DEBUG, {
    // float nan = std::nanf("");
    // if (bm_memset_device_ext(m_handles[devid], &nan, 1, *mem) != BM_SUCCESS) {
    //   BMRT_LOG(FATAL, "bm_memset_device_ext failed");
    // }
    u64 mem_addr = bm_mem_get_device_addr(*mem);
    u64 mem_size = bm_mem_get_device_size(*mem);
    BMRT_LOG(DEBUG, "alloc mem devid=%d: %s [0x%llx, 0x%llx), size=%lld[0x%x]", devid, desc.c_str(), mem_addr, mem_addr+mem_size, mem_size, mem_size);
  });

  // Setting all neuron to nan can be useful when debugging net inference
  mem_pair_t mem_pair = { bm_mem_get_device_addr(*mem), bm_mem_get_device_size(*mem)};
  m_profile->record_alloc_device_mem(mem_pair, desc);
  return mem_pair.first;
}

u64 Bmruntime::must_alloc_device_mem_u64(uint32_t devid, bm_device_mem_u64_t *mem, u64 size, const std::string &desc, int type_len)
{
  if (size == 0) {
    *mem = bm_mem_from_device_u64(backend_->ctx_start_addr(), 0);
  } else {
    bm_status_t status = bm_malloc_device_byte_heap_mask_u64(m_handles[devid], mem, m_neuron_heap_mask, size*type_len);
    if (BM_SUCCESS != status) {
      BMRT_LOG(FATAL, "device mem alloc failed: size=%llu[0x%x] type_len=%d status=%d desc=%s",
              size, size, type_len, status, desc.c_str());
    }
  }

  // Setting all neuron to nan can be useful when debugging net inference
  mem_pair_t mem_pair = { bm_mem_get_device_addr_u64(*mem), bm_mem_get_device_size_u64(*mem)};
  m_profile->record_alloc_device_mem(mem_pair, desc);
  BMRT_LOG_RUN(DEBUG, {
    u64 mem_addr = bm_mem_get_device_addr_u64(*mem);
    u64 mem_size = bm_mem_get_device_size_u64(*mem);
    BMRT_LOG(DEBUG, "alloc mem devid=%d: %s [0x%llx, 0x%llx), size=%lld[0x%x]", devid, desc.c_str(), mem_addr, mem_addr+mem_size, mem_size, mem_size);
  });

  return mem_pair.first;
}

bm_device_mem_t Bmruntime::must_alloc_device_mem(uint32_t devid, u64 size, const std::string &desc, int type_len){
  bm_device_mem_t mem;
  must_alloc_device_mem(devid, &mem, size, desc, type_len);
  return mem;
}

bm_device_mem_u64_t Bmruntime::must_alloc_device_mem_u64(uint32_t devid, u64 size, const string& desc, int type_len) {
  bm_device_mem_u64_t mem;
  must_alloc_device_mem_u64(devid, &mem, size, desc, type_len);
  return mem;
}

void Bmruntime::must_free_device_mem(uint32_t devid, bm_device_mem_t& mem){
  if (bm_mem_get_device_size(mem) == 0) {
      return;
  }
  if (!alloc_mem) {
    return;
  }
  BMRT_LOG_RUN(DEBUG, {
    u64 mem_addr = bm_mem_get_device_addr(mem);
    u64 mem_size = bm_mem_get_device_size(mem);
    BMRT_LOG(DEBUG, "free mem devid=%d: [0x%llx, 0x%llx), size=%lld[0x%x]", devid, mem_addr, mem_addr+mem_size, mem_size, mem_size);
  });
  bm_free_device(m_handles[devid], mem);
  m_profile->record_free_device_mem(bm_mem_get_device_addr(mem));
}

void Bmruntime::must_free_device_mem_u64(uint32_t devid, bm_device_mem_u64_t& mem){
  if (bm_mem_get_device_size_u64(mem) == 0) {
      return;
  }
  if (!alloc_mem) {
    return;
  }
  BMRT_LOG_RUN(DEBUG, {
    u64 mem_addr = bm_mem_get_device_addr_u64(mem);
    u64 mem_size = bm_mem_get_device_size_u64(mem);
    BMRT_LOG(DEBUG, "free mem devid=%d: [0x%llx, 0x%llx), size=%lld[0x%x]", devid, mem_addr, mem_addr+mem_size, mem_size, mem_size);
  });
  bm_free_device_u64(m_handles[devid], mem);
  m_profile->record_free_device_mem(bm_mem_get_device_addr_u64(mem));
}

u64 Bmruntime::alloc_device_mem(uint32_t devid, bm_device_mem_t &mem, u64 size, const std::string &desc, int type_len, bool auto_free_mem) {
  uint64_t device_addr;
  if (alloc_mem) {
    device_addr = must_alloc_device_mem(devid, &mem, size, desc, type_len);
    if (auto_free_mem) {
      m_device_mem_vec.push_back(mem);
      m_device_mem_ids.push_back(devid);
    }
  } else {
    size *= type_len;
    auto iter = find(dmem_info.begin(), dmem_info.end(), desc);
    if (iter != dmem_info.end()) {
      device_addr = iter->addr + iter->offset;
      BMRT_ASSERT_INFO((iter->offset + size <= iter->size), "Error: device memory: %s overflow, alloc failed. size=%llu[0x%x]", desc.c_str(), size, size);
      if (auto_free_mem)
        iter->offset += size;
      bm_set_device_mem(&mem, size, device_addr);
      BMRT_LOG(DEBUG, "alloc mem %s [0x%llx, 0x%llx), size=%lld[0x%x]", desc.c_str(), device_addr, device_addr+size, size, size);
    } else {
      BMRT_LOG(FATAL, "Error: device memory: %s don't alloc", desc.c_str());
    }
  }
  return device_addr;
}

void Bmruntime::reset_device_mem(const std::string &desc) {
  auto iter = find(dmem_info.begin(), dmem_info.end(), desc);
  if (iter != dmem_info.end()) {
    iter->offset = 0;
  }
}

void Bmruntime::clear_device_mem(const std::string &desc) {
  auto iter = find(dmem_info.begin(), dmem_info.end(), desc);
  if (iter != dmem_info.end()) {
    dmem_info.erase(iter);
  }
}

u64 Bmruntime::alloc_device_mem_u64(uint32_t devid, bm_device_mem_u64_t &mem, u64 size, const std::string &desc, int type_len, bool auto_free_mem) {
  uint64_t device_addr;
  if (alloc_mem) {
    device_addr = must_alloc_device_mem_u64(devid, &mem, size, desc, type_len);
    if (auto_free_mem) {
      m_sg_device_mem_vec.push_back(mem);
      m_sg_device_mem_ids.push_back(devid);
    }
  } else {
    size *= type_len;
    auto iter = find(dmem_info.begin(), dmem_info.end(), desc);
    if (iter != dmem_info.end()) {
      device_addr = iter->addr + iter->offset;
      BMRT_ASSERT_INFO((iter->offset + size <= iter->size), "Error: device memory: %s overflow, alloc failed. size=%llu[0x%x]", desc.c_str(), size, size);
      if (auto_free_mem)
        iter->offset += size;
      bm_set_device_mem_u64(&mem, size, device_addr);
      BMRT_LOG(DEBUG, "alloc mem %s [0x%llx, 0x%llx), size=%lld[0x%x]", desc.c_str(), device_addr, device_addr+size, size, size);
    } else {
      BMRT_LOG(FATAL, "Error: device memory: %s don't alloc", desc.c_str());
    }
  }
  return device_addr;
}

bm_device_mem_t Bmruntime::alloc_device_mem(uint32_t devid, u64 size, const std::string &desc, int type_len, bool auto_free_mem){
  bm_device_mem_t mem;
  alloc_device_mem(devid, mem, size, desc, type_len, auto_free_mem);
  return mem;
}

bm_device_mem_u64_t Bmruntime::alloc_device_mem_u64(uint32_t devid, u64 size, const std::string &desc, int type_len, bool auto_free_mem){
  bm_device_mem_u64_t mem;
  alloc_device_mem_u64(devid, mem, size, desc, type_len, auto_free_mem);
  return mem;
}

void Bmruntime::free_device_mem(uint32_t devid, bm_device_mem_t& mem){
  if (!alloc_mem) {
    return;
  }
  must_free_device_mem(devid, mem);
}

void Bmruntime::free_device_mem_u64(uint32_t devid, bm_device_mem_u64_t& mem){
  if (!alloc_mem) {
    return;
  }
  must_free_device_mem_u64(devid, mem);
}
  int Bmruntime::get_inner_neuron_number(const char* net_name) {
    int net_idx = get_net_idx(net_name);
    auto net_ctx = m_net_ctx_v[net_idx];
    return net_ctx->stage_v[0]->neuron_size.size();
  }

  bm_device_mem_t Bmruntime::get_inner_neuron_memory(const char* net_name, int mem_index, const int* core_list, int core_num) {
    int net_idx = get_net_idx(net_name);
    auto net_ctx = m_net_ctx_v[net_idx];
    auto u64_mem = net_ctx->stage_v[0]->neuron_mem.at(mem_index);
    return bm_mem_from_device(bm_mem_get_device_addr_u64(u64_mem), (unsigned)bm_mem_get_device_size_u64(u64_mem));
  }

}  // namespace bmruntime
