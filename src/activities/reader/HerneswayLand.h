#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// The Land (S4.10): the book's map plates. The book carries each map as a
// 960x1280 8-bit greyscale PNG (signed asset). The reader turns it into BMP
// plates in the book's cache folder: the whole map at half size (480x640) and,
// for a map that can be zoomed, its four quarters at full size. Plate names
// carry the asset's SHA-256 prefix, so a changed map makes new plates.
namespace hernesway_land {

// Quarters in the order Prev/Next step round them.
enum Quarter : int { WHOLE = -1, NORTH_WEST = 0, NORTH_EAST = 1, SOUTH_EAST = 2, SOUTH_WEST = 3 };
const char* quarterName(int quarter);

// Plates are 1-bit line art: the map's greys thresholded to black and white
// (the owner compared this with dithered greys on the device and saw no difference).
std::string platePath(const std::string& bookPath, const char* mapName, const std::string& shaPrefix, int quarter);
bool platesExist(const std::string& bookPath, const char* mapName, const std::string& shaPrefix, bool quarters);
// Decodes the PNG (which must be the signed width x height) and writes the plates.
// False on any failure (nothing half-made is kept).
bool makePlates(const std::string& bookPath, const char* mapName, const std::string& shaPrefix, bool quarters,
                const uint8_t* png, size_t pngLen, int width, int height);

}  // namespace hernesway_land
