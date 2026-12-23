// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <poppler/cpp/poppler-page.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.h"

namespace grpc_poppler {

// A pixel layout this service renders in, and its bytes per pixel.
struct RasterLayout {
  ai::protomolt::parse::pdf::v1::PixelFormat format;
  uint32_t bytes_per_pixel;
};

// The layout that serves a request's pixel_format: every layout of the
// contract as asked for, and BGR8 when the request names none (or one this
// build does not know; the raster says what it is). GRAY8 is splash's own
// gray rendering, not a converted BGR one.
RasterLayout LayoutFor(ai::protomolt::parse::pdf::v1::PixelFormat requested);

// Renders one page through poppler-cpp, annotations included. paper is the
// page's background as 0xRRGGBB. False when poppler gives no image.
bool RenderWithAnnotations(const poppler::page& page, int page_index,
                           double dpi, uint32_t paper,
                           const RasterLayout& layout,
                           ai::protomolt::parse::pdf::v1::PageRaster* raster);

enum class CoreRender {
  // raster holds the page.
  kRendered,
  // poppler's core API could not open the document.
  kDocumentUnreadable,
  // The document has no such page, or splash produced no bitmap.
  kFailed,
};

// Renders one page in the given layout without its annotations: the content
// stream alone, no markup, no form widgets. poppler-cpp's page_renderer
// always draws annotations, so this goes through poppler's core API with a
// second core document over the same bytes and the same splash set-up
// page_renderer uses (rows padded to four bytes, no antialiasing hints),
// which keeps the content pixel for pixel what Render gives with annotations
// left in. paper is the page's background as 0xRRGGBB.
CoreRender RenderWithoutAnnotations(
    const std::string& data, const std::optional<std::string>& password,
    int page_index, double dpi, uint32_t paper,
    const RasterLayout& layout,
    ai::protomolt::parse::pdf::v1::PageRaster* raster);

}  // namespace grpc_poppler
