#pragma once

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace tc::scene {

// Macros: one script per .tcx file in a list of folders; a macro's name is its file name without
// ".tcx" ([A-Za-z_][A-Za-z0-9_]*; other files are ignored). Earlier folders win on equal names.
// The texts are read when scanning and kept, so find() is a lookup. Thread-safe.
class MacroLibrary {
public:
    explicit MacroLibrary(std::vector<std::string> folders);

    // The process's library over defaultFolders(), scanned on first use.
    static MacroLibrary& instance();
    // ~/.tech-comper/macros (%USERPROFILE% on Windows), then each entry of TC_MACRO_PATH
    // (':'-separated, ';' on Windows), then bundledFolder() when there is one (last: any other
    // folder's macro of the same name wins).
    static std::vector<std::string> defaultFolders();
    // The starter macros that ship with tech-comper: $TC_BUNDLED_MACROS, else
    // share/tech-comper/macros next to the binary holding this code (an installed app, tc-render
    // or the Python module: <dir>/../share/..., <dir>/share/..., <dir>/macros, the wheel's <dir>/tech_comper/macros), else the source
    // tree's macros/ (development builds). Empty when none exists.
    static std::string bundledFolder();
    static bool validName(const std::string& name);

    void setFolders(std::vector<std::string> folders);  // rescans
    std::vector<std::string> folders() const;
    void reload();  // rescans the folders

    std::vector<std::string> names() const;  // sorted
    std::optional<std::string> find(const std::string& name) const;
    std::string pathOf(const std::string& name) const;  // empty if none

    // Writes `text` to folders()[0]/name.tcx (making the folder), then rescans. Empty on
    // success, else why not: an invalid name, an existing file without `overwrite`, I/O errors.
    std::string save(const std::string& name, const std::string& text, bool overwrite);

private:
    struct Entry {
        std::string path, text;
    };
    void scanLocked();

    mutable std::mutex mutex_;
    std::vector<std::string> folders_;
    std::map<std::string, Entry> macros_;
};

}  // namespace tc::scene
