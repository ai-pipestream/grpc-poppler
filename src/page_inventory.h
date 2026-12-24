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

// The page inventory of one document as the Parse header lists it. Holds no
// poppler object, so it can outlive the document it was read from
// (src/inventory_cache.h).
using PageList =
    google::protobuf::RepeatedPtrField<ai::protomolt::parse::pdf::v1::PageInfo>;

// The page's /Rotate as the contract reports it: 0, 90, 180 or 270 degrees
// clockwise. page::orientation() reads the /Rotate value poppler folded
// into [0, 360); poppler draws any other value upright, so it reports 0.
int RotationDegrees(const poppler::page& page);

// Loads the page_count pages of the document and describes them. The pages of span are
// kept in loaded (index 0 is span.begin; null when poppler cannot load it),
// the others are freed as soon as they are described. warnings gets the pages
// the document counts but poppler cannot load, and what poppler reported
// while it loaded each page.
PageList ReadPageInventory(
    const poppler::document& document, int page_count, PageSpan span,
    PopplerErrorScope& errors,
    std::vector<std::unique_ptr<poppler::page>>* loaded,
    std::vector<ai::protomolt::parse::pdf::v1::ParseWarning>* warnings);

// Loads the pages of span alone, for a document whose inventory is known.
std::vector<std::unique_ptr<poppler::page>> LoadPages(
    const poppler::document& document, PageSpan span,
    PopplerErrorScope& errors,
    std::vector<ai::protomolt::parse::pdf::v1::ParseWarning>* warnings);

// Pages loaded in this process by the two functions above, for tests.
uint64_t PageLoads();

}  // namespace grpc_poppler
