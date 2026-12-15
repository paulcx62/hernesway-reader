#pragma once

#include <string>

// Cover thumbnails for Hernesway books (.hwb) on Home. The cover comes from the
// book itself (its signed `cover` asset): the reader checks it and copies it into
// the book's cache folder when it opens the book, and Home (which has no Core)
// makes thumbnails from that copy. So a book that has never been opened, or whose
// cache was cleared, shows its embedded cover after its next opening. A book
// without a cover inside, or whose embedded cover won't convert, falls back to an
// image beside it with the same name (<name>.jpg/.jpeg/.png/.bmp) or cover.*.
namespace hernesway_cover {

// The book's cache folder (/.crosspoint/hwb_<hash>), cleared with CrossPoint's book
// caches. It holds the cover copy, its stamp, thumbnails and The Land's map plates.
std::string cacheDir(const std::string& bookPath);
// The thumbnail path template, with [HEIGHT] for the size Home asks for. It names
// the embedded cover's SHA-256 when there is one, so a changed cover makes new thumbnails.
std::string thumbTemplate(const std::string& bookPath);
// True when there is an image to make a cover from.
bool hasImage(const std::string& bookPath);
// Makes the thumbnail at `height` from the embedded cover, or else the companion
// image. False when neither converts.
bool makeThumb(const std::string& bookPath, int height);

// The embedded cover as copied into the cache folder: its path and SHA-256
// (lowercase hex), both empty when there is no complete copy.
struct Embedded {
  std::string path;
  std::string sha;
};
Embedded embedded(const std::string& bookPath);

}  // namespace hernesway_cover
