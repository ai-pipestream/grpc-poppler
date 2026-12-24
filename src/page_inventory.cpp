// SPDX-License-Identifier: GPL-3.0-or-later

#include "page_inventory.h"

#include <atomic>
#include <optional>
#include <string>
#include <utility>

namespace grpc_poppler {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

std::atomic<uint64_t> page_loads{0};

std::unique_ptr<poppler::page> LoadPage(const poppler::document& document,
                                        int index) {
  page_loads.fetch_add(1, std::memory_order_relaxed);
  return std::unique_ptr<poppler::page>(document.create_page(index));
}

void SetBox(const poppler::rectf& rect, pdfv1::BoundingBox* box) {
  box->set_x0(rect.left());
  box->set_y0(rect.top());
  box->set_x1(rect.right());
  box->set_y1(rect.bottom());
}

void DescribePage(const poppler::page& page, int index,
                  pdfv1::PageInfo* info) {
  const int rotation = RotationDegrees(page);
  const bool quarter_turn = rotation == 90 || rotation == 270;
  const poppler::rectf rect = page.page_rect();
  info->set_page_index(static_cast<uint32_t>(index));
  info->set_width_pts(quarter_turn ? rect.height() : rect.width());
  info->set_height_pts(quarter_turn ? rect.width() : rect.height());
  info->set_rotation_degrees(rotation);
  SetBox(page.page_rect(poppler::media_box), info->mutable_media_box());
  SetBox(page.page_rect(poppler::crop_box), info->mutable_crop_box());
  info->set_page_space(pdfv1::PAGE_SPACE_CROP_BOX);
}

}  // namespace

int RotationDegrees(const poppler::page& page) {
  switch (page.orientation()) {
    case poppler::page::landscape:
      return 90;
    case poppler::page::upside_down:
      return 180;
    case poppler::page::seascape:
      return 270;
    default:
      return 0;
  }
}

PageInventory ReadPageInventory(
    const poppler::document& document, PageSpan span,
    PopplerErrorScope& errors,
    std::vector<std::unique_ptr<poppler::page>>* loaded) {
  PageInventory inventory;
  loaded->clear();
  for (int i = 0; i < document.pages(); ++i) {
    std::unique_ptr<poppler::page> page = LoadPage(document, i);
    if (page == nullptr) {
      // A page tree that holds fewer pages than its /Count.
      pdfv1::ParseWarning& warning = inventory.warnings.emplace_back();
      warning.set_page_index(static_cast<uint32_t>(i));
      warning.set_family(pdfv1::PDF_FAMILY_PAGE_INVENTORY);
      warning.set_message("poppler could not load page " + std::to_string(i) +
                          "; it is left out of the inventory and the page "
                          "chunks");
    } else {
      DescribePage(*page, i, inventory.pages.Add());
    }
    // XRef::fetch (poppler/XRef.cc at the pinned version) says this, and
    // nothing else that starts so, whenever it rebuilds the table of a
    // document that is already open.
    if (errors.Find({"xref num "}) != nullptr) inventory.rebuilt_xref = true;
    errors.Take(static_cast<uint32_t>(i), pdfv1::PDF_FAMILY_PAGE_INVENTORY,
                &inventory.warnings);
    if (i >= span.begin && i < span.end) loaded->push_back(std::move(page));
  }
  return inventory;
}

std::vector<std::unique_ptr<poppler::page>> LoadKnownPages(
    const poppler::document& document, PageSpan span,
    PopplerErrorScope& errors) {
  std::vector<std::unique_ptr<poppler::page>> loaded;
  for (int i = span.begin; i < span.end; ++i) {
    loaded.push_back(LoadPage(document, i));
  }
  std::vector<pdfv1::ParseWarning> known;
  errors.Take(std::nullopt, pdfv1::PDF_FAMILY_PAGE_INVENTORY, &known);
  return loaded;
}

uint64_t PageLoads() { return page_loads.load(std::memory_order_relaxed); }

}  // namespace grpc_poppler
