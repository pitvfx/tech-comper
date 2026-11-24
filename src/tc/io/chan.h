#pragma once

#include <string>
#include <vector>

namespace tc::io {

// A column file of animation: one row per key, whitespace-separated numbers, the frame first:
//   1001  12.5 140.0 -380.25  -2.0 31.5 0.0  35.0
// Blank lines and lines starting with '#' are skipped. Nuke's .chan export (frame, translate
// x y z, rotate x y z[, focal ...]) is one; so is any table with a frame column.
struct ChanTable {
    std::vector<double> frames;
    std::vector<std::vector<double>> values;  // per row, the numbers after the frame
};

// Reads `path` into `table`. Returns an error message ("file:line: ..."), empty on success. Every
// row must have the same number of columns.
std::string readChanFile(const std::string& path, ChanTable& table);

}  // namespace tc::io
