#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace tc::io {

// Map a file channel name (OIIO/EXR) to a tech-comper channel name, Nuke style:
//   R G B A            -> rgba.red rgba.green rgba.blue rgba.alpha
//   Z                  -> depth.Z
//   diffuse.R          -> diffuse.red      (R/G/B/A suffixes renamed in any layer)
//   N.x / foo          -> N.x / other.foo  (unlayered unknowns go to "other")
std::string tcChannelName(std::string_view fileName);

// The reverse, for writing: rgba.red -> R, depth.Z -> Z, diffuse.red -> diffuse.R,
// other.foo -> foo; anything else is written as it is. tcChannelName(fileChannelName(n)) == n for
// every name tcChannelName can produce.
std::string fileChannelName(std::string_view tcName);

// A path with a frame pattern resolved: "plate.####.exr" or "plate.%04d.exr" at frame 7 gives
// "plate.0007.exr" (the frame is rounded; negative frames get a '-'). Paths without one are
// returned as they are. Environment variables and ~ are expanded first (expandPath).
std::string resolveFramePath(const std::string& pattern, double frame);

// $NAME and ${NAME} (letters, digits, '_') become the environment variable's value, and a leading
// ~ (alone or before '/' or '\') the home folder ($HOME, %USERPROFILE% on Windows) (2026-12-15:
// scenes can point at footage as "$TC_FOOTAGE/shot/plate.####.exr"). A variable that isn't set,
// and a '$' not followed by a name, stay as they are (so the error names them).
std::string expandPath(const std::string& path);

// Counts files written by this process (writeImage). Reads check their file again when it moves,
// so a file written here is seen at once; changes from other programs within Read's recheck interval.
std::uint64_t fileWriteGeneration();
void bumpFileWriteGeneration();

}  // namespace tc::io
