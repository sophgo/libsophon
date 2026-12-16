#include "bmruntime_context.hpp"

namespace bmruntime {

DevMemPtr ComputeMemory::Create(const std::string &net_name, uint64_t size,
                                uint32_t core_mask, bool reuse) {
  if (m_customer.count(net_name)) {
    return m_customer[net_name];
  }
  // core_mask = core_mask | (1 << core_id) for core_id in range(core_num)
  // -1 means pre alloced memory and can be used by any core
  BMRT_ASSERT_INFO(core_mask != 0, "core_mask can't be zero");
  std::unique_lock<std::mutex> lock(m_mtx);

  if (core_mask != -1 && m_memory.count(core_mask) == 0 && m_memory.count(-1)) {
    // assign context with core_mask=-1 to current core_mask
    m_memory[core_mask] = m_memory[-1];
    m_users[core_mask] = m_users[-1];
    m_memory.erase(-1);
    m_users.erase(-1);
  }

  // context is not exist with this core_mask
  if (m_memory.count(core_mask) == 0) {
    m_memory[core_mask][net_name] =
        DevMem::CreateAutoManaged(m_handle, size, reuse);
    m_users[core_mask][size] = {net_name};
    return m_memory[core_mask][net_name];
  }

  // context is already created with this net_name
  auto context = m_memory[core_mask].begin()->second;
  if (m_memory[core_mask].count(net_name)) {
    context = m_memory[core_mask][net_name];
    if (context->Size() >= size) {
      BMRT_LOG(DEBUG, "Reuse memory, net_name: %s, size: %ld", net_name.c_str(), size);
      return context;
    } else if (context->Reuse() && reuse) {
      BMRT_LOG(
          WARNING,
          "Memory is exist, net_name: %s, size: 0x%lx and the incoming size "
          "is 0x%lx, need to grow",
          net_name.c_str(), context->Size(), size);
    }
  } else if (reuse && !context->Reuse()) {
    // to find a reusable context in current core_mask, if exist, assign to current net_name
    for(auto &iter : m_memory[core_mask]) {
      if (iter.second->Reuse()) {
        context = iter.second;
        break;
      }
    }
  }

  // update context size
  if (m_users[core_mask].count(size) == 0) {
    m_users[core_mask][size] = {net_name};
  } else {
    m_users[core_mask][size].push_back(net_name);
  }

  if (!context->Reuse() || !reuse) {
    // instructions of DMA has been changed with previous memory and malloc
    // again, like BM1684/BM1684X
    context = DevMem::CreateAutoManaged(m_handle, size, reuse);
  } else if (size > context->Size()) {
    if (context->Published()) {
      // Fix(MLIR-982): 这个块已经把绝对地址经 bm_net_info_t 交给应用了。
      // Resize 是先 free 旧块再 malloc 新块（见 DevMem::Resize），等于整块搬迁；
      // 空出来的旧块随即会被下一次分配拿走（本例正是更大模型的 dynamic_ir 和
      // 动态输出 shape 缓冲区），而应用仍在用旧地址写自己的 io，从而静默写坏
      // 那块不相干的内存。这个洞没法靠"读取 net_info 时重算地址"补上：应用完全
      // 合法地会把每个 tensor 的 bm_device_mem_t 按值缓存一次、之后不再回读。
      // 因此这里改为：已发布的块原地不动，为新 net 另分配一块；旧块继续归已经
      // 绑定它的那些 net 所有（它们的 io 就在里面），随最后一个 net 一起释放。
      BMRT_LOG(INFO,
               "Shared neuron block for net %s (0x%lx bytes) is published; "
               "allocating a new 0x%lx-byte block instead of relocating it",
               net_name.c_str(), context->Size(), size);
      context = DevMem::CreateAutoManaged(m_handle, size, reuse);
    } else {
      // 先同步再扩容：可能还有模型正在用这块内存。
      Sync(core_mask);
      context->Resize(size);
    }
  }
  m_memory[core_mask][net_name] = context;
  return context;
}

DevMemPtr ComputeMemory::Add(DevMemPtr context, const std::string &net_name,
                             uint64_t size, uint32_t core_mask) {
  std::unique_lock<std::mutex> lock(m_mtx);
  BMRT_ASSERT_INFO(m_memory.count(core_mask), "core_mask is not exist");

  if (m_memory[core_mask].count(net_name)) {
    auto context = m_memory[core_mask][net_name];
    BMRT_ASSERT_INFO(context->Size() >= size,
                     "context size should be bigger than mem_size");
    return context;
  }

  m_memory[core_mask][net_name] = context;
  if (m_users[core_mask].count(size) == 0) {
    m_users[core_mask][size] = {net_name};
  } else {
    m_users[core_mask][size].push_back(net_name);
  }
  return context;
}

DevMemPtr ComputeMemory::Get(const std::string &net_name, uint64_t size,
                             uint32_t core_mask, bool reuse) {
  {
    std::unique_lock<std::mutex> lock(m_mtx);
    if (m_memory.count(core_mask) && m_memory[core_mask].count(net_name)) {
      auto cached = m_memory[core_mask][net_name];
      if (cached->Size() >= size) {
        return cached;
      }
      // Cached block is too small — likely from a different stage of the
      // same combine_model that shares (net_name, core_mask) as the cache key.
      // Invalidate the stale entry and fall through to Create() for a proper
      // allocation of the requested size.
      BMRT_LOG(WARNING,
               "Cached memory for %s is too small (0x%lx < 0x%lx), "
               "invalidating and reallocating",
               net_name.c_str(), cached->Size(), size);
      // Ensure the core is idle before we touch its memory pool.
      Sync(core_mask);
      // Remove the stale entry from m_memory and m_users, mirroring
      // the cleanup logic of Destroy().  If the inner map becomes empty,
      // erase the outer entry so that Create() sees m_memory.count(core_mask)==0
      // and takes the fresh-allocation path instead of dereferencing an empty map.
      m_memory[core_mask].erase(net_name);
      m_users[core_mask][cached->Size()].remove(net_name);
      if (m_users[core_mask][cached->Size()].empty()) {
        m_users[core_mask].erase(cached->Size());
      }
      if (m_memory[core_mask].empty()) {
        m_memory.erase(core_mask);
        m_users.erase(core_mask);
      }
    }
  }

  return Create(net_name, size, core_mask, reuse);
}

void ComputeMemory::Destroy(const std::string &net_name, uint64_t size) {
  std::unique_lock<std::mutex> lock(m_mtx);

  std::list<uint32_t> core_masks;
  for (auto &iter : m_memory) {
    if (iter.second.count(net_name)) {
      core_masks.push_back(iter.first);
    }
  }

  BMRT_LOG(DEBUG, "DestroyContext: %s, mem_size: 0x%lx", net_name.c_str(),
           size);
  for (auto &core_mask : core_masks) {
    // context is exist
    auto context = m_memory[core_mask][net_name];
    m_memory[core_mask].erase(net_name);
    m_users[core_mask][size].remove(net_name);
    if (m_users[core_mask][size].empty()) {
      m_users[core_mask].erase(size);
    }
    if (m_memory[core_mask].empty()) {
      m_memory.erase(core_mask);
      m_users.erase(core_mask);
      continue;
    }

    // Shrink the shared buffer down to the largest size still requested by the
    // remaining users of *this* context.  m_users records the size each net
    // asked for when it joined; a value of 0 means "I just reuse the buffer
    // that is already there", NOT "I need zero bytes".  Never shrink to 0, and
    // never dereference begin() on an empty map.
    if (context.use_count() > 1 && !m_users[core_mask].empty()) {
      uint64_t remain_max = m_users[core_mask].begin()->first; // greater<> => max
      if (remain_max > 0 && remain_max < size && context->Reuse() &&
          !context->Published()) {
        Sync(core_mask);
        context->Resize(remain_max);
      } else if (remain_max < size && context->Published()) {
        // Fix(MLIR-982): 缩容同样会搬移块，所以地址已公开的块在还有用户时
        // 必须保持原尺寸（也就保持原基址）；它随最后一个绑定它的 net 一起释放。
        BMRT_LOG(DEBUG,
                 "keep published context size 0x%lx for %s: remaining users ask "
                 "for 0x%lx",
                 context->Size(), net_name.c_str(), remain_max);
      } else if (remain_max < size) {
        BMRT_LOG(DEBUG,
                 "keep context size 0x%lx for %s: remaining users ask for 0x%lx",
                 context->Size(), net_name.c_str(), remain_max);
      }
    }
  }
}

void ComputeMemory::RegisterCustomer(uint64_t addr, uint64_t size,
                                     const std::string &name) {
  auto mem = DevMem::CreateUserManaged(addr, size);
  m_customer[name] = mem;
  BMRT_LOG(DEBUG, "Register memory addr: 0x%lx, size: 0x%lx", addr, size);
}

} // namespace bmruntime
