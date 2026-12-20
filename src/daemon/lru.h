#ifndef AGNI_SRC_DAEMON_LRU_H_
#define AGNI_SRC_DAEMON_LRU_H_

#include <cstddef>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>

namespace crux {

// Generic bounded LRU cache with both entry-count and byte-budget limits (not
// internally locked; callers hold a mutex when shared across threads).
template <typename Key, typename Value>
class DaemonLru {
 public:
  DaemonLru(size_t max_entries, size_t max_bytes)
      : max_entries_(max_entries), max_bytes_(max_bytes) {}

  void put(const Key& key, Value value, size_t bytes) {
    if (max_entries_ == 0 || (max_bytes_ > 0 && bytes > max_bytes_)) {
      return;
    }
    if (const auto it = map_.find(key); it != map_.end()) {
      total_bytes_ -= it->second->bytes;
      order_.erase(it->second);
      map_.erase(it);
    }
    while (!order_.empty() &&
           (order_.size() >= max_entries_ ||
            (max_bytes_ > 0 && total_bytes_ + bytes > max_bytes_))) {
      const auto& back = order_.back();
      total_bytes_ -= back.bytes;
      map_.erase(back.key);
      order_.pop_back();
    }
    order_.push_front(Node{key, std::move(value), bytes});
    map_.emplace(key, order_.begin());
    total_bytes_ += bytes;
  }

  Value* get(const Key& key) {
    const auto it = map_.find(key);
    if (it == map_.end()) {
      return nullptr;
    }
    order_.splice(order_.begin(), order_, it->second);
    return &it->second->value;
  }

  std::optional<Value> take(const Key& key) {
    const auto it = map_.find(key);
    if (it == map_.end()) {
      return std::nullopt;
    }
    Value out = std::move(it->second->value);
    total_bytes_ -= it->second->bytes;
    order_.erase(it->second);
    map_.erase(it);
    return out;
  }

  bool erase(const Key& key) {
    const auto it = map_.find(key);
    if (it == map_.end()) {
      return false;
    }
    total_bytes_ -= it->second->bytes;
    order_.erase(it->second);
    map_.erase(it);
    return true;
  }

  void clear() {
    order_.clear();
    map_.clear();
    total_bytes_ = 0;
  }

  [[nodiscard]] size_t size() const noexcept { return order_.size(); }
  [[nodiscard]] size_t total_bytes() const noexcept { return total_bytes_; }

 private:
  // NOLINTNEXTLINE(bugprone-exception-escape): Value move may allocate on MSVC
  struct Node {
    Key key;
    Value value;
    size_t bytes = 0;
  };
  size_t max_entries_ = 0;
  size_t max_bytes_ = 0;
  size_t total_bytes_ = 0;
  std::list<Node> order_;
  std::unordered_map<Key, typename std::list<Node>::iterator> map_;
};

}  // namespace crux

#endif  // AGNI_SRC_DAEMON_LRU_H_
