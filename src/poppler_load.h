// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace grpc_poppler {

// Whether the bytes carry a "%PDF-" header where poppler looks for one:
// anywhere in the first 1024 bytes, not only at byte 0. poppler then reads
// every offset of the file from the header on (PDFDoc::checkHeader), so a
// file with a byte order mark, blank lines or mail headers in front opens.
bool HasPdfHeader(std::string_view data);

// poppler's own verdict on a document poppler-cpp did not open: the
// PDFDoc::getErrorCode() of a core document opened over the same bytes
// with the same password (ErrorCodes.h: 0 none, 2 bad catalog, 3 damaged,
// 4 encrypted and not authorized, 10 file I/O). poppler-cpp keeps only
// "locked or not" of it, which is not enough to type a load failure.
// What poppler reports while opening goes to the caller's
// PopplerErrorScope, as it did for the poppler-cpp open.
int CoreLoadErrorCode(const std::string& data,
                      const std::optional<std::string>& password);

// The codes of poppler's ErrorCodes.h that type a load failure. That
// header defines them as macros, so they are repeated here rather than
// pulled into every includer; poppler_load.cpp checks them against it.
inline constexpr int kCoreErrorNone = 0;
inline constexpr int kCoreErrorBadCatalog = 2;
inline constexpr int kCoreErrorDamaged = 3;
inline constexpr int kCoreErrorEncrypted = 4;

// The code in words, for a load_detail.
const char* CoreLoadErrorWords(int code);

// What a core document opened over the same bytes tells of the document's
// cross-reference table that poppler-cpp keeps to itself.
struct XrefFacts {
  // poppler rebuilt the table to open the document, by scanning the file (a
  // startxref that points nowhere useful, a damaged table). It tells of that
  // only through the core PDFDoc's xrefReconstructedCallback, not through
  // its error callback, and poppler-cpp's open takes no such callback.
  bool rebuilt = false;
  // The table tells the same whichever objects are read first. poppler reads
  // the older sections of a table (/Prev) when it first needs an entry it has
  // not seen, and an object number the table leaves out makes it rebuild the
  // table, both without a word. An entry it has moved (a table that starts at
  // 1 with the entry of 0) gives way to an older section's. Each can change
  // what other objects read as. False too when poppler had anything to say about an entry.
  bool settled = false;
};

// Tables read for `settled` in this process, for tests.
uint64_t TableLooks();

// Opens a core document over the bytes with the password, and reads every
// entry of its table when want_settled (settled is false otherwise). What
// poppler reports while opening goes to the caller's PopplerErrorScope.
XrefFacts ReadXrefFacts(const std::string& data,
                        const std::optional<std::string>& password,
                        bool want_settled);

}  // namespace grpc_poppler
