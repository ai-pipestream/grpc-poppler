// SPDX-License-Identifier: GPL-3.0-or-later

#include "poppler_load.h"

#include <memory>

// poppler's core headers, installed by its ENABLE_UNSTABLE_API_ABI_HEADERS
// option; poppler.pc puts <includedir>/poppler on the include path.
#include <ErrorCodes.h>
#include <Object.h>
#include <PDFDoc.h>
#include <Stream.h>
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

bool CoreXrefRebuiltAtLoad(const std::string& data,
                           const std::optional<std::string>& password) {
  EnsurePopplerErrorCapture();
  std::optional<GooString> owner;
  std::optional<GooString> user;
  if (password.has_value()) {
    owner.emplace(*password);
    user.emplace(*password);
  }
  bool rebuilt = false;
  // MemStream borrows the bytes; `data` outlives the document. The
  // callback runs inside the constructor, and nothing reads the document
  // after it, so only the open's rebuilds are counted.
  PDFDoc doc(std::make_unique<MemStream>(data.data(), 0,
                                         static_cast<Goffset>(data.size()),
                                         Object::null()),
             owner, user, [&rebuilt] { rebuilt = true; });
  return rebuilt;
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
