#pragma once

// Hernesway's own release version, kept apart from CROSSPOINT_VERSION (the
// CrossPoint base this fork is built on). HERNESWAY_VERSION comes from
// [hernesway] version in platformio.ini and is set for every environment.
#ifndef HERNESWAY_VERSION
#error "HERNESWAY_VERSION is not defined: set [hernesway] version in platformio.ini"
#endif

#if defined(HERNESWAY_DEV) && HERNESWAY_DEV
#define HERNESWAY_VERSION_FULL HERNESWAY_VERSION "-dev"
#else
#define HERNESWAY_VERSION_FULL HERNESWAY_VERSION
#endif

// "Hernesway 1.0.0" for headers and status lines. Show the CrossPoint base by
// naming CROSSPOINT_VERSION in the .cpp itself: dev envs define it only for sources
// whose own text contains it (scripts/git_branch.py).
#define HERNESWAY_VERSION_LABEL "Hernesway " HERNESWAY_VERSION_FULL

namespace hernesway_release {
// Firmware updates come only from Hernesway's own releases, never from upstream
// CrossPoint: an upstream image would replace Hernesway on the reader's device.
// Release tags are v<version>; each board's asset is hernesway-<version>-<board>.bin.
constexpr char kLatestReleaseUrl[] = "https://api.github.com/repos/paulcx62/hernesway-reader/releases/latest";
constexpr char kAssetPrefix[] = "hernesway-";
}  // namespace hernesway_release
