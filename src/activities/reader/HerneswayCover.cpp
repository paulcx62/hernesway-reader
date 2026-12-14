#include "HerneswayCover.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Txt.h>

#include <functional>

namespace hernesway_cover {

std::string cacheDir(const std::string& bookPath) {
  return "/.crosspoint/hwb_" + std::to_string(std::hash<std::string>{}(bookPath));
}

bool hasImage(const std::string& bookPath) { return !Txt::findCompanionCoverImage(bookPath).empty(); }

std::string thumbTemplate(const std::string& bookPath) { return cacheDir(bookPath) + "/thumb_[HEIGHT].bmp"; }

bool makeThumb(const std::string& bookPath, const int height) {
  const std::string image = Txt::findCompanionCoverImage(bookPath);
  if (image.empty()) return false;
  const std::string dir = cacheDir(bookPath);
  Storage.mkdir(dir.c_str());
  const std::string thumb = dir + "/thumb_" + std::to_string(height) + ".bmp";
  const bool ok = Txt::convertCoverImageToBmp(image, thumb, height);
  if (!ok) LOG_ERR("HWB", "Could not make a cover from %s", image.c_str());
  return ok;
}

}  // namespace hernesway_cover
