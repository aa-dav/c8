#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <stdexcept>
#include <sstream>
#include <fstream>
#include <iostream>

namespace c8 {

struct SourceLoc {
    std::string file;
    int line = 0;
    int col = 0;
    bool valid() const { return line > 0; }
};

class Diagnostics {
public:
    void error(const SourceLoc& loc, const std::string& msg) {
        ++errors_;
        print("error", loc, msg);
    }
    void warning(const SourceLoc& loc, const std::string& msg) {
        ++warnings_;
        print("warning", loc, msg);
    }
    int errors() const { return errors_; }
    int warnings() const { return warnings_; }

private:
    void print(const char* kind, const SourceLoc& loc, const std::string& msg) {
        if (loc.valid()) {
            std::cerr << loc.file << ":" << loc.line << ":" << loc.col
                      << ": " << kind << ": " << msg << "\n";
        } else {
            std::cerr << kind << ": " << msg << "\n";
        }
    }
    int errors_ = 0;
    int warnings_ = 0;
};

inline std::string readFile(const std::string& path, bool& ok) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { ok = false; return {}; }
    std::ostringstream ss;
    ss << f.rdbuf();
    ok = true;
    return ss.str();
}

inline bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

inline std::string basenameNoExt(const std::string& path) {
    size_t slash = path.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    return base;
}

} // namespace c8
