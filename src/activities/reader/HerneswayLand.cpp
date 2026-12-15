#include "HerneswayLand.h"

#include <HalStorage.h>
#include <Logging.h>
#include <PNGdec.h>
#include <esp_heap_caps.h>

#include <cstring>
#include <memory>
#include <new>

#include "HerneswayCover.h"

namespace hernesway_land {

namespace {
constexpr const char* TAG = "HWB";
// Line art: a grey darker than this is ink (the drafts were previewed at 200).
constexpr uint8_t INK_THRESHOLD = 200;
// The largest map side accepted (the BMP reader's limit is 2048 wide).
constexpr int MAX_SIDE = 2048;

struct Decode {
  uint8_t* image = nullptr;
  int width = 0;
  int height = 0;
  bool ok = true;
};

int drawRow(PNGDRAW* draw) {
  auto* d = static_cast<Decode*>(draw->pUser);
  if (draw->y < 0 || draw->y >= d->height || draw->iWidth != d->width || draw->iPixelType != 0 || draw->iBpp != 8) {
    d->ok = false;
    return 0;
  }
  std::memcpy(d->image + size_t(draw->y) * d->width, draw->pPixels, d->width);
  return 1;
}

void put16(uint8_t* p, uint16_t v) {
  p[0] = uint8_t(v);
  p[1] = uint8_t(v >> 8);
}
void put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; i++) p[i] = uint8_t(v >> (8 * i));
}

// Writes a top-down 1-bit BMP; `pixel(x, y)` gives the grey, thresholded to ink or paper.
template <typename Pixel>
bool writeBmp(const std::string& path, const int width, const int height, Pixel pixel) {
  const uint32_t rowBytes = ((uint32_t(width) + 31) / 32) * 4;
  const uint32_t dataOffset = 14 + 40 + 2 * 4;
  const uint32_t fileSize = dataOffset + rowBytes * uint32_t(height);
  const std::string tmp = path + ".tmp";
  HalFile f;
  if (!Storage.openFileForWrite(TAG, tmp, f)) return false;
  uint8_t head[62] = {};
  head[0] = 'B';
  head[1] = 'M';
  put32(head + 2, fileSize);
  put32(head + 10, dataOffset);
  put32(head + 14, 40);
  put32(head + 18, uint32_t(width));
  put32(head + 22, uint32_t(-height));  // negative: rows are stored top-down
  put16(head + 26, 1);
  put16(head + 28, 1);
  put32(head + 34, rowBytes * uint32_t(height));
  put32(head + 46, 2);
  // Palette: index 0 black, index 1 white.
  head[58] = head[59] = head[60] = 255;
  bool ok = f.write(head, sizeof(head)) == sizeof(head);
  std::unique_ptr<uint8_t[]> row(new (std::nothrow) uint8_t[rowBytes]);
  if (!row) ok = false;
  for (int y = 0; ok && y < height; y++) {
    std::memset(row.get(), 0, rowBytes);
    for (int x = 0; x < width; x++) {
      if (pixel(x, y) >= INK_THRESHOLD) row[x >> 3] |= uint8_t(0x80 >> (x & 7));  // 1 = white
    }
    ok = f.write(row.get(), rowBytes) == rowBytes;
  }
  f.flush();
  ok = f.close() && ok;
  if (ok) ok = Storage.replaceFile(tmp.c_str(), path.c_str());
  if (!ok) Storage.remove(tmp.c_str());
  return ok;
}
}  // namespace

const char* quarterName(const int quarter) {
  switch (quarter) {
    case NORTH_WEST:
      return "north-west";
    case NORTH_EAST:
      return "north-east";
    case SOUTH_EAST:
      return "south-east";
    case SOUTH_WEST:
      return "south-west";
    default:
      return "";
  }
}

std::string platePath(const std::string& bookPath, const char* mapName, const std::string& shaPrefix,
                      const int quarter) {
  std::string name = std::string("/land_") + mapName + "_" + shaPrefix;
  name += quarter == WHOLE ? std::string("_whole") : "_q" + std::to_string(quarter);
  return hernesway_cover::cacheDir(bookPath) + name + ".bmp";
}

bool platesExist(const std::string& bookPath, const char* mapName, const std::string& shaPrefix, const bool quarters) {
  const int last = quarters ? SOUTH_WEST : WHOLE;
  for (int q = WHOLE; q <= last; q++) {
    if (!Storage.exists(platePath(bookPath, mapName, shaPrefix, q).c_str())) return false;
  }
  return true;
}

bool makePlates(const std::string& bookPath, const char* mapName, const std::string& shaPrefix, const bool quarters,
                const uint8_t* png, const size_t pngLen, const int width, const int height) {
  const uint32_t t0 = millis();
  if (width < 2 || height < 2 || (width & 1) || (height & 1) || width > MAX_SIDE || height > MAX_SIDE) {
    LOG_ERR(TAG, "Map is %dx%d: not an even size up to %d", width, height, MAX_SIDE);
    return false;
  }
  // The decoder (about 60 KB with this build's PNG_MAX_BUFFERED_PIXELS) goes in PSRAM explicitly.
  void* mem = heap_caps_malloc(sizeof(PNG), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!mem) return false;
  PNG* decoder = new (mem) PNG();
  const auto destroy = [&]() {
    decoder->~PNG();
    heap_caps_free(mem);
  };
  Decode d;
  if (decoder->openRAM(const_cast<uint8_t*>(png), int(pngLen), drawRow) != PNG_SUCCESS) {
    LOG_ERR(TAG, "Map PNG would not open");
    destroy();
    return false;
  }
  d.width = decoder->getWidth();
  d.height = decoder->getHeight();
  if (d.width != width || d.height != height || decoder->getPixelType() != 0 || decoder->getBpp() != 8) {
    LOG_ERR(TAG, "Map PNG is %dx%d, type %d, %d bpp: not the signed %dx%d 8-bit grey", d.width, d.height,
            decoder->getPixelType(), decoder->getBpp(), width, height);
    decoder->close();
    destroy();
    return false;
  }
  d.image = static_cast<uint8_t*>(heap_caps_malloc(size_t(d.width) * d.height, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!d.image) {
    decoder->close();
    destroy();
    return false;
  }
  const int rc = decoder->decode(&d, 0);
  decoder->close();
  destroy();
  bool ok = rc == PNG_SUCCESS && d.ok;
  if (!ok) LOG_ERR(TAG, "Map PNG decode failed: %d", rc);

  Storage.mkdir(hernesway_cover::cacheDir(bookPath).c_str());
  const int hw = d.width / 2;
  const int hh = d.height / 2;
  const uint8_t* img = d.image;
  const int w = d.width;
  if (ok) {
    // The whole map at half size: each pixel the mean of a 2x2 block.
    ok = writeBmp(platePath(bookPath, mapName, shaPrefix, WHOLE), hw, hh, [&](int x, int y) {
      const uint8_t* p = img + size_t(2 * y) * w + 2 * x;
      return uint8_t((p[0] + p[1] + p[w] + p[w + 1] + 2) / 4);
    });
  }
  for (int q = NORTH_WEST; ok && quarters && q <= SOUTH_WEST; q++) {
    const int ox = (q == NORTH_EAST || q == SOUTH_EAST) ? hw : 0;
    const int oy = (q == SOUTH_EAST || q == SOUTH_WEST) ? hh : 0;
    ok = writeBmp(platePath(bookPath, mapName, shaPrefix, q), hw, hh,
                  [&](int x, int y) { return img[size_t(oy + y) * w + ox + x]; });
  }
  heap_caps_free(d.image);
  if (!ok) {
    for (int q = WHOLE; q <= SOUTH_WEST; q++) Storage.remove(platePath(bookPath, mapName, shaPrefix, q).c_str());
  }
  LOG_INF(TAG, "Map plates for %s %s in %u ms", mapName, ok ? "made" : "failed", unsigned(millis() - t0));
  return ok;
}

}  // namespace hernesway_land
