#include "HerneswayCover.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Txt.h>

#include <functional>

#include "HerneswayCoverStore.h"

namespace hernesway_cover {

namespace {
std::string replaceHeight(std::string tmpl, const int height) {
  const std::string key = "[HEIGHT]";
  const size_t at = tmpl.find(key);
  if (at != std::string::npos) tmpl.replace(at, key.size(), std::to_string(height));
  return tmpl;
}
bool isLowerHex(const std::string& s) {
  for (const char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}
std::string companionThumbTemplate(const std::string& bookPath) { return cacheDir(bookPath) + "/thumb_[HEIGHT].bmp"; }
}  // namespace

std::string cacheDir(const std::string& bookPath) {
  return "/.crosspoint/hwb_" + std::to_string(std::hash<std::string>{}(bookPath));
}

// The stamp is "<sha256 hex> <jpg|png>", written last, after the copy is complete.
Embedded embedded(const std::string& bookPath) {
  std::string stamp;
  const std::string path = store::stampPath(bookPath);
  if (!Storage.exists(path.c_str()) || !Storage.readFileToString("HWB", path, 80, stamp)) return {};
  while (!stamp.empty() && (stamp.back() == '\n' || stamp.back() == '\r' || stamp.back() == ' ')) stamp.pop_back();
  if (stamp.size() != 68 || stamp[64] != ' ') return {};
  const std::string sha = stamp.substr(0, 64);
  const std::string ext = stamp.substr(65);
  if (!isLowerHex(sha) || (ext != "jpg" && ext != "png")) return {};
  const std::string image = store::imagePath(bookPath, ext == "png");
  if (!Storage.exists(image.c_str())) return {};
  return {image, sha};
}

bool hasImage(const std::string& bookPath) {
  return !embedded(bookPath).path.empty() || !Txt::findCompanionCoverImage(bookPath).empty();
}

std::string thumbTemplate(const std::string& bookPath) {
  const Embedded e = embedded(bookPath);
  if (!e.sha.empty()) return cacheDir(bookPath) + "/thumb_" + e.sha.substr(0, 12) + "_[HEIGHT].bmp";
  return companionThumbTemplate(bookPath);
}

bool makeThumb(const std::string& bookPath, const int height) {
  const std::string dir = cacheDir(bookPath);
  Storage.mkdir(dir.c_str());
  const Embedded e = embedded(bookPath);
  if (!e.path.empty()) {
    const std::string thumb =
        replaceHeight(cacheDir(bookPath) + "/thumb_" + e.sha.substr(0, 12) + "_[HEIGHT].bmp", height);
    if (Txt::convertCoverImageToBmp(e.path, thumb, height)) return true;
    LOG_ERR("HWB", "Could not make a cover from %s", e.path.c_str());
    // Fall back to an image beside the book; Home uses thumbTemplate's name, so
    // a fallback thumbnail is written under the embedded cover's name.
    const std::string image = Txt::findCompanionCoverImage(bookPath);
    return !image.empty() && Txt::convertCoverImageToBmp(image, thumb, height);
  }
  const std::string image = Txt::findCompanionCoverImage(bookPath);
  if (image.empty()) return false;
  const bool ok = Txt::convertCoverImageToBmp(image, replaceHeight(companionThumbTemplate(bookPath), height), height);
  if (!ok) LOG_ERR("HWB", "Could not make a cover from %s", image.c_str());
  return ok;
}

}  // namespace hernesway_cover
