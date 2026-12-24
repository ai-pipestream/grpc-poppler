// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdlib>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "page_inventory.h"

namespace grpc_poppler {

// Page inventories by document, so that a client reading a document page by
// page has its pages loaded once and not on every call. The key is the
// SHA-256 this server verified, with the password beside it, and the byte
// length and poppler's page count as a guard. Shared across requests and mutex-guarded.
//
// Bounds are an LRU document count and a total of pages; both come from the
// environment
// (GRPC_POPPLER_INVENTORY_MAX_DOCUMENTS, GRPC_POPPLER_INVENTORY_MAX_PAGES)
// unless explicit limits are passed, which is what the tests do. An
// inventory is far smaller than its document, so it is kept apart from the
// bytes and outlives their eviction.
class InventoryCache {
 public:
  struct Limits {
    size_t max_documents = 8;
    size_t max_pages = 100'000;
  };

  struct Key {
    std::string sha256_hex;
    size_t byte_length = 0;
    int page_count = 0;
    // The hash of the password the document was opened with, empty without
    // one: a document can hold other pages for another password.
    std::string password_sha256_hex;
    bool operator==(const Key&) const = default;
  };

  // 0 in either variable disables the cache.
  static Limits LimitsFromEnv() {
    Limits limits;
    if (const char* env = std::getenv("GRPC_POPPLER_INVENTORY_MAX_DOCUMENTS")) {
      limits.max_documents = std::strtoull(env, nullptr, 10);
    }
    if (const char* env = std::getenv("GRPC_POPPLER_INVENTORY_MAX_PAGES")) {
      limits.max_pages = std::strtoull(env, nullptr, 10);
    }
    return limits;
  }

  explicit InventoryCache(Limits limits) : limits_(limits) {}

  // The inventory for a key, or nullptr on a miss. Hits refresh the entry's
  // LRU position.
  std::shared_ptr<const PageList> Lookup(const Key& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key.sha256_hex);
    if (it == entries_.end() || !(it->second->key == key)) return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second);
    return it->second->inventory;
  }

  // Keeps an inventory, in place of one held under the same hash. One
  // larger than the total is not stored.
  void Insert(Key key, std::shared_ptr<const PageList> inventory) {
    const size_t size = Size(*inventory);
    if (limits_.max_documents == 0 || limits_.max_pages == 0 ||
        size > limits_.max_pages) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = entries_.find(key.sha256_hex); it != entries_.end()) {
      Remove(it->second);
    }
    lru_.push_front(Entry{std::move(key), std::move(inventory)});
    entries_.emplace(lru_.front().key.sha256_hex, lru_.begin());
    total_ += size;
    while (lru_.size() > limits_.max_documents ||
           total_ > limits_.max_pages) {
      Remove(std::prev(lru_.end()));
    }
  }

 private:
  struct Entry {
    Key key;
    std::shared_ptr<const PageList> inventory;
  };

  static size_t Size(const PageList& inventory) {
    return static_cast<size_t>(inventory.size());
  }

  // Called with the mutex held.
  void Remove(std::list<Entry>::iterator entry) {
    total_ -= Size(*entry->inventory);
    entries_.erase(entry->key.sha256_hex);
    lru_.erase(entry);
  }

  const Limits limits_;
  std::mutex mutex_;
  // Front is most recently used.
  std::list<Entry> lru_;
  std::unordered_map<std::string, std::list<Entry>::iterator> entries_;
  size_t total_ = 0;
};

}  // namespace grpc_poppler
