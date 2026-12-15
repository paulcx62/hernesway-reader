#include "HerneswayCoverStore.h"

#include <HalStorage.h>
#include <Logging.h>

#include "HerneswayCover.h"

namespace hernesway_cover::store {

namespace {
constexpr const char* TAG = "HWB";
// Writes a file through a .tmp copy; the result counts the flush and close.
bool writeReplacing(const std::string& path, const uint8_t* bytes, const size_t len) {
  const std::string tmp = path + ".tmp";
  HalFile f;
  if (!Storage.openFileForWrite(TAG, tmp, f)) return false;
  bool ok = f.write(bytes, len) == len;
  f.flush();
  ok = f.close() && ok;
  ok = ok && Storage.replaceFile(tmp.c_str(), path.c_str());
  if (!ok) Storage.remove(tmp.c_str());
  return ok;
}
}  // namespace

std::string stampPath(const std::string& bookPath) { return cacheDir(bookPath) + "/cover.sha"; }

std::string imagePath(const std::string& bookPath, const bool png) {
  return cacheDir(bookPath) + (png ? "/cover.png" : "/cover.jpg");
}

void forget(const std::string& bookPath) {
  const std::string stamp = stampPath(bookPath);
  if (Storage.exists(stamp.c_str())) Storage.remove(stamp.c_str());
}

bool install(const std::string& bookPath, const uint8_t* bytes, const size_t len, const bool png,
             const std::string& shaHex) {
  Storage.mkdir(cacheDir(bookPath).c_str());
  const std::string stamp = stampPath(bookPath);
  if (Storage.exists(stamp.c_str()) && !Storage.remove(stamp.c_str())) {
    LOG_ERR(TAG, "Could not remove %s", stamp.c_str());
    return false;
  }
  if (!writeReplacing(imagePath(bookPath, png), bytes, len)) {
    LOG_ERR(TAG, "Could not write the cover copy");
    return false;
  }
  Storage.remove(imagePath(bookPath, !png).c_str());
  const std::string line = shaHex + (png ? " png" : " jpg");
  if (!writeReplacing(stamp, reinterpret_cast<const uint8_t*>(line.data()), line.size())) {
    LOG_ERR(TAG, "Could not write %s", stamp.c_str());
    return false;
  }
  return true;
}

}  // namespace hernesway_cover::store
