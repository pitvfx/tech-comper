#include "tc/io/chan.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fstream>

namespace tc::io {

std::string readChanFile(const std::string& path, ChanTable& table) {
    table = {};
    std::ifstream in(path);
    if (!in) return "can't read " + path;
    std::string line;
    for (int n = 1; std::getline(in, line); ++n) {
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#') continue;
        std::vector<double> row;
        const char* p = line.c_str() + first;
        while (*p) {
            char* end = nullptr;
            errno = 0;
            const double v = std::strtod(p, &end);
            if (end == p || errno == ERANGE)
                return path + ":" + std::to_string(n) + ": expected a number, found '" + std::string(p, std::min<std::size_t>(12, std::char_traits<char>::length(p))) + "'";
            row.push_back(v);
            p = end;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == ',') ++p;
        }
        if (row.size() < 2) return path + ":" + std::to_string(n) + ": a row needs a frame and at least one value";
        if (!table.values.empty() && row.size() - 1 != table.values.front().size())
            return path + ":" + std::to_string(n) + ": " + std::to_string(row.size()) + " columns, but the first row has " +
                   std::to_string(table.values.front().size() + 1);
        table.frames.push_back(row[0]);
        table.values.emplace_back(row.begin() + 1, row.end());
    }
    if (table.frames.empty()) return path + ": no keys";
    return {};
}

}  // namespace tc::io
