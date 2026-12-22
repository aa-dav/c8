#include "lexer.h"
#include "parser.h"
#include "sema.h"
#include "codegen.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <utility>
#ifdef _WIN32
#include <process.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace c8;

static void usage() {
    std::cerr <<
        "c8c - C8 compiler for the Z80 (ZX Spectrum 48K)\n"
        "\n"
        "usage: c8c [options] input.c8\n"
        "\n"
        "options:\n"
        "  -o FILE             write assembler output to FILE (default: input.asm)\n"
        "  -O                  enable code optimizations\n"
        "  -O0                 disable code optimizations (default)\n"
        "  -O1                 same as -O\n"
        "  -O2                 -O plus IX when BC/DE/HL are not enough\n"
        "  -R XXXX             set the origin (load address) in hex; default 5E20\n"
        "  -C                  assemble the .asm with sjasmplus after generating it\n"
        "                      (needs SJASMPLUS = path to the sjasmplus folder/file,\n"
        "                      or a bare command found in PATH)\n"
        "  -s                  drop unused functions and global variables\n"
        "  -D NAME[=VALUE]     define a preprocessor macro (VALUE defaults to 1)\n"
        "  -v, --verbose       print compilation statistics\n"
        "  -Wno-conversion     disable implicit narrowing warnings\n"
        "  -Wno-recursion      disable call-cycle warnings\n"
        "  -h, --help          show this help\n";
}

// input.asm -> input.tap (replace the extension if there is one).
static std::string replaceExtension(const std::string& path, const char* ext) {
    size_t slash = path.find_last_of("/\\");
    size_t dot = path.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
        return path.substr(0, dot) + ext;
    return path + ext;
}

// 5E20, 0x5E20 and $5E20 are all accepted.
static bool parseHexWord(const std::string& s, int& out) {
    size_t i = 0;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        i = 2;
    else if (!s.empty() && s[0] == '$')
        i = 1;
    if (i >= s.size() || s.size() - i > 4) return false;
    int v = 0;
    for (; i < s.size(); ++i) {
        char c = s[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        v = v * 16 + d;
    }
    out = v;
    return true;
}

static bool isMacroName(const std::string& s) {
    if (s.empty()) return false;
    if (!(std::isalpha((unsigned char)s[0]) || s[0] == '_')) return false;
    for (size_t i = 1; i < s.size(); ++i) {
        if (!(std::isalnum((unsigned char)s[i]) || s[i] == '_')) return false;
    }
    return true;
}

// SJASMPLUS may name the folder, the executable itself, or a bare command
// that is looked up in PATH.
static std::string findSjasmplus() {
    const char* env = std::getenv("SJASMPLUS");
    namespace fs = std::filesystem;
    std::error_code ec;
    std::string root = env ? env : "";
    if (!root.empty() && fs::is_regular_file(root, ec)) return root;

    auto exists = [&](const fs::path& p) {
        std::error_code e;
        return fs::is_regular_file(p, e);
    };

    if (!root.empty() && (root.find('/') != std::string::npos ||
                          root.find('\\') != std::string::npos)) {
        fs::path dir(root);
#ifdef _WIN32
        fs::path exeWin = dir / "sjasmplus.exe";
        if (exists(exeWin)) return exeWin.string();
#endif
        fs::path exe = dir / "sjasmplus";
        if (exists(exe)) return exe.string();
        return "";
    }

    std::vector<std::string> names;
    if (!root.empty()) names.push_back(root);
    names.push_back("sjasmplus");
    names.push_back("sjasmplus.exe");

    for (const std::string& name : names) {
        if (exists(name)) return name;
    }

    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv) return "";
    std::string path(pathEnv);
#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find(sep, start);
        if (end == std::string::npos) end = path.size();
        std::string dir = path.substr(start, end - start);
        if (!dir.empty()) {
            for (const std::string& name : names) {
                fs::path candidate = fs::path(dir) / name;
                if (exists(candidate)) return candidate.string();
            }
        }
        if (end == path.size()) break;
        start = end + 1;
    }
    return "";
}

static bool fileExists(const std::string& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

static bool runSjasmplus(const std::string& exe, const std::string& asmPath) {
    // sjasmplus prefers forward slashes in file names on all platforms.
    std::string arg = asmPath;
    for (char& c : arg)
        if (c == '\\') c = '/';
#ifdef _WIN32
    const char* args[3];
    args[0] = exe.c_str();
    args[1] = arg.c_str();
    args[2] = nullptr;
    intptr_t rc = _spawnvp(_P_WAIT, exe.c_str(), args);
    return rc == 0;
#else
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        char* argv[3];
        argv[0] = const_cast<char*>(exe.c_str());
        argv[1] = const_cast<char*>(arg.c_str());
        argv[2] = nullptr;
        execvp(exe.c_str(), argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

static std::string executableDir() {
#ifdef _WIN32
    char buf[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return "";
    std::string path(buf, n);
#else
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return "";
    buf[n] = '\0';
    std::string path(buf, (size_t)n);
#endif
    size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

// #include lookup: the current directory and <compiler dir>/../include.
static std::vector<std::string> includeSearchDirs() {
    namespace fs = std::filesystem;
    std::vector<std::string> dirs;
    dirs.push_back(".");
    std::string exeDir = executableDir();
    if (!exeDir.empty()) {
        fs::path inc = fs::path(exeDir) / ".." / "include";
        dirs.push_back(inc.lexically_normal().string());
    }
    return dirs;
}

int main(int argc, char** argv) {
    std::string input;
    std::string output;
    Options opts;
    bool verbose = false;
    bool makeBinaries = false;
    std::vector<std::pair<std::string, std::string>> defines;

    auto addDefineSpec = [&](const std::string& spec) {
        if (spec.empty()) {
            std::cerr << "c8c: -D requires a macro name\n";
            return false;
        }
        std::string name;
        std::string value;
        size_t eq = spec.find('=');
        if (eq == std::string::npos) {
            name = spec;
            value = "1";
        } else {
            name = spec.substr(0, eq);
            value = spec.substr(eq + 1);
        }
        if (!isMacroName(name)) {
            std::cerr << "c8c: -D expects NAME[=VALUE], got '" << spec
                      << "'\n";
            return false;
        }
        defines.emplace_back(name, value);
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (a == "-o") {
            if (i + 1 >= argc) {
                std::cerr << "c8c: -o requires an argument\n";
                return 2;
            }
            output = argv[++i];
        } else if (a == "-v" || a == "--verbose") {
            verbose = true;
        } else if (a == "-O" || a == "-O1") {
            opts.optimize = true;
            opts.optimize2 = false;
        } else if (a == "-O2") {
            opts.optimize = true;
            opts.optimize2 = true;
        } else if (a == "-O0") {
            opts.optimize = false;
            opts.optimize2 = false;
        } else if (a == "-R") {
            if (i + 1 >= argc) {
                std::cerr << "c8c: -R requires a hex address\n";
                return 2;
            }
            int v;
            if (!parseHexWord(argv[++i], v)) {
                std::cerr << "c8c: -R expects a hexadecimal address (e.g. 5E20)\n";
                return 2;
            }
            opts.origin = v;
        } else if (a.size() > 2 && a.compare(0, 2, "-R") == 0) {
            int v;
            if (!parseHexWord(a.substr(2), v)) {
                std::cerr << "c8c: -R expects a hexadecimal address (e.g. 5E20)\n";
                return 2;
            }
            opts.origin = v;
        } else if (a == "-C") {
            makeBinaries = true;
        } else if (a == "-s") {
            opts.dropUnused = true;
        } else if (a == "-D") {
            if (i + 1 >= argc) {
                std::cerr << "c8c: -D requires a macro name\n";
                return 2;
            }
            if (!addDefineSpec(argv[++i])) return 2;
        } else if (a.size() > 2 && a.compare(0, 2, "-D") == 0) {
            if (!addDefineSpec(a.substr(2))) return 2;
        } else if (a.size() > 2 && a.compare(0, 2, "-O") == 0) {
            std::cerr << "c8c: unknown optimization level '" << a << "'\n";
            return 2;
        } else if (a == "-Wno-conversion") {
            opts.warnConversion = false;
        } else if (a == "-Wno-recursion") {
            opts.warnRecursion = false;
        } else if (!a.empty() && a[0] == '-') {
            std::cerr << "c8c: unknown option '" << a << "'\n";
            return 2;
        } else if (input.empty()) {
            input = a;
        } else {
            std::cerr << "c8c: more than one input file\n";
            return 2;
        }
    }

    if (input.empty()) {
        usage();
        return 2;
    }

    if (output.empty()) {
        size_t slash = input.find_last_of("/\\");
        size_t dot = input.find_last_of('.');
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
            output = input.substr(0, dot) + ".asm";
        } else {
            output = input + ".asm";
        }
    }

    if (opts.origin < kMinOrigin) {
        char want[16], have[16];
        std::snprintf(have, sizeof(have), "0x%04X", opts.origin);
        std::snprintf(want, sizeof(want), "0x%04X", kMinOrigin);
        std::cerr << "c8c: org " << have
                  << " is too low for the BASIC loader (minimum " << want
                  << ")\n";
        return 2;
    }

    std::string sjasmplus;
    if (makeBinaries) {
        sjasmplus = findSjasmplus();
        if (sjasmplus.empty()) {
            std::cerr << "c8c: -C requires the SJASMPLUS environment variable "
                         "to point to the sjasmplus folder/executable "
                         "(or sjasmplus in PATH); nothing was compiled\n";
            return 2;
        }
    }

    bool ok = false;
    std::string src = readFile(input, ok);
    if (!ok) {
        std::cerr << "c8c: cannot read '" << input << "'\n";
        return 1;
    }

    Diagnostics diag;
    AstArena arena;

    try {
        Lexer lexer(input, src, diag, includeSearchDirs());
        for (const auto& d : defines) lexer.addDefine(d.first, d.second);
        std::vector<Token> tokens = lexer.tokenize();
        Parser parser(std::move(tokens), diag, arena);
        std::vector<TopDecl*> tops = parser.parseProgram();

        if (diag.errors() != 0) {
            std::cerr << "c8c: " << diag.errors() << " error(s)\n";
            return 1;
        }

        Sema sema(arena, diag, opts);
        if (!sema.run(tops)) {
            std::cerr << "c8c: " << diag.errors() << " error(s)\n";
            return 1;
        }

        CodeGen gen(sema, diag, opts);
        if (!gen.emit(tops, output)) {
            std::cerr << "c8c: code generation failed\n";
            return 1;
        }

        if (makeBinaries) {
            const std::string binPath = replaceExtension(output, ".bin");
            const std::string tapPath = replaceExtension(output, ".tap");
            std::remove(binPath.c_str());
            std::remove(tapPath.c_str());
            if (!runSjasmplus(sjasmplus, output)) {
                std::cerr << "c8c: sjasmplus failed; no .bin/.tap written\n";
                return 1;
            }
            if (!fileExists(binPath) || !fileExists(tapPath)) {
                std::cerr << "c8c: sjasmplus did not produce "
                             "'" << binPath << "' and '" << tapPath << "'\n";
                return 1;
            }
        }

        if (verbose) {
            size_t funcs = 0, objs = 0, bss = 0;
            for (const auto& o : sema.objects()) {
                ++objs;
                if (o->isBss) ++bss;
            }
            for (const auto& kv : sema.globals()) {
                if (kv.second->kind == SymKind::Func && kv.second->defined)
                    ++funcs;
            }
            std::cerr << "c8c: functions=" << funcs
                      << " objects=" << objs
                      << " bss=" << bss
                      << " strings=" << sema.strings().size()
                      << " warnings=" << diag.warnings();
            if (opts.optimize) {
                const OptimizeStats& st = gen.optimizeStats();
                std::cerr << (opts.optimize2 ? " opt=2" : " opt=on")
                          << " rewrites=" << st.rewrites
                          << " removed=" << st.removed
                          << " jr=" << st.jrConversions;
            }
            std::cerr << "\n";
        }
    } catch (const std::exception& ex) {
        std::cerr << "c8c: " << ex.what() << "\n";
        return 1;
    }

    if (makeBinaries) {
        std::cerr << "c8c: " << input << " -> " << output << ", "
                  << replaceExtension(output, ".bin") << ", "
                  << replaceExtension(output, ".tap") << "\n";
    } else {
        std::cerr << "c8c: " << input << " -> " << output << "\n";
    }
    return 0;
}
