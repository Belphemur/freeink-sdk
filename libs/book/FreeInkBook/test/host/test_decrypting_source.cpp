// Host tests for the DecryptingBookSource seam and the encrypted-manifest
// gate. Run with test/host/run.sh.

#include <BookCatalog.h>
#include <DecryptingBookSource.h>
#include <FreeInkBook.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int checksRun = 0;
int checksFailed = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    ++checksRun;                                                          \
    if (!(cond)) {                                                        \
      ++checksFailed;                                                     \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);         \
    }                                                                     \
  } while (0)

#define CHECK_EQ(a, b)                                                                  \
  do {                                                                                  \
    ++checksRun;                                                                        \
    const auto va = (a);                                                                \
    const auto vb = (b);                                                                \
    if (!(va == vb)) {                                                                  \
      ++checksFailed;                                                                   \
      std::printf("FAIL %s:%d  %s == %s  (%ld != %ld)\n", __FILE__, __LINE__, #a, #b,   \
                  static_cast<long>(va), static_cast<long>(vb));                        \
    }                                                                                   \
  } while (0)

using namespace freeink::book;

class RawSource : public BookSource {
 public:
  std::vector<uint8_t> bytes;
  bool fail = false;
  int calls = 0;

  bool load(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (f == nullptr) return false;
    std::fseek(f, 0, SEEK_END);
    bytes.resize(static_cast<size_t>(std::ftell(f)));
    std::rewind(f);
    const size_t got = std::fread(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    bytes.resize(got);
    return true;
  }

  int32_t readAt(uint64_t offset, void* dst, uint32_t len) override {
    ++calls;
    if (fail) return -1;
    if (offset >= bytes.size()) return 0;
    const size_t amount = len < bytes.size() - offset ? len : bytes.size() - offset;
    std::memcpy(dst, bytes.data() + offset, amount);
    return static_cast<int32_t>(amount);
  }

  uint64_t size() const override { return bytes.size(); }
};

struct XorCtx {
  uint8_t mask = 0xA5;
  bool fail = false;
  int calls = 0;
  uint64_t offsets[8] = {};
  uint32_t lens[8] = {};
};

bool xorDecrypt(void* opaque, uint64_t offset, uint32_t len, uint8_t* buf) {
  auto* ctx = static_cast<XorCtx*>(opaque);
  if (ctx->calls < 8) {
    ctx->offsets[ctx->calls] = offset;
    ctx->lens[ctx->calls] = len;
  }
  ++ctx->calls;
  if (ctx->fail) return false;
  for (uint32_t i = 0; i < len; ++i) buf[i] ^= static_cast<uint8_t>(ctx->mask + offset + i);
  return true;
}

bool identityDecrypt(void*, uint64_t, uint32_t, uint8_t*) { return true; }

class HostCacheStorage : public CacheStorage {
 public:
  explicit HostCacheStorage(const char* dir) : dir_(dir) {}

  bool exists(const char* name) override {
    FILE* f = std::fopen(path(name), "rb");
    if (f == nullptr) return false;
    std::fclose(f);
    return true;
  }
  bool remove(const char* name) override { return ::remove(path(name)) == 0; }
  int64_t fileSize(const char* name) override {
    FILE* f = std::fopen(path(name), "rb");
    if (f == nullptr) return -1;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fclose(f);
    return size;
  }
  int32_t readAt(const char* name, uint32_t offset, void* dst, uint32_t len) override {
    FILE* f = std::fopen(path(name), "rb");
    if (f == nullptr) return -1;
    std::fseek(f, static_cast<long>(offset), SEEK_SET);
    const size_t n = std::fread(dst, 1, len, f);
    std::fclose(f);
    return static_cast<int32_t>(n);
  }
  bool beginWrite(const char* name) override {
    write_ = std::fopen(path(name), "wb");
    return write_ != nullptr;
  }
  bool write(const void* data, uint32_t len) override {
    return write_ != nullptr && std::fwrite(data, 1, len, write_) == len;
  }
  bool endWrite() override {
    if (write_ == nullptr) return false;
    const bool ok = std::fclose(write_) == 0;
    write_ = nullptr;
    return ok;
  }

 private:
  const char* path(const char* name) {
    std::snprintf(pathBuf_, sizeof(pathBuf_), "%s/%s", dir_, name);
    return pathBuf_;
  }
  const char* dir_;
  char pathBuf_[1024] = {};
  FILE* write_ = nullptr;
};

char fixturePath[1024];
const char* fixture(const char* dir, const char* name) {
  std::snprintf(fixturePath, sizeof(fixturePath), "%s/%s", dir, name);
  return fixturePath;
}

void testPassThrough(const char* fixtures) {
  RawSource raw;
  CHECK(raw.load(fixture(fixtures, "minimal.epub")));

  DecryptingBookSource plain(raw, nullptr);
  uint8_t a[64] = {};
  uint8_t b[64] = {};
  CHECK_EQ(plain.size(), raw.size());
  CHECK_EQ(plain.readAt(7, a, sizeof(a)), static_cast<int32_t>(sizeof(a)));
  CHECK_EQ(raw.readAt(7, b, sizeof(b)), static_cast<int32_t>(sizeof(b)));
  CHECK(std::memcmp(a, b, sizeof(a)) == 0);
  const int rawCalls = raw.calls;
  CHECK_EQ(plain.readAt(raw.size() - 3, a, sizeof(a)), 3);
  CHECK_EQ(raw.calls - rawCalls, 1);
}

void testDecryptWindows() {
  RawSource raw;
  for (uint32_t i = 0; i < 128; ++i) raw.bytes.push_back(static_cast<uint8_t>(i));
  XorCtx ctx;
  DecryptingBookSource source(raw, xorDecrypt, &ctx);

  uint8_t buf[32] = {};
  CHECK_EQ(source.readAt(0, buf, 16), 16);
  for (uint32_t i = 0; i < 16; ++i) CHECK_EQ(buf[i], static_cast<uint8_t>(i ^ (0xA5 + i)));
  CHECK_EQ(source.readAt(17, buf, 14), 14);
  for (uint32_t i = 0; i < 14; ++i) {
    CHECK_EQ(buf[i], static_cast<uint8_t>((17 + i) ^ (0xA5 + 17 + i)));
  }
  CHECK_EQ(source.readAt(64, buf, sizeof(buf)), 32);
  for (uint32_t i = 0; i < sizeof(buf); ++i) {
    CHECK_EQ(buf[i], static_cast<uint8_t>((64 + i) ^ (0xA5 + 64 + i)));
  }
  CHECK_EQ(ctx.calls, 3);
  CHECK_EQ(ctx.offsets[0], 0u);
  CHECK_EQ(ctx.lens[0], 16u);
  CHECK_EQ(ctx.offsets[1], 17u);
  CHECK_EQ(ctx.lens[1], 14u);
  CHECK_EQ(ctx.offsets[2], 64u);
  CHECK_EQ(ctx.lens[2], 32u);
  CHECK_EQ(source.size(), raw.size());

  const int beforeRawCalls = raw.calls;
  CHECK_EQ(source.readAt(128, buf, sizeof(buf)), 0);
  CHECK_EQ(raw.calls - beforeRawCalls, 1);
  CHECK_EQ(ctx.calls, 3);  // no callback for a short read of zero bytes

  ctx.fail = true;
  CHECK_EQ(source.readAt(0, buf, 16), -1);
  raw.fail = true;
  const int beforeFailedCalls = ctx.calls;
  CHECK_EQ(source.readAt(0, buf, 16), -1);
  CHECK_EQ(ctx.calls, beforeFailedCalls);  // raw I/O failure never reaches the callback
}

// Minimal AES-128 block decryptor for the host-only firmware stand-in. The
// SDK contains no crypto; the fixture is encrypted by openssl in run.sh and
// this callback mimics the firmware bridge's CBC window mapping.
struct Aes128 {
  uint8_t roundKeys[176] = {};
  uint8_t sbox[256] = {};
  uint8_t inverse[256] = {};

  static uint8_t mul(uint8_t a, uint8_t b) {
    uint8_t out = 0;
    for (int i = 0; i < 8; ++i) {
      if ((b & 1) != 0) out ^= a;
      const uint8_t carry = static_cast<uint8_t>(a & 0x80) != 0 ? 0x1Bu : 0u;
      a = static_cast<uint8_t>((a << 1) ^ carry);
      b = static_cast<uint8_t>(b >> 1);
    }
    return out;
  }
  static uint8_t rot8(uint8_t x, int n) {
    return static_cast<uint8_t>((x << n) | (x >> (8 - n)));
  }

  explicit Aes128(const uint8_t key[16]) {
    for (unsigned x = 0; x < 256; ++x) {
      uint8_t inv = 0;  // zero maps to 0x63 through the affine transform
      if (x != 0) {
        inv = 1;  // in GF(2^8), x^254 is the multiplicative inverse
        for (int i = 0; i < 254; ++i) inv = mul(inv, x);
      }
      const uint8_t s = static_cast<uint8_t>(inv ^ rot8(inv, 1) ^ rot8(inv, 2) ^ rot8(inv, 3) ^
                                             rot8(inv, 4) ^ 0x63u);
      sbox[x] = s;
      inverse[s] = static_cast<uint8_t>(x);
    }
    for (int i = 0; i < 16; ++i) roundKeys[i] = key[i];
    uint8_t rcon = 1;
    for (int i = 4; i < 44; ++i) {
      uint8_t temp[4];
      for (int j = 0; j < 4; ++j) temp[j] = roundKeys[(i - 1) * 4 + j];
      if (i % 4 == 0) {
        // RotWord + SubWord: copy first, the substitution overwrites temp.
        const uint8_t r0 = temp[0], r1 = temp[1], r2 = temp[2], r3 = temp[3];
        temp[0] = sbox[r1];
        temp[1] = sbox[r2];
        temp[2] = sbox[r3];
        temp[3] = sbox[r0];
        temp[0] = static_cast<uint8_t>(temp[0] ^ rcon);
        rcon = mul(rcon, 2);
      }
      for (int j = 0; j < 4; ++j) {
        roundKeys[i * 4 + j] =
            static_cast<uint8_t>(roundKeys[(i - 4) * 4 + j] ^ temp[j]);
      }
    }
  }

  void decryptBlock(const uint8_t in[16], uint8_t out[16]) const {
    for (int i = 0; i < 16; ++i) out[i] = static_cast<uint8_t>(in[i] ^ roundKeys[160 + i]);
    for (int round = 9; round >= 1; --round) {
      uint8_t t[16];
      for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
          t[r + 4 * c] = out[r + 4 * ((c - r + 4) % 4)];
        }
      }
      for (int i = 0; i < 16; ++i) t[i] = inverse[t[i]];
      for (int i = 0; i < 16; ++i) t[i] = static_cast<uint8_t>(t[i] ^ roundKeys[round * 16 + i]);
      for (int c = 0; c < 4; ++c) {
        const uint8_t* s = t + 4 * c;
        const uint8_t a0 = s[0], a1 = s[1], a2 = s[2], a3 = s[3];
        out[4 * c + 0] = static_cast<uint8_t>(mul(a0, 14) ^ mul(a1, 11) ^ mul(a2, 13) ^ mul(a3, 9));
        out[4 * c + 1] = static_cast<uint8_t>(mul(a0, 9) ^ mul(a1, 14) ^ mul(a2, 11) ^ mul(a3, 13));
        out[4 * c + 2] = static_cast<uint8_t>(mul(a0, 13) ^ mul(a1, 9) ^ mul(a2, 14) ^ mul(a3, 11));
        out[4 * c + 3] = static_cast<uint8_t>(mul(a0, 11) ^ mul(a1, 13) ^ mul(a2, 9) ^ mul(a3, 14));
      }
    }
    uint8_t t[16];
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 4; ++c) t[r + 4 * c] = out[r + 4 * ((c - r + 4) % 4)];
    }
    for (int i = 0; i < 16; ++i) out[i] = static_cast<uint8_t>(inverse[t[i]] ^ roundKeys[i]);
  }
};

struct AesCtx {
  RawSource* raw = nullptr;
  uint64_t ivOffset = 0;
  uint32_t blobBytes = 0;
  Aes128* aes = nullptr;
  int calls = 0;
  uint64_t maxEnd = 0;
};

bool aesDecrypt(void* opaque, uint64_t offset, uint32_t len, uint8_t* buf) {
  auto* ctx = static_cast<AesCtx*>(opaque);
  ++ctx->calls;
  if (len == 0 || ctx->raw == nullptr || ctx->aes == nullptr) return true;
  const uint64_t base = ctx->ivOffset;
  const uint64_t plainEnd = base + ctx->blobBytes - 16;
  uint64_t end = offset + len;
  if (end > plainEnd) end = plainEnd;
  if (end > ctx->maxEnd) ctx->maxEnd = end;
  if (end <= base || offset >= plainEnd) return true;
  const uint64_t first = offset <= base ? 0u : (offset - base) / 16;
  const uint64_t last = (end - base + 15) / 16;
  for (uint64_t k = first; k < last; ++k) {
    uint8_t prev[16] = {};
    uint8_t cipher[16] = {};
    uint8_t plain[16] = {};
    if (ctx->raw->readAt(base + 16 * k, prev, sizeof(prev)) != 16) return false;
    if (ctx->raw->readAt(base + 16 * (k + 1), cipher, sizeof(cipher)) != 16) return false;
    ctx->aes->decryptBlock(cipher, plain);
    for (int i = 0; i < 16; ++i) plain[i] = static_cast<uint8_t>(plain[i] ^ prev[i]);
    const uint64_t blockStart = base + 16 * k;
    const uint64_t from = offset > blockStart ? offset : blockStart;
    const uint64_t to = end < blockStart + 16 ? end : blockStart + 16;
    for (uint64_t p = from; p < to; ++p) buf[p - offset] = plain[p - blockStart];
  }
  return true;
}

uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

uint64_t dataOffsetOf(RawSource& raw, const ZipEntry& entry) {
  uint8_t local[30] = {};
  if (raw.readAt(entry.localHeaderOffset, local, sizeof(local)) != 30) return 0;
  return static_cast<uint64_t>(entry.localHeaderOffset) + sizeof(local) + le16(local + 26) +
         le16(local + 28);
}

void testEncryptedChapter(const char* fixtures, const char* cacheDir, const char* name,
                          bool storedPlaintext) {
  RawSource raw;
  CHECK(raw.load(fixture(fixtures, name)));
  RawSource expected;
  CHECK(expected.load(fixture(fixtures, "ch2_plain.xhtml")));

  char catalogArenaBuf[64 * 1024] = {};
  Arena catalogArena(catalogArenaBuf, sizeof(catalogArenaBuf));
  ZipCatalog zip;
  CHECK_EQ(static_cast<int>(zip.open(raw, catalogArena)), static_cast<int>(BookStatus::Ok));
  const ZipEntry* entry = zip.find("OEBPS/text/ch2.xhtml");
  CHECK(entry != nullptr);
  if (entry == nullptr) return;
  CHECK_EQ(entry->method, 0u);  // ZIP member is deliberately stored

  {
    const uint8_t k[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const uint8_t c[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                           0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    const uint8_t plain[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                               0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    Aes128 probe(k);
    uint8_t out[16] = {};
    probe.decryptBlock(c, out);  // FIPS-197 known-answer test
    CHECK(std::memcmp(out, plain, sizeof(out)) == 0);
  }
  Aes128 aes(reinterpret_cast<const uint8_t*>("\x00\x11\x22\x33\x44\x55\x66\x77"
                                              "\x88\x99\xaa\xbb\xcc\xdd\xee\xff"));
  AesCtx ctx;
  ctx.raw = &raw;
  ctx.ivOffset = dataOffsetOf(raw, *entry);
  ctx.blobBytes = entry->compressedSize;
  ctx.aes = &aes;
  DecryptingBookSource decrypted(raw, aesDecrypt, &ctx);

  uint8_t bookBuf[64 * 1024] = {};
  uint8_t scratchBuf[256 * 1024] = {};
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(decrypted, bookArena, scratch)), static_cast<int>(BookStatus::Ok));
  const ZipEntry* decodedEntry = book.zip().find("OEBPS/text/ch2.xhtml");
  CHECK(decodedEntry != nullptr);
  if (decodedEntry != nullptr) {
    CHECK_EQ(decodedEntry->contentMethod, storedPlaintext ? 0u : 8u);
    CHECK_EQ(decodedEntry->plaintextSize, expected.bytes.size());
  }
  const ManifestItem* chapter = nullptr;
  for (size_t i = 0; i < book.manifestCount(); ++i) {
    const ManifestItem* item = book.manifestItem(i);
    if (item != nullptr && std::strcmp(item->href, "OEBPS/text/ch2.xhtml") == 0) chapter = item;
  }
  CHECK(chapter != nullptr);
  if (chapter == nullptr) return;
  const size_t marked = scratch.mark();
  ZipEntryReader reader;
  CHECK_EQ(static_cast<int>(book.openItem(*chapter, &reader, scratch)), static_cast<int>(BookStatus::Ok));
  CHECK_EQ(reader.entry()->method, storedPlaintext ? 0u : 8u);
  std::vector<uint8_t> output;
  uint8_t chunk[1021];
  for (;;) {
    const int32_t n = reader.read(chunk, sizeof(chunk));
    CHECK(n >= 0);
    if (n <= 0) break;
    output.insert(output.end(), chunk, chunk + n);
    CHECK(output.size() <= expected.bytes.size() + 16);
  }
  CHECK_EQ(output.size(), expected.bytes.size());
  CHECK(output == expected.bytes);
  scratch.release(marked);
  CHECK(ctx.calls > 0);
  if (storedPlaintext) {
    // The callback may decrypt whole AES blocks internally, but must never
    // reach past the ciphertext's last block.
    CHECK(ctx.maxEnd <= ctx.ivOffset + ((expected.bytes.size() + 15) / 16) * 16);
  }

  // The SD-backed catalog must carry the same per-entry metadata so the TTF
  // engine inflates a manifest-Method=8 entry whose ZIP member is stored.
  HostCacheStorage cache(cacheDir);
  cache.remove(BookCatalog::kCatalogName);
  {
    Arena buildScratch(scratchBuf, sizeof(scratchBuf));
    CHECK_EQ(static_cast<int>(BookCatalog::build(decrypted, cache, buildScratch)),
             static_cast<int>(BookStatus::Ok));
  }
  uint8_t catBookBuf[32 * 1024] = {};
  Arena catBookArena(catBookBuf, sizeof(catBookBuf));
  Arena catScratch(scratchBuf, sizeof(scratchBuf));
  BookCatalog catalog;
  CHECK_EQ(static_cast<int>(catalog.open(decrypted, cache, catBookArena, catScratch)),
           static_cast<int>(BookStatus::Ok));
  const int spineIndex = catalog.spineIndexForHref("OEBPS/text/ch2.xhtml");
  CHECK(spineIndex >= 0);
  if (spineIndex < 0) return;
  ZipEntry catEntry;
  CHECK_EQ(static_cast<int>(catalog.spineEntry(static_cast<size_t>(spineIndex), &catEntry)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(catEntry.contentMethod, storedPlaintext ? 0u : 8u);
  CHECK_EQ(catEntry.plaintextSize, expected.bytes.size());
  const size_t catMark = catScratch.mark();
  ZipEntryReader catReader;
  CHECK_EQ(static_cast<int>(catReader.open(decrypted, catEntry, catScratch)),
           static_cast<int>(BookStatus::Ok));
  std::vector<uint8_t> catOutput;
  uint8_t catChunk[997];
  for (;;) {
    const int32_t n = catReader.read(catChunk, sizeof(catChunk));
    CHECK(n >= 0);
    if (n <= 0) break;
    catOutput.insert(catOutput.end(), catChunk, catChunk + n);
    CHECK(catOutput.size() <= expected.bytes.size() + 16);
  }
  CHECK_EQ(catOutput.size(), expected.bytes.size());
  CHECK(catOutput == expected.bytes);
  catScratch.release(catMark);
}

void testEncryptedManifestGate(const char* fixtures, const char* cacheDir) {
  RawSource raw;
  CHECK(raw.load(fixture(fixtures, "encrypted.epub")));

  uint8_t bookBuf[64 * 1024];
  uint8_t scratchBuf[256 * 1024];
  {
    Arena bookArena(bookBuf, sizeof(bookBuf));
    Arena scratch(scratchBuf, sizeof(scratchBuf));
    Book book;
    CHECK_EQ(static_cast<int>(book.open(raw, bookArena, scratch)), static_cast<int>(BookStatus::Encrypted));
  }
  DecryptingBookSource decrypted(raw, identityDecrypt);
  {
    Arena bookArena(bookBuf, sizeof(bookBuf));
    Arena scratch(scratchBuf, sizeof(scratchBuf));
    Book book;
    CHECK_EQ(static_cast<int>(book.open(decrypted, bookArena, scratch)), static_cast<int>(BookStatus::Ok));
    CHECK(std::strcmp(book.metadata().title, "The Test Book") == 0);
  }

  HostCacheStorage cache(cacheDir);
  cache.remove("seam_catalog.fibc");
  {
    Arena scratch(scratchBuf, sizeof(scratchBuf));
    CHECK_EQ(static_cast<int>(BookCatalog::build(raw, cache, scratch)), static_cast<int>(BookStatus::Encrypted));
  }
  {
    Arena scratch(scratchBuf, sizeof(scratchBuf));
    CHECK_EQ(static_cast<int>(BookCatalog::build(decrypted, cache, scratch)), static_cast<int>(BookStatus::Ok));
  }
  // The cache was built through a decrypting source: a raw reopen must fail
  // closed even though the container fingerprint still matches.
  {
    Arena rawBookArena(bookBuf, sizeof(bookBuf));
    Arena rawScratch(scratchBuf, sizeof(scratchBuf));
    BookCatalog rawCatalog;
    CHECK_EQ(static_cast<int>(rawCatalog.open(raw, cache, rawBookArena, rawScratch)),
             static_cast<int>(BookStatus::Encrypted));
  }
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  BookCatalog catalog;
  CHECK_EQ(static_cast<int>(catalog.open(decrypted, cache, bookArena, scratch)), static_cast<int>(BookStatus::Ok));
  CHECK_EQ(catalog.spineCount(), 11u);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: test_decrypting_source <fixtures> <cache-dir>\n");
    return 2;
  }
  testPassThrough(argv[1]);
  testDecryptWindows();
  testEncryptedChapter(argv[1], argv[2], "encrypted.epub", true);
  testEncryptedChapter(argv[1], argv[2], "encrypted_deflate.epub", false);
  testEncryptedManifestGate(argv[1], argv[2]);
  std::printf("%d checks, %d failed\n", checksRun, checksFailed);
  return checksFailed == 0 ? 0 : 1;
}
