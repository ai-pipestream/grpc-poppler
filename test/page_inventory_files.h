// SPDX-License-Identifier: GPL-3.0-or-later

// The PDFs that page_inventory_test.cpp writes: sound ones, and ones whose
// cross-reference table does not say what the file holds.

#pragma once

#include <array>
#include <cstddef>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace page_inventory_files {

inline constexpr std::array<const char*, 3> kFonts = {"Helvetica", "Times-Roman",
                                               "Courier"};

// The objects of a document of count Letter pages: catalog, page tree, the
// three fonts, then a page and its content stream by turns. Page i draws
// "Page<i>" in kFonts[i % 3], the one font in its resources. The page tree
// has a null where null_page would be.
inline constexpr int kFirstPage = 3 + static_cast<int>(kFonts.size());
inline int PageObject(int page) { return kFirstPage + 2 * page; }
inline int ContentObject(int page) { return PageObject(page) + 1; }

inline std::string Content(const std::string& text) {
  const std::string content = "BT /F1 24 Tf 72 700 Td (" + text + ") Tj ET";
  return "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" +
         content + "\nendstream";
}

// extra goes into the page's dictionary.
inline std::string Page(int page, int content, const std::string& extra = "") {
  return "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << "
         "/Font << /F1 " +
         std::to_string(3 + page % 3) + " 0 R >> >> /Contents " +
         std::to_string(content) + " 0 R " + extra + " >>";
}

inline std::vector<std::string> Objects(int count, std::optional<int> null_page = {}) {
  std::vector<std::string> objects;
  objects.push_back("<< /Type /Catalog /Pages 2 0 R >>");
  std::string kids;
  for (int i = 0; i < count; ++i) {
    kids += null_page == i ? "null " : std::to_string(PageObject(i)) + " 0 R ";
  }
  objects.push_back("<< /Type /Pages /Kids [" + kids + "] /Count " +
                    std::to_string(count) + " >>");
  for (const char* font : kFonts) {
    objects.push_back(std::string("<< /Type /Font /Subtype /Type1 /BaseFont /") +
                      font + " >>");
  }
  for (int i = 0; i < count; ++i) {
    objects.push_back(Page(i, ContentObject(i)));
    objects.push_back(Content("Page" + std::to_string(i)));
  }
  return objects;
}

// A file under construction: the offset of each object number written.
struct File {
  std::string out;
  std::map<int, size_t> offsets;

  explicit File(const std::string& tag) : out("%PDF-1.7\n%" + tag + "\n") {}

  void Add(int number, const std::string& body) {
    offsets[number] = out.size();
    out += std::to_string(number) + " 0 obj\n" + body + "\nendobj\n";
  }
  void AddAll(const std::vector<std::string>& objects) {
    for (size_t i = 0; i < objects.size(); ++i) {
      Add(static_cast<int>(i) + 1, objects[i]);
    }
  }
  static std::string Trailer(int size, std::optional<size_t> prev) {
    return "/Size " + std::to_string(size) + " /Root 1 0 R" +
           (prev.has_value() ? " /Prev " + std::to_string(*prev) : "");
  }
  // A table of the object numbers given, one subsection each and 0 with
  // them, and the end of the file. Returns where the table starts.
  size_t EndWithTable(const std::map<int, size_t>& entries, int size,
                      std::optional<size_t> prev = std::nullopt) {
    const size_t at = out.size();
    out += "xref\n0 1\n0000000000 65535 f \n";
    for (const auto& [number, offset] : entries) {
      std::array<char, 32> line{};
      std::snprintf(line.data(), line.size(), "%010zu 00000 n \n", offset);
      out += std::to_string(number) + " 1\n" + line.data();
    }
    out += "trailer\n<< " + Trailer(size, prev) + " >>\nstartxref\n" +
           std::to_string(at) + "\n%%EOF\n";
    return at;
  }
  // The same as a cross-reference stream, object number `number`.
  size_t EndWithStream(const std::map<int, size_t>& entries, int size,
                       int number, std::optional<size_t> prev = std::nullopt) {
    const size_t at = out.size();
    std::map<int, size_t> all = entries;
    all[number] = at;
    std::string index = "0 1 ";
    std::string data("\0\0\0\0\0\xff\xff", 7);
    for (const auto& [entry, offset] : all) {
      index += std::to_string(entry) + " 1 ";
      data += '\1';
      for (int shift = 24; shift >= 0; shift -= 8) {
        data += static_cast<char>((offset >> shift) & 0xff);
      }
      data += std::string(2, '\0');
    }
    out += std::to_string(number) + " 0 obj\n<< /Type /XRef /W [1 4 2] /Index [" +
           index + "] " + Trailer(size, prev) + " /Length " +
           std::to_string(data.size()) + " >>\nstream\n" + data +
           "\nendstream\nendobj\nstartxref\n" + std::to_string(at) +
           "\n%%EOF\n";
    return at;
  }
};

// The cross-reference entry of misplaced_page, when there is one, points
// off_by bytes past the page: poppler opens the document as a sound one and
// rebuilds the table from a scan of the file when it first needs that page.
// The scan also finds what the table leaves out, a second content stream
// for page 2 that draws "Leftover".
struct Damage {
  std::optional<int> misplaced_page;
  std::optional<int> null_page;
  size_t off_by = 9;
};

inline std::string MakePdf(int count, const std::string& tag,
                    const Damage& damage = {}) {
  File file(tag);
  file.AddAll(Objects(count, damage.null_page));
  std::map<int, size_t> entries = file.offsets;
  if (damage.misplaced_page.has_value()) {
    entries[PageObject(*damage.misplaced_page)] += damage.off_by;
    file.Add(ContentObject(2), Content("Leftover"));
  }
  file.EndWithTable(entries, PageObject(count));
  return file.out;
}

// The table leaves page 5 out: poppler rebuilds it when it first needs that
// page, and says nothing. Page 2 then reads "Leftover".
inline std::string UnlistedPage(int count) {
  File file("unlisted page of " + std::to_string(count));
  file.AddAll(Objects(count));
  std::map<int, size_t> entries = file.offsets;
  entries.erase(PageObject(5));
  file.Add(ContentObject(2), Content("Leftover"));
  file.EndWithTable(entries, PageObject(count));
  return file.out;
}

// An update whose /Size stops short of objects that only the older section
// lists, page 2's content among them. poppler does not find that content
// until something else has made it read the older section.
inline std::string ShortUpdate(bool streams) {
  constexpr int kPages = 8;
  const int moved = PageObject(kPages);
  std::vector<std::string> objects = Objects(kPages);
  objects[static_cast<size_t>(PageObject(2)) - 1] = Page(2, moved);
  objects.push_back(Content("Moved"));
  File file(streams ? "short update, streams" : "short update, tables");
  file.AddAll(objects);
  const int size = moved + 1;
  const size_t first = streams
                           ? file.EndWithStream(file.offsets, size + 1, size)
                           : file.EndWithTable(file.offsets, size);
  // Rewritten: the catalog, the page tree, the fonts and page 2. The other
  // pages are in the older section alone.
  file.offsets.clear();
  for (const int number : {1, 2, 3, 4, 5, PageObject(2)}) {
    file.Add(number, objects[static_cast<size_t>(number) - 1]);
  }
  const int short_size = moved - 1;
  if (streams) {
    // The section is an object too; it takes the place of page 6's content.
    file.EndWithStream(file.offsets, short_size, ContentObject(6), first);
  } else {
    file.EndWithTable(file.offsets, short_size, first);
  }
  return file.out;
}

// A sound update: the newer section lists page 1 alone, rewritten, and the
// older one the rest.
inline std::string SoundUpdate(int count) {
  File file("sound update");
  file.AddAll(Objects(count));
  const int size = PageObject(count);
  const size_t first = file.EndWithTable(file.offsets, size);
  file.offsets.clear();
  file.Add(ContentObject(1), Content("Updated"));
  file.EndWithTable(file.offsets, size, first);
  return file.out;
}

// Page 0 has an annotation whose /P is no page of the tree, so reading it
// walks the whole tree, past the slip in page 6's dictionary.
inline std::string StrayAnnotation() {
  constexpr int kPages = 8;
  const int annotation = PageObject(kPages);
  std::vector<std::string> objects = Objects(kPages);
  objects[static_cast<size_t>(PageObject(0)) - 1] =
      Page(0, ContentObject(0),
           "/Annots [" + std::to_string(annotation) + " 0 R]");
  objects[static_cast<size_t>(PageObject(6)) - 1] =
      Page(6, ContentObject(6), "/Junk <GG>");
  objects.push_back(
      "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (note) "
      "/P 3 0 R >>");
  File file("stray annotation");
  file.AddAll(objects);
  file.EndWithTable(file.offsets, annotation + 1);
  return file.out;
}

// Three revisions. The second starts right after the first one's "%%EOF",
// with object 22, a font of page 2. Page 2 also names an object that is not
// there, so poppler rebuilds the table when it reads that page's text, by a
// scan that does not see an object glued to the word before it. Page 2 then
// has its font only if the older sections were not read before. Every number
// is listed, so the table itself is settled.
inline std::string GluedFont() {
  constexpr int kPages = 8;
  const int font = PageObject(kPages);
  std::vector<std::string> objects = Objects(kPages);
  File file("glued font");
  file.AddAll(objects);
  const size_t first = file.EndWithTable(file.offsets, font);
  file.out.pop_back();
  objects[static_cast<size_t>(PageObject(2)) - 1] =
      "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << "
      "/Font << /F0 999 0 R /F1 " +
      std::to_string(font) + " 0 R >> >> /Contents " +
      std::to_string(ContentObject(2)) + " 0 R >>";
  file.offsets.clear();
  file.Add(font, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>");
  file.Add(PageObject(2), objects[static_cast<size_t>(PageObject(2)) - 1]);
  const size_t second = file.EndWithTable(file.offsets, font + 1, first);
  file.offsets.clear();
  for (int number = 1; number <= ContentObject(2); ++number) {
    file.Add(number, objects[static_cast<size_t>(number) - 1]);
  }
  file.EndWithTable(file.offsets, font + 1, second);
  return file.out;
}

// A stream whose /Length is -1 stays marked as being read, without a word,
// once anything has asked for it: page 5 does so when it is loaded. Page 0
// draws from the same stream, and the catalog names it as the metadata.
inline std::string StuckStream() {
  constexpr int kPages = 8;
  const int stream = PageObject(kPages);
  std::vector<std::string> objects = Objects(kPages);
  const std::string reference = std::to_string(stream) + " 0 R";
  objects[0] = "<< /Type /Catalog /Pages 2 0 R /Metadata " + reference + " >>";
  objects[static_cast<size_t>(PageObject(0)) - 1] = Page(0, stream);
  objects[static_cast<size_t>(PageObject(5)) - 1] =
      Page(5, ContentObject(5), "/PieceInfo " + reference);
  objects.push_back("<< /Length -1 >>\nstream\n\nendstream");
  File file("stuck stream");
  file.AddAll(objects);
  file.EndWithTable(file.offsets, stream + 1);
  return file.out;
}

// The newer section starts at 1 and holds the free entry of object 0, which
// poppler forgives by moving it: object 1, page 0's content, is then free
// until the older section is read, which takes page 5. A second copy of the
// content draws "Leftover".
inline std::string MovedEntry() {
  constexpr int kPages = 8;
  std::vector<std::string> objects = Objects(kPages);
  const int catalog = PageObject(kPages);
  objects.push_back(objects[0]);
  objects[0] = Content("Page0");
  objects[static_cast<size_t>(PageObject(0)) - 1] = Page(0, 1);
  File file("moved entry");
  file.AddAll(objects);
  const std::string root = "/Size " + std::to_string(catalog + 1) + " /Root " +
                           std::to_string(catalog) + " 0 R";
  const auto table = [&file](const std::map<int, size_t>& entries) {
    std::string out;
    for (const auto& [number, offset] : entries) {
      std::array<char, 32> line{};
      std::snprintf(line.data(), line.size(), "%010zu 00000 n \n", offset);
      out += std::to_string(number) + " 1\n" + line.data();
    }
    return out;
  };
  const size_t first = file.out.size();
  file.out += "xref\n0 1\n0000000000 65535 f \n" + table(file.offsets) +
              "trailer\n<< " + root + " >>\n";
  std::map<int, size_t> listed = file.offsets;
  listed.erase(1);
  listed.erase(PageObject(5));
  file.Add(1, Content("Leftover"));
  const size_t second = file.out.size();
  file.out += "xref\n1 1\n0000000000 65535 f \n" + table(listed) +
              "trailer\n<< " + root + " /Prev " + std::to_string(first) +
              " >>\nstartxref\n" + std::to_string(second) + "\n%%EOF\n";
  return file.out;
}

// The catalog names an object that is not there, as the entry given. poppler
// looks for it when it reads the outline or the attachments, before any page,
// and rebuilds the table, by a scan that also finds what the table leaves
// out: a content stream of page 2 that draws "Leftover", and a page 5 of
// another size.
inline std::string DanglingCatalog(const std::string& entry) {
  constexpr int kPages = 8;
  std::vector<std::string> objects = Objects(kPages);
  objects[0] = "<< /Type /Catalog /Pages 2 0 R " + entry + " >>";
  File file("dangling " + entry);
  file.AddAll(objects);
  const std::map<int, size_t> entries = file.offsets;
  file.Add(ContentObject(2), Content("Leftover"));
  std::string page = objects[static_cast<size_t>(PageObject(5)) - 1];
  page.replace(page.find("612 792"), 7, "300 400");
  file.Add(PageObject(5), page);
  file.EndWithTable(entries, 60);
  return file.out;
}

// The entry of the page tree's root is off, so counting the pages, the first
// read of all, rebuilds the table. The rest is sound.
inline std::string MisplacedPageTree() {
  File file("misplaced page tree");
  file.AddAll(Objects(8));
  std::map<int, size_t> entries = file.offsets;
  entries[2] += 9;
  file.EndWithTable(entries, PageObject(8));
  return file.out;
}

}  // namespace page_inventory_files
