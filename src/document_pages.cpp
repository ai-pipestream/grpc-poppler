// SPDX-License-Identifier: GPL-3.0-or-later

#include "document_pages.h"

#include <utility>

#include <poppler/cpp/poppler-toc.h>

#include "poppler_load.h"
#include "sha256.h"

namespace grpc_poppler {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

std::optional<std::string> DocumentPassword(
    const pdfv1::PdfDocument& document) {
  if (!document.has_password()) return std::nullopt;
  return document.password();
}

std::unique_ptr<poppler::document> OpenDocument(
    const std::string& data, const pdfv1::PdfDocument& request) {
  const std::string password =
      request.has_password() ? request.password() : std::string();
  return std::unique_ptr<poppler::document>(
      poppler::document::load_from_raw_data(data.data(), data.size(), password,
                                            password));
}

DocumentOverview ReadOverview(const poppler::document& document) {
  DocumentOverview overview;
  overview.page_count = document.pages();
  const std::unique_ptr<poppler::toc> toc(document.create_toc());
  overview.has_outline = toc != nullptr && toc->root() != nullptr &&
                         !toc->root()->children().empty();
  overview.has_attachments = document.has_embedded_files();
  return overview;
}

bool XrefRebuiltAtLoad(const std::string& bytes, const std::string& sha256_hex,
                       const pdfv1::PdfDocument& document,
                       DocumentCache& cache) {
  if (!sha256_hex.empty()) {
    if (const std::optional<bool> known = cache.XrefRebuilt(sha256_hex)) {
      return *known;
    }
  }
  const bool rebuilt =
      ReadXrefFacts(bytes, DocumentPassword(document), false).rebuilt;
  if (!sha256_hex.empty()) {
    cache.RecordXrefRebuilt(sha256_hex, rebuilt);
  }
  return rebuilt;
}

bool PreparePages(const std::string& bytes, const std::string& sha256_hex,
                  const std::string& range_sha256_hex,
                  const pdfv1::PdfDocument& request, int page_count,
                  PageSpan span, PopplerErrorScope& errors,
                  DocumentCache& documents, InventoryCache& inventories,
                  std::unique_ptr<poppler::document>* document,
                  pdfv1::ParseHeader* header,
                  std::vector<std::unique_ptr<poppler::page>>* pages,
                  std::vector<pdfv1::ParseWarning>* warnings) {
  const bool none = span.begin == span.end;
  const bool every = span.begin == 0 && span.end == page_count;
  const bool part = !(none || every);
  const bool keep = inventories.enabled() &&
                    (!sha256_hex.empty() || (part && !range_sha256_hex.empty()));
  const InventoryCache::Key key{
      sha256_hex.empty() ? range_sha256_hex : sha256_hex, bytes.size(),
      page_count,
      request.has_password() ? Sha256Hex(request.password()) : ""};
  std::shared_ptr<const KnownDocument> known =
      keep ? inventories.Lookup(key) : nullptr;
  if (known != nullptr && known->listed) {
    if (known->load_all && !none) {
      // What poppler says meanwhile is in known->warnings already.
      PopplerErrorScope again;
      std::vector<pdfv1::ParseWarning> said_again;
      ReadPageInventory(**document, page_count, span, again, pages,
                        &said_again);
    } else {
      *pages = LoadPages(**document, span, errors, warnings);
    }
  } else {
    auto found = std::make_shared<KnownDocument>();
    bool settled = false;
    if (known != nullptr) {
      found->rebuilt = known->rebuilt;
      settled = !known->load_all;
    } else if (keep || part) {
      const XrefFacts facts =
          ReadXrefFacts(bytes, DocumentPassword(request), true);
      found->rebuilt = facts.rebuilt;
      settled = facts.settled;
    } else {
      found->rebuilt = XrefRebuiltAtLoad(bytes, sha256_hex, request, documents);
    }
    // A core open that found out says again what the load said.
    errors.TakeAfterReopen(std::nullopt, std::nullopt, &found->warnings);
    const size_t said_before = found->warnings.size();
    if (every) {
      found->pages = ReadPageInventory(**document, page_count, span, errors,
                                       pages, &found->warnings);
      found->load_all = !settled || found->warnings.size() != said_before;
    } else {
      PopplerErrorScope own_errors;
      std::unique_ptr<poppler::document> own =
          OpenDocument(bytes, request);
      if (own == nullptr || own->is_locked()) return false;
      ReadOverview(*own);
      std::vector<pdfv1::ParseWarning> said_again;
      own_errors.Take(std::nullopt, std::nullopt, &said_again);
      std::vector<std::unique_ptr<poppler::page>> own_pages;
      found->pages = ReadPageInventory(*own, page_count, span, own_errors,
                                       &own_pages, &found->warnings);
      found->load_all = !settled || found->warnings.size() != said_before;
      if (found->load_all && !none) {
        *pages = std::move(own_pages);
        *document = std::move(own);
      } else {
        *pages = LoadPages(**document, span, errors, warnings);
      }
    }
    if (keep && known == nullptr) inventories.Insert(key, found);
    known = std::move(found);
  }
  if (known->rebuilt) warnings->emplace_back().set_message(kXrefRebuiltWarning);
  warnings->insert(warnings->end(), known->warnings.begin(),
                   known->warnings.end());
  *header->mutable_pages() = known->pages;
  return true;
}

}  // namespace grpc_poppler
