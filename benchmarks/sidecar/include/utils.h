#pragma once

#include "glog/logging.h"
#include <cstddef>
#include <string_view>
#include <unordered_map>

using ReplicaIndex = int;
using RPCID = int64_t;
using Priority = int32_t;

struct TransparentHash {
  using is_transparent = void; // important for heterogeneous lookup
  std::size_t operator()(std::string_view txt) const noexcept {
    return std::hash<std::string_view>{}(txt);
  }
};

struct TransparentEqual {
  using is_transparent = void;
  bool operator()(std::string_view lhs, std::string_view rhs) const noexcept {
    return lhs == rhs;
  }
};
