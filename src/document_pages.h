// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <poppler/cpp/poppler-document.h>
#include <poppler/cpp/poppler-page.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.h"
#include "document_cache.h"
#include "inventory_cache.h"
#include "page_inventory.h"
#include "poppler_errors.h"

namespace grpc_poppler {

// Hashes below are the ones this server verified, empty for bytes that came
// without one.

// The document-level warning for a rebuilt cross-reference table.
inline constexpr const char* kXrefRebuiltWarning =
    "poppler rebuilt the cross-reference table by scanning the file to open "
    "the document: startxref or the table is damaged";

// The password a request opens its document with, for the readers that
// open a second, core document over the same bytes.
std::optional<std::string> DocumentPassword(
    const ai::protomolt::parse::pdf::v1::PdfDocument& document);

// The document over the bytes, null when poppler opens nothing at all.
std::unique_ptr<poppler::document> OpenDocument(
    const std::string& data,
    const ai::protomolt::parse::pdf::v1::PdfDocument& request);

// What the capabilities say of a document that opened.
struct DocumentOverview {
  int page_count = 0;
  bool has_outline = false;
  bool has_attachments = false;
};

// Reads it from the document. Each part can make poppler repair the document,
// so these are the first reads of every document pages are read from.
DocumentOverview ReadOverview(const poppler::document& document);

// Whether poppler rebuilt the cross-reference table to open a document
// that loaded (src/poppler_load.h). poppler says nothing of it through its
// error callback, so a repaired document would pass for a sound one. The
// answer is kept beside the bytes in the document cache: a document
// addressed by hash is opened a second time for it once, not on every call.
// Bytes that are not cached are opened again on each call.
bool XrefRebuiltAtLoad(
    const std::string& bytes, const std::string& sha256_hex,
    const ai::protomolt::parse::pdf::v1::PdfDocument& document,
    DocumentCache& cache);

// Lists the document's pages in header, and puts the pages of span, loaded
// and ready to be read, in pages.
//
// poppler repairs an open document as it goes, and what it finds can depend
// on what was read before. So that a request has one answer, whatever was
// asked for earlier, its pages are always read from the same state: a document
// of which only ReadOverview was read, and in which then either the pages of
// span were loaded and no others, or every page was, for a document where the
// others can matter. *document comes in that state. The first call for a
// document finds out which of the two it is (src/inventory_cache.h) from
// documents of its own. It puts the one it has loaded every page of in
// *document when that is the one to read. False when poppler does not open
// the bytes again. range_sha256_hex is what the caller hashed itself of bytes
// that came without a hash, for a request with a range: that is mostly quicker
// than finding out again. Empty when it did not, and then nothing is kept.
bool PreparePages(
    const std::string& bytes, const std::string& sha256_hex,
    const std::string& range_sha256_hex,
    const ai::protomolt::parse::pdf::v1::PdfDocument& request, int page_count,
    PageSpan span, PopplerErrorScope& errors, DocumentCache& documents,
    InventoryCache& inventories, std::unique_ptr<poppler::document>* document,
    ai::protomolt::parse::pdf::v1::ParseHeader* header,
    std::vector<std::unique_ptr<poppler::page>>* pages,
    std::vector<ai::protomolt::parse::pdf::v1::ParseWarning>* warnings);

}  // namespace grpc_poppler
