#include "BookMetadataCache.h"

#include <BufferedFile.h>
#include <Logging.h>
#include <Serialization.h>
#include <Utf8.h>
#include <ZipFile.h>

#include <deque>
#include <mutex>
#include <optional>
#include <utility>

#include "FsHelpers.h"

#ifdef CROSSPOINT_BOOKBIN_PSRAM
#include <esp_heap_caps.h>

namespace serialization {
// Cursor over the whole-file PSRAM mirror of book.bin, shaped like HalFile /
// BufferedFileReader so the entry decoders below run over it unchanged -- the
// only seam the mirror needs is the reader type handed to them.
// Every access is clamped to the mirror: a short/corrupt mirror must degrade to
// truncated reads (empty strings), never an out-of-bounds walk.
class BookBinMirrorReader {
 public:
  BookBinMirrorReader(const uint8_t* base, const size_t size) : base(base), size(size) {}

  size_t read(void* dst, const size_t len) {
    const size_t n = std::min(len, remaining());
    memcpy(dst, base + pos, n);
    pos += n;
    return n;
  }
  size_t remaining() const { return pos < size ? size - pos : 0; }
  bool seek(const size_t target) {
    if (target > size) return false;
    pos = target;
    return true;
  }

 private:
  const uint8_t* base;
  size_t size;
  size_t pos = 0;
};

// serialization:: overloads mirroring the HalFile ones in Serialization.h. These
// must precede the entry decoders in the anonymous namespace below:
// readSpineEntryFrom/readTocEntryFrom call serialization::readString by qualified
// name, which is not subject to ADL, so the overload set is fixed at the point
// where those templates are defined rather than where they are instantiated.
template <typename T>
void readPod(BookBinMirrorReader& in, T& value) {
  in.read(&value, sizeof(T));
}

inline void readString(BookBinMirrorReader& in, std::string& s) {
  uint32_t len = 0;
  readPod(in, len);
  // Clamp before resize(): a garbage length out of a corrupt mirror would
  // otherwise ask for a multi-MB allocation, where the file path is bounded by
  // what the file can actually supply.
  const size_t n = std::min(static_cast<size_t>(len), in.remaining());
  s.resize(n);
  if (n > 0) {
    in.read(&s[0], n);
  }
}
}  // namespace serialization
#endif  // CROSSPOINT_BOOKBIN_PSRAM

namespace {
// Single source of truth lives in the header, so an out-of-class caller can ask
// whether an existing book.bin is the version this build accepts.
constexpr uint8_t BOOK_CACHE_VERSION = BookMetadataCache::CACHE_VERSION;
constexpr char bookBinFile[] = "/book.bin";
constexpr char tmpSpineBinFile[] = "/spine.bin.tmp";
constexpr char tmpTocBinFile[] = "/toc.bin.tmp";
// Buffer size for the buildBookBin streams. 3 buffers x 4KB, transient (freed on
// return); 4KB = 8 SD sectors per transfer, enough to stop the sector-cache thrash.
constexpr size_t BUILD_IO_BUFFER_SIZE = 4096;
// The render task and the main loop both ask for sizes.
std::mutex sizeWindowLock;

// Entry (de)serializers, templated so they run over HalFile and the Buffered*
// wrappers alike (two instantiations each -- a few hundred bytes of flash, in
// exchange for the build path streaming at SD speed instead of per-pod).
template <typename F>
uint32_t writeSpineEntryTo(F& file, const BookMetadataCache::SpineEntry& entry) {
  const uint32_t pos = file.position();
  serialization::writeString(file, entry.href);
  serialization::writePod(file, entry.cumulativeSize);
  serialization::writePod(file, entry.tocIndex);
  return pos;
}

template <typename F>
uint32_t writeTocEntryTo(F& file, const BookMetadataCache::TocEntry& entry) {
  const uint32_t pos = file.position();
  serialization::writeString(file, entry.title);
  serialization::writeString(file, entry.href);
  serialization::writeString(file, entry.anchor);
  serialization::writePod(file, entry.level);
  serialization::writePod(file, entry.spineIndex);
  return pos;
}

template <typename F>
BookMetadataCache::SpineEntry readSpineEntryFrom(F& file) {
  BookMetadataCache::SpineEntry entry;
  serialization::readString(file, entry.href);
  serialization::readPod(file, entry.cumulativeSize);
  serialization::readPod(file, entry.tocIndex);
  return entry;
}

template <typename F>
BookMetadataCache::TocEntry readTocEntryFrom(F& file) {
  BookMetadataCache::TocEntry entry;
  serialization::readString(file, entry.title);
  serialization::readString(file, entry.href);
  serialization::readString(file, entry.anchor);
  serialization::readPod(file, entry.level);
  serialization::readPod(file, entry.spineIndex);
  return entry;
}
}  // namespace

/* ============= WRITING / BUILDING FUNCTIONS ================ */

bool BookMetadataCache::beginWrite() {
  buildMode = true;
  spineCount = 0;
  tocCount = 0;
  LOG_DBG("BMC", "Entering write mode");
  return true;
}

bool BookMetadataCache::beginContentOpfPass() {
  LOG_DBG("BMC", "Beginning content opf pass");

  // Open spine file for writing
  if (!Storage.openFileForWrite("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    return false;
  }
  // Wrapper OOM is fine: createSpineEntry falls back to unbuffered writes.
  passOut = makeUniqueNoThrow<serialization::BufferedFileWriter>(spineFile, BUILD_IO_BUFFER_SIZE);
  return true;
}

bool BookMetadataCache::endContentOpfPass() {
  const bool flushed = !passOut || passOut->flush();
  passOut.reset();
  // Explicit close() required: member variable persists beyond function scope
  spineFile.close();
  if (!flushed) {
    LOG_ERR("BMC", "Failed writing spine tmp file");
  }
  return flushed;
}

bool BookMetadataCache::beginTocPass() {
  LOG_DBG("BMC", "Beginning toc pass");

  if (!Storage.openFileForRead("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    return false;
  }
  if (!Storage.openFileForWrite("BMC", cachePath + tmpTocBinFile, tocFile)) {
    // Explicit close() required: member variable persists beyond function scope
    spineFile.close();
    return false;
  }

  spineHrefIndex.reset();
  if (spineCount >= LARGE_SPINE_THRESHOLD) {
    spineHrefIndex = makeUniqueNoThrow<std::deque<SpineHrefIndexEntry>>();
    if (!spineHrefIndex) {
      // createTocEntry then scans the spine file for every TOC entry.
      LOG_ERR("BMC", "Failed to allocate %u B spine href index; scanning %d spine items per TOC entry",
              static_cast<unsigned>(sizeof(std::deque<SpineHrefIndexEntry>)), spineCount);
    }
  }
  if (spineHrefIndex) {
    spineHrefIndex->resize(spineCount);
    spineFile.seek(0);
    for (int i = 0; i < spineCount; i++) {
      auto entry = readSpineEntry(spineFile);
      SpineHrefIndexEntry idx;
      idx.hrefHash = fnvHash64(entry.href);
      idx.hrefLen = static_cast<uint16_t>(entry.href.size());
      idx.spineIndex = static_cast<int16_t>(i);
      (*spineHrefIndex)[i] = idx;
    }
    std::sort(spineHrefIndex->begin(), spineHrefIndex->end(),
              [](const SpineHrefIndexEntry& a, const SpineHrefIndexEntry& b) {
                return a.hrefHash < b.hrefHash || (a.hrefHash == b.hrefHash && a.hrefLen < b.hrefLen);
              });
    spineFile.seek(0);
    LOG_DBG("BMC", "Using fast index for %d spine items", spineCount);
  }

  // Wrapper OOM is fine: createTocEntry falls back to unbuffered writes.
  passOut = makeUniqueNoThrow<serialization::BufferedFileWriter>(tocFile, BUILD_IO_BUFFER_SIZE);
  return true;
}

bool BookMetadataCache::endTocPass() {
  const bool flushed = !passOut || passOut->flush();
  passOut.reset();
  if (!flushed) {
    LOG_ERR("BMC", "Failed writing toc tmp file");
  }
  // Explicit close() required: member variables persist beyond function scope
  tocFile.close();
  spineFile.close();

  spineHrefIndex.reset();

  return flushed;
}

bool BookMetadataCache::endWrite() {
  if (!buildMode) {
    LOG_DBG("BMC", "endWrite called but not in build mode");
    return false;
  }

  buildMode = false;
  LOG_DBG("BMC", "Wrote %d spine, %d TOC entries", spineCount, tocCount);
  return true;
}

bool BookMetadataCache::buildBookBin(const std::string& epubPath, const BookMetadata& metadata) {
#ifdef CROSSPOINT_BOOKBIN_PSRAM
  // book.bin is about to be rewritten, so any mirror of it is stale. (In practice
  // the build always runs on a freshly constructed cache that was never loaded;
  // this keeps the invariant local to the one function that invalidates the file.)
  releaseMirror();
#endif
  // Open all three files, writing to meta, reading from spine and toc
  if (!Storage.openFileForWrite("BMC", cachePath + bookBinFile, bookFile)) {
    return false;
  }

  if (!Storage.openFileForRead("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    // Explicit close() required: member variable persists beyond function scope
    bookFile.close();
    return false;
  }

  if (!Storage.openFileForRead("BMC", cachePath + tmpTocBinFile, tocFile)) {
    // Explicit close() required: member variables persist beyond function scope
    bookFile.close();
    spineFile.close();
    return false;
  }

  // Buffered streams for the whole build: every access below is sequential per
  // file, but interleaved ACROSS files, which thrashes SdFat's single shared
  // sector cache when unbuffered (one 512B SD transaction per 4-byte pod --
  // measured 31s for a 1,732-spine omnibus). Three 4KB buffers, freed on return.
  serialization::BufferedFileWriter bookOut(bookFile, BUILD_IO_BUFFER_SIZE);
  serialization::BufferedFileReader spineIn(spineFile, BUILD_IO_BUFFER_SIZE);
  serialization::BufferedFileReader tocIn(tocFile, BUILD_IO_BUFFER_SIZE);

  constexpr uint32_t headerASize =
      sizeof(BOOK_CACHE_VERSION) + /* LUT Offset */ sizeof(uint32_t) + sizeof(spineCount) + sizeof(tocCount);
  const uint32_t metadataSize = metadata.title.size() + metadata.author.size() + metadata.language.size() +
                                metadata.coverItemHref.size() + metadata.textReferenceHref.size() +
                                sizeof(uint32_t) * 5;
  const uint32_t lutSize = sizeof(uint32_t) * spineCount + sizeof(uint32_t) * tocCount;
  const uint32_t lutOffset = headerASize + metadataSize;

  // Header A
  serialization::writePod(bookOut, BOOK_CACHE_VERSION);
  serialization::writePod(bookOut, lutOffset);
  serialization::writePod(bookOut, spineCount);
  serialization::writePod(bookOut, tocCount);
  // Metadata
  serialization::writeString(bookOut, metadata.title);
  serialization::writeString(bookOut, metadata.author);
  serialization::writeString(bookOut, metadata.language);
  serialization::writeString(bookOut, metadata.coverItemHref);
  serialization::writeString(bookOut, metadata.textReferenceHref);

  // Loop through spine entries, writing LUT positions
  spineIn.seek(0);
  for (int i = 0; i < spineCount; i++) {
    const uint32_t pos = spineIn.position();
    readSpineEntryFrom(spineIn);
    serialization::writePod(bookOut, pos + lutOffset + lutSize);
  }
  // Total size of the spine tmp file: entries land in book.bin after the toc LUT
  // and the full spine block, so toc LUT positions are offset by it.
  const auto spineBytes = static_cast<uint32_t>(spineIn.position());

  // Loop through toc entries, writing LUT positions
  tocIn.seek(0);
  for (int i = 0; i < tocCount; i++) {
    const uint32_t pos = tocIn.position();
    readTocEntryFrom(tocIn);
    serialization::writePod(bookOut, pos + lutOffset + lutSize + spineBytes);
  }

  // LUTs complete
  // Loop through spines from spine file matching up TOC indexes, calculating cumulative size and writing to book.bin

  // Build spineIndex->tocIndex mapping in one pass (O(n) instead of O(n*m))
  std::deque<int16_t> spineToTocIndex(spineCount, -1);
  tocIn.seek(0);
  for (int j = 0; j < tocCount; j++) {
    auto tocEntry = readTocEntryFrom(tocIn);
    if (tocEntry.spineIndex >= 0 && tocEntry.spineIndex < spineCount) {
      if (spineToTocIndex[tocEntry.spineIndex] == -1) {
        spineToTocIndex[tocEntry.spineIndex] = static_cast<int16_t>(j);
      }
    }
  }

  const bool isZip = !FsHelpers::hasTxtExtension(epubPath) && !FsHelpers::hasMarkdownExtension(epubPath);
  ZipFile zip(epubPath);
  std::optional<std::deque<uint32_t>> spineSizes;
  size_t rawSize = 0;
  if (isZip) {
    // Pre-open zip file to speed up size calculations
    if (!zip.open()) {
      LOG_ERR("BMC", "Could not open EPUB zip for size calculations");
      // Explicit close() required: member variables persist beyond function scope
      bookFile.close();
      spineFile.close();
      tocFile.close();
      return false;
    }
    // NOTE: We intentionally skip calling loadAllFileStatSlims() here.
    // For large EPUBs (2000+ chapters), pre-loading all ZIP central directory entries
    // into memory causes OOM crashes on ESP32-C3's limited ~380KB RAM.
    // Instead, for large books we use a batch lookup that scans the ZIP central
    // directory once per chunk and matches against spine targets using hash comparison.
    // This is O(n*log(m)) instead of O(n*m) while avoiding memory exhaustion.
    // See: https://github.com/crosspoint-reader/crosspoint-reader/issues/134

    if (spineCount >= LARGE_SPINE_THRESHOLD) {
      LOG_DBG("BMC", "Using batch size lookup for %d spine items", spineCount);

      std::deque<ZipFile::SizeTarget> targets;
      spineSizes.emplace(spineCount, 0);
      int matched = 0;

      spineIn.seek(0);
      for (int i = 0; i < spineCount; i++) {
        auto entry = readSpineEntryFrom(spineIn);
        std::string path = FsHelpers::normalisePath(entry.href);

        ZipFile::SizeTarget t;
        t.hash = ZipFile::fnvHash64(path.c_str(), path.size());
        t.len = static_cast<uint16_t>(path.size());
        t.index = static_cast<uint16_t>(i);
        targets.push_back(t);
        // Targets take 16 B per spine item, so look sizes up 2,048 items at a time.
        if (targets.size() < 2048 && i + 1 < spineCount) continue;

        std::sort(targets.begin(), targets.end(), [](const ZipFile::SizeTarget& a, const ZipFile::SizeTarget& b) {
          return a.hash < b.hash || (a.hash == b.hash && a.len < b.len);
        });
        matched += zip.fillUncompressedSizes(targets, *spineSizes);
        targets.clear();
      }
      LOG_DBG("BMC", "Batch lookup matched %d/%d spine items", matched, spineCount);
    }
  } else {
    HalFile rawFile;
    if (Storage.openFileForRead("BMC", epubPath, rawFile)) {
      rawSize = rawFile.size();
    }
  }

  uint32_t cumSize = 0;
  spineIn.seek(0);
  int lastSpineTocIndex = -1;
  for (int i = 0; i < spineCount; i++) {
    auto spineEntry = readSpineEntryFrom(spineIn);
    spineEntry.tocIndex = spineToTocIndex[i];
    if (spineEntry.tocIndex == -1) {
      if (isZip) {
        LOG_DBG("BMC", "Warning: Could not find TOC entry for spine item %d: %s, using title from last section", i,
                spineEntry.href.c_str());
      }
      spineEntry.tocIndex = lastSpineTocIndex;
    }
    lastSpineTocIndex = spineEntry.tocIndex;

    size_t itemSize = rawSize;
    if (isZip) {
      itemSize = spineSizes ? (*spineSizes)[i] : 0;
      if (itemSize == 0) {
        const std::string path = FsHelpers::normalisePath(spineEntry.href);
        if (!zip.getInflatedFileSize(path.c_str(), &itemSize)) {
          LOG_ERR("BMC", "Warning: Could not get size for spine item: %s", path.c_str());
        }
      }
    }

    cumSize += itemSize;
    spineEntry.cumulativeSize = cumSize;
    writeSpineEntryTo(bookOut, spineEntry);
  }
  spineSizes.reset();
  if (isZip) zip.close();

  // Loop through toc entries from toc file writing to book.bin
  tocIn.seek(0);
  for (int i = 0; i < tocCount; i++) {
    auto tocEntry = readTocEntryFrom(tocIn);
    writeTocEntryTo(bookOut, tocEntry);
  }

  const bool written = bookOut.flush();

  // Explicit close() required: member variables persist beyond function scope
  bookFile.close();
  spineFile.close();
  tocFile.close();

  if (!written) {
    // A short write (card full/removed) would leave a truncated book.bin that
    // still passes the version check on load; remove it so the next open rebuilds.
    LOG_ERR("BMC", "Failed writing book.bin, removing truncated file");
    Storage.remove((cachePath + bookBinFile).c_str());
    return false;
  }

  LOG_DBG("BMC", "Successfully built book.bin");
  return true;
}

bool BookMetadataCache::cleanupTmpFiles() const {
  const auto spineBinFile = cachePath + tmpSpineBinFile;
  if (Storage.exists(spineBinFile.c_str())) {
    Storage.remove(spineBinFile.c_str());
  }
  const auto tocBinFile = cachePath + tmpTocBinFile;
  if (Storage.exists(tocBinFile.c_str())) {
    Storage.remove(tocBinFile.c_str());
  }
  return true;
}

uint32_t BookMetadataCache::writeSpineEntry(HalFile& file, const SpineEntry& entry) const {
  return writeSpineEntryTo(file, entry);
}

uint32_t BookMetadataCache::writeTocEntry(HalFile& file, const TocEntry& entry) const {
  return writeTocEntryTo(file, entry);
}

// Note: for the LUT to be accurate, this **MUST** be called for all spine items before `addTocEntry` is ever called
// this is because in this function we're marking positions of the items
void BookMetadataCache::createSpineEntry(const std::string& href) {
  if (!buildMode || !spineFile) {
    LOG_DBG("BMC", "createSpineEntry called but not in build mode");
    return;
  }

  const SpineEntry entry(href, 0, -1);
  if (passOut) {
    writeSpineEntryTo(*passOut, entry);
  } else {
    writeSpineEntry(spineFile, entry);
  }
  spineCount++;
}

void BookMetadataCache::createTocEntry(const std::string& title, const std::string& href, const std::string& anchor,
                                       const uint8_t level) {
  if (!buildMode || !tocFile || !spineFile) {
    LOG_DBG("BMC", "createTocEntry called but not in build mode");
    return;
  }

  int16_t spineIndex = -1;

  if (spineHrefIndex) {
    uint64_t targetHash = fnvHash64(href);
    uint16_t targetLen = static_cast<uint16_t>(href.size());

    auto it =
        std::lower_bound(spineHrefIndex->begin(), spineHrefIndex->end(), SpineHrefIndexEntry{targetHash, targetLen, 0},
                         [](const SpineHrefIndexEntry& a, const SpineHrefIndexEntry& b) {
                           return a.hrefHash < b.hrefHash || (a.hrefHash == b.hrefHash && a.hrefLen < b.hrefLen);
                         });

    while (it != spineHrefIndex->end() && it->hrefHash == targetHash && it->hrefLen == targetLen) {
      spineIndex = it->spineIndex;
      break;
    }

    if (spineIndex == -1) {
      LOG_DBG("BMC", "createTocEntry: Could not find spine item for TOC href %s", href.c_str());
    }
  } else {
    spineFile.seek(0);
    for (int i = 0; i < spineCount; i++) {
      auto spineEntry = readSpineEntry(spineFile);
      if (spineEntry.href == href) {
        spineIndex = static_cast<int16_t>(i);
        break;
      }
    }
    if (spineIndex == -1) {
      LOG_DBG("BMC", "createTocEntry: Could not find spine item for TOC href %s", href.c_str());
    }
  }

  // Tools that pre-hyphenate a book (Calibre's "Insert soft hyphens") also add U+00AD to the
  // nav document's titles. A title is drawn as stored, and the fonts draw U+00AD as a hyphen.
  // Removed before composing, so a base letter and its mark on either side of one still combine.
  std::string storedTitle = title;
  for (size_t pos = 0; (pos = storedTitle.find("\xC2\xAD", pos)) != std::string::npos;) storedTitle.erase(pos, 2);
  // Compose the title to NFC at index time so the cache stores precomposed glyphs;
  // device fonts have no combining-mark positioning, so NFD titles render broken.
  storedTitle = utf8ComposeNfc(storedTitle);
  const TocEntry entry(std::move(storedTitle), href, anchor, level, spineIndex);
  if (passOut) {
    writeTocEntryTo(*passOut, entry);
  } else {
    writeTocEntry(tocFile, entry);
  }
  tocCount++;
}

/* ============= READING / LOADING FUNCTIONS ================ */

bool BookMetadataCache::load() {
  loaded = false;
#ifdef CROSSPOINT_BOOKBIN_PSRAM
  // A second load() on the same object (re-open after a rebuild) must not serve
  // the previous file's bytes, and must be allowed to mirror the new one.
  releaseMirror();
  mirrorLoadAttempted = false;
#endif
  if (!Storage.openFileForRead("BMC", cachePath + bookBinFile, bookFile)) {
    return false;
  }

  const auto rejectCache = [&] {
    // Explicit close() required: member variable persists beyond function scope
    bookFile.close();
    return false;
  };
  uint8_t version = 0;
  if (!serialization::tryReadPod(bookFile, version) || version != BOOK_CACHE_VERSION) {
    LOG_DBG("BMC", "Cache version mismatch: expected %d, got %d", BOOK_CACHE_VERSION, version);
    return rejectCache();
  }

  if (!serialization::tryReadPod(bookFile, lutOffset) || !serialization::tryReadPod(bookFile, spineCount) ||
      !serialization::tryReadPod(bookFile, tocCount) ||
      !serialization::tryReadString(bookFile, coreMetadata.title, lutOffset) ||
      !serialization::tryReadString(bookFile, coreMetadata.author, lutOffset) ||
      !serialization::tryReadString(bookFile, coreMetadata.language, lutOffset) ||
      !serialization::tryReadString(bookFile, coreMetadata.coverItemHref, lutOffset) ||
      !serialization::tryReadString(bookFile, coreMetadata.textReferenceHref, lutOffset) ||
      bookFile.position() != lutOffset) {
    return rejectCache();
  }

  // Spine entries follow the LUTs in index order; keep every SIZE_WINDOW-th cumulative size.
  const size_t fileSize = bookFile.size();
  const uint32_t lutSize = (static_cast<uint32_t>(spineCount) + tocCount) * sizeof(uint32_t);
  if (lutOffset > fileSize || lutSize > fileSize - lutOffset || !bookFile.seek(lutOffset + lutSize)) {
    return rejectCache();
  }
  windowStarts.clear();
  bookSize = 0;
  windowFirst = -1;
  windowStarts.reserve((spineCount + SIZE_WINDOW - 1) / SIZE_WINDOW);
  for (uint16_t i = 0; i < spineCount; i++) {
    if (i % SIZE_WINDOW == 0) windowStarts.push_back(bookSize);
    uint32_t hrefLen;
    int16_t tocIndex;
    if (!serialization::tryReadPod(bookFile, hrefLen) || hrefLen > fileSize - bookFile.position() ||
        !bookFile.seekCur(hrefLen) || !serialization::tryReadPod(bookFile, bookSize) ||
        !serialization::tryReadPod(bookFile, tocIndex)) {
      return rejectCache();
    }
  }

  loaded = true;
  LOG_DBG("BMC", "Loaded cache data: %d spine, %d TOC entries", spineCount, tocCount);
  return true;
}

uint32_t BookMetadataCache::getCumulativeSize(const int index) const {
  if (!loaded || index < 0 || index >= spineCount) {
    return 0;
  }
  // Window edges come from RAM, so a page at a window's first item does not read the one before.
  if (index == spineCount - 1) return bookSize;
  const int first = index / SIZE_WINDOW * SIZE_WINDOW;
  if (index - first == SIZE_WINDOW - 1) return windowStarts[index / SIZE_WINDOW + 1];
  std::lock_guard<std::mutex> lock(sizeWindowLock);
  // A failed read answers the total before the window.
  if (windowFirst != first && !fillWindow(first)) return windowStarts[index / SIZE_WINDOW];
  return window[index - first];
}

bool BookMetadataCache::fillWindow(const int first) const {
  windowFirst = -1;
  // Own handle: getSpineEntry() moves bookFile.
  HalFile file;
  uint32_t pos = 0;
  const auto u32 = [&file](uint32_t& v) { return file.read(&v, sizeof(v)) == static_cast<int>(sizeof(v)); };
  bool ok = Storage.openFileForRead("BMC", cachePath + bookBinFile, file) &&
            file.seek(lutOffset + sizeof(uint32_t) * first) && u32(pos) && file.seek(pos);
  // Spine entry: href length, href, cumulative size, TOC index.
  for (int i = 0; ok && i < SIZE_WINDOW && first + i < spineCount; i++) {
    uint32_t hrefLen = 0;
    ok = u32(hrefLen) && file.seek(file.position() + hrefLen) && u32(window[i]) &&
         file.seek(file.position() + sizeof(int16_t));
  }
  if (ok) windowFirst = first;
  return ok;
}

int BookMetadataCache::getSpineIndexForSize(const uint32_t size) const {
  if (!loaded || spineCount == 0 || size > bookSize) return -1;
  // windowStarts[w] is the total through item w * SIZE_WINDOW - 1, so the answer lies in the window
  // before the first start that reaches `size`. Its last total comes from RAM and always reaches it.
  const auto next = std::lower_bound(windowStarts.begin() + 1, windowStarts.end(), size);
  const int first = static_cast<int>(next - windowStarts.begin() - 1) * SIZE_WINDOW;
  const int last = std::min<int>(spineCount, first + SIZE_WINDOW) - 1;
  std::lock_guard<std::mutex> lock(sizeWindowLock);
  // One refill attempt; on failure every total in the window falls back below `size`, as before.
  if (windowFirst != first && !fillWindow(first)) return last;
  for (int i = first; i < last; i++) {
    if (window[i - first] >= size) return i;
  }
  return last;
}

#ifdef CROSSPOINT_BOOKBIN_PSRAM
// Mirror the finalized book.bin into PSRAM so spine/TOC lookups become memory
// reads. Today each getSpineEntry/getTocEntry below costs two SD seeks plus the
// entry read: the status-bar chapter title pays one on EVERY page render (via
// Epub::getTocIndexForSpineIndex + getTocItem), and Epub::resolveHrefToSpineIndex
// (footnote and TOC href resolution) pays an O(n) scan of the whole spine. The
// file is small -- a few KB to ~200KB on a 1,732-spine omnibus -- and, once
// written, immutable for the life of the cache: buildBookBin is the only thing
// that replaces it, and every rewrite is followed by a fresh BookMetadataCache +
// load().
//
// Silent fallback: an oversized file or a failed allocation simply leaves
// mirror == nullptr, and every read stays on bookFile exactly as before.
//
// Filled lazily, on the first spine/TOC lookup, NOT from load(): Epub::load()
// also runs for cover-thumbnail generation and for metadata probes (title,
// author, language -- all read straight out of the header), and those never call
// a getter. Mirroring in load() made every one of them pay a whole-file PSRAM
// alloc + read + free for a mirror nothing would read.
void BookMetadataCache::ensureMirror() {
  if (mirrorLoadAttempted) return;
  mirrorLoadAttempted = true;  // one attempt per load(), success or not
  loadMirror();
}

void BookMetadataCache::loadMirror() {
  releaseMirror();
  const size_t size = bookFile.size();
  if (size == 0) return;
  if (size > MAX_MIRROR_BYTES) {
    LOG_DBG("BMC", "book.bin is %u bytes, past the mirror cap; serving from SD", static_cast<unsigned>(size));
    return;
  }
  auto* buf = static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!buf) {
    LOG_DBG("BMC", "No PSRAM for a %u-byte book.bin mirror; serving from SD", static_cast<unsigned>(size));
    return;
  }

  // The Epub hands this one bookFile handle to every consumer, so borrow it and
  // put the cursor back: the fallback path and any future writer must see the
  // handle exactly as the caller left it.
  const size_t resume = bookFile.position();
  size_t got = 0;
  if (bookFile.seek(0)) {
    while (got < size) {
      const int n = bookFile.read(buf + got, size - got);
      if (n <= 0) break;
      got += static_cast<size_t>(n);
    }
  }
  bookFile.seek(resume);

  if (got != size) {
    heap_caps_free(buf);
    LOG_ERR("BMC", "Short read mirroring book.bin (%u/%u); serving from SD", static_cast<unsigned>(got),
            static_cast<unsigned>(size));
    return;
  }
  mirror = buf;
  mirrorSize = static_cast<uint32_t>(size);
  LOG_DBG("BMC", "Mirrored book.bin (%u bytes) into PSRAM", static_cast<unsigned>(mirrorSize));
}

void BookMetadataCache::releaseMirror() {
  if (!mirror) return;
  heap_caps_free(mirror);
  mirror = nullptr;
  mirrorSize = 0;
}
#endif  // CROSSPOINT_BOOKBIN_PSRAM

BookMetadataCache::SpineEntry BookMetadataCache::getSpineEntry(const int index) {
  if (!loaded) {
    LOG_ERR("BMC", "getSpineEntry called but cache not loaded");
    return {};
  }

  if (index < 0 || index >= static_cast<int>(spineCount)) {
    LOG_ERR("BMC", "getSpineEntry index %d out of range", index);
    return {};
  }

#ifdef CROSSPOINT_BOOKBIN_PSRAM
  // Same LUT walk, served from the mirror. This getter (with getTocEntry below)
  // is the only place book.bin is seeked in read mode after load(), so it is the
  // whole seam -- and the only pair of callers that make a mirror worth filling,
  // hence the lazy fill here rather than in load(). Both branches decode through
  // the same readSpineEntryFrom template, so the entry format keeps exactly one
  // implementation.
  ensureMirror();
  if (mirror) {
    serialization::BookBinMirrorReader in(mirror, mirrorSize);
    // A refused seek means the target is past the mirror (short or corrupt
    // file). Decoding from wherever the cursor happens to sit would return a
    // well-formed entry for the wrong spine item; give up instead.
    if (!in.seek(lutOffset + sizeof(uint32_t) * index)) return {};
    uint32_t spineEntryPos = 0;
    serialization::readPod(in, spineEntryPos);
    if (!in.seek(spineEntryPos)) return {};
    return readSpineEntryFrom(in);
  }
#endif

  // Seek to spine LUT item, read from LUT and get out data
  bookFile.seek(lutOffset + sizeof(uint32_t) * index);
  uint32_t spineEntryPos;
  serialization::readPod(bookFile, spineEntryPos);
  bookFile.seek(spineEntryPos);
  return readSpineEntry(bookFile);
}

BookMetadataCache::TocEntry BookMetadataCache::getTocEntry(const int index) {
  if (!loaded) {
    LOG_ERR("BMC", "getTocEntry called but cache not loaded");
    return {};
  }

  if (index < 0 || index >= static_cast<int>(tocCount)) {
    LOG_ERR("BMC", "getTocEntry index %d out of range", index);
    return {};
  }

#ifdef CROSSPOINT_BOOKBIN_PSRAM
  // Same lazy fill and same out-of-bounds handling as getSpineEntry above.
  ensureMirror();
  if (mirror) {
    serialization::BookBinMirrorReader in(mirror, mirrorSize);
    if (!in.seek(lutOffset + sizeof(uint32_t) * spineCount + sizeof(uint32_t) * index)) return {};
    uint32_t tocEntryPos = 0;
    serialization::readPod(in, tocEntryPos);
    if (!in.seek(tocEntryPos)) return {};
    return readTocEntryFrom(in);
  }
#endif

  // Seek to TOC LUT item, read from LUT and get out data
  bookFile.seek(lutOffset + sizeof(uint32_t) * spineCount + sizeof(uint32_t) * index);
  uint32_t tocEntryPos;
  serialization::readPod(bookFile, tocEntryPos);
  bookFile.seek(tocEntryPos);
  return readTocEntry(bookFile);
}

BookMetadataCache::SpineEntry BookMetadataCache::readSpineEntry(HalFile& file) const {
  return readSpineEntryFrom(file);
}

BookMetadataCache::TocEntry BookMetadataCache::readTocEntry(HalFile& file) const { return readTocEntryFrom(file); }
