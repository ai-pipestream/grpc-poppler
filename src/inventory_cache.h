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
#include <vector>

#include "page_inventory.h"

namespace grpc_poppler {

// What reading every page of a document once has told. Holds no poppler
// object, so it can outlive the document it was read from.
struct KnownDocument {
  // poppler rebuilt the cross-reference table to open it (src/poppler_load.h).
  bool rebuilt = false;
  // What a page of it reads as can depend on the pages read before it, so
  // every page is loaded before any is read.
  bool load_all = false;
  // Its pages, as the Parse header lists them, and what poppler said while
  // they were loaded.
  PageList pages;
  std::vector<ai::protomolt::parse::pdf::v1::ParseWarning> warnings;
  // False when pages and warnings are too many to keep: only the two flags
  // are known then.
  bool listed = true;
};

// What is known of documents, so that a client reading one page by page has
// its pages loaded once and not on every call. The key is the SHA-256 this
// server verified and the password, with the byte length and poppler's page
// count as a guard. Shared across requests and mutex-guarded.
//
// Bounds are an LRU document count and a total of pages, in which a warning
// counts as a page; both come from the environment
// (GRPC_POPPLER_INVENTORY_MAX_DOCUMENTS, GRPC_POPPLER_INVENTORY_MAX_PAGES)
// unless explicit limits are passed, which is what the tests do. An entry is
// far smaller than its document, so it is kept apart from the bytes and
// outlives their eviction.
class InventoryCache {
 public:
  struct Limits {
    size_t max_documents = 1024;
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

  bool enabled() const {
    return limits_.max_documents > 0 && limits_.max_pages > 0;
  }

  // What is known under a key, or nullptr on a miss. Hits refresh the
  // entry's LRU position.
  std::shared_ptr<const KnownDocument> Lookup(const Key& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(Name(key));
    if (it == entries_.end() || !(it->second->key == key)) return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second);
    return it->second->known;
  }

  // Keeps what is known, in place of what was held for the same hash and
  // password. Of a document larger than the total only the flags are kept.
  void Insert(Key key, std::shared_ptr<const KnownDocument> known) {
    if (!enabled()) return;
    if (Size(*known) > limits_.max_pages) {
      known = std::make_shared<const KnownDocument>(KnownDocument{
          known->rebuilt, known->load_all, {}, {}, /*listed=*/false});
    }
    const size_t size = Size(*known);
    const std::string name = Name(key);
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = entries_.find(name); it != entries_.end()) {
      Remove(it->second);
    }
    lru_.push_front(Entry{std::move(key), std::move(known)});
    entries_.emplace(name, lru_.begin());
    total_ += size;
    while (lru_.size() > limits_.max_documents ||
           total_ > limits_.max_pages) {
      Remove(std::prev(lru_.end()));
    }
  }

 private:
  struct Entry {
    Key key;
    std::shared_ptr<const KnownDocument> known;
  };

  static std::string Name(const Key& key) {
    return key.sha256_hex + ' ' + key.password_sha256_hex;
  }

  static size_t Size(const KnownDocument& known) {
    return static_cast<size_t>(known.pages.size()) + known.warnings.size();
  }

  // Called with the mutex held.
  void Remove(std::list<Entry>::iterator entry) {
    total_ -= Size(*entry->known);
    entries_.erase(Name(entry->key));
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
