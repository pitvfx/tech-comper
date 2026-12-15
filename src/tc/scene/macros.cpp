#include "tc/scene/macros.h"

#include <cstdlib>
#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include <filesystem>
#include <fstream>
#include <sstream>

namespace tc::scene {

namespace fs = std::filesystem;

namespace {

bool readFile(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream s;
    s << f.rdbuf();
    out = s.str();
    return true;
}

}  // namespace

MacroLibrary::MacroLibrary(std::vector<std::string> folders) : folders_(std::move(folders)) {
    std::lock_guard<std::mutex> lock(mutex_);
    scanLocked();
}

MacroLibrary& MacroLibrary::instance() {
    static MacroLibrary library(defaultFolders());
    return library;
}

std::vector<std::string> MacroLibrary::defaultFolders() {
    std::vector<std::string> out;
#ifdef _WIN32
    const char* home = std::getenv("USERPROFILE");
    const char sep = ';';
#else
    const char* home = std::getenv("HOME");
    const char sep = ':';
#endif
    if (home && *home) out.push_back((fs::path(home) / ".tech-comper" / "macros").string());
    if (const char* extra = std::getenv("TC_MACRO_PATH")) {
        std::string s = extra;
        std::size_t start = 0;
        while (start <= s.size()) {
            std::size_t end = s.find(sep, start);
            if (end == std::string::npos) end = s.size();
            if (end > start) out.push_back(s.substr(start, end - start));
            start = end + 1;
        }
    }
    if (const std::string bundled = bundledFolder(); !bundled.empty()) out.push_back(bundled);
    return out;
}

std::string MacroLibrary::bundledFolder() {
    std::error_code ec;
    auto isDir = [&](const fs::path& p) { return !p.empty() && fs::is_directory(p, ec); };
    if (const char* env = std::getenv("TC_BUNDLED_MACROS"); env && *env) return isDir(env) ? std::string(env) : std::string();
    // The folder of the binary this code is in (the app or tool, or the Python module).
    fs::path binary;
#if defined(_WIN32)
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = {};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&MacroLibrary::bundledFolder), &module) &&
        GetModuleFileNameW(module, name, MAX_PATH))
        binary = fs::path(name);
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&MacroLibrary::bundledFolder), &info) && info.dli_fname) binary = fs::path(info.dli_fname);
#endif
    if (!binary.empty()) {
        const fs::path dir = fs::absolute(binary, ec).parent_path();
        for (const fs::path& p : {dir.parent_path() / "share" / "tech-comper" / "macros", dir / "share" / "tech-comper" / "macros", dir / "macros",
                                  dir / "tech_comper" / "macros"})
            if (isDir(p)) return p.string();
    }
#ifdef TC_SOURCE_MACRO_DIR
    if (isDir(TC_SOURCE_MACRO_DIR)) return TC_SOURCE_MACRO_DIR;
#endif
    return {};
}

bool MacroLibrary::validName(const std::string& name) {
    if (name.empty()) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        const bool digit = c >= '0' && c <= '9';
        if (!(letter || (i > 0 && digit))) return false;
    }
    return true;
}

void MacroLibrary::setFolders(std::vector<std::string> folders) {
    std::lock_guard<std::mutex> lock(mutex_);
    folders_ = std::move(folders);
    scanLocked();
}

std::vector<std::string> MacroLibrary::folders() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return folders_;
}

void MacroLibrary::reload() {
    std::lock_guard<std::mutex> lock(mutex_);
    scanLocked();
}

void MacroLibrary::scanLocked() {
    macros_.clear();
    for (const std::string& folder : folders_) {
        std::error_code ec;
        fs::directory_iterator it(folder, ec), end;
        if (ec) continue;
        std::map<std::string, Entry> here;  // sorted, so a folder's files are read in name order
        for (; it != end; it.increment(ec)) {
            if (ec) break;
            // path::string() throws on Windows when a name doesn't fit the ANSI code page: skip
            // such entries instead of failing the whole scan.
            try {
                const fs::path& p = it->path();
                if (p.extension() != ".tcx") continue;
                const std::string name = p.stem().string();
                if (!validName(name) || macros_.count(name) || here.count(name)) continue;
                std::error_code fec;
                if (!it->is_regular_file(fec)) continue;
                Entry e;
                e.path = p.string();
                if (readFile(p, e.text)) here.emplace(name, std::move(e));
            } catch (const std::exception&) {
                continue;
            }
        }
        for (auto& [name, e] : here) macros_.emplace(name, std::move(e));
    }
}

std::vector<std::string> MacroLibrary::names() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    out.reserve(macros_.size());
    for (const auto& kv : macros_) out.push_back(kv.first);
    return out;
}

std::optional<std::string> MacroLibrary::find(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = macros_.find(name);
    if (it == macros_.end()) return std::nullopt;
    return it->second.text;
}

std::string MacroLibrary::pathOf(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = macros_.find(name);
    return it == macros_.end() ? std::string() : it->second.path;
}

std::string MacroLibrary::save(const std::string& name, const std::string& text, bool overwrite) {
    if (!validName(name))
        return "'" + name + "' isn't a valid macro name (letters, digits and _, not starting with a digit)";
    std::lock_guard<std::mutex> lock(mutex_);
    if (folders_.empty()) return "no macro folder to save into";
    const fs::path dir = folders_.front();
    const fs::path dest = dir / (name + ".tcx");
    std::error_code ec;
    if (!overwrite && fs::exists(dest, ec)) return "the macro '" + name + "' already exists (" + dest.string() + ")";
    fs::create_directories(dir, ec);
    if (ec) return "can't create " + dir.string() + ": " + ec.message();
    const fs::path tmp = dir / ("." + name + ".tcx.tmp");
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return "can't write " + tmp.string();
        f << text;
        f.close();
        if (!f) return "can't write " + tmp.string();
    }
    fs::rename(tmp, dest, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return "can't write " + dest.string();
    }
    scanLocked();
    return {};
}

}  // namespace tc::scene
