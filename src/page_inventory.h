// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>
#include <poppler/cpp/poppler-document.h>
#include <poppler/cpp/poppler-page.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "poppler_errors.h"

namespace grpc_poppler {

// Pages [begin, end) of a request, as engine page indexes.
struct PageSpan {
  int begin = 0;
  int end = 0;
};

// The page inventory of one document: what the Parse header lists and what
// the trailer says of loading the pages. Holds no poppler object, so it can
// outlive the document it was read from (src/inventory_cache.h).
struct PageInventory {
  google::protobuf::RepeatedPtrField<ai::protomolt::parse::pdf::v1::PageInfo>
      pages;
  // Pages the document counts but poppler cannot load, and what poppler
  // reported while it loaded the pages.
  std::vector<ai::protomolt::parse::pdf::v1::ParseWarning> warnings;
  // Loading some page made poppler rebuild the open document's
  // cross-reference table. That changes what every later read of that
  // document finds, so a request that skips the loading would read the other
  // pages differently: such an inventory is not to be reused.
  bool rebuilt_xref = false;
};

// The page's /Rotate as the contract reports it: 0, 90, 180 or 270 degrees
// clockwise. page::orientation() reads the /Rotate value poppler folded
// into [0, 360); poppler draws any other value upright, so it reports 0.
int RotationDegrees(const poppler::page& page);

// Loads every page of the document and describes it. The pages of span are
// kept in loaded (index 0 is span.begin; null when poppler cannot load it),
// the others are freed as soon as they are described. What poppler reports
// on the way is taken from errors into the inventory's warnings.
PageInventory ReadPageInventory(
    const poppler::document& document, PageSpan span,
    PopplerErrorScope& errors,
    std::vector<std::unique_ptr<poppler::page>>* loaded);

// Loads the pages of span alone, for a document whose inventory is known.
// What poppler reports on the way is dropped: the same bytes said it when
// the inventory was read, and its warnings carry it.
std::vector<std::unique_ptr<poppler::page>> LoadKnownPages(
    const poppler::document& document, PageSpan span,
    PopplerErrorScope& errors);

// Pages loaded in this process by the two functions above, for tests.
uint64_t PageLoads();

}  // namespace grpc_poppler
