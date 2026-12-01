#pragma once

#include <droplet/export.h>
#include <droplet/types.h>
#include <droplet/utils/singleton.h>

#include <atomic>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace droplet {

class DROPLET_API FdCtx final {
 public:
};

class DROPLET_API FdManager final : public Singleton<FdManager> {
  friend class Singleton<FdManager>;

 public:
};

}  // namespace droplet