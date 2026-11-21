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

}  // namespace tc::io
