// SPDX-License-Identifier: GPL-3.0-or-later

#include "poppler_load.h"

#include <atomic>
#include <memory>
#include <vector>

// poppler's core headers, installed by its ENABLE_UNSTABLE_API_ABI_HEADERS
// option; poppler.pc puts <includedir>/poppler on the include path.
#include <ErrorCodes.h>
#include <Object.h>
#include <PDFDoc.h>
#include <Stream.h>
#include <XRef.h>
#include <goo/GooString.h>

#include "poppler_errors.h"

namespace grpc_poppler {

static_assert(kCoreErrorNone == errNone && kCoreErrorBadCatalog == errBadCatalog &&
                  kCoreErrorDamaged == errDamaged &&
                  kCoreErrorEncrypted == errEncrypted,
              "poppler's load error codes moved");

bool HasPdfHeader(std::string_view data) {
  // PDFDoc::checkHeader reads headerSearchSize bytes and tries every start
  // below that count less five.
  constexpr size_t kSearchSize = 1024;
  constexpr std::string_view kHeader = "%PDF-";
  return data.substr(0, kSearchSize - 1).find(kHeader) !=
         std::string_view::npos;
}

int CoreLoadErrorCode(const std::string& data,
                      const std::optional<std::string>& password) {
  EnsurePopplerErrorCapture();
  std::optional<GooString> owner;
  std::optional<GooString> user;
  if (password.has_value()) {
    owner.emplace(*password);
    user.emplace(*password);
  }
  // MemStream borrows the bytes; `data` outlives the document.
  PDFDoc doc(std::make_unique<MemStream>(data.data(), 0,
                                         static_cast<Goffset>(data.size()),
                                         Object::null()),
             owner, user);
  return doc.isOk() ? errNone : doc.getErrorCode();
}

namespace {
std::atomic<uint64_t> table_looks{0};
}  // namespace

uint64_t TableLooks() { return table_looks.load(std::memory_order_relaxed); }

XrefFacts ReadXrefFacts(const std::string& data,
                        const std::optional<std::string>& password,
                        bool want_settled) {
  EnsurePopplerErrorCapture();
  std::optional<GooString> owner;
  std::optional<GooString> user;
  if (password.has_value()) {
    owner.emplace(*password);
    user.emplace(*password);
  }
  bool rebuilt = false;
  // MemStream borrows the bytes; `data` outlives the document. The callback
  // runs inside the constructor for the open's rebuilds, and after it for
  // those that reading the table brings on.
  PDFDoc doc(std::make_unique<MemStream>(data.data(), 0,
                                         static_cast<Goffset>(data.size()),
                                         Object::null()),
             owner, user, [&rebuilt] { rebuilt = true; });
  XrefFacts facts;
  facts.rebuilt = rebuilt;
  if (!want_settled || !doc.isOk()) return facts;
  table_looks.fetch_add(1, std::memory_order_relaxed);

  rebuilt = false;
  // Said about the table and not about the request, which may never need the
  // entries it is about; facts.settled carries that something was said.
  PopplerErrorScope said;
  XRef* xref = doc.getXRef();
  const int size = xref->getNumObjects();
  bool settled = true;
  for (int i = 0; settled && i < size; ++i) {
    // Without an offset poppler takes the entry for one it has not read, and
    // replaces it by an older section's as soon as it reads that.
    const bool replaceable = xref->getEntry(i)->offset == -1;
    settled = !replaceable && !rebuilt && said.Find({}) == nullptr &&
              xref->getNumObjects() == size;
  }
  facts.settled = settled;
  std::vector<ai::protomolt::parse::pdf::v1::ParseWarning> about_the_table;
  said.Take(std::nullopt, std::nullopt, &about_the_table);
  return facts;
}

const char* CoreLoadErrorWords(int code) {
  switch (code) {
    case errNone:
      return "no error";
    case errOpenFile:
      return "could not open the file";
    case errBadCatalog:
      return "could not read the page catalog";
    case errDamaged:
      return "damaged file";
    case errEncrypted:
      return "encrypted, not authorized";
    case errFileIO:
      return "file I/O error";
    default:
      return "unexpected code";
  }
}

}  // namespace grpc_poppler
