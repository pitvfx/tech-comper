#pragma once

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
// returned as they are.
std::string resolveFramePath(const std::string& pattern, double frame);

}  // namespace tc::io
