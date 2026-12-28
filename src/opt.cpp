#include "opt.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unordered_map>

namespace c8 {
namespace {

// ---------------------------------------------------------------------------
// Instruction parsing
// ---------------------------------------------------------------------------

struct Ins {
    std::string mn;
    std::vector<std::string> ops;
};

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

std::string lowerCopy(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool parseIns(const std::string& text, Ins& out) {
    std::string t = trim(text);
    if (t.empty() || t[0] == ';') return false;
    size_t p = 0;
    while (p < t.size() && !std::isspace((unsigned char)t[p])) ++p;
    out.mn = lowerCopy(t.substr(0, p));
    std::string rest = trim(t.substr(p));
    out.ops.clear();
    if (rest.empty()) return true;

    size_t start = 0;
    int depth = 0;
    for (size_t i = 0; i <= rest.size(); ++i) {
        char c = (i == rest.size()) ? ',' : rest[i];
        if (c == '(') {
            ++depth;
        } else if (c == ')') {
            if (depth > 0) --depth;
        } else if (c == ',' && depth == 0) {
            out.ops.push_back(trim(rest.substr(start, i - start)));
            start = i + 1;
        }
    }
    return true;
}

bool isReg8(const std::string& s) {
    return s == "a" || s == "b" || s == "c" || s == "d" ||
           s == "e" || s == "h" || s == "l";
}

bool isReg16(const std::string& s) {
    return s == "bc" || s == "de" || s == "hl" || s == "sp";
}

bool isCond(const std::string& s) {
    return s == "nz" || s == "z" || s == "nc" || s == "c" ||
           s == "po" || s == "pe" || s == "p" || s == "m";
}

bool isJrCond(const std::string& s) {
    return s == "nz" || s == "z" || s == "nc" || s == "c";
}

bool isMemOperand(const std::string& s, std::string& inner) {
    if (s.size() < 3 || s.front() != '(' || s.back() != ')') return false;
    inner = trim(s.substr(1, s.size() - 2));
    return !inner.empty();
}

// Z80 has a direct immediate store only for (hl), (ix+d) and (iy+d).
bool supportsImmediateByteStore(const std::string& s) {
    std::string t = lowerCopy(s);
    if (t == "(hl)") return true;
    if (t.size() < 6 || t.front() != '(' || t.back() != ')') return false;
    if (t.rfind("(ix", 0) != 0 && t.rfind("(iy", 0) != 0) return false;
    return t.find_first_of("+-", 3) != std::string::npos;
}

bool looksLikeLabel(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!std::isalnum((unsigned char)c) && c != '_' && c != '.' &&
            c != '$' && c != '@')
            return false;
    }
    return true;
}

bool isRegisterDest(const std::string& s) {
    return isReg8(s) || s == "hl" || s == "de" || s == "bc" ||
           s == "sp" || s == "af";
}

bool oneByteMnemonic(const std::string& m) {
    return m == "nop" || m == "halt" || m == "di" || m == "ei" ||
           m == "exx" || m == "cpl" || m == "neg" || m == "daa" ||
           m == "scf" || m == "ccf" || m == "rlca" || m == "rrca" ||
           m == "rla" || m == "rra";
}

bool twoByteBlock(const std::string& m) {
    return m == "ldi" || m == "ldd" || m == "ldir" || m == "lddr" ||
           m == "cpi" || m == "cpd" || m == "cpir" || m == "cpdr" ||
           m == "ini" || m == "ind" || m == "inir" || m == "indr" ||
           m == "outi" || m == "outd" || m == "otir" || m == "otdr" ||
           m == "reti" || m == "retn";
}

// Size in bytes of one emitted instruction, or -1 when the form is not known.
int insSize(const Ins& in) {
    const std::string& m = in.mn;
    const std::vector<std::string>& o = in.ops;
    std::string inner;

    if (oneByteMnemonic(m)) return 1;
    if (twoByteBlock(m)) return 2;

    if (m == "ret") {
        if (o.empty()) return 1;
        if (o.size() == 1 && isCond(o[0])) return 1;
        return -1;
    }
    if (m == "rst") return 1;
    if (m == "im") return 2;

    if (m == "push" || m == "pop") {
        if (o.size() != 1) return -1;
        if (o[0] == "ix" || o[0] == "iy") return 2;
        if (isReg16(o[0]) || o[0] == "af") return 1;
        return -1;
    }

    if (m == "ex") {
        if (o.size() == 2 && o[0] == "de" && o[1] == "hl") return 1;
        if (o.size() == 2 && o[0] == "af" && o[1] == "af'") return 1;
        if (o.size() == 2 && o[0] == "(sp)" && o[1] == "hl") return 1;
        if (o.size() == 2 && o[0] == "(sp)" &&
            (o[1] == "ix" || o[1] == "iy"))
            return 2;
        return -1;
    }

    if (m == "call") {
        if (o.size() == 1) return 3;
        if (o.size() == 2 && isCond(o[0])) return 3;
        return -1;
    }

    if (m == "jp") {
        if (o.size() == 1) {
            if (isMemOperand(o[0], inner)) {
                return (inner == "ix" || inner == "iy") ? 2 : 1;
            }
            return 3;
        }
        if (o.size() == 2 && isCond(o[0])) return 3;
        return -1;
    }

    if (m == "jr" || m == "djnz") {
        if (m == "jr" && o.size() == 2 && isCond(o[0])) return 2;
        if (o.size() == 1) return 2;
        return -1;
    }

    if (m == "in") {
        if (o.size() == 2) {
            if (o[1] == "(c)") return 2;
            if (isMemOperand(o[1], inner)) return 2;
        }
        return -1;
    }

    if (m == "out") {
        if (o.size() == 2) {
            if (o[0] == "(c)") return 2;
            if (isMemOperand(o[0], inner)) return 2;
        }
        return -1;
    }

    if (m == "bit" || m == "set" || m == "res") {
        for (const std::string& op : o) {
            if (isMemOperand(op, inner) && inner != "hl") return 4;
        }
        return 2;
    }

    if (m == "sla" || m == "sra" || m == "srl" || m == "sll" ||
        m == "rl" || m == "rr" || m == "rlc" || m == "rrc") {
        if (o.size() != 1) return -1;
        if (isMemOperand(o[0], inner)) return (inner == "hl") ? 2 : 4;
        return 2;
    }

    if (m == "inc" || m == "dec") {
        if (o.size() != 1) return -1;
        if (o[0] == "ix" || o[0] == "iy") return 2;
        if (isReg8(o[0]) || isReg16(o[0]) || o[0] == "(hl)") return 1;
        if (isMemOperand(o[0], inner)) return 3;
        return -1;
    }

    if (m == "ld") {
        if (o.size() != 2) return -1;
        const std::string& d = o[0];
        const std::string& s = o[1];
        bool smem = isMemOperand(s, inner);

        if (isReg8(d)) {
            if (isReg8(s)) return 1;
            if (smem) {
                if (s == "(hl)" || s == "(bc)" || s == "(de)") return 1;
                return 3;
            }
            return 2;
        }
        if (d == "(hl)") {
            if (isReg8(s)) return 1;
            if (smem) return -1;
            return 2;
        }
        if (isMemOperand(d, inner)) {
            if (d == "(bc)" || d == "(de)") return (s == "a") ? 1 : -1;
            if (isReg8(s)) return 3;
            if (isReg16(s) || s == "ix" || s == "iy")
                return (s == "hl") ? 3 : 4;
            if ((inner == "ix" || inner == "iy") && !smem) return 4;
            return -1;
        }
        if (isReg16(d) || d == "ix" || d == "iy" || d == "af") {
            if (isReg16(s) || s == "ix" || s == "iy" || s == "af") {
                if (d == "sp" && s == "hl") return 1;
                if (d == "hl" && s == "sp") return 1;
                if (d == "sp" && (s == "ix" || s == "iy")) return 2;
                return -1;
            }
            if (smem) return (d == "hl") ? 3 : 4;
            return (d == "ix" || d == "iy") ? 4 : 3;
        }
        return -1;
    }

    if (m == "add" || m == "adc" || m == "sub" || m == "sbc" ||
        m == "and" || m == "or" || m == "xor" || m == "cp") {
        if (o.empty()) return -1;
        if (o.size() == 2) {
            if (o[0] == "hl" && (m == "add" || m == "adc" || m == "sbc"))
                return (m == "add") ? 1 : 2;
            if (o[0] == "a" && (m == "add" || m == "adc" || m == "sbc")) {
                if (isReg8(o[1]) || o[1] == "(hl)") return 1;
                if (isMemOperand(o[1], inner)) return 3;
                return 2;
            }
            if (o[0] == "ix" || o[0] == "iy") return 2;
            return -1;
        }
        if (o.size() == 1) {
            if (isReg8(o[0]) || o[0] == "(hl)") return 1;
            if (isMemOperand(o[0], inner)) return 3;
            return 2;
        }
        return -1;
    }

    return -1;
}

// ---------------------------------------------------------------------------
// Layout: label addresses and known-byte tracking
// ---------------------------------------------------------------------------

struct Layout {
    std::vector<long long> addr;
    std::vector<bool> known;
    std::unordered_map<std::string, long long> labels;
    std::unordered_map<std::string, bool> labelKnown;
};

bool isDataDirective(const std::string& t, long long& size) {
    std::string first = t.substr(0, t.find_first_of(" \t"));
    std::string low = lowerCopy(first);

    auto countItems = [](const std::string& rest) -> long long {
        if (rest.find('"') != std::string::npos) return -1; // string literal
        if (trim(rest).empty()) return -1;
        long long n = 1;
        int depth = 0;
        for (char c : rest) {
            if (c == '(') ++depth;
            else if (c == ')') { if (depth > 0) --depth; }
            else if (c == ',' && depth == 0) ++n;
        }
        return n;
    };

    std::string rest = t.substr(first.size());

    if (low == "db" || low == "defb" || low == "defm") {
        size = countItems(rest);
        return size >= 0;
    }
    if (low == "dw" || low == "defw") {
        size = countItems(rest);
        if (size < 0) return false;
        size *= 2;
        return true;
    }
    if (low == "ds" || low == "defs") {
        std::string n = trim(rest);
        if (n.empty()) return false;
        for (char c : n) {
            if (!std::isdigit((unsigned char)c)) return false;
        }
        size = std::strtoll(n.c_str(), nullptr, 10);
        return true;
    }
    return false;
}

Layout computeLayout(const std::vector<AsmLine>& lines) {
    Layout lay;
    lay.addr.assign(lines.size(), 0);
    lay.known.assign(lines.size(), false);

    long long cur = 0;
    bool known = true;

    for (size_t i = 0; i < lines.size(); ++i) {
        lay.addr[i] = cur;
        lay.known[i] = known;

        const std::string& full = lines[i].text;
        std::string t = trim(full);
        if (t.empty() || t[0] == ';') continue;

        // A label occupies no bytes and is a potential jump target.
        if (!lines[i].instruction && t.back() == ':') {
            std::string name = trim(t.substr(0, t.size() - 1));
            if (!name.empty() && name.find_first_of(" \t") == std::string::npos) {
                // An unknown line in one function must not poison the layout
                // of every following function.  jp/jr targets are local, so
                // restart the relative address calculation at each function
                // label; inline asm lines are still sized where possible.
                if (name.rfind("__c8_f_", 0) == 0) {
                    cur = 0;
                    known = true;
                    lay.addr[i] = cur;
                    lay.known[i] = known;
                }
                lay.labels[name] = cur;
                lay.labelKnown[name] = known;
                continue;
            }
        }

        long long size = -1;
        Ins in;
        if (parseIns(full, in)) size = insSize(in);
        if (size < 0) {
            std::string first = t.substr(0, t.find_first_of(" \t"));
            std::string low = lowerCopy(first);
            if (low == "org") {
                // Only the initial "org" can be modelled; a later one moves
                // the program counter and invalidates all distances.
                if (cur != 0) known = false;
                size = 0;
            } else if (low == "device" || low == "savebin" ||
                       low == "output" || low == "include" || low == "end") {
                size = 0;
            } else if (isDataDirective(t, size)) {
                // size set above
            } else {
                known = false;
                size = 0;
            }
        }
        if (!known) continue;
        cur += size;
    }
    return lay;
}

// ---------------------------------------------------------------------------
// Rewrite rules
// ---------------------------------------------------------------------------

// "jp L" / "jr L" / "jp cc,L" / "jr cc,L" followed by the label "L:".
bool ruleJumpToNextLabel(const std::vector<AsmLine>& lines, size_t i,
                         const Ins& a) {
    if (a.mn != "jp" && a.mn != "jr") return false;
    std::string target;
    if (a.ops.size() == 1 && looksLikeLabel(a.ops[0])) {
        target = a.ops[0];
    } else if (a.ops.size() == 2 && isCond(a.ops[0]) &&
               looksLikeLabel(a.ops[1])) {
        target = a.ops[1];
    } else {
        return false;
    }
    if (i + 1 >= lines.size()) return false;
    if (lines[i + 1].instruction) return false;
    return lines[i + 1].text == target + ":";
}

bool ruleTailCall(const std::vector<AsmLine>& lines, size_t i, const Ins& a) {
    if (a.mn != "call" || a.ops.size() != 1) return false;
    if (!looksLikeLabel(a.ops[0])) return false;
    if (i + 1 >= lines.size() || !lines[i + 1].instruction) return false;
    Ins b;
    if (!parseIns(lines[i + 1].text, b)) return false;
    return b.mn == "ret" && b.ops.empty();
}

bool ruleStoreReload(const std::vector<AsmLine>& lines, size_t i,
                     const Ins& a) {
    if (a.mn != "ld" || a.ops.size() != 2) return false;
    std::string mem;
    if (!isMemOperand(a.ops[0], mem)) return false;
    if (!isRegisterDest(a.ops[1])) return false;
    if (i + 1 >= lines.size() || !lines[i + 1].instruction) return false;

    Ins b;
    if (!parseIns(lines[i + 1].text, b)) return false;
    if (b.mn != "ld" || b.ops.size() != 2) return false;
    if (b.ops[0] != a.ops[1]) return false;
    std::string mem2;
    if (!isMemOperand(b.ops[1], mem2)) return false;
    return mem2 == mem;
}

// Two consecutive loads into the same register: the first is dead.
bool ruleDeadLoad(const std::vector<AsmLine>& lines, size_t i, const Ins& a) {
    if (a.mn != "ld" || a.ops.size() != 2) return false;
    if (!isRegisterDest(a.ops[0])) return false;
    if (i + 1 >= lines.size() || !lines[i + 1].instruction) return false;

    Ins b;
    if (!parseIns(lines[i + 1].text, b)) return false;
    if (b.mn != "ld" || b.ops.size() != 2) return false;
    // "ld x,x" does not overwrite x, so the preceding load is still needed.
    if (b.ops[0] == b.ops[1]) return false;
    return b.ops[0] == a.ops[0] && isRegisterDest(b.ops[0]);
}

// Unconditional transfer: everything up to the next label is unreachable.
bool isUnconditionalTransfer(const Ins& a) {
    if (a.mn == "ret" && a.ops.empty()) return true;
    if (a.mn == "jp" && a.ops.size() == 1 && looksLikeLabel(a.ops[0]))
        return true;
    if (a.mn == "jr" && a.ops.size() == 1 && looksLikeLabel(a.ops[0]))
        return true;
    return false;
}

// Instructions after which control cannot fall through to the next line.
// Unlike isUnconditionalTransfer this also accepts the indirect and restart
// forms, which are barriers even though they do not name a label.
bool endsControlFlow(const Ins& a) {
    if ((a.mn == "ret" || a.mn == "reti" || a.mn == "retn") &&
        a.ops.empty())
        return true;
    if ((a.mn == "jp" || a.mn == "jr") && a.ops.size() == 1) return true;
    if (a.mn == "rst" && a.ops.size() == 1) return true;
    return false;
}

// Recognise a direct jump to "from" and produce the equivalent jump to "to".
// All rewritten references become jp; the later jp->jr shortening pass will
// tighten them again when the new target is inside the relative range.
bool redirectLabelJump(const Ins& in, const std::string& from,
                       const std::string& to, std::string& replacement) {
    if (in.mn != "jp" && in.mn != "jr") return false;
    std::string cond;
    if (in.ops.size() == 1 && looksLikeLabel(in.ops[0]) &&
        in.ops[0] == from) {
        // unconditional
    } else if (in.ops.size() == 2 && isCond(in.ops[0]) &&
               looksLikeLabel(in.ops[1]) && in.ops[1] == from) {
        cond = in.ops[0];
    } else {
        return false;
    }
    replacement = "        jp ";
    if (!cond.empty()) replacement += cond + ", ";
    replacement += to;
    return true;
}

// "ld a,(m); inc/dec a; ld (m),a" (and the add/sub 1 forms) can update memory
// in place through HL.  For add/sub the carry flag differs, but codegen never
// consumes a carry across a statement boundary: every flag reader is preceded
// by the instruction that sets the flags it needs.
bool ruleIncDecMemory(const std::vector<AsmLine>& lines, size_t i, const Ins& a,
                      std::string& mem, bool& increment) {
    if (a.mn != "ld" || a.ops.size() != 2) return false;
    if (a.ops[0] != "a" || !isMemOperand(a.ops[1], mem)) return false;
    // "(hl)" and friends name a register, not an address we could load.
    if (isReg16(mem) || mem == "ix" || mem == "iy" || mem == "c") return false;
    std::string memLower = lowerCopy(mem);
    if (memLower.find("ix") != std::string::npos ||
        memLower.find("iy") != std::string::npos)
        return false;
    if (i + 2 >= lines.size()) return false;
    if (!lines[i + 1].instruction || !lines[i + 2].instruction) return false;

    Ins b;
    if (!parseIns(lines[i + 1].text, b)) return false;
    if (b.mn == "inc" && b.ops.size() == 1 && b.ops[0] == "a") {
        increment = true;
    } else if (b.mn == "dec" && b.ops.size() == 1 && b.ops[0] == "a") {
        increment = false;
    } else if (b.mn == "add" && b.ops.size() == 2 && b.ops[0] == "a" &&
        b.ops[1] == "1") {
        increment = true;
    } else if (b.mn == "sub" && b.ops.size() == 1 && b.ops[0] == "1") {
        increment = false;
    } else {
        return false;
    }

    Ins c;
    if (!parseIns(lines[i + 2].text, c)) return false;
    if (c.mn != "ld" || c.ops.size() != 2 || c.ops[1] != "a") return false;
    std::string mem2;
    return isMemOperand(c.ops[0], mem2) && mem2 == mem;
}

// "ld d,h" + "ld e,l" + "ld h,d" + "ld l,e": the copy back to HL is a no-op
// because HL was not changed in between (same for the BC pair).
bool rulePairRoundTrip(const std::vector<AsmLine>& lines, size_t i) {
    if (i + 3 >= lines.size()) return false;
    for (size_t k = 0; k < 4; ++k)
        if (!lines[i + k].instruction) return false;

    Ins a, b, c, d;
    if (!parseIns(lines[i + 0].text, a) || !parseIns(lines[i + 1].text, b) ||
        !parseIns(lines[i + 2].text, c) || !parseIns(lines[i + 3].text, d))
        return false;

    auto ld = [](const Ins& in, const char* x, const char* y) {
        return in.mn == "ld" && in.ops.size() == 2 && in.ops[0] == x &&
               in.ops[1] == y;
    };
    if (ld(a, "d", "h") && ld(b, "e", "l") && ld(c, "h", "d") &&
        ld(d, "l", "e"))
        return true;
    if (ld(a, "b", "h") && ld(b, "c", "l") && ld(c, "h", "b") &&
        ld(d, "l", "c"))
        return true;
    return false;
}

// "ld l,a" leaves A equal to L.  A following 16-bit zero test normally does
// "ld a,h; or l"; it can instead test "or h" without reloading A.
bool ruleZeroTestAEqualsL(const std::vector<AsmLine>& lines, size_t i,
                          const Ins& a) {
    if (a.mn != "ld" || a.ops.size() != 2 || a.ops[0] != "l" ||
        a.ops[1] != "a")
        return false;
    if (i + 2 >= lines.size() || !lines[i + 1].instruction ||
        !lines[i + 2].instruction)
        return false;
    Ins b, c;
    if (!parseIns(lines[i + 1].text, b) || !parseIns(lines[i + 2].text, c))
        return false;
    if (b.mn != "ld" || b.ops.size() != 2 || b.ops[0] != "a" ||
        b.ops[1] != "h")
        return false;
    return c.mn == "or" && c.ops.size() == 1 && c.ops[0] == "l";
}

// whose value is not observable after the call: the store is dead.
bool ruleDeadLocalStore(const std::vector<AsmLine>& lines, size_t i,
                        const Ins& a,
                        const std::unordered_set<std::string>& droppable) {
    if (a.mn != "ld" || a.ops.size() != 2) return false;
    std::string mem;
    if (!isMemOperand(a.ops[0], mem)) return false;
    if (!droppable.count(mem)) return false;
    if (i + 1 >= lines.size() || !lines[i + 1].instruction) return false;
    Ins b;
    if (!parseIns(lines[i + 1].text, b)) return false;
    return b.mn == "ret" && b.ops.empty();
}

bool convertOneJpToJr(std::vector<AsmLine>& lines, OptimizeStats& stats) {
    Layout lay = computeLayout(lines);
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].instruction || !lay.known[i]) continue;
        Ins in;
        if (!parseIns(lines[i].text, in) || in.mn != "jp") continue;

        std::string target;
        std::string cond;
        if (in.ops.size() == 1) {
            target = in.ops[0];
        } else if (in.ops.size() == 2 && isCond(in.ops[0])) {
            cond = in.ops[0];
            target = in.ops[1];
        } else {
            continue;
        }
        if (!looksLikeLabel(target)) continue;
        if (!cond.empty() && !isJrCond(cond)) continue;
        // Layout addresses restart at each function label.  Only compiler
        // block labels are therefore relative to the current function; a
        // cross-function tail jump must stay an absolute JP.
        if (target.rfind("__c8_L_", 0) != 0) continue;

        auto it = lay.labels.find(target);
        if (it == lay.labels.end()) continue;
        auto k = lay.labelKnown.find(target);
        if (k == lay.labelKnown.end() || !k->second) continue;

        long long disp = it->second - (lay.addr[i] + 2);
        if (disp < -128 || disp > 127) continue;

        lines[i].text = cond.empty() ? ("        jr " + target)
                                     : ("        jr " + cond + ", " + target);
        stats.jrConversions++;
        stats.rewrites++;
        return true;
    }
    return false;
}

} // namespace

bool mentionsLabel(const std::string& text, const std::string& label) {
    size_t pos = 0;
    while ((pos = text.find(label, pos)) != std::string::npos) {
        size_t end = pos + label.size();
        bool leftOk = pos == 0 ||
            !(std::isalnum((unsigned char)text[pos - 1]) ||
              text[pos - 1] == '_');
        bool rightOk = end >= text.size() ||
            !(std::isalnum((unsigned char)text[end]) || text[end] == '_');
        if (leftOk && rightOk) return true;
        pos = end;
    }
    return false;
}

std::string normalized(const std::string& s) {
    std::string out;
    for (char c : s)
        if (!std::isspace((unsigned char)c))
            out += (char)std::tolower((unsigned char)c);
    return out;
}

// "ld (slot),a" followed by inline-asm "ld a,(slot)" is a redundant round
// trip: the store leaves A intact, so the asm reload can go.  The dead-store
// pass below then removes the store if nothing else uses the slot.
bool foldStoreAsmReload(std::vector<AsmLine>& lines, OptimizeStats& stats,
                        const std::unordered_set<std::string>& foldableStores) {
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        if (!lines[i].instruction || lines[i + 1].instruction) continue;
        Ins a;
        if (!parseIns(lines[i].text, a)) continue;
        if (a.mn != "ld" || a.ops.size() != 2) continue;
        std::string mem;
        if (!isMemOperand(a.ops[0], mem)) continue;
        if (mem.rfind("__c8_t_", 0) != 0 && !foldableStores.count(mem))
            continue;
        if (a.ops[1] != "a" && a.ops[1] != "hl") continue;
        std::string want = "ld" + a.ops[1] + ",(" + mem + ")";
        if (normalized(lines[i + 1].text) != want) continue;
        lines.erase(lines.begin() + i + 1);
        stats.rewrites++;
        stats.removed++;
        return true;
    }
    return false;
}

// Stores into compiler-private temp slots or non-volatile automatic
// local/parameter slots are unobservable when no other instruction reads the
// slot; other stores to the same slot do not count as reads.  This removes
// parameter materialization that the asm-reload fold turned into pure overhead.
bool removeOneDeadTempStore(std::vector<AsmLine>& lines, OptimizeStats& stats,
                            const std::unordered_set<std::string>& foldableStores) {
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].instruction) continue;
        Ins a;
        if (!parseIns(lines[i].text, a)) continue;
        if (a.mn != "ld" || a.ops.size() != 2) continue;
        std::string mem;
        if (!isMemOperand(a.ops[0], mem)) continue;
        if (mem.rfind("__c8_t_", 0) != 0 && !foldableStores.count(mem))
            continue;
        if (mem.find('+') != std::string::npos) continue;
        bool used = false;
        for (size_t j = 0; j < lines.size(); ++j) {
            if (j == i) continue;
            if (trim(lines[j].text) == mem + ":") continue;
            if (!mentionsLabel(lines[j].text, mem)) continue;
            Ins other;
            std::string otherMem;
            if (lines[j].instruction && parseIns(lines[j].text, other) &&
                other.mn == "ld" && other.ops.size() == 2 &&
                isMemOperand(other.ops[0], otherMem) && otherMem == mem) {
                // Another store to the same slot is not a read.
                continue;
            }
            used = true;
            break;
        }
        if (used) continue;
        lines.erase(lines.begin() + i);
        stats.rewrites++;
        stats.removed++;
        return true;
    }
    return false;
}

bool isPushablePair(const std::string& r) {
    return r == "bc" || r == "de" || r == "hl" || r == "ix";
}

bool directPairBytes(const std::string& p, std::string& hi, std::string& lo) {
    if (p == "bc") { hi = "b"; lo = "c"; return true; }
    if (p == "de") { hi = "d"; lo = "e"; return true; }
    if (p == "hl") { hi = "h"; lo = "l"; return true; }
    return false;
}

// "ld (slot),rr" followed immediately by "ld rr2,(slot)" is only a register
// transfer when the slot is not used anywhere else.  For BC/DE/HL a pair of
// byte moves is faster than push/pop; push/pop is needed only when IX is one
// of the pairs (its high/low bytes have no documented move instructions).
bool rulePairTransfer(
    const std::vector<AsmLine>& lines, size_t i, const Ins& a,
    const std::unordered_set<std::string>& foldableStores,
    std::string& firstIns, std::string& secondIns) {
    if (a.mn != "ld" || a.ops.size() != 2) return false;
    std::string mem;
    if (!isMemOperand(a.ops[0], mem)) return false;
    if (!isPushablePair(a.ops[1])) return false;
    if (i + 1 >= lines.size() || !lines[i + 1].instruction) return false;

    Ins b;
    if (!parseIns(lines[i + 1].text, b)) return false;
    if (b.mn != "ld" || b.ops.size() != 2) return false;
    std::string mem2;
    if (!isMemOperand(b.ops[1], mem2)) return false;
    if (mem2 != mem) return false;
    if (!isPushablePair(b.ops[0])) return false;
    if (b.ops[0] == a.ops[1]) return false;
    if (mem.find('+') != std::string::npos) return false;
    if (mem.rfind("__c8_t_", 0) != 0 && !foldableStores.count(mem))
        return false;

    // The store's side effect must be unobservable after replacing it.
    for (size_t j = 0; j < lines.size(); ++j) {
        if (j == i || j == i + 1) continue;
        if (trim(lines[j].text) == mem + ":") continue;
        if (mentionsLabel(lines[j].text, mem)) return false;
    }

    std::string src = a.ops[1];
    std::string dst = b.ops[0];
    std::string shi, slo, dhi, dlo;
    if (directPairBytes(src, shi, slo) &&
        directPairBytes(dst, dhi, dlo)) {
        firstIns = "        ld " + dhi + ", " + shi;
        secondIns = "        ld " + dlo + ", " + slo;
    } else {
        firstIns = "        push " + src;
        secondIns = "        pop " + dst;
    }
    return true;
}

bool invertCond(std::string& c) {
    if (c == "z") { c = "nz"; return true; }
    if (c == "nz") { c = "z"; return true; }
    if (c == "c") { c = "nc"; return true; }
    if (c == "nc") { c = "c"; return true; }
    return false;
}

// "jr cc, X; jr Y; X:" -> "jr !cc, Y; X:"
bool ruleInvertCondJump(const std::vector<AsmLine>& lines, size_t i,
                        const Ins& a, OptimizeStats& stats,
                        std::string& replacement) {
    if (a.mn != "jr" || a.ops.size() != 2) return false;
    std::string cond = a.ops[0];
    if (!invertCond(cond)) return false;
    std::string target = a.ops[1];
    if (i + 2 >= lines.size() || !lines[i + 1].instruction)
        return false;
    Ins b;
    if (!parseIns(lines[i + 1].text, b)) return false;
    if (b.mn != "jr" || b.ops.size() != 1) return false;
    if (trim(lines[i + 2].text) != target + ":") return false;
    replacement = "        jr " + cond + ", " + b.ops[0];
    stats.rewrites++;
    stats.removed++;
    return true;
}

// "ld a,(M); or a; jr cc,L; ld a,(M)" -> drop the second load: A and M are
// unchanged by the test, so the body sees the already-loaded byte.
bool ruleRedundantReload(const std::vector<AsmLine>& lines, size_t i,
                         const Ins& a) {
    if (a.mn != "ld" || a.ops.size() != 2 || a.ops[0] != "a") return false;
    std::string mem;
    if (!isMemOperand(a.ops[1], mem)) return false;
    if (i < 3) return false;
    Ins first, test, jump;
    if (!lines[i - 3].instruction || !parseIns(lines[i - 3].text, first))
        return false;
    if (first.mn != "ld" || first.ops.size() != 2 || first.ops[1] != a.ops[1])
        return false;
    if (!lines[i - 2].instruction || !parseIns(lines[i - 2].text, test))
        return false;
    if (test.mn != "or") return false;
    if (!lines[i - 1].instruction || !parseIns(lines[i - 1].text, jump))
        return false;
    if (jump.mn != "jr" && jump.mn != "jp") return false;
    if (jump.ops.size() != 2) return false;
    return true;
}

// Stores to a non-observable automatic local/parameter whose slot is never
// read in the function are dead.  Unlike the "store before ret" rule this
// also covers stores in the middle of the body.
void removeDeadSlotStores(std::vector<AsmLine>& lines,
                          const std::unordered_set<std::string>& droppable,
                          OptimizeStats& stats) {
    for (const std::string& label : droppable) {
        bool read = false;
        for (const AsmLine& line : lines) {
            if (!mentionsLabel(line.text, label)) continue;
            if (trim(line.text) == label + ":") continue;
            Ins ins;
            std::string mem;
            if (line.instruction && parseIns(line.text, ins) &&
                ins.mn == "ld" && ins.ops.size() == 2 &&
                isMemOperand(ins.ops[0], mem) && mem == label)
                continue;  // a store, not a read
            read = true;
            break;
        }
        if (read) continue;
        for (size_t i = 0; i < lines.size();) {
            Ins ins;
            std::string mem;
            if (lines[i].instruction && parseIns(lines[i].text, ins) &&
                ins.mn == "ld" && ins.ops.size() == 2 &&
                isMemOperand(ins.ops[0], mem) && mem == label) {
                lines.erase(lines.begin() + i);
                stats.rewrites++;
                stats.removed++;
                continue;
            }
            ++i;
        }
    }
}

// Remove BSS slots for compiler-private temporaries and automatic
// local/parameter slots whose label no longer appears anywhere in the final
// assembly.
void pruneUnusedBss(std::vector<AsmLine>& lines, OptimizeStats& stats) {
    size_t bssStart = lines.size(), bssEnd = lines.size();
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string t = trim(lines[i].text);
        if (t == "__c8_bss_start:") bssStart = i;
        if (t == "__c8_bss_end:") { bssEnd = i; break; }
    }
    if (bssStart == lines.size() || bssEnd == lines.size()) return;

    for (size_t i = bssStart + 1; i < bssEnd;) {
        std::string t = trim(lines[i].text);
        if (t.size() < 2 || t.back() != ':') { ++i; continue; }
        std::string label = t.substr(0, t.size() - 1);
        if (label.rfind("__c8_t_", 0) != 0 &&
            label.rfind("__c8_l_", 0) != 0 &&
            label.rfind("__c8_p_", 0) != 0) {
            ++i;
            continue;
        }
        size_t blockEnd = i + 1;
        while (blockEnd < bssEnd) {
            std::string b = trim(lines[blockEnd].text);
            if (b.size() >= 2 && b.back() == ':') break;
            ++blockEnd;
        }
        bool used = false;
        for (size_t k = 0; k < lines.size(); ++k) {
            if (k >= i && k < blockEnd) continue;
            if (mentionsLabel(lines[k].text, label)) { used = true; break; }
        }
        if (used) { i = blockEnd; continue; }
        lines.erase(lines.begin() + i, lines.begin() + blockEnd);
        bssEnd -= blockEnd - i;
        stats.rewrites++;
        stats.removed += (long)(blockEnd - i);
    }
}

// ---------------------------------------------------------------------------
// Byte-register equality dataflow.  This removes redundant register copies
// such as "ld h,d; ld l,e" at a loop head when both incoming paths already
// have H==D and L==E.
// ---------------------------------------------------------------------------

int regIndex(const std::string& r) {
    if (r == "a") return 0;
    if (r == "b") return 1;
    if (r == "c") return 2;
    if (r == "d") return 3;
    if (r == "e") return 4;
    if (r == "h") return 5;
    if (r == "l") return 6;
    return -1;
}

const char* byteRegName(int idx) {
    static const char* names[] = {"a", "b", "c", "d", "e", "h", "l"};
    if (idx < 0 || idx >= 7) return "";
    return names[idx];
}

int eqBit(int a, int b) {
    if (a > b) std::swap(a, b);
    return a * 7 + b;
}

bool eqHas(uint64_t s, int a, int b) {
    if (a == b) return true;
    if (a < 0 || b < 0) return false;
    return (s & (1ULL << eqBit(a, b))) != 0;
}

uint64_t eqClearReg(uint64_t s, int r) {
    if (r < 0) return s;
    for (int x = 0; x < 7; ++x)
        if (x != r) s &= ~(1ULL << eqBit(r, x));
    return s;
}

uint64_t eqAssignReg(uint64_t s, int dst, int src) {
    if (dst < 0) return s;
    if (dst == src) return s;
    uint64_t old = s;
    s = eqClearReg(s, dst);
    for (int x = 0; x < 7; ++x)
        if (x == src || eqHas(old, src, x))
            s |= 1ULL << eqBit(dst, x);
    return s;
}

bool pairBytes(const std::string& p, int& lo, int& hi) {
    if (p == "bc") { lo = 1; hi = 2; return true; }
    if (p == "de") { lo = 3; hi = 4; return true; }
    if (p == "hl") { lo = 5; hi = 6; return true; }
    return false;
}

uint64_t applyEquality(uint64_t s, const Ins& in) {
    const std::string& m = in.mn;
    auto clearRegName = [&](const std::string& r) {
        s = eqClearReg(s, regIndex(r));
    };
    auto clearPairName = [&](const std::string& p) {
        int a, b;
        if (pairBytes(p, a, b)) {
            s = eqClearReg(s, a);
            s = eqClearReg(s, b);
        }
    };

    if (m == "ld" && in.ops.size() == 2) {
        const std::string& d = in.ops[0];
        const std::string& q = in.ops[1];
        int d1, d2, s1, s2;
        bool dp = pairBytes(d, d1, d2);
        bool sp = pairBytes(q, s1, s2);
        if (dp) {
            if (d == q) return s;
            s = eqClearReg(s, d1);
            s = eqClearReg(s, d2);
            if (sp) {
                s = eqAssignReg(s, d1, s1);
                s = eqAssignReg(s, d2, s2);
            }
            return s;
        }
        int dr = regIndex(d);
        if (dr >= 0) {
            int sr = regIndex(q);
            if (sr >= 0) return eqAssignReg(s, dr, sr);
            return eqClearReg(s, dr);
        }
        return s;
    }
    if (m == "pop" && in.ops.size() == 1) {
        if (in.ops[0] == "af") return eqClearReg(s, 0);
        clearPairName(in.ops[0]);
        return s;
    }
    if (m == "push") return s;
    if (m == "call" || m == "rst" || m == "ex" || m == "exx") return 0;
    if (m == "inc" || m == "dec") {
        if (!in.ops.empty()) {
            if (regIndex(in.ops[0]) >= 0) clearRegName(in.ops[0]);
            else clearPairName(in.ops[0]);
        }
        return s;
    }
    if (m == "djnz") {
        s = eqClearReg(s, 1);
        return s;
    }
    if (m == "add" || m == "adc" || m == "sbc") {
        if (!in.ops.empty() && in.ops[0] == "hl") {
            s = eqClearReg(s, 5);
            s = eqClearReg(s, 6);
        } else {
            s = eqClearReg(s, 0);
        }
        return s;
    }
    if (m == "sub" || m == "and" || m == "or" || m == "xor" ||
        m == "cp" || m == "neg" || m == "cpl") {
        s = eqClearReg(s, 0);
        return s;
    }
    if (m == "sla" || m == "sra" || m == "srl" || m == "sll" ||
        m == "rl" || m == "rr" || m == "rlc" || m == "rrc" ||
        m == "set" || m == "res") {
        if (!in.ops.empty()) clearRegName(in.ops.back());
        return s;
    }
    if (m == "in" && !in.ops.empty()) {
        clearRegName(in.ops[0]);
        return s;
    }
    if (m == "ldi" || m == "ldd" || m == "ldir" || m == "lddr") {
        for (int r : {1, 2, 3, 4, 5, 6}) s = eqClearReg(s, r);
        return s;
    }
    if (m == "cpir" || m == "cpdr") {
        for (int r : {1, 2, 5, 6}) s = eqClearReg(s, r);
        return s;
    }
    if (m == "nop" || m == "halt" || m == "di" || m == "ei" ||
        m == "jp" || m == "jr" || m == "ret" || m == "bit" ||
        m == "out")
        return s;
    // Unknown instruction: be conservative.
    return 0;
}

std::string labelNameOf(const std::string& text) {
    std::string t = trim(text);
    size_t semi = t.find(';');
    if (semi != std::string::npos) t = trim(t.substr(0, semi));
    if (t.empty() || t.back() != ':') return "";
    t.pop_back();
    t = trim(t);
    return looksLikeLabel(t) ? t : "";
}

std::vector<size_t> successorsOf(const std::vector<AsmLine>& lines, size_t i,
                                 const Ins* ins,
                                 const std::unordered_map<std::string, size_t>& labels) {
    std::vector<size_t> out;
    auto add = [&](const std::string& target) {
        auto it = labels.find(target);
        if (it != labels.end()) out.push_back(it->second);
    };
    auto addNext = [&]() {
        if (i + 1 < lines.size()) out.push_back(i + 1);
    };
    if (!ins) {
        addNext();
        return out;
    }
    if (ins->mn == "ret") {
        if (!ins->ops.empty()) addNext();
        return out;
    }
    if (ins->mn == "halt") return out;
    if (ins->mn == "jp" || ins->mn == "jr") {
        if (ins->ops.size() == 1 && looksLikeLabel(ins->ops[0])) {
            add(ins->ops[0]);
        } else if (ins->ops.size() == 2 && isCond(ins->ops[0]) &&
                   looksLikeLabel(ins->ops[1])) {
            add(ins->ops[1]);
            addNext();
        }
        return out;
    }
    if (ins->mn == "djnz") {
        if (!ins->ops.empty()) add(ins->ops[0]);
        addNext();
        return out;
    }
    addNext();
    return out;
}

bool redundantRegisterLd(const Ins& in, uint64_t s) {
    if (in.mn != "ld" || in.ops.size() != 2) return false;
    int d1, d2, s1, s2;
    if (pairBytes(in.ops[0], d1, d2) &&
        pairBytes(in.ops[1], s1, s2)) {
        return eqHas(s, d1, s1) && eqHas(s, d2, s2);
    }
    int dr = regIndex(in.ops[0]);
    int sr = regIndex(in.ops[1]);
    return dr >= 0 && sr >= 0 && eqHas(s, dr, sr);
}

std::vector<uint32_t> computeLiveOut(const std::vector<AsmLine>& lines,
                                     bool userCallsPreservePairs);

void removeRedundantRegisterCopies(std::vector<AsmLine>& lines,
                                   OptimizeStats& stats,
                                   bool propagateSources) {
    size_t n = lines.size();
    std::unordered_map<std::string, size_t> labels;
    for (size_t i = 0; i < n; ++i) {
        if (lines[i].instruction) continue;
        std::string name = labelNameOf(lines[i].text);
        if (!name.empty() && !labels.count(name)) labels[name] = i;
    }

    std::vector<uint64_t> in(n, 0);
    std::vector<char> known(n, 0);
    std::vector<size_t> work;
    auto seed = [&](size_t i) {
        if (!known[i]) {
            known[i] = 1;
            in[i] = 0;
            work.push_back(i);
        }
    };
    for (size_t i = 0; i < n; ++i) {
        if (lines[i].instruction) continue;
        std::string name = labelNameOf(lines[i].text);
        if (!name.empty() && name.rfind("__c8_f_", 0) == 0) seed(i);
    }
    if (n > 0) seed(0);

    while (!work.empty()) {
        size_t i = work.back();
        work.pop_back();
        Ins ins;
        bool isIns = lines[i].instruction && parseIns(lines[i].text, ins);
        uint64_t s = in[i];
        if (isIns) {
            s = applyEquality(s, ins);
        } else {
            std::string name = labelNameOf(lines[i].text);
            std::string t = trim(lines[i].text);
            if (name.empty() && !t.empty() && t[0] != ';') s = 0;
        }
        for (size_t succ : successorsOf(lines, i, isIns ? &ins : nullptr,
                                        labels)) {
            if (!known[succ]) {
                known[succ] = 1;
                in[succ] = s;
                work.push_back(succ);
            } else {
                uint64_t merged = in[succ] & s;
                if (merged != in[succ]) {
                    in[succ] = merged;
                    work.push_back(succ);
                }
            }
        }
    }

    std::vector<uint32_t> liveOut;
    if (propagateSources) liveOut = computeLiveOut(lines, true);

    std::vector<AsmLine> out;
    out.reserve(lines.size());
    for (size_t i = 0; i < n; ++i) {
        if (lines[i].instruction && known[i]) {
            Ins ins;
            if (parseIns(lines[i].text, ins)) {
                if (redundantRegisterLd(ins, in[i])) {
                    stats.rewrites++;
                    stats.removed++;
                    continue;
                }
                if (ins.mn == "ex" && ins.ops.size() == 2 &&
                    ((ins.ops[0] == "de" && ins.ops[1] == "hl") ||
                     (ins.ops[0] == "hl" && ins.ops[1] == "de")) &&
                    eqHas(in[i], regIndex("d"), regIndex("h")) &&
                    eqHas(in[i], regIndex("e"), regIndex("l"))) {
                    // Swapping two pairs that are byte-for-byte equal.
                    stats.rewrites++;
                    stats.removed++;
                    continue;
                }
                if (propagateSources && ins.mn == "ld" && ins.ops.size() == 2 &&
                    isReg8(ins.ops[0]) && isReg8(ins.ops[1])) {
                    int src = regIndex(ins.ops[1]);
                    int canonical = src;
                    for (int c = 0; c < 7; ++c) {
                        if (eqHas(in[i], src, c)) {
                            canonical = c;
                            break;
                        }
                    }
                    if (canonical == src) {
                        // The usual canonical choice is the lowest-numbered
                        // equal register, but the source itself stops that
                        // search.  If it is the only remaining candidate,
                        // prefer an equal register whose value is dead after
                        // this copy: a preceding copy then becomes dead and
                        // the chain collapses (L<-H, E<-L, A<-E -> A<-H).
                        for (int c = 0; c < 7; ++c) {
                            if (c == src || !eqHas(in[i], src, c))
                                continue;
                            if ((liveOut[i] & (1u << c)) == 0) {
                                canonical = c;
                                break;
                            }
                        }
                    }
                    if (canonical != src) {
                        if (regIndex(ins.ops[0]) == canonical) {
                            stats.rewrites++;
                            stats.removed++;
                            continue;
                        }
                        AsmLine rewritten = lines[i];
                        rewritten.text = "        ld " + ins.ops[0] + ", " +
                                         byteRegName(canonical);
                        out.push_back(rewritten);
                        stats.rewrites++;
                        continue;
                    }
                }
            }
        }
        out.push_back(lines[i]);
    }
    lines.swap(out);
}

// Remove a repeated load of the same immediate into A, and a repeated XOR A
// when the flags from the earlier XOR A are still intact.  This is what turns
// "xor a; ld (x),a; xor a; ld (y),a" into a single zeroing.
bool parseImmediateByte(const std::string& s, int& value) {
    if (s.empty()) return false;
    const char* begin = s.c_str();
    int base = 10;
    if (s[0] == '$') {
        base = 16;
        begin++;
    } else if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        begin += 2;
    }
    char* end = nullptr;
    long v = std::strtol(begin, &end, base);
    if (!end || *end != '\0' || v < 0 || v > 255) return false;
    value = (int)v;
    return true;
}

bool parseImmediate16(const std::string& s, int& value) {
    if (s.empty()) return false;
    const char* begin = s.c_str();
    int base = 10;
    if (s[0] == '$') {
        base = 16;
        begin++;
    } else if (s.size() > 2 && s[0] == '0' &&
               (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        begin += 2;
    }
    char* end = nullptr;
    long v = std::strtol(begin, &end, base);
    if (!end || *end != '\0' || v < 0 || v > 65535) return false;
    value = (int)v;
    return true;
}

// True when the current flags are overwritten before any instruction reads
// them.  A replacement that changes flags (for example ld a,0 -> xor a) is
// safe only in this situation.
bool flagsKilledBeforeUse(const std::vector<AsmLine>& lines, size_t from,
                          bool callsKillFlags = false) {
    for (size_t i = from; i < lines.size(); ++i) {
        if (!lines[i].instruction) {
            std::string t = trim(lines[i].text);
            if (t.empty() || t[0] == ';') {
                ++i;
                continue;
            }
            std::string name = labelNameOf(t);
            if (name.empty()) return false;
            // Internal block labels are no-ops on the scanned path.  Anything
            // else (functions, data, inline-asm labels) is a boundary.
            if (name.rfind("__c8_L_", 0) != 0) return false;
            continue;
        }
        Ins in;
        if (!parseIns(lines[i].text, in)) return false;
        if (callsKillFlags && (in.mn == "call" || in.mn == "rst"))
            return true;
        const std::string& m = in.mn;
        if (m == "ld") {
            if (in.ops.size() == 2 && in.ops[0] == "a" &&
                (in.ops[1] == "i" || in.ops[1] == "r"))
                return false;
            continue;
        }
        if (m == "push") {
            if (in.ops.size() == 1 && in.ops[0] == "af") return false;
            continue;
        }
        if (m == "pop") {
            if (in.ops.size() == 1 && in.ops[0] == "af") return true;
            continue;
        }
        if ((m == "inc" || m == "dec") && in.ops.size() == 1 &&
            (in.ops[0] == "bc" || in.ops[0] == "de" ||
             in.ops[0] == "hl" || in.ops[0] == "ix" ||
             in.ops[0] == "iy"))
            continue;
        if (m == "nop" || m == "exx" || m == "set" || m == "res" ||
            m == "out") {
            continue;
        }
        if (m == "ex") {
            for (const auto& op : in.ops)
                if (op == "af") return false;
            continue;
        }
        if (m == "in") {
            if (in.ops.size() == 2 && in.ops[0] == "a" &&
                lowerCopy(in.ops[1]) != "(c)")
                continue;
            return false;
        }
        if (m == "cp" || m == "and" || m == "or" || m == "xor" ||
            m == "sub" || m == "neg")
            return true;
        if (m == "add") {
            if (!in.ops.empty() && in.ops[0] == "a") return true;
            return false;
        }
        if (m == "sla" || m == "sra" || m == "srl" || m == "sll" ||
            m == "rlc" || m == "rrc")
            return true;
        return false;
    }
    return false;
}

void removeRedundantALoads(std::vector<AsmLine>& lines, OptimizeStats& stats) {
    bool knownA = false;
    int aval = 0;
    bool xorFlags = false;
    std::vector<AsmLine> out;
    out.reserve(lines.size());

    for (const AsmLine& line : lines) {
        if (!line.instruction) {
            std::string name = labelNameOf(line.text);
            std::string t = trim(line.text);
            if (!name.empty() || (!t.empty() && t[0] != ';')) {
                knownA = false;
                xorFlags = false;
            }
            out.push_back(line);
            continue;
        }
        Ins in;
        if (!parseIns(line.text, in)) {
            knownA = false;
            xorFlags = false;
            out.push_back(line);
            continue;
        }

        if (in.mn == "xor" && in.ops.size() == 1 && in.ops[0] == "a") {
            if (knownA && aval == 0 && xorFlags) {
                stats.rewrites++;
                stats.removed++;
                continue;
            }
            knownA = true;
            aval = 0;
            xorFlags = true;
            out.push_back(line);
            continue;
        }

        if (in.mn == "ld" && in.ops.size() == 2 && in.ops[0] == "a") {
            int imm = 0;
            if (parseImmediateByte(in.ops[1], imm)) {
                if (knownA && aval == imm) {
                    stats.rewrites++;
                    stats.removed++;
                    continue;
                }
                knownA = true;
                aval = imm;
                out.push_back(line);
                continue;
            }
            knownA = false;
            out.push_back(line);
            continue;
        }

        // All other LD forms leave A and the flags untouched.
        if (in.mn == "ld" || in.mn == "nop") {
            out.push_back(line);
            continue;
        }

        knownA = false;
        xorFlags = false;
        out.push_back(line);
    }
    lines.swap(out);
}

// ---------------------------------------------------------------------------
// Register liveness / dead register-write elimination.
// ---------------------------------------------------------------------------

constexpr uint32_t kAllRegs = 0x7f;  // a b c d e h l

int regBitOf(const std::string& r) {
    if (r == "a") return 0;
    if (r == "b") return 1;
    if (r == "c") return 2;
    if (r == "d") return 3;
    if (r == "e") return 4;
    if (r == "h") return 5;
    if (r == "l") return 6;
    return -1;
}

uint32_t regMaskOf(const std::string& r) {
    int bit = regBitOf(r);
    return bit >= 0 ? (1u << bit) : 0u;
}

uint32_t pairMaskOf(const std::string& r) {
    if (r == "bc") return regMaskOf("b") | regMaskOf("c");
    if (r == "de") return regMaskOf("d") | regMaskOf("e");
    if (r == "hl") return regMaskOf("h") | regMaskOf("l");
    return 0;
}

uint32_t memAddressMask(const std::string& inner) {
    if (inner == "hl" || inner.rfind("hl+", 0) == 0 ||
        inner.rfind("hl-", 0) == 0) {
        return pairMaskOf("hl");
    }
    if (inner == "bc") return pairMaskOf("bc");
    if (inner == "de") return pairMaskOf("de");
    return 0;
}

uint32_t operandReadMask(const std::string& op) {
    if (isReg8(op)) return regMaskOf(op);
    if (op == "bc" || op == "de" || op == "hl") return pairMaskOf(op);
    if (op == "af") return regMaskOf("a");
    std::string inner;
    if (isMemOperand(op, inner)) return memAddressMask(inner);
    return 0;
}

// The codegen pattern for "load a 16-bit value, subtract a constant pair":
//   ld rr, const
//   ld hl, (__c8_t_...)
//   or a
//   sbc hl, rr
// (the two loads may be in the other order).  The slot is a compiler-private
// temporary, so no volatile or aliased access is involved.
bool matchLoadSubSequence(const std::vector<AsmLine>& lines, size_t start,
                          std::string& pair) {
    if (start + 4 > lines.size()) return false;
    for (size_t k = start; k < start + 4; ++k)
        if (!lines[k].instruction) return false;
    Ins lo0, lo1, clear, sub;
    if (!parseIns(lines[start].text, lo0) ||
        !parseIns(lines[start + 1].text, lo1) ||
        !parseIns(lines[start + 2].text, clear) ||
        !parseIns(lines[start + 3].text, sub)) {
        return false;
    }
    if (clear.mn != "or" || clear.ops.size() != 1 ||
        clear.ops[0] != "a" || sub.mn != "sbc" ||
        sub.ops.size() != 2 || sub.ops[0] != "hl") {
        return false;
    }
    pair = sub.ops[1];
    if (pair != "bc" && pair != "de") return false;
    auto isPairConst = [&](const Ins& in) {
        if (in.mn != "ld" || in.ops.size() != 2 || in.ops[0] != pair)
            return false;
        int value = 0;
        return parseImmediate16(in.ops[1], value);
    };
    auto isTempLoad = [&](const Ins& in) {
        if (in.mn != "ld" || in.ops.size() != 2 || in.ops[0] != "hl")
            return false;
        std::string inner;
        if (!isMemOperand(in.ops[1], inner)) return false;
        if (inner.rfind("__c8_t_", 0) != 0) return false;
        return memAddressMask(inner) == 0;
    };
    return (isPairConst(lo0) && isTempLoad(lo1)) ||
           (isTempLoad(lo0) && isPairConst(lo1));
}

// "ld b,h; ld c,l; pop hl; add hl,bc" (or the DE variant) followed by an
// instruction that overwrites the pair without reading it.  The popped value
// can be loaded directly into the other pair, and the add is commutative.
bool rulePopAddPair(const std::vector<AsmLine>& lines, size_t i,
                    std::string& pair) {
    if (i + 4 >= lines.size()) return false;
    for (size_t k = 0; k < 5; ++k)
        if (!lines[i + k].instruction) return false;

    Ins a, b, c, d, e;
    if (!parseIns(lines[i].text, a) || !parseIns(lines[i + 1].text, b) ||
        !parseIns(lines[i + 2].text, c) || !parseIns(lines[i + 3].text, d) ||
        !parseIns(lines[i + 4].text, e)) {
        return false;
    }
    if (a.mn != "ld" || b.mn != "ld" || c.mn != "pop" || d.mn != "add" ||
        a.ops.size() != 2 || b.ops.size() != 2 || c.ops.size() != 1 ||
        d.ops.size() != 2 || c.ops[0] != "hl" || d.ops[0] != "hl") {
        return false;
    }
    if (a.ops[0] == "b" && a.ops[1] == "h" && b.ops[0] == "c" &&
        b.ops[1] == "l" && d.ops[1] == "bc") {
        pair = "bc";
    } else if (a.ops[0] == "d" && a.ops[1] == "h" && b.ops[0] == "e" &&
               b.ops[1] == "l" && d.ops[1] == "de") {
        pair = "de";
    } else {
        return false;
    }
    uint32_t pm = pairMaskOf(pair);
    if (e.mn == "ld" && e.ops.size() == 2 && e.ops[0] == pair &&
        (operandReadMask(e.ops[1]) & pm) == 0)
        return true;
    if (e.mn == "pop" && e.ops.size() == 1 && e.ops[0] == pair)
        return true;
    return false;
}

uint32_t pushPopMask(const std::string& op) {
    if (isReg8(op)) return regMaskOf(op);
    if (op == "bc" || op == "de" || op == "hl" || op == "af")
        return op == "af" ? regMaskOf("a") : pairMaskOf(op);
    return 0;
}

void registerUseDef(const Ins& in, uint32_t& use, uint32_t& def) {
    use = kAllRegs;
    def = 0;
    const std::string& m = in.mn;
    const std::vector<std::string>& o = in.ops;

    if (m == "ld" && o.size() == 2) {
        const std::string& dst = o[0];
        const std::string& src = o[1];
        use = 0;
        use |= operandReadMask(src);
        if (isReg8(dst)) {
            def = regMaskOf(dst);
        } else if (dst == "bc" || dst == "de" || dst == "hl") {
            def = pairMaskOf(dst);
        } else {
            std::string inner;
            if (isMemOperand(dst, inner)) use |= memAddressMask(inner);
        }
        return;
    }
    if (m == "push" && o.size() == 1) {
        use = pushPopMask(o[0]);
        def = 0;
        return;
    }
    if (m == "pop" && o.size() == 1) {
        use = 0;
        def = pushPopMask(o[0]);
        return;
    }
    if (m == "ret") {
        // Be conservative about the return values; the flags are not needed
        // for dead-LD elimination because LD never changes flags.
        use = regMaskOf("a") | pairMaskOf("hl");
        def = 0;
        return;
    }
    if (m == "halt") {
        use = kAllRegs;
        def = 0;
        return;
    }

    auto writeMask = [&](const std::string& op) -> uint32_t {
        if (isReg8(op)) return regMaskOf(op);
        if (op == "bc" || op == "de" || op == "hl") return pairMaskOf(op);
        if (op == "af") return regMaskOf("a");
        return 0;
    };

    // "xor a" and "sub a" always produce zero, so the previous A value is
    // irrelevant even though A is also an implicit source in the ALU form.
    if ((m == "xor" || m == "sub") &&
        ((o.size() == 1 && o[0] == "a") ||
         (o.size() == 2 && o[0] == "a" && o[1] == "a"))) {
        use = 0;
        def = regMaskOf("a");
        return;
    }

    // Arithmetic and bitwise instructions.  Unknown forms keep the
    // conservative all-registers fallback.
    if (m == "add" || m == "adc" || m == "sbc" || m == "sub" ||
        m == "and" || m == "or" || m == "xor" || m == "cp") {
        if (o.size() == 2 && o[0] == "hl" &&
            (m == "add" || m == "adc" || m == "sbc")) {
            use = pairMaskOf("hl") | operandReadMask(o[1]);
            def = pairMaskOf("hl");
            return;
        }
        if (o.size() == 2 && o[0] == "a") {
            use = regMaskOf("a") | operandReadMask(o[1]);
            def = m == "cp" ? 0 : regMaskOf("a");
            return;
        }
        if (o.size() == 1) {
            use = regMaskOf("a") | operandReadMask(o[0]);
            def = m == "cp" ? 0 : regMaskOf("a");
            return;
        }
        return;
    }
    if (m == "inc" || m == "dec") {
        if (o.size() == 1) {
            std::string inner;
            uint32_t mask = writeMask(o[0]);
            if (mask) {
                use = mask;
                def = mask;
                return;
            }
            if (isMemOperand(o[0], inner)) {
                use = memAddressMask(inner);
                def = 0;
                return;
            }
            if (o[0] == "ix" || o[0] == "iy") {
                use = 0;
                def = 0;
                return;
            }
        }
        return;
    }
    if (m == "djnz") {
        use = regMaskOf("b");
        def = regMaskOf("b");
        return;
    }
    if (m == "neg" || m == "cpl" || m == "rlca" || m == "rrca" ||
        m == "rla" || m == "rra" || m == "daa") {
        use = regMaskOf("a");
        def = regMaskOf("a");
        return;
    }
    if (m == "scf" || m == "ccf" || m == "nop") {
        use = 0;
        def = 0;
        return;
    }
    if (m == "sla" || m == "sra" || m == "srl" || m == "sll" ||
        m == "rl" || m == "rr" || m == "rlc" || m == "rrc") {
        if (o.size() == 1) {
            std::string inner;
            uint32_t mask = writeMask(o[0]);
            if (mask) {
                use = mask;
                def = mask;
                return;
            }
            if (isMemOperand(o[0], inner)) {
                use = memAddressMask(inner);
                def = 0;
                return;
            }
            if (o[0] == "ix" || o[0] == "iy") {
                use = 0;
                def = 0;
                return;
            }
        }
        return;
    }
    if (m == "bit" && o.size() == 2) {
        std::string inner;
        if (isReg8(o[1])) {
            use = regMaskOf(o[1]);
        } else if (isMemOperand(o[1], inner)) {
            use = memAddressMask(inner);
        } else {
            return;
        }
        def = 0;
        return;
    }
    if ((m == "set" || m == "res") && o.size() == 2) {
        std::string inner;
        uint32_t mask = writeMask(o[1]);
        if (mask) {
            use = mask;
            def = mask;
            return;
        }
        if (isMemOperand(o[1], inner)) {
            use = memAddressMask(inner);
            def = 0;
            return;
        }
        return;
    }
    if (m == "jp" || m == "jr") {
        if (o.size() == 1) {
            if (looksLikeLabel(o[0])) {
                use = 0;
                def = 0;
                return;
            }
            if (o[0] == "(hl)") {
                use = pairMaskOf("hl");
                def = 0;
                return;
            }
            if (o[0] == "(ix)" || o[0] == "(iy)") {
                use = 0;
                def = 0;
                return;
            }
        } else if (o.size() == 2 && isCond(o[0]) && looksLikeLabel(o[1])) {
            use = 0;
            def = 0;
            return;
        }
    }
    if (m == "ldi" || m == "ldd" || m == "ldir" || m == "lddr") {
        use = pairMaskOf("hl") | pairMaskOf("de") | pairMaskOf("bc");
        def = use;
        return;
    }
}

bool instructionRegisterEffects(const std::string& text, uint32_t& use,
                                uint32_t& def) {
    Ins in;
    if (!parseIns(text, in)) return false;
    registerUseDef(in, use, def);
    // The default of registerUseDef is "may use everything, writes nothing".
    // A recognized no-operand form such as HALT is safe; any other such form
    // (external CALL/RST, OUT, unknown instruction) is opaque and must make
    // the caller use a conservative mask.
    if (use == kAllRegs && def == 0) {
        if (in.mn == "halt") return true;
        return false;
    }
    return true;
}

int instructionSizeBytes(const std::string& text) {
    Ins in;
    if (!parseIns(text, in)) return 0;
    int size = insSize(in);
    return size > 0 ? size : 0;
}

bool deadPureLd(const Ins& in, uint32_t liveOut) {
    if (in.mn != "ld" || in.ops.size() != 2) return false;
    const std::string& dst = in.ops[0];
    const std::string& src = in.ops[1];
    uint32_t dm = 0;
    if (isReg8(dst)) dm = regMaskOf(dst);
    else if (dst == "bc" || dst == "de" || dst == "hl") dm = pairMaskOf(dst);
    else return false;

    // Reading memory may have side effects (memory-mapped devices, volatile
    // slots), so only remove register/immediate/address-constant sources.
    std::string inner;
    if (isMemOperand(src, inner)) return false;
    // LD A,I and LD A,R update the flags.
    if (src == "i" || src == "r") return false;
    return (dm & liveOut) == 0;
}

// Compute the set of registers live immediately after every line.  This is
// the shared CFG liveness used by passes that must know whether a pair or a
// byte register is still needed.
std::vector<uint32_t> computeLiveOut(const std::vector<AsmLine>& lines,
                                     bool userCallsPreservePairs = false) {
    const size_t n = lines.size();
    std::vector<uint32_t> liveOut(n, 0);
    if (n == 0) return liveOut;

    std::unordered_map<std::string, size_t> labels;
    for (size_t i = 0; i < n; ++i) {
        if (lines[i].instruction) continue;
        std::string name = labelNameOf(lines[i].text);
        if (!name.empty() && !labels.count(name)) labels[name] = i;
    }

    std::vector<uint32_t> use(n, 0), def(n, 0), liveIn(n, 0);
    std::vector<std::vector<size_t>> succ(n), pred(n);
    for (size_t i = 0; i < n; ++i) {
        Ins ins;
        bool isIns = lines[i].instruction && parseIns(lines[i].text, ins);
        if (isIns) {
            registerUseDef(ins, use[i], def[i]);
            if (lines[i].callKnown) {
                use[i] = lines[i].callUse;
                def[i] = lines[i].callDef;
            } else if (userCallsPreservePairs && ins.mn == "call" &&
                ins.ops.size() == 1) {
                std::string target = lowerCopy(ins.ops[0]);
                if (target.rfind("__c8_f_", 0) == 0 &&
                    target != "__c8_f_main") {
                    // C8 functions preserve BC/DE and do not take arguments
                    // in them, so such a call neither reads nor writes those
                    // pairs for the caller's local values.
                    use[i] &= ~(pairMaskOf("bc") | pairMaskOf("de"));
                }
            }
            succ[i] = successorsOf(lines, i, &ins, labels);
        } else {
            def[i] = 0;
            std::string name = labelNameOf(lines[i].text);
            std::string t = trim(lines[i].text);
            if (!name.empty() || t.empty() || t[0] == ';') {
                use[i] = 0;
            } else {
                // Raw inline assembly or an opaque directive: it may read
                // any register, so do not treat it as a no-op.
                use[i] = kAllRegs;
            }
            succ[i] = successorsOf(lines, i, nullptr, labels);
        }
        for (size_t s : succ[i]) pred[s].push_back(i);
    }

    std::vector<char> queued(n, 1);
    std::vector<size_t> work;
    work.reserve(n);
    for (size_t i = 0; i < n; ++i) work.push_back(i);
    while (!work.empty()) {
        size_t i = work.back();
        work.pop_back();
        queued[i] = 0;
        uint32_t out = 0;
        for (size_t s : succ[i]) out |= liveIn[s];
        uint32_t in = use[i] | (out & ~def[i]);
        if (in == liveIn[i]) continue;
        liveIn[i] = in;
        for (size_t p : pred[i]) {
            if (!queued[p]) {
                queued[p] = 1;
                work.push_back(p);
            }
        }
    }

    for (size_t i = 0; i < n; ++i) {
        uint32_t out = 0;
        for (size_t s : succ[i]) out |= liveIn[s];
        liveOut[i] = out;
    }
    return liveOut;
}

// Compiler temporaries are plain BSS labels.  Two of them can share storage
// when they belong to the same function, have the same size, and are never
// live simultaneously.  Uses and definitions are explicit memory operands
// emitted by the spill paths, so liveness over the final instruction CFG is
// enough to colour the slots.
void coalesceTempSlots(std::vector<AsmLine>& lines,
                       std::vector<TempSlotInfo>& slots) {
    const size_t N = lines.size();
    const size_t S = slots.size();
    if (N == 0 || S < 2) return;

    std::unordered_map<std::string, size_t> byLabel;
    byLabel.reserve(S * 2);
    for (size_t s = 0; s < S; ++s)
        if (!slots[s].label.empty()) byLabel[slots[s].label] = s;
    if (byLabel.empty()) return;

    struct LineUses {
        std::vector<int> uses;
        std::vector<int> defs;
    };
    std::vector<LineUses> lineUses(N);
    std::vector<char> referenced(S, 0), supported(S, 1);

    for (size_t i = 0; i < N; ++i) {
        const AsmLine& line = lines[i];
        if (line.text.find("__c8_t_") == std::string::npos) continue;
        std::string t = trim(line.text);
        if (t.empty() || t[0] == ';') continue;
        std::vector<int> mentioned;
        for (const auto& kv : byLabel) {
            if (mentionsLabel(line.text, kv.first))
                mentioned.push_back((int)kv.second);
        }
        if (mentioned.empty()) continue;
        for (int s : mentioned) referenced[(size_t)s] = 1;

        if (!line.instruction) {
            // A label definition is not a use.  This matters when the same
            // pass runs on the final output, which already contains the BSS
            // definitions of the temporary slots.
            if (!labelNameOf(t).empty()) continue;
            for (int s : mentioned) supported[(size_t)s] = 0;
            continue;
        }
        Ins in;
        if (!parseIns(line.text, in) || in.mn != "ld" ||
            in.ops.size() != 2) {
            for (int s : mentioned) supported[(size_t)s] = 0;
            continue;
        }
        for (int s : mentioned) {
            const std::string& label = slots[(size_t)s].label;
            std::string inner;
            bool dstMem = isMemOperand(in.ops[0], inner) && inner == label;
            bool srcMem = isMemOperand(in.ops[1], inner) && inner == label;
            bool inDst = mentionsLabel(in.ops[0], label);
            bool inSrc = mentionsLabel(in.ops[1], label);
            if (dstMem && !inSrc) {
                lineUses[i].defs.push_back(s);
            } else if (srcMem && !inDst) {
                lineUses[i].uses.push_back(s);
            } else {
                // Offsets, address constants and other exotic uses stay
                // unique; the common compiler-generated forms are plain LD.
                supported[(size_t)s] = 0;
            }
        }
    }

    std::vector<int> dense(S, -1);
    int M = 0;
    for (size_t s = 0; s < S; ++s) {
        if (referenced[s] && supported[s]) dense[s] = M++;
    }
    if (M < 2) return;

    const size_t words = ((size_t)M + 63) / 64;
    std::vector<std::vector<uint64_t>> useBits(N);
    std::vector<std::vector<uint64_t>> defBits(N);
    for (size_t i = 0; i < N; ++i) {
        useBits[i].assign(words, 0);
        defBits[i].assign(words, 0);
        for (int s : lineUses[i].uses) {
            int d = dense[(size_t)s];
            if (d >= 0)
                useBits[i][(size_t)d >> 6] |= 1ULL << (d & 63);
        }
        for (int s : lineUses[i].defs) {
            int d = dense[(size_t)s];
            if (d >= 0)
                defBits[i][(size_t)d >> 6] |= 1ULL << (d & 63);
        }
    }

    std::unordered_map<std::string, size_t> labels;
    for (size_t i = 0; i < N; ++i) {
        if (lines[i].instruction) continue;
        std::string name = labelNameOf(lines[i].text);
        if (!name.empty() && !labels.count(name)) labels[name] = i;
    }
    std::vector<std::vector<size_t>> succ(N), pred(N);
    for (size_t i = 0; i < N; ++i) {
        Ins ins;
        bool isIns = lines[i].instruction && parseIns(lines[i].text, ins);
        succ[i] = successorsOf(lines, i, isIns ? &ins : nullptr, labels);
        for (size_t s : succ[i]) pred[s].push_back(i);
    }

    std::vector<std::vector<uint64_t>> liveIn(N);
    for (size_t i = 0; i < N; ++i) liveIn[i].assign(words, 0);
    std::vector<char> queued(N, 1);
    std::vector<size_t> work;
    work.reserve(N);
    for (size_t i = 0; i < N; ++i) work.push_back(i);
    while (!work.empty()) {
        size_t i = work.back();
        work.pop_back();
        queued[i] = 0;
        std::vector<uint64_t> out(words, 0);
        for (size_t s : succ[i]) {
            for (size_t w = 0; w < words; ++w)
                out[w] |= liveIn[s][w];
        }
        bool changed = false;
        for (size_t w = 0; w < words; ++w) {
            uint64_t in = useBits[i][w] | (out[w] & ~defBits[i][w]);
            if (in != liveIn[i][w]) {
                liveIn[i][w] = in;
                changed = true;
            }
        }
        if (changed) {
            for (size_t p : pred[i]) {
                if (!queued[p]) {
                    queued[p] = 1;
                    work.push_back(p);
                }
            }
        }
    }

    std::vector<std::vector<unsigned char>> adj(
        (size_t)M, std::vector<unsigned char>((size_t)M, 0));
    for (size_t i = 0; i < N; ++i) {
        std::vector<uint64_t> live = liveIn[i];
        for (size_t s : succ[i]) {
            for (size_t w = 0; w < words; ++w)
                live[w] |= liveIn[s][w];
        }
        for (size_t w = 0; w < words; ++w) live[w] |= defBits[i][w];
        std::vector<int> ids;
        for (int id = 0; id < M; ++id) {
            if (live[(size_t)id >> 6] & (1ULL << (id & 63)))
                ids.push_back(id);
        }
        for (size_t a = 0; a < ids.size(); ++a) {
            for (size_t b = a + 1; b < ids.size(); ++b) {
                adj[(size_t)ids[a]][(size_t)ids[b]] = 1;
                adj[(size_t)ids[b]][(size_t)ids[a]] = 1;
            }
        }
    }

    std::map<std::pair<std::string, size_t>, std::vector<int>> groups;
    for (size_t s = 0; s < S; ++s) {
        if (dense[s] >= 0)
            groups[{slots[s].owner, slots[s].size}].push_back((int)s);
    }

    std::vector<char> removed(S, 0);
    std::vector<std::pair<std::string, std::string>> renames;
    for (auto& group : groups) {
        const std::vector<int>& members = group.second;
        const size_t n = members.size();
        if (n < 2) continue;
        std::vector<std::vector<int>> nbr(n);
        for (size_t i = 0; i < n; ++i) {
            for (size_t j = 0; j < n; ++j) {
                if (i != j &&
                    adj[(size_t)dense[(size_t)members[i]]]
                       [(size_t)dense[(size_t)members[j]]])
                    nbr[i].push_back((int)j);
            }
        }
        std::vector<int> color(n, -1);
        for (size_t step = 0; step < n; ++step) {
            int best = -1, bestSat = -1, bestDeg = -1;
            for (int i = 0; i < (int)n; ++i) {
                if (color[(size_t)i] >= 0) continue;
                std::unordered_set<int> used;
                for (int j : nbr[(size_t)i])
                    if (color[(size_t)j] >= 0)
                        used.insert(color[(size_t)j]);
                int sat = (int)used.size();
                int deg = (int)nbr[(size_t)i].size();
                if (sat > bestSat || (sat == bestSat && deg > bestDeg)) {
                    best = i;
                    bestSat = sat;
                    bestDeg = deg;
                }
            }
            if (best < 0) break;
            std::unordered_set<int> used;
            for (int j : nbr[(size_t)best])
                if (color[(size_t)j] >= 0)
                    used.insert(color[(size_t)j]);
            int c = 0;
            while (used.count(c)) ++c;
            color[(size_t)best] = c;
        }
        int maxColor = 0;
        for (int c : color) if (c > maxColor) maxColor = c;
        if (maxColor == 0) continue;
        std::vector<int> rep((size_t)maxColor + 1, -1);
        for (size_t i = 0; i < n; ++i) {
            int c = color[i];
            if (rep[(size_t)c] < 0 || members[i] < rep[(size_t)c])
                rep[(size_t)c] = members[i];
        }
        for (size_t i = 0; i < n; ++i) {
            int s = members[i];
            int r = rep[(size_t)color[i]];
            if (s == r) continue;
            removed[(size_t)s] = 1;
            renames.push_back({slots[(size_t)s].label,
                               slots[(size_t)r].label});
        }
    }
    if (renames.empty()) return;

    auto replaceWholeLabel = [](std::string& text, const std::string& from,
                                const std::string& to) {
        size_t pos = 0;
        while ((pos = text.find(from, pos)) != std::string::npos) {
            size_t end = pos + from.size();
            bool leftOk =
                pos == 0 ||
                !(std::isalnum((unsigned char)text[pos - 1]) ||
                  text[pos - 1] == '_');
            bool rightOk =
                end >= text.size() ||
                !(std::isalnum((unsigned char)text[end]) ||
                  text[end] == '_');
            if (leftOk && rightOk) {
                text.replace(pos, from.size(), to);
                pos += to.size();
            } else {
                pos = end;
            }
        }
    };
    for (AsmLine& line : lines) {
        for (const auto& r : renames)
            replaceWholeLabel(line.text, r.first, r.second);
    }
    std::vector<TempSlotInfo> kept;
    kept.reserve(S);
    for (size_t s = 0; s < S; ++s)
        if (!removed[s]) kept.push_back(slots[s]);
    slots.swap(kept);
}

bool removeDeadRegisterWrites(std::vector<AsmLine>& lines,
                              OptimizeStats& stats) {
    const size_t n = lines.size();
    if (n == 0) return false;

    std::vector<uint32_t> liveOut = computeLiveOut(lines);
    std::vector<AsmLine> out;
    out.reserve(n);
    bool changed = false;
    for (size_t i = 0; i < n; ++i) {
        if (lines[i].instruction) {
            Ins ins;
            if (parseIns(lines[i].text, ins)) {
                if (deadPureLd(ins, liveOut[i])) {
                    stats.removed++;
                    stats.rewrites++;
                    changed = true;
                    continue;
                }
            }
        }
        out.push_back(lines[i]);
    }
    lines.swap(out);
    return changed;
}

// Locally check whether a register (or a byte pair) is dead after a point.
// Internal labels are skipped and unconditional jumps to them are followed;
// conditional branches, calls, returns and raw inline assembly are barriers.
bool registerDeadAfter(const std::vector<AsmLine>& lines, size_t from,
                       uint32_t mask) {
    std::unordered_map<std::string, size_t> labels;
    for (size_t k = 0; k < lines.size(); ++k) {
        if (lines[k].instruction) continue;
        std::string name = labelNameOf(lines[k].text);
        if (!name.empty() && !labels.count(name)) labels[name] = k;
    }
    std::unordered_set<size_t> visited;
    for (size_t i = from; i < lines.size();) {
        if (!lines[i].instruction) {
            std::string t = trim(lines[i].text);
            if (t.empty() || t[0] == ';') continue;
            std::string name = labelNameOf(t);
            if (name.empty() || name.rfind("__c8_L_", 0) != 0) return false;
            ++i;
            continue;
        }
        Ins in;
        if (!parseIns(lines[i].text, in)) return false;
        uint32_t use = 0, def = 0;
        registerUseDef(in, use, def);
        if (use & mask) return false;
        if ((def & mask) == mask) return true;
        if (def & mask) return false;
        if ((in.mn == "jr" || in.mn == "jp") && in.ops.size() == 1 &&
            looksLikeLabel(in.ops[0]) &&
            in.ops[0].rfind("__c8_L_", 0) == 0) {
            auto it = labels.find(in.ops[0]);
            if (it == labels.end()) return false;
            if (!visited.insert(it->second).second) return false;
            i = it->second;
            continue;
        }
        if (in.mn == "jp" || in.mn == "jr" || in.mn == "call" ||
            in.mn == "ret" || in.mn == "reti" || in.mn == "retn" ||
            in.mn == "rst" || in.mn == "djnz" || in.mn == "halt")
            return false;
        ++i;
    }
    return false;
}

// If the instruction before a store is a direct pair copy into the register
// being stored, return the source pair.  Codegen emits these as two byte moves
// in high/low order.
bool pairCopyBefore(const std::vector<AsmLine>& lines, size_t idx,
                    const std::string& dstPair, std::string& srcPair) {
    if (idx < 2 || !lines[idx - 2].instruction ||
        !lines[idx - 1].instruction)
        return false;
    Ins first, second;
    if (!parseIns(lines[idx - 2].text, first) ||
        !parseIns(lines[idx - 1].text, second))
        return false;
    std::string dhi, dlo;
    if (!directPairBytes(dstPair, dhi, dlo)) return false;
    for (const char* s : {"bc", "de", "hl"}) {
        if (dstPair == s) continue;
        std::string shi, slo;
        if (!directPairBytes(s, shi, slo)) continue;
        if (first.mn == "ld" && first.ops.size() == 2 &&
            first.ops[0] == dhi && first.ops[1] == shi &&
            second.mn == "ld" && second.ops.size() == 2 &&
            second.ops[0] == dlo && second.ops[1] == slo) {
            srcPair = s;
            return true;
        }
    }
    return false;
}

// Same for a single byte-register copy immediately before the store.
bool byteCopyBefore(const std::vector<AsmLine>& lines, size_t idx,
                    const std::string& dst, std::string& src) {
    if (idx < 1 || !lines[idx - 1].instruction) return false;
    Ins in;
    if (!parseIns(lines[idx - 1].text, in)) return false;
    if (in.mn != "ld" || in.ops.size() != 2 || in.ops[0] != dst ||
        !isReg8(in.ops[1]) || in.ops[1] == dst)
        return false;
    src = in.ops[1];
    return true;
}

// A spilled value is often stored to a temp slot and later reloaded into a
// register that still holds it even though that register was never changed in
// between.  The spill is then pure overhead.  The value can be in the stored
// register itself or in another register that was copied into it immediately
// before the store.  The slot may have other reloads elsewhere in the
// function; only the reload that is proven redundant on this straight-line
// path is removed.  If that was the slot's last read, its store is removed
// too.
bool removeRetainedSpillPair(std::vector<AsmLine>& lines, OptimizeStats& stats) {
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].instruction) continue;
        Ins store;
        if (!parseIns(lines[i].text, store)) continue;
        if (store.mn != "ld" || store.ops.size() != 2) continue;
        std::string slot;
        if (!isMemOperand(store.ops[0], slot)) continue;
        if (slot.rfind("__c8_t_", 0) != 0 ||
            slot.find('+') != std::string::npos)
            continue;
        const std::string& src = store.ops[1];
        std::vector<std::pair<std::string, uint32_t>> held;
        if (isReg8(src)) {
            held.push_back({src, regMaskOf(src)});
            std::string copySrc;
            if (byteCopyBefore(lines, i, src, copySrc))
                held.push_back({copySrc, regMaskOf(copySrc)});
        } else if (src == "bc" || src == "de" || src == "hl") {
            held.push_back({src, pairMaskOf(src)});
            std::string copySrc;
            if (pairCopyBefore(lines, i, src, copySrc))
                held.push_back({copySrc, pairMaskOf(copySrc)});
        } else {
            continue;
        }

        size_t reload = lines.size();
        for (size_t j = i + 1; j < lines.size(); ++j) {
            if (!lines[j].instruction) {
                std::string t = trim(lines[j].text);
                if (t.empty() || t[0] == ';') continue;
                break;
            }
            Ins in;
            if (!parseIns(lines[j].text, in)) break;

            std::string mem;
            if (mentionsLabel(lines[j].text, slot)) {
                if (in.mn == "ld" && in.ops.size() == 2 &&
                    isMemOperand(in.ops[1], mem) && mem == slot) {
                    for (const auto& h : held) {
                        if (in.ops[0] == h.first) {
                            reload = j;
                            break;
                        }
                    }
                }
                break;
            }

            // Unknown control flow, calls and stack juggling may destroy the
            // held value or the slot's contents.  Everything else is safe as
            // long as it does not define one of the registers holding the
            // stored value.
            if (in.mn == "jp" || in.mn == "jr" || in.mn == "call" ||
                in.mn == "ret" || in.mn == "reti" || in.mn == "retn" ||
                in.mn == "rst" || in.mn == "djnz" || in.mn == "halt" ||
                in.mn == "push" || in.mn == "pop" || in.mn == "exx" ||
                in.mn == "ex" || in.mn == "ldi" || in.mn == "ldd" ||
                in.mn == "ldir" || in.mn == "lddr" || in.mn == "cpir" ||
                in.mn == "cpdr" || in.mn == "inir" || in.mn == "otir" ||
                in.mn == "ini" || in.mn == "ind" || in.mn == "outi" ||
                in.mn == "outd")
                break;
            bool badSp = false;
            for (const std::string& op : in.ops) {
                if (op == "sp" || op.find("(sp") != std::string::npos) {
                    badSp = true;
                    break;
                }
            }
            if (badSp) break;
            uint32_t use = 0, def = 0;
            registerUseDef(in, use, def);
            held.erase(std::remove_if(held.begin(), held.end(),
                                      [&](const auto& h) {
                                          return (def & h.second) != 0;
                                      }),
                       held.end());
            if (held.empty()) break;
        }
        if (reload == lines.size()) continue;

        lines.erase(lines.begin() + reload);
        stats.rewrites++;
        stats.removed++;

        // If that was the last read of the slot, the store is dead too.
        bool read = false;
        for (size_t j = 0; j < lines.size(); ++j) {
            if (j == i) continue;
            if (trim(lines[j].text) == slot + ":") continue;
            if (!mentionsLabel(lines[j].text, slot)) continue;
            Ins other;
            std::string otherMem;
            if (lines[j].instruction && parseIns(lines[j].text, other) &&
                other.mn == "ld" && other.ops.size() == 2 &&
                isMemOperand(other.ops[0], otherMem) && otherMem == slot) {
                continue;
            }
            read = true;
            break;
        }
        if (!read) {
            lines.erase(lines.begin() + i);
            stats.removed++;
        }
        return true;
    }
    return false;
}

// A pair loaded from a compiler temporary already holds that temporary's
// value.  Keep tracking that fact across ordinary instructions and drop a
// later reload from the same slot while the pair is still intact.  Only
// private __c8_t_* slots are tracked; their addresses are never exposed to C
// pointers, so ordinary indirect stores cannot alias them.
bool removeRedundantTempReloads(std::vector<AsmLine>& lines,
                                OptimizeStats& stats) {
    const char* pairs[] = {"bc", "de", "hl"};
    auto pairIndex = [&](const std::string& r) -> int {
        for (int i = 0; i < 3; ++i)
            if (r == pairs[i]) return i;
        return -1;
    };
    std::string held[3];
    std::vector<AsmLine> out;
    out.reserve(lines.size());
    bool changed = false;
    auto clearAll = [&]() {
        for (int i = 0; i < 3; ++i) held[i].clear();
    };
    auto clearSlot = [&](const std::string& slot) {
        for (int i = 0; i < 3; ++i)
            if (held[i] == slot) held[i].clear();
    };
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].instruction) {
            std::string t = trim(lines[i].text);
            if (!t.empty() && t[0] != ';') clearAll();
            out.push_back(lines[i]);
            continue;
        }
        Ins in;
        if (!parseIns(lines[i].text, in)) {
            clearAll();
            out.push_back(lines[i]);
            continue;
        }
        if (in.mn == "ld" && in.ops.size() == 2) {
            int pi = pairIndex(in.ops[0]);
            std::string mem;
            if (pi >= 0 && isMemOperand(in.ops[1], mem) &&
                mem.rfind("__c8_t_", 0) == 0) {
                if (held[pi] == mem) {
                    stats.rewrites++;
                    stats.removed++;
                    changed = true;
                    continue;
                }
                held[pi] = mem;
                out.push_back(lines[i]);
                continue;
            }
            int si = pairIndex(in.ops[1]);
            if (isMemOperand(in.ops[0], mem) &&
                mem.rfind("__c8_t_", 0) == 0) {
                clearSlot(mem);
                if (si >= 0) held[si] = mem;
                out.push_back(lines[i]);
                continue;
            }
        }
        for (const std::string& op : in.ops) {
            std::string mem;
            if (isMemOperand(op, mem) && mem.rfind("__c8_t_", 0) == 0)
                clearSlot(mem);
        }
        if (in.mn == "call" || in.mn == "rst" || in.mn == "jp" ||
            in.mn == "jr" || in.mn == "ret" || in.mn == "reti" ||
            in.mn == "retn" || in.mn == "djnz" || in.mn == "halt" ||
            in.mn == "ex" || in.mn == "exx" || in.mn == "ldi" ||
            in.mn == "ldd" || in.mn == "ldir" || in.mn == "lddr" ||
            in.mn == "cpir" || in.mn == "cpdr" || in.mn == "inir" ||
            in.mn == "otir" || in.mn == "ini" || in.mn == "ind" ||
            in.mn == "outi" || in.mn == "outd") {
            clearAll();
            out.push_back(lines[i]);
            continue;
        }
        uint32_t use = 0, def = 0;
        registerUseDef(in, use, def);
        for (int p = 0; p < 3; ++p)
            if (def & pairMaskOf(pairs[p])) held[p].clear();
        out.push_back(lines[i]);
    }
    if (changed) lines.swap(out);
    return changed;
}

// A two-move pair copy (HL->DE or DE->HL) can be replaced by EX DE,HL when
// the source pair is dead after the copy.  EX is one byte and preserves the
// destination value while avoiding two LD instructions.
bool replacePairCopyWithExchange(std::vector<AsmLine>& lines,
                                 OptimizeStats& stats) {
    std::vector<uint32_t> liveOut;
    bool haveLive = false;
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        if (!lines[i].instruction || !lines[i + 1].instruction) continue;
        Ins a, b;
        if (!parseIns(lines[i].text, a) ||
            !parseIns(lines[i + 1].text, b))
            continue;
        if (a.mn != "ld" || b.mn != "ld" || a.ops.size() != 2 ||
            b.ops.size() != 2)
            continue;
        std::string source;
        bool hlToDe =
            (a.ops[0] == "d" && a.ops[1] == "h" &&
             b.ops[0] == "e" && b.ops[1] == "l") ||
            (a.ops[0] == "e" && a.ops[1] == "l" &&
             b.ops[0] == "d" && b.ops[1] == "h");
        bool deToHl =
            (a.ops[0] == "h" && a.ops[1] == "d" &&
             b.ops[0] == "l" && b.ops[1] == "e") ||
            (a.ops[0] == "l" && a.ops[1] == "e" &&
             b.ops[0] == "h" && b.ops[1] == "d");
        if (hlToDe) source = "hl";
        else if (deToHl) source = "de";
        else continue;
        if (!haveLive) {
            liveOut = computeLiveOut(lines);
            haveLive = true;
        }
        if (liveOut[i + 1] & pairMaskOf(source)) continue;
        lines[i].text = "        ex de, hl";
        lines.erase(lines.begin() + (i + 1));
        stats.rewrites++;
        stats.removed++;
        return true;
    }
    return false;
}

// A zero/non-zero branch immediately after inc/dec r can reuse the flags
// already set by inc/dec.  TruthBranch8 was emitted as ld a,r; or a, which
// also leaves Z correct, but both instructions are redundant when only the
// Z/NZ condition is consumed by the following branch.  The C8 IR never keeps
// arithmetic flags live across IR operations; the next IR operation sets its
// own flags before a conditional use.
bool removeRedundantZeroTestAfterIncDec(std::vector<AsmLine>& lines,
                                         OptimizeStats& stats) {
    for (size_t i = 0; i + 2 < lines.size(); ++i) {
        if (!lines[i].instruction) continue;
        Ins dec;
        if (!parseIns(lines[i].text, dec)) continue;
        if ((dec.mn != "inc" && dec.mn != "dec") ||
            dec.ops.size() != 1 || !isReg8(dec.ops[0]))
            continue;
        const std::string& r = dec.ops[0];
        size_t j = i + 1;
        if (r != "a") {
            if (j >= lines.size() || !lines[j].instruction) continue;
            Ins load;
            if (!parseIns(lines[j].text, load)) continue;
            if (load.mn != "ld" || load.ops.size() != 2 ||
                load.ops[0] != "a" || load.ops[1] != r)
                continue;
            ++j;
        }
        if (j >= lines.size() || !lines[j].instruction) continue;
        Ins test;
        if (!parseIns(lines[j].text, test)) continue;
        if (test.mn != "or" || test.ops.size() != 1 ||
            test.ops[0] != "a")
            continue;
        ++j;
        if (j >= lines.size() || !lines[j].instruction) continue;
        Ins branch;
        if (!parseIns(lines[j].text, branch)) continue;
        if ((branch.mn != "jr" && branch.mn != "jp") ||
            branch.ops.size() != 2 || !isCond(branch.ops[0]) ||
            (branch.ops[0] != "z" && branch.ops[0] != "nz"))
            continue;
        size_t eraseCount = j - (i + 1);
        lines.erase(lines.begin() + i + 1, lines.begin() + j);
        stats.rewrites++;
        stats.removed += eraseCount;
        return true;
    }
    return false;
}

// push de; ld de,K; pop hl leaves DE=K and HL=old DE.  EX DE,HL followed by
// the same load does the same without the stack round trip.
bool replacePairStackSwap(std::vector<AsmLine>& lines, OptimizeStats& stats) {
    for (size_t i = 0; i + 2 < lines.size(); ++i) {
        if (!lines[i].instruction || !lines[i + 1].instruction ||
            !lines[i + 2].instruction)
            continue;
        Ins a, b, c;
        if (!parseIns(lines[i].text, a) || !parseIns(lines[i + 1].text, b) ||
            !parseIns(lines[i + 2].text, c))
            continue;
        int value = 0;
        if (a.mn == "push" && a.ops.size() == 1 && a.ops[0] == "de" &&
            b.mn == "ld" && b.ops.size() == 2 && b.ops[0] == "de" &&
            parseImmediate16(b.ops[1], value) && c.mn == "pop" &&
            c.ops.size() == 1 && c.ops[0] == "hl") {
            lines[i].text = "        ex de, hl";
            lines.erase(lines.begin() + i + 2);
            stats.rewrites++;
            stats.removed++;
            return true;
        }
        if (a.mn == "push" && a.ops.size() == 1 && a.ops[0] == "hl" &&
            b.mn == "ld" && b.ops.size() == 2 && b.ops[0] == "hl" &&
            parseImmediate16(b.ops[1], value) && c.mn == "pop" &&
            c.ops.size() == 1 && c.ops[0] == "de") {
            lines[i].text = "        ex de, hl";
            lines.erase(lines.begin() + i + 2);
            stats.rewrites++;
            stats.removed++;
            return true;
        }
    }
    return false;
}

// ld de,K; push de; ... (DE fully overwritten without reading K) ...; pop de
// can simply load K after the region.  The old value is not needed until the
// pop, so the stack round trip and its 21 cycles disappear.  This is the
// constant-base rematerialisation pattern left after inline arithmetic; it
// also applies to BC and HL.
bool sinkConstantPairAcrossPushPop(std::vector<AsmLine>& lines,
                                   OptimizeStats& stats) {
    for (size_t i = 0; i + 2 < lines.size(); ++i) {
        if (!lines[i].instruction || !lines[i + 1].instruction) continue;
        Ins load, push;
        if (!parseIns(lines[i].text, load) || !parseIns(lines[i + 1].text, push))
            continue;
        if (load.mn != "ld" || load.ops.size() != 2) continue;
        const std::string& pair = load.ops[0];
        if (pair != "bc" && pair != "de" && pair != "hl") continue;
        int value = 0;
        if (!parseImmediate16(load.ops[1], value) &&
            !looksLikeLabel(load.ops[1]))
            continue;
        if (push.mn != "push" || push.ops.size() != 1 ||
            push.ops[0] != pair)
            continue;
        uint32_t pairMask = pairMaskOf(pair);
        uint32_t touched = 0;
        bool ok = false;
        size_t j = i + 2;
        for (; j < lines.size(); ++j) {
            if (!lines[j].instruction) break;
            Ins in;
            if (!parseIns(lines[j].text, in)) break;
            if (in.mn == "pop" && in.ops.size() == 1 && in.ops[0] == pair) {
                ok = true;
                break;
            }
            if (in.mn == "push" || in.mn == "pop" || in.mn == "call" ||
                in.mn == "ret" || in.mn == "reti" || in.mn == "retn" ||
                in.mn == "jp" || in.mn == "jr" || in.mn == "djnz" ||
                in.mn == "halt" || in.mn == "exx")
                break;
            uint32_t use = 0, def = 0;
            if (!instructionRegisterEffects(lines[j].text, use, def))
                break;
            if (use & pairMask & ~touched) break;
            touched |= def & pairMask;
        }
        if (!ok || !(touched == pairMask)) continue;
        AsmLine moved = lines[i];
        lines[j].text = moved.text;
        // push/pop are a balanced pair; the load has been moved to the pop
        // position, so only the original two leading lines are removed.
        lines.erase(lines.begin() + i, lines.begin() + i + 2);
        stats.rewrites++;
        stats.removed += 2;
        return true;
    }
    return false;
}

// ex de,hl followed by storing DE through a fixed address changes both pairs,
// but the stored value is just the old HL.  If HL and DE are both dead after
// the store, store HL directly and drop the EX.
bool removeRedundantExStore(std::vector<AsmLine>& lines,
                            OptimizeStats& stats) {
    std::vector<uint32_t> liveOut;
    bool haveLive = false;
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        if (!lines[i].instruction || !lines[i + 1].instruction) continue;
        Ins a, b;
        if (!parseIns(lines[i].text, a) || !parseIns(lines[i + 1].text, b))
            continue;
        if (a.mn != "ex" || a.ops.size() != 2 || a.ops[0] != "de" ||
            a.ops[1] != "hl")
            continue;
        if (b.mn != "ld" || b.ops.size() != 2 || b.ops[1] != "de") continue;
        std::string mem;
        if (!isMemOperand(b.ops[0], mem)) continue;
        std::string lm = lowerCopy(mem);
        if (lm == "hl" || lm == "de" || lm == "bc" || lm == "ix" ||
            lm == "iy" || lm.rfind("ix", 0) == 0 ||
            lm.rfind("iy", 0) == 0 || lm.rfind("hl", 0) == 0 ||
            lm.rfind("de", 0) == 0 || lm.rfind("bc", 0) == 0)
            continue;
        if (!haveLive) {
            liveOut = computeLiveOut(lines);
            haveLive = true;
        }
        if (liveOut[i + 1] &
            (pairMaskOf("hl") | pairMaskOf("de")))
            continue;
        lines[i].text = "        ld " + b.ops[0] + ", hl";
        lines.erase(lines.begin() + i + 1);
        stats.rewrites++;
        stats.removed++;
        return true;
    }
    return false;
}

// ld de,K followed later by add hl,de: when K is a multiple of 256, adding
// it only changes H.  Replace the addition by K/256 inc h (or the shorter
// dec h sequence for a high-byte value near 0xFF) and drop the constant load
// if DE is otherwise unused.  256/512/768/1024 become one/two/three/four
// inc h instructions.  Codegen-generated arithmetic does not consume flags
// across IR operations, so the different flag result of inc h is safe here.
bool foldAddHLHighByte(std::vector<AsmLine>& lines, OptimizeStats& stats) {
    std::vector<uint32_t> liveOut;
    bool haveLive = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].instruction) continue;
        Ins load;
        if (!parseIns(lines[i].text, load)) continue;
        int value = 0;
        if (load.mn != "ld" || load.ops.size() != 2 ||
            load.ops[0] != "de" ||
            !parseImmediate16(load.ops[1], value))
            continue;
        unsigned k = (unsigned)value & 0xFFFFu;
        if (k == 0 || (k & 0xFFu) != 0) continue;
        unsigned hi = (k >> 8) & 0xFFu;
        bool increment = hi <= 128;
        int repeats = (int)(increment ? hi : 256 - hi);
        // 4 instructions are four bytes, the same size as the old ld/add
        // pair but still faster and free of the DE dependency.  Larger
        // repetitions would grow the code, so leave those alone.
        if (repeats <= 0 || repeats > 4) continue;
        size_t target = lines.size();
        for (size_t j = i + 1; j < lines.size(); ++j) {
            if (!lines[j].instruction) break;
            Ins in;
            if (!parseIns(lines[j].text, in)) break;
            if (in.mn == "add" && in.ops.size() == 2 &&
                in.ops[0] == "hl" && in.ops[1] == "de") {
                target = j;
                break;
            }
            if (in.mn == "jp" || in.mn == "jr" || in.mn == "djnz" ||
                in.mn == "call" || in.mn == "ret" || in.mn == "rst" ||
                in.mn == "halt" || in.mn == "ex" || in.mn == "exx" ||
                in.mn == "ldir" || in.mn == "lddr" || in.mn == "ldi" ||
                in.mn == "ldd")
                break;
            uint32_t use = 0, def = 0;
            if (!instructionRegisterEffects(lines[j].text, use, def))
                break;
            uint32_t dem = pairMaskOf("de");
            if ((use & dem) != 0 || (def & dem) != 0) break;
        }
        if (target == lines.size()) continue;
        if (!haveLive) {
            liveOut = computeLiveOut(lines);
            haveLive = true;
        }
        if (liveOut[target] & pairMaskOf("de")) continue;
        std::string op = increment ? "        inc h" : "        dec h";
        lines.erase(lines.begin() + i);
        size_t at = target - 1;
        lines[at].text = op;
        lines[at].instruction = true;
        lines[at].callKnown = false;
        for (int r = 1; r < repeats; ++r) {
            lines.insert(lines.begin() + (long long)at + r,
                         AsmLine{op, true});
        }
        stats.rewrites++;
        if (repeats == 1) stats.removed++;
        return true;
    }
    return false;
}

// A wrapper epilogue can restore saved registers between a final call and
// RET: call f; pop ...; ret.  Restore them before jumping to f instead, which
// turns the call/ret pair into a tail jump without disturbing the outer
// return address.
bool foldTailCallThroughPops(std::vector<AsmLine>& lines,
                             OptimizeStats& stats) {
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].instruction) continue;
        Ins call;
        if (!parseIns(lines[i].text, call) || call.mn != "call" ||
            call.ops.size() != 1 ||
            call.ops[0].rfind("__c8_f_", 0) != 0)
            continue;
        std::vector<AsmLine> pops;
        uint32_t popWrites = 0;
        size_t j = i + 1;
        bool foundRet = false;
        while (j < lines.size() && lines[j].instruction) {
            Ins in;
            if (!parseIns(lines[j].text, in)) break;
            if (in.mn == "pop" && in.ops.size() == 1) {
                pops.push_back(lines[j]);
                uint32_t u = 0, d = 0;
                if (!instructionRegisterEffects(lines[j].text, u, d)) {
                    popWrites = kAllRegs;
                } else {
                    popWrites |= d;
                }
                ++j;
                continue;
            }
            if (in.mn == "ret" && in.ops.empty()) {
                foundRet = true;
                break;
            }
            break;
        }
        if (!foundRet) continue;
        // The pops used to happen after the callee returned.  For a tail jump
        // they happen before entering it, so they must not overwrite an
        // argument register of the callee (notably pop af for an A argument).
        if (!lines[i].callKnown || (popWrites & lines[i].callUse)) continue;
        AsmLine jp = lines[i];
        jp.text = "        jp " + call.ops[0];
        jp.callKnown = false;
        lines.erase(lines.begin() + i, lines.begin() + j + 1);
        lines.insert(lines.begin() + i, pops.begin(), pops.end());
        lines.insert(lines.begin() + i + (long long)pops.size(), jp);
        stats.rewrites++;
        stats.removed++;
        return true;
    }
    return false;
}

// A push/pop pair around a straight-line sequence is only needed when the
// restored pair is read afterward.  If liveness says it is dead at the pop,
// drop both stack instructions; the code between them is otherwise unchanged.
bool removeDeadStackSaves(std::vector<AsmLine>& lines,
                          OptimizeStats& stats) {
    std::vector<uint32_t> liveOut;
    bool haveLive = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].instruction) continue;
        Ins push;
        if (!parseIns(lines[i].text, push)) continue;
        if (push.mn != "push" || push.ops.size() != 1) continue;
        const std::string& r = push.ops[0];
        if (r != "bc" && r != "de" && r != "hl") continue;
        // Saves at the start of a function belong to the ABI wrapper and
        // must be restored even if no local use reads the register later.
        bool prologuePush = false;
        for (size_t k = i; k-- > 0;) {
            if (!lines[k].instruction) {
                std::string t = trim(lines[k].text);
                if (t.empty() || t[0] == ';') continue;
                std::string label = labelNameOf(t);
                // Wrapper saves live directly after a function entry label.
                // Internal IR block labels are ordinary loop/branch targets;
                // a push there is a scratch save, not an ABI prologue.
                if (!label.empty() && label.rfind("__c8_L_", 0) != 0)
                    prologuePush = true;
                break;
            }
            Ins prev;
            if (!parseIns(lines[k].text, prev) || prev.mn != "push") break;
        }
        if (prologuePush) continue;
        size_t pop = lines.size();
        bool ok = true;
        for (size_t j = i + 1; j < lines.size(); ++j) {
            if (!lines[j].instruction) {
                std::string t = trim(lines[j].text);
                if (t.empty() || t[0] == ';') continue;
                ok = false;
                break;
            }
            Ins in;
            if (!parseIns(lines[j].text, in)) {
                ok = false;
                break;
            }
            if (in.mn == "pop" && in.ops.size() == 1 && in.ops[0] == r) {
                pop = j;
                break;
            }
            bool barrier = in.mn == "push" || in.mn == "pop" ||
                           in.mn == "call" || in.mn == "rst" ||
                           in.mn == "jp" || in.mn == "jr" ||
                           in.mn == "ret" || in.mn == "reti" ||
                           in.mn == "retn" || in.mn == "djnz" ||
                           in.mn == "halt" || in.mn == "ex" ||
                           in.mn == "exx" || in.mn == "ldi" ||
                           in.mn == "ldd" || in.mn == "ldir" ||
                           in.mn == "lddr" || in.mn == "cpir" ||
                           in.mn == "cpdr" || in.mn == "inir" ||
                           in.mn == "otir" || in.mn == "ini" ||
                           in.mn == "ind" || in.mn == "outi" ||
                           in.mn == "outd";
            for (const std::string& op : in.ops)
                if (op == "sp" || op.find("(sp") != std::string::npos)
                    barrier = true;
            if (barrier) {
                ok = false;
                break;
            }
        }
        if (!ok || pop == lines.size()) continue;
        if (!haveLive) {
            liveOut = computeLiveOut(lines);
            haveLive = true;
        }
        if (liveOut[pop] & pairMaskOf(r)) {
            // The push's own use can make the pair live through a loop
            // back-edge even though the saved value is not needed at all.
            // Re-check the CFG with this save/restore pair neutralized: if the
            // pair is dead without them, removing both is valid.
            std::vector<AsmLine> masked = lines;
            masked[i].text = "        nop";
            masked[i].callKnown = false;
            masked[pop].text = "        nop";
            masked[pop].callKnown = false;
            liveOut = computeLiveOut(masked);
            haveLive = false;
            if (liveOut[pop] & pairMaskOf(r)) continue;
        }
        lines.erase(lines.begin() + pop);
        lines.erase(lines.begin() + i);
        stats.rewrites++;
        stats.removed += 2;
        return true;
    }
    return false;
}

// IR block labels are emitted unconditionally, but a block entered only by
// fallthrough needs no label.  Removing unreferenced __c8_L_ labels exposes
// peephole opportunities across branches (for example the duplicated reload
// after a while-condition test) and costs no code bytes.
bool pruneUnusedLocalLabels(std::vector<AsmLine>& lines, OptimizeStats&) {
    bool changed = false;
    bool haveIrLabel = false;
    for (size_t i = 0; i < lines.size();) {
        if (lines[i].instruction) {
            ++i;
            continue;
        }
        std::string name = labelNameOf(lines[i].text);
        if (name.rfind("__c8_f_", 0) == 0) {
            haveIrLabel = false;
            ++i;
            continue;
        }
        if (name.empty() || name.rfind("__c8_L_", 0) != 0) {
            ++i;
            continue;
        }
        // Keep one IR block label per function as a stable marker while the
        // optimizer works; it is stripped at the end of the final pass.
        if (!haveIrLabel && name.find("_ir_") != std::string::npos) {
            haveIrLabel = true;
            ++i;
            continue;
        }
        bool used = false;
        for (size_t j = 0; j < lines.size(); ++j) {
            if (j == i) continue;
            if (mentionsLabel(lines[j].text, name)) {
                used = true;
                break;
            }
        }
        if (used) {
            ++i;
            continue;
        }
        lines.erase(lines.begin() + i);
        changed = true;
    }
    return changed;
}

// A block whose only code is an unconditional jump is a trampoline.  When the
// label has no other entry (in particular no fallthrough) and every explicit
// reference is a direct jump, redirect those jumps to the final target and
// remove the label and the jump.  This is common after lowering nested loops.
bool threadOneTrampolineLabel(std::vector<AsmLine>& lines,
                              OptimizeStats& stats) {
    std::unordered_map<std::string, size_t> labels;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].instruction) continue;
        std::string name = labelNameOf(lines[i].text);
        if (!name.empty()) {
            if (labels.count(name)) return false;
            labels[name] = i;
        }
    }

    for (size_t lab = 0; lab < lines.size(); ++lab) {
        if (lines[lab].instruction) continue;
        std::string from = labelNameOf(lines[lab].text);
        if (from.rfind("__c8_L_", 0) != 0) continue;

        size_t jump = lab + 1;
        while (jump < lines.size() && !lines[jump].instruction) {
            std::string t = trim(lines[jump].text);
            if (!t.empty() && t[0] != ';') break;
            ++jump;
        }
        if (jump >= lines.size() || !lines[jump].instruction) continue;
        Ins j;
        if (!parseIns(lines[jump].text, j)) continue;
        if ((j.mn != "jp" && j.mn != "jr") || j.ops.size() != 1 ||
            !looksLikeLabel(j.ops[0]))
            continue;
        std::string to = j.ops[0];
        if (to == from) continue;
        if (!labels.count(to)) continue;

        // Only remove the trampoline when no other label shares its address and
        // the preceding instruction cannot fall through into it.
        bool noFallthrough = false;
        bool sawOtherLabel = false;
        size_t prev = lab;
        while (prev > 0) {
            --prev;
            const AsmLine& line = lines[prev];
            if (line.instruction) {
                Ins p;
                if (parseIns(line.text, p)) noFallthrough = endsControlFlow(p);
                break;
            }
            std::string t = trim(line.text);
            if (t.empty() || t[0] == ';') continue;
            if (!labelNameOf(line.text).empty()) sawOtherLabel = true;
            break;
        }
        if (sawOtherLabel || !noFallthrough) continue;

        // Every reference must be a direct jp/jr target.  Address-taken or
        // otherwise used labels are left alone.
        bool ok = true;
        size_t redirects = 0;
        std::vector<std::pair<size_t, std::string>> rewrites;
        for (size_t k = 0; k < lines.size(); ++k) {
            if (k == lab || k == jump) continue;
            const AsmLine& line = lines[k];
            if (line.instruction) {
                Ins in;
                if (!parseIns(line.text, in)) {
                    if (mentionsLabel(line.text, from)) ok = false;
                    if (!ok) break;
                    continue;
                }
                if (!mentionsLabel(line.text, from)) continue;
                std::string replacement;
                if (!redirectLabelJump(in, from, to, replacement)) {
                    ok = false;
                    break;
                }
                rewrites.push_back({k, replacement});
                ++redirects;
                continue;
            }
            std::string t = trim(line.text);
            if (t.empty() || t[0] == ';') continue;
            std::string name = labelNameOf(line.text);
            if (!name.empty()) {
                if (name == from) {
                    ok = false;
                    break;
                }
                continue;
            }
            if (mentionsLabel(line.text, from)) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;

        for (const auto& r : rewrites) lines[r.first].text = r.second;
        lines.erase(lines.begin() + jump);
        lines.erase(lines.begin() + lab);
        stats.rewrites += redirects + 1;
        stats.removed += 1;
        return true;
    }
    (void)labels;
    return false;
}

// An unsigned comparison emits "load const; load value; or a; sbc hl,rr" and
// a conditional branch.  A following body that subtracts the same constant
// reloads both operands and repeats the subtraction even though HL still holds
// the result and the branch has not changed any register or memory.  Reuse
// that result and drop the repeated four instructions.
bool removeRepeatedLoadSubtract(std::vector<AsmLine>& lines,
                                OptimizeStats& stats) {
    for (size_t br = 4; br + 4 < lines.size(); ++br) {
        if (!lines[br].instruction) continue;
        Ins branch;
        if (!parseIns(lines[br].text, branch) ||
            (branch.mn != "jr" && branch.mn != "jp") ||
            branch.ops.size() != 2 || !isCond(branch.ops[0]) ||
            !looksLikeLabel(branch.ops[1])) {
            continue;
        }
        std::string pair;
        if (!matchLoadSubSequence(lines, br - 4, pair)) continue;
        bool same = true;
        for (size_t k = 0; k < 4; ++k) {
            if (!lines[br + 1 + k].instruction ||
                trim(lines[br - 4 + k].text) !=
                    trim(lines[br + 1 + k].text)) {
                same = false;
                break;
            }
        }
        if (!same) continue;
        lines.erase(lines.begin() + (br + 1),
                    lines.begin() + (br + 5));
        stats.rewrites++;
        stats.removed += 4;
        return true;
    }
    return false;
}

// A pair copied immediately before a 16-bit store is only useful if the
// destination pair is still needed after the store.  The copied-from pair
// already holds the value, so store it directly and drop the copy.
//   ld d,h; ld e,l; ld (slot),de  ->  ld (slot),hl
bool removeDeadPairCopyBeforeStore(std::vector<AsmLine>& lines,
                                   OptimizeStats& stats) {
    std::vector<uint32_t> liveOut;
    bool haveLiveOut = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].instruction) continue;
        Ins store;
        if (!parseIns(lines[i].text, store)) continue;
        if (store.mn != "ld" || store.ops.size() != 2) continue;
        std::string slot;
        if (!isMemOperand(store.ops[0], slot)) continue;
        if (memAddressMask(slot) != 0 ||
            slot.find('+') != std::string::npos ||
            slot == "ix" || slot == "iy") {
            continue;
        }
        const std::string& dstPair = store.ops[1];
        if (dstPair != "bc" && dstPair != "de" && dstPair != "hl")
            continue;
        std::string srcPair;
        if (!pairCopyBefore(lines, i, dstPair, srcPair)) continue;
        if (!haveLiveOut) {
            liveOut = computeLiveOut(lines);
            haveLiveOut = true;
        }
        if (liveOut[i] & pairMaskOf(dstPair)) continue;
        lines[i].text =
            "        ld " + store.ops[0] + ", " + srcPair;
        lines.erase(lines.begin() + (i - 2), lines.begin() + i);
        stats.rewrites++;
        stats.removed += 2;
        return true;
    }
    return false;
}

// Word multiplication/division/modulo helper calls are emitted with an
// unconditional push bc/push de ... pop de/pop bc pair, because the helpers
// use those registers as scratch.  When a restored pair is dead after its
// pop, both the push and the pop are unnecessary; the wrapper still protects
// the caller's copy if the function itself is required to preserve the pair.
bool isRuntimePairHelperCall(const Ins& in) {
    if (in.mn != "call" || in.ops.size() != 1) return false;
    static const char* names[] = {
        "__c8_mul16",  "__c8_divu16", "__c8_divs16",
        "__c8_modu16", "__c8_mods16",
    };
    for (const char* name : names)
        if (in.ops[0] == name) return true;
    return false;
}

bool removeDeadRuntimeHelperSaves(std::vector<AsmLine>& lines,
                                  OptimizeStats& stats) {
    const size_t n = lines.size();
    if (n < 6) return false;
    std::vector<uint32_t> liveOut;
    bool haveLiveOut = false;
    for (size_t i = 0; i + 4 < n; ++i) {
        if (!lines[i].instruction || !lines[i + 1].instruction) continue;
        Ins p1, p2;
        if (!parseIns(lines[i].text, p1) ||
            !parseIns(lines[i + 1].text, p2))
            continue;
        if (p1.mn != "push" || p1.ops.size() != 1 || p1.ops[0] != "bc")
            continue;
        if (p2.mn != "push" || p2.ops.size() != 1 || p2.ops[0] != "de")
            continue;

        size_t callAt = n;
        bool straight = true;
        for (size_t j = i + 2; j + 2 < n; ++j) {
            if (!lines[j].instruction) {
                std::string t = trim(lines[j].text);
                if (t.empty() || t[0] == ';') continue;
                straight = false;
                break;
            }
            Ins in;
            if (!parseIns(lines[j].text, in)) {
                straight = false;
                break;
            }
            if (isRuntimePairHelperCall(in)) {
                callAt = j;
                break;
            }
            if (in.mn == "call" || in.mn == "jp" || in.mn == "jr" ||
                in.mn == "ret" || in.mn == "reti" || in.mn == "retn" ||
                in.mn == "rst" || in.mn == "djnz" || in.mn == "halt" ||
                in.mn == "push" || in.mn == "pop" || in.mn == "ex" ||
                in.mn == "exx") {
                straight = false;
                break;
            }
            for (const std::string& op : in.ops) {
                if (lowerCopy(op).find("sp") != std::string::npos) {
                    straight = false;
                    break;
                }
            }
            if (!straight) break;
        }
        if (!straight || callAt == n || callAt + 2 >= n) continue;

        if (!lines[callAt + 1].instruction ||
            !lines[callAt + 2].instruction)
            continue;
        Ins popDe, popBc;
        if (!parseIns(lines[callAt + 1].text, popDe) ||
            !parseIns(lines[callAt + 2].text, popBc))
            continue;
        if (popDe.mn != "pop" || popDe.ops.size() != 1 ||
            popDe.ops[0] != "de" || popBc.mn != "pop" ||
            popBc.ops.size() != 1 || popBc.ops[0] != "bc")
            continue;

        if (!haveLiveOut) {
            liveOut = computeLiveOut(lines, true);
            haveLiveOut = true;
        }
        bool deadDe = (liveOut[callAt + 1] & pairMaskOf("de")) == 0;
        bool deadBc = (liveOut[callAt + 2] & pairMaskOf("bc")) == 0;
        if (!deadDe && !deadBc) continue;

        std::vector<AsmLine> out;
        out.reserve(lines.size());
        for (size_t k = 0; k < n; ++k) {
            if (deadBc && (k == i || k == callAt + 2)) continue;
            if (deadDe && (k == i + 1 || k == callAt + 1)) continue;
            out.push_back(std::move(lines[k]));
        }
        lines.swap(out);
        int pairs = (deadBc ? 1 : 0) + (deadDe ? 1 : 0);
        stats.rewrites += pairs;
        stats.removed += 2 * pairs;
        return true;
    }
    return false;
}

// The optimizer keeps one IR block label per function while it works because
// some peephole decisions depend on the label boundaries.  Once all code is
// final, remove those markers as well if no instruction refers to them.
void stripUnusedIrMarkers(std::vector<AsmLine>& lines) {
    bool haveIrLabel = false;
    for (size_t i = 0; i < lines.size();) {
        if (lines[i].instruction) {
            ++i;
            continue;
        }
        std::string name = labelNameOf(lines[i].text);
        if (name.rfind("__c8_f_", 0) == 0) {
            haveIrLabel = false;
            ++i;
            continue;
        }
        if (name.empty() || name.rfind("__c8_L_", 0) != 0) {
            ++i;
            continue;
        }
        if (haveIrLabel || name.find("_ir_") == std::string::npos) {
            ++i;
            continue;
        }
        haveIrLabel = true;
        bool used = false;
        for (size_t j = 0; j < lines.size(); ++j) {
            if (j == i) continue;
            if (mentionsLabel(lines[j].text, name)) {
                used = true;
                break;
            }
        }
        if (used) {
            ++i;
            continue;
        }
        lines.erase(lines.begin() + i);
    }
}

// A function-local pair copy can preserve HL while a long-lived value is
// needed.  When that pair is not otherwise used, push hl/pop hl is shorter
// and, more importantly, frees the pair from the function's callee-save
// wrapper.  A byte save of A into B/C/D/E can likewise become push af/pop af
// and free the whole pair from the wrapper.  Only straight-line regions are
// touched.
bool foldStackTemporaries(std::vector<AsmLine>& lines, size_t begin,
                          size_t& end, bool allowByteSave) {
    if (begin > end || end > lines.size()) return false;

    for (size_t k = begin; k < end; ++k) {
        if (lines[k].instruction) continue;
        std::string t = trim(lines[k].text);
        if (t.empty() || t[0] == ';') continue;
        if (!labelNameOf(t).empty()) continue;
        // Raw inline assembly or data inside the function: do not touch it.
        return false;
    }

    auto hasToken = [](const std::string& s, const char* token) {
        for (size_t i = 0; i < s.size();) {
            if (std::isalnum((unsigned char)s[i]) || s[i] == '_') {
                size_t j = i;
                while (j < s.size() &&
                       (std::isalnum((unsigned char)s[j]) || s[j] == '_'))
                    ++j;
                if (lowerCopy(s.substr(i, j - i)) == token) return true;
                i = j;
            } else {
                ++i;
            }
        }
        return false;
    };
    auto mentionsPair = [&](const Ins& in, int kind) {
        const char* r1 = kind == 0 ? "d" : "b";
        const char* r2 = kind == 0 ? "e" : "c";
        const char* pair = kind == 0 ? "de" : "bc";
        for (const std::string& op : in.ops) {
            if (hasToken(op, r1) || hasToken(op, r2) || hasToken(op, pair))
                return true;
        }
        if (in.mn == "call" || in.mn == "rst" || in.mn == "exx" ||
            in.mn == "ldi" || in.mn == "ldd" || in.mn == "ldir" ||
            in.mn == "lddr" || in.mn == "in" || in.mn == "out")
            return true;
        if (kind == 1) {
            if (in.mn == "djnz" || in.mn == "cpir" || in.mn == "cpdr" ||
                in.mn == "inir" || in.mn == "otir" || in.mn == "ini" ||
                in.mn == "ind" || in.mn == "outi" || in.mn == "outd")
                return true;
        }
        return false;
    };
    auto preservingUserCall = [&](const Ins& in) {
        if (in.mn != "call" || in.ops.size() != 1) return false;
        std::string target = lowerCopy(in.ops[0]);
        return target.rfind("__c8_f_", 0) == 0 && target != "__c8_f_main";
    };
    auto mentionsPairForASave = [&](const Ins& in, int kind) {
        // User functions preserve BC/DE by the C8 calling convention.  Other
        // calls, RSTs and special instructions are treated as uses, because
        // the wrapper may still have to save the pair for them.
        if (preservingUserCall(in)) return false;
        return mentionsPair(in, kind);
    };
    auto pairBytesFor = [](const std::string& pair, std::string& hi,
                           std::string& lo) {
        if (pair == "bc") {
            hi = "b";
            lo = "c";
            return true;
        }
        if (pair == "de") {
            hi = "d";
            lo = "e";
            return true;
        }
        if (pair == "hl") {
            hi = "h";
            lo = "l";
            return true;
        }
        return false;
    };
    auto mentionsNamedPair = [&](const Ins& in, const std::string& pair) {
        std::string hi, lo;
        if (!pairBytesFor(pair, hi, lo)) return true;
        for (const std::string& op : in.ops) {
            if (hasToken(op, hi.c_str()) || hasToken(op, lo.c_str()) ||
                hasToken(op, pair.c_str()))
                return true;
        }
        if (in.mn == "call" || in.mn == "rst" || in.mn == "exx" ||
            in.mn == "ldi" || in.mn == "ldd" || in.mn == "ldir" ||
            in.mn == "lddr" || in.mn == "cpi" || in.mn == "cpd" ||
            in.mn == "cpir" || in.mn == "cpdr" || in.mn == "ini" ||
            in.mn == "ind" || in.mn == "inir" || in.mn == "otir" ||
            in.mn == "outi" || in.mn == "outd" || in.mn == "in" ||
            in.mn == "out")
            return true;
        return false;
    };
    auto pairCopy = [&](const Ins& a, const Ins& b, std::string& src,
                        std::string& dst) {
        if (a.mn != "ld" || b.mn != "ld" || a.ops.size() != 2 ||
            b.ops.size() != 2)
            return false;
        for (const char* sName : {"bc", "de", "hl"}) {
            std::string shi, slo;
            pairBytesFor(sName, shi, slo);
            for (const char* dName : {"bc", "de", "hl"}) {
                if (std::string(sName) == dName) continue;
                std::string dhi, dlo;
                pairBytesFor(dName, dhi, dlo);
                bool highLow = a.ops[0] == dhi && a.ops[1] == shi &&
                               b.ops[0] == dlo && b.ops[1] == slo;
                bool lowHigh = a.ops[0] == dlo && a.ops[1] == slo &&
                               b.ops[0] == dhi && b.ops[1] == shi;
                if (highLow || lowHigh) {
                    src = sName;
                    dst = dName;
                    return true;
                }
            }
        }
        return false;
    };

    bool changed = false;
    for (;;) {
        std::vector<AsmLine> body(lines.begin() + (long)begin,
                                  lines.begin() + (long)end);
        std::vector<uint32_t> live = computeLiveOut(body, true);
        bool transformed = false;
        for (size_t i = begin; i + 1 < end && !transformed; ++i) {
            if (!lines[i].instruction || !lines[i + 1].instruction) continue;
            Ins a, b;
            if (!parseIns(lines[i].text, a) ||
                !parseIns(lines[i + 1].text, b)) {
                return changed;
            }
            std::string src, dst;
            if (!pairCopy(a, b, src, dst)) continue;
            for (size_t j = i + 2; j + 1 < end && !transformed; ++j) {
                if (!lines[j].instruction || !lines[j + 1].instruction)
                    continue;
                Ins c, d;
                if (!parseIns(lines[j].text, c) ||
                    !parseIns(lines[j + 1].text, d)) {
                    return changed;
                }
                std::string backSrc, backDst;
                if (!pairCopy(c, d, backSrc, backDst) ||
                    backSrc != dst || backDst != src)
                    continue;

                bool safe = true;
                for (size_t k = i + 2; k < j; ++k) {
                    if (!lines[k].instruction) {
                        std::string t = trim(lines[k].text);
                        if (t.empty() || t[0] == ';') continue;
                        safe = false;
                        break;
                    }
                    Ins in;
                    if (!parseIns(lines[k].text, in)) {
                        safe = false;
                        break;
                    }
                    if (in.mn == "jp" || in.mn == "jr" ||
                        in.mn == "call" || in.mn == "ret" ||
                        in.mn == "rst" || in.mn == "djnz" ||
                        in.mn == "push" || in.mn == "pop" ||
                        in.mn == "exx" || in.mn == "ex" ||
                        in.mn == "reti" || in.mn == "retn" ||
                        in.mn == "halt") {
                        safe = false;
                        break;
                    }
                    for (const std::string& op : in.ops) {
                        if (hasToken(op, "sp")) {
                            safe = false;
                            break;
                        }
                    }
                    if (!safe) break;
                    if (mentionsNamedPair(in, dst)) {
                        safe = false;
                        break;
                    }
                }
                if (!safe) continue;

                size_t afterRestore = j + 1 - begin;
                if (afterRestore >= live.size() ||
                    (live[afterRestore] & pairMaskOf(dst)) != 0)
                    continue;

                // The backup pair is dead after the restore, so preserve the
                // source on the stack for this straight-line span instead.
                lines[i] = {"        push " + src, true};
                lines.erase(lines.begin() + (i + 1));
                size_t r = j - 1;
                lines[r] = {"        pop " + src, true};
                lines.erase(lines.begin() + (r + 1));
                end -= 2;
                transformed = true;
                changed = true;
            }
        }
        if (!transformed) break;
    }

    // A pair saved in a compiler temporary and reloaded later (possibly into
    // another pair) is the memory form of the same save/restore.  When that
    // temporary has no other mentions and the span is straight-line, replace
    // it with push of the source pair and pop of the destination pair.
    for (;;) {
        size_t save = end;
        size_t restore = end;
        std::string savePair, restorePair;
        for (size_t i = begin; i < end && save == end; ++i) {
            if (!lines[i].instruction) continue;
            Ins a;
            if (!parseIns(lines[i].text, a)) return changed;
            if (a.mn != "ld" || a.ops.size() != 2) continue;
            std::string slot;
            if (!isMemOperand(a.ops[0], slot) ||
                slot.rfind("__c8_t_", 0) != 0)
                continue;
            if (a.ops[1] != "bc" && a.ops[1] != "de" &&
                a.ops[1] != "hl" && a.ops[1] != "ix")
                continue;
            int mentions = 0;
            std::string loadPair;
            size_t load = end;
            for (size_t k = begin; k < end; ++k) {
                if (!lines[k].instruction) continue;
                if (!mentionsLabel(lines[k].text, slot)) continue;
                ++mentions;
                if (k <= i) continue;
                if (load == end) {
                    Ins b;
                    if (!parseIns(lines[k].text, b)) continue;
                    std::string inner;
                    if (b.mn == "ld" && b.ops.size() == 2 &&
                        isMemOperand(b.ops[1], inner) && inner == slot &&
                        (b.ops[0] == "bc" || b.ops[0] == "de" ||
                         b.ops[0] == "hl" || b.ops[0] == "ix")) {
                        load = k;
                        loadPair = b.ops[0];
                    }
                }
            }
            if (mentions != 2 || load == end) continue;
            bool safe = true;
            for (size_t k = i + 1; k < load; ++k) {
                if (!lines[k].instruction) {
                    std::string t = trim(lines[k].text);
                    if (t.empty() || t[0] == ';') continue;
                    safe = false;
                    break;
                }
                Ins in;
                if (!parseIns(lines[k].text, in)) {
                    safe = false;
                    break;
                }
                if (in.mn == "jp" || in.mn == "jr" || in.mn == "call" ||
                    in.mn == "ret" || in.mn == "rst" ||
                    in.mn == "djnz" || in.mn == "push" ||
                    in.mn == "pop" || in.mn == "exx" || in.mn == "ex" ||
                    in.mn == "reti" || in.mn == "retn" ||
                    in.mn == "halt") {
                    safe = false;
                    break;
                }
                for (const std::string& op : in.ops) {
                    if (hasToken(op, "sp")) {
                        safe = false;
                        break;
                    }
                }
                if (!safe) break;
            }
            if (!safe) continue;
            save = i;
            restore = load;
            savePair = a.ops[1];
            restorePair = loadPair;
            break;
        }
        if (save == end) break;
        lines[save] = {"        push " + savePair, true};
        lines[restore] = {"        pop " + restorePair, true};
        changed = true;
    }

    // A -> B/C/D/E saves are also often just a short-lived copy of A.  When
    // the whole pair is free elsewhere in the function, AF on the stack is a
    // better temporary and lets the wrapper drop the callee-save pair.
    if (allowByteSave) for (;;) {
        size_t save = end;
        size_t restore = end;
        int kind = -1;
        for (size_t i = begin; i < end && kind < 0; ++i) {
            if (!lines[i].instruction) continue;
            Ins a;
            if (!parseIns(lines[i].text, a)) continue;
            if (a.mn != "ld" || a.ops.size() != 2 || a.ops[1] != "a")
                continue;
            int k = -1;
            if (a.ops[0] == "b" || a.ops[0] == "c") k = 1;
            else if (a.ops[0] == "d" || a.ops[0] == "e") k = 0;
            else continue;
            bool aClobbered = false;
            for (size_t j = i + 1; j < end; ++j) {
                if (!lines[j].instruction) {
                    std::string t = trim(lines[j].text);
                    if (t.empty() || t[0] == ';') continue;
                    break;
                }
                Ins b;
                if (!parseIns(lines[j].text, b)) break;
                if (b.mn == "ld" && b.ops.size() == 2 &&
                    b.ops[0] == "a" && b.ops[1] == a.ops[0]) {
                    if (!aClobbered) break;
                    save = i;
                    restore = j;
                    kind = k;
                    break;
                }
                if (b.mn == "jp" || b.mn == "jr" || b.mn == "call" ||
                    b.mn == "ret" || b.mn == "rst" || b.mn == "djnz" ||
                    b.mn == "push" || b.mn == "pop" || b.mn == "exx" ||
                    b.mn == "ex")
                    break;
                bool badSp = false;
                for (const std::string& op : b.ops) {
                    if (hasToken(op, "sp")) {
                        badSp = true;
                        break;
                    }
                }
                if (badSp || mentionsPair(b, k)) break;
                uint32_t use = 0, def = 0;
                registerUseDef(b, use, def);
                if (def & regMaskOf("a")) aClobbered = true;
            }
        }
        if (kind < 0) break;

        bool otherUse = false;
        for (size_t k = begin; k < end; ++k) {
            if (k == save || k == restore) continue;
            if (!lines[k].instruction) continue;
            Ins in;
            if (!parseIns(lines[k].text, in)) {
                otherUse = true;
                break;
            }
            if (mentionsPairForASave(in, kind)) {
                otherUse = true;
                break;
            }
        }
        if (otherUse) break;
        if (!flagsKilledBeforeUse(lines, restore + 1, true)) break;

        lines[save] = {"        push af", true};
        lines[restore] = {"        pop af", true};
        changed = true;
    }

    // foldStackTemporaries sometimes turns a round-trip pair copy into
    // "push src ... pop dst" and leaves the explicit copy back to src.  If
    // src was untouched between push and pop, pop already made both pairs
    // equal, so that copy-back is a self-copy.  Drop it.
    for (;;) {
        bool removed = false;
        for (size_t i = begin; i < end && !removed; ++i) {
            if (!lines[i].instruction) continue;
            Ins p;
            if (!parseIns(lines[i].text, p) || p.mn != "push" ||
                p.ops.size() != 1)
                continue;
            const std::string& src = p.ops[0];
            if (src != "bc" && src != "de" && src != "hl") continue;
            for (size_t j = i + 1; j + 2 < end; ++j) {
                if (!lines[j].instruction) {
                    std::string t = trim(lines[j].text);
                    if (!t.empty() && t[0] != ';') break;
                    continue;
                }
                Ins q;
                if (!parseIns(lines[j].text, q)) break;
                if (q.mn == "push" || q.mn == "call" ||
                    q.mn == "jp" || q.mn == "jr" || q.mn == "ret" ||
                    q.mn == "rst" || q.mn == "djnz" || q.mn == "ex" ||
                    q.mn == "exx" || q.mn == "reti" || q.mn == "retn")
                    break;
                bool safeBetween = true;
                for (const std::string& op : q.ops)
                    if (hasToken(op, "sp")) safeBetween = false;
                if (!safeBetween || mentionsNamedPair(q, src)) break;
                // The pop itself closes the interval.
                if (q.mn == "pop" && q.ops.size() == 1) {
                    if (q.ops[0] == src || q.ops[0] == "ix") break;
                    if (!lines[j + 1].instruction ||
                        !lines[j + 2].instruction)
                        break;
                    Ins c, d;
                    if (!parseIns(lines[j + 1].text, c) ||
                        !parseIns(lines[j + 2].text, d))
                        break;
                    std::string bs, bd;
                    if (pairCopy(c, d, bs, bd) && bs == q.ops[0] &&
                        bd == src) {
                        lines.erase(lines.begin() + (long long)(j + 1),
                                    lines.begin() + (long long)(j + 3));
                        end -= 2;
                        changed = true;
                        removed = true;
                    }
                    break;
                }
            }
            if (removed) break;
        }
        if (!removed) break;
    }
    // Once the copy-back is gone, a push/pop pair that only copies src to
    // dst is cheaper as the two direct byte loads when no instruction in
    // between mentions either pair (and the stack itself is not touched).
    for (;;) {
        bool converted = false;
        for (size_t i = begin; i < end && !converted; ++i) {
            if (!lines[i].instruction) continue;
            Ins p;
            if (!parseIns(lines[i].text, p) || p.mn != "push" ||
                p.ops.size() != 1)
                continue;
            const std::string& src = p.ops[0];
            if (src != "bc" && src != "de" && src != "hl") continue;
            for (size_t j = i + 1; j < end; ++j) {
                if (!lines[j].instruction) {
                    std::string t = trim(lines[j].text);
                    if (!t.empty() && t[0] != ';') break;
                    continue;
                }
                Ins q;
                if (!parseIns(lines[j].text, q)) break;
                if (q.mn == "push" || q.mn == "call" || q.mn == "jp" ||
                    q.mn == "jr" || q.mn == "ret" || q.mn == "rst" ||
                    q.mn == "djnz" || q.mn == "ex" || q.mn == "exx" ||
                    q.mn == "reti" || q.mn == "retn")
                    break;
                if (q.mn == "pop" && q.ops.size() == 1) {
                    const std::string& dst = q.ops[0];
                    if (dst == src || dst == "ix") break;
                    if (dst != "bc" && dst != "de" && dst != "hl")
                        break;
                    bool safe = true;
                    for (size_t k = i + 1; k < j; ++k) {
                        if (!lines[k].instruction) {
                            std::string t = trim(lines[k].text);
                            if (!t.empty() && t[0] != ';') safe = false;
                            continue;
                        }
                        Ins mid;
                        if (!parseIns(lines[k].text, mid)) {
                            safe = false;
                            break;
                        }
                        if (mentionsNamedPair(mid, src) ||
                            mentionsNamedPair(mid, dst)) {
                            safe = false;
                            break;
                        }
                        for (const std::string& op : mid.ops)
                            if (hasToken(op, "sp")) safe = false;
                        if (!safe) break;
                    }
                    if (safe) {
                        std::string shi, slo, dhi, dlo;
                        pairBytesFor(src, shi, slo);
                        pairBytesFor(dst, dhi, dlo);
                        lines[i] = {"        ld " + dhi + ", " + shi, true};
                        lines[j] = {"        ld " + dlo + ", " + slo, true};
                        changed = true;
                        converted = true;
                    }
                    break;
                }
                if (mentionsNamedPair(q, src))
                    break;
            }
            if (converted) break;
        }
        if (!converted) break;
    }
    // Merge two straight-line save intervals of the same pair:
    // push r ... pop r ... push r ... pop r.  The code between the two
    // intervals must neither touch r nor use the stack, otherwise the first
    // restore would be observable.  mul16/mul8 call wrappers commonly emit
    // exactly this pattern around back-to-back runtime calls.
    for (;;) {
        bool merged = false;
        for (size_t i = begin; i < end && !merged; ++i) {
            if (!lines[i].instruction) continue;
            Ins p;
            if (!parseIns(lines[i].text, p) || p.mn != "push" ||
                p.ops.size() != 1)
                continue;
            const std::string& reg = p.ops[0];
            if (reg != "bc" && reg != "de" && reg != "hl") continue;
            size_t j = i + 1;
            bool foundPop = false;
            for (; j < end; ++j) {
                if (!lines[j].instruction) {
                    std::string t = trim(lines[j].text);
                    if (!t.empty() && t[0] != ';') break;
                    continue;
                }
                Ins q;
                if (!parseIns(lines[j].text, q)) break;
                if (q.mn == "pop" && q.ops.size() == 1 &&
                    q.ops[0] == reg) {
                    foundPop = true;
                    break;
                }
                if (q.mn == "push" || q.mn == "pop" || q.mn == "jp" ||
                    q.mn == "jr" || q.mn == "ret" || q.mn == "rst" ||
                    q.mn == "djnz" || q.mn == "ex" || q.mn == "exx" ||
                    q.mn == "halt" || q.mn == "reti" || q.mn == "retn")
                    break;
                bool badSp = false;
                for (const std::string& op : q.ops)
                    if (hasToken(op, "sp")) badSp = true;
                if (badSp) break;
            }
            if (!foundPop) continue;
            size_t qidx = end;
            for (size_t k = j + 1; k < end; ++k) {
                if (!lines[k].instruction) {
                    std::string t = trim(lines[k].text);
                    if (!t.empty() && t[0] != ';') break;
                    continue;
                }
                Ins in;
                if (!parseIns(lines[k].text, in)) break;
                if (in.mn == "push" && in.ops.size() == 1 &&
                    in.ops[0] == reg) {
                    qidx = k;
                    break;
                }
                if (in.mn == "push" || in.mn == "pop" || in.mn == "jp" ||
                    in.mn == "jr" || in.mn == "ret" || in.mn == "rst" ||
                    in.mn == "djnz" || in.mn == "ex" || in.mn == "exx" ||
                    in.mn == "halt" || in.mn == "reti" ||
                    in.mn == "retn")
                    break;
                bool badSp = false;
                for (const std::string& op : in.ops)
                    if (hasToken(op, "sp")) badSp = true;
                if (badSp) break;
                if (mentionsNamedPair(in, reg)) break;
            }
            if (qidx == end) continue;
            bool hasPop2 = false;
            for (size_t k = qidx + 1; k < end; ++k) {
                if (!lines[k].instruction) {
                    std::string t = trim(lines[k].text);
                    if (!t.empty() && t[0] != ';') break;
                    continue;
                }
                Ins in;
                if (!parseIns(lines[k].text, in)) break;
                if (in.mn == "pop" && in.ops.size() == 1 &&
                    in.ops[0] == reg) {
                    hasPop2 = true;
                    break;
                }
                if (in.mn == "push" || in.mn == "pop" || in.mn == "jp" ||
                    in.mn == "jr" || in.mn == "ret" || in.mn == "rst" ||
                    in.mn == "djnz" || in.mn == "ex" || in.mn == "exx" ||
                    in.mn == "halt" || in.mn == "reti" ||
                    in.mn == "retn")
                    break;
                bool badSp = false;
                for (const std::string& op : in.ops)
                    if (hasToken(op, "sp")) badSp = true;
                if (badSp) break;
            }
            if (!hasPop2) continue;
            lines.erase(lines.begin() + (long long)qidx);
            lines.erase(lines.begin() + (long long)j);
            end -= 2;
            changed = true;
            merged = true;
        }
        if (!merged) break;
    }

    return changed;
}

std::vector<AsmLine> optimizeAssembly(
    std::vector<AsmLine> lines, OptimizeStats& stats,
    const std::unordered_set<std::string>& droppableStores,
    const std::unordered_set<std::string>& foldableStores,
    bool functionBody) {
    std::unordered_set<std::string> removableSlots = droppableStores;
    removableSlots.insert(foldableStores.begin(), foldableStores.end());
    for (int iter = 0; iter < 32; ++iter) {
        bool changed = pruneUnusedLocalLabels(lines, stats);
        while (removeRetainedSpillPair(lines, stats)) changed = true;
        while (removeRedundantTempReloads(lines, stats)) changed = true;
        while (removeDeadStackSaves(lines, stats)) changed = true;
        while (removeRedundantZeroTestAfterIncDec(lines, stats))
            changed = true;
        while (replacePairStackSwap(lines, stats)) changed = true;
        while (sinkConstantPairAcrossPushPop(lines, stats)) changed = true;
        while (removeRedundantExStore(lines, stats)) changed = true;
        if (!functionBody)
            while (threadOneTrampolineLabel(lines, stats)) changed = true;
        if (!functionBody)
            while (foldTailCallThroughPops(lines, stats)) changed = true;
        while (removeRepeatedLoadSubtract(lines, stats)) changed = true;
        while (removeDeadPairCopyBeforeStore(lines, stats)) changed = true;
        while (foldAddHLHighByte(lines, stats)) changed = true;
        std::vector<AsmLine> out;
        out.reserve(lines.size());

        for (size_t i = 0; i < lines.size();) {
            const AsmLine& line = lines[i];
            Ins a;
            bool aok = line.instruction && parseIns(line.text, a);
            if (!aok) {
                out.push_back(line);
                ++i;
                continue;
            }

            // Four to seven logical right shifts of A can be done as the
            // opposite rotation followed by a mask.  This is both shorter and
            // faster than repeating SRL A, as long as the flags it produces
            // are not observed before being overwritten.
            if (a.mn == "srl" && a.ops.size() == 1 && a.ops[0] == "a") {
                size_t run = 1;
                while (i + run < lines.size() &&
                       lines[i + run].instruction) {
                    Ins b;
                    if (!parseIns(lines[i + run].text, b) ||
                        b.mn != "srl" || b.ops.size() != 1 ||
                        b.ops[0] != "a")
                        break;
                    ++run;
                }
                if (run >= 4 && run <= 7 &&
                    flagsKilledBeforeUse(lines, i + run, true)) {
                    int rotations = 8 - (int)run;
                    for (int k = 0; k < rotations; ++k)
                        out.push_back({"        rlca", true});
                    out.push_back({"        and " +
                                       std::to_string((1 << rotations) - 1),
                                   true});
                    i += run;
                    stats.rewrites++;
                    if (run > (size_t)rotations + 1)
                        stats.removed += run - (size_t)rotations - 1;
                    changed = true;
                    continue;
                }
            }

            // "ld r,n; ld (hl),r" (or (ix+d)/(iy+d)) is one immediate store
            // when r is dead afterwards.  The LD does not change flags, so the
            // replacement does not change them either.
            if (a.mn == "ld" && a.ops.size() == 2 && isReg8(a.ops[0])) {
                int value = 0;
                if (parseImmediateByte(a.ops[1], value) &&
                    i + 1 < lines.size() && lines[i + 1].instruction) {
                    Ins b;
                    if (parseIns(lines[i + 1].text, b) && b.mn == "ld" &&
                        b.ops.size() == 2 && b.ops[1] == a.ops[0] &&
                        supportsImmediateByteStore(b.ops[0]) &&
                        registerDeadAfter(lines, i + 2,
                                          regMaskOf(a.ops[0]))) {
                        out.push_back({"        ld " + b.ops[0] + ", " +
                                           a.ops[1],
                                       true});
                        i += 2;
                        stats.rewrites++;
                        stats.removed++;
                        changed = true;
                        continue;
                    }
                }
            }

            // "xor a; ld (hl),a" -> "ld (hl),0" when A and the flags are dead
            // after the store.  ld (hl),0 itself does not set flags.
            if ((a.mn == "xor" || a.mn == "sub") && a.ops.size() == 1 &&
                a.ops[0] == "a" && i + 1 < lines.size() &&
                lines[i + 1].instruction) {
                Ins b;
                if (parseIns(lines[i + 1].text, b) && b.mn == "ld" &&
                    b.ops.size() == 2 && b.ops[1] == "a" &&
                    supportsImmediateByteStore(b.ops[0]) &&
                    registerDeadAfter(lines, i + 2, regMaskOf("a")) &&
                    flagsKilledBeforeUse(lines, i + 2, true)) {
                    out.push_back({"        ld " + b.ops[0] + ", 0", true});
                    i += 2;
                    stats.rewrites++;
                    stats.removed++;
                    changed = true;
                    continue;
                }
            }

            // "ld a,0" and "xor a" both leave A=0, but only the latter
            // changes flags.  Replace it when those flags are dead.
            if (a.mn == "ld" && a.ops.size() == 2 && a.ops[0] == "a") {
                int value = 0;
                if (parseImmediateByte(a.ops[1], value) && value == 0 &&
                    flagsKilledBeforeUse(lines, i + 1)) {
                    out.push_back({"        xor a", true});
                    ++i;
                    stats.rewrites++;
                    changed = true;
                    continue;
                }
            }

            // "ld a,(m); [ld r,a;] ld hl,m; inc/dec (hl)": load the address
            // first and read the old value through (hl).  A is then needed
            // only if it is still live after the sequence.
            if (a.mn == "ld" && a.ops.size() == 2 && a.ops[0] == "a" &&
                i + 3 < lines.size()) {
                std::string mem;
                if (isMemOperand(a.ops[1], mem) && !isReg16(mem) &&
                    mem != "ix" && mem != "iy" && mem != "c" &&
                    lowerCopy(mem).find("ix") == std::string::npos &&
                    lowerCopy(mem).find("iy") == std::string::npos) {
                    Ins sb, sc;
                    if (lines[i + 1].instruction && lines[i + 2].instruction &&
                        parseIns(lines[i + 1].text, sb) &&
                        parseIns(lines[i + 2].text, sc) &&
                        sb.mn == "ld" && sb.ops.size() == 2 &&
                        sb.ops[0] == "hl" && sb.ops[1] == mem &&
                        (sc.mn == "inc" || sc.mn == "dec") &&
                        sc.ops.size() == 1 && sc.ops[0] == "(hl)") {
                        bool aDead =
                            registerDeadAfter(lines, i + 3, regMaskOf("a"));
                        out.push_back({"        ld hl, " + mem, true});
                        if (!aDead)
                            out.push_back({"        ld a, (hl)", true});
                        out.push_back({"        " + sc.mn + " (hl)", true});
                        i += 3;
                        stats.rewrites++;
                        changed = true;
                        continue;
                    }
                    Ins b, c, d;
                    bool parsed = lines[i + 1].instruction &&
                                  lines[i + 2].instruction &&
                                  lines[i + 3].instruction &&
                                  parseIns(lines[i + 1].text, b) &&
                                  parseIns(lines[i + 2].text, c) &&
                                  parseIns(lines[i + 3].text, d);
                    if (parsed && b.mn == "ld" && b.ops.size() == 2 &&
                        b.ops[1] == "a" &&
                        (b.ops[0] == "b" || b.ops[0] == "c" ||
                         b.ops[0] == "d" || b.ops[0] == "e") &&
                        c.mn == "ld" && c.ops.size() == 2 &&
                        c.ops[0] == "hl" && c.ops[1] == mem &&
                        (d.mn == "inc" || d.mn == "dec") &&
                        d.ops.size() == 1 && d.ops[0] == "(hl)") {
                        bool aDead =
                            registerDeadAfter(lines, i + 4, regMaskOf("a"));
                        out.push_back({"        ld hl, " + mem, true});
                        if (aDead) {
                            out.push_back({"        ld " + b.ops[0] +
                                               ", (hl)",
                                           true});
                        } else {
                            out.push_back({"        ld a, (hl)", true});
                            out.push_back({"        ld " + b.ops[0] + ", a",
                                           true});
                        }
                        out.push_back({"        " + d.mn + " (hl)", true});
                        i += 4;
                        stats.rewrites++;
                        changed = true;
                        continue;
                    }
                }
            }

            // Duplicate load after "or a; jr cc".
            if (ruleRedundantReload(lines, i, a)) {
                ++i;
                stats.rewrites++;
                stats.removed++;
                changed = true;
                continue;
            }

            // Duplicate "ret".
            if (a.mn == "ret" && a.ops.empty() && i + 1 < lines.size() &&
                lines[i + 1].instruction) {
                Ins b;
                if (parseIns(lines[i + 1].text, b) && b.mn == "ret" &&
                    b.ops.empty()) {
                    out.push_back(line);
                    i += 2;
                    stats.rewrites++;
                    stats.removed++;
                    changed = true;
                    continue;
                }
            }

            // Register-cache copy round trip.
            if (rulePairRoundTrip(lines, i)) {
                out.push_back(lines[i]);
                out.push_back(lines[i + 1]);
                i += 4;
                stats.rewrites++;
                stats.removed += 2;
                changed = true;
                continue;
            }

            // Store into a non-observable local/parameter slot, then "ret".
            if (ruleDeadLocalStore(lines, i, a, droppableStores)) {
                i += 1;
                stats.rewrites++;
                stats.removed++;
                changed = true;
                continue;
            }

            // Jump to the label directly after it.
            if (ruleJumpToNextLabel(lines, i, a)) {
                i += 1;
                stats.rewrites++;
                stats.removed++;
                changed = true;
                continue;
            }

            // "jr cc, X; jr Y; X:" -> "jr !cc, Y".
            std::string invertedJump;
            if (ruleInvertCondJump(lines, i, a, stats, invertedJump)) {
                out.push_back({invertedJump, true});
                i += 2;
                changed = true;
                continue;
            }

            // "call f" followed by "ret" is a tail call.
            if (!functionBody && ruleTailCall(lines, i, a)) {
                out.push_back({"        jp " + a.ops[0], true});
                i += 2;
                stats.rewrites++;
                stats.removed++;
                changed = true;
                continue;
            }

            // "ld (m),r" followed by "ld r,(m)".
            std::string firstIns, secondIns;
            if (rulePairTransfer(lines, i, a, foldableStores,
                                 firstIns, secondIns)) {
                out.push_back({firstIns, true});
                out.push_back({secondIns, true});
                i += 2;
                stats.rewrites++;
                stats.removed++;
                changed = true;
                continue;
            }

            std::string popPair;
            if (rulePopAddPair(lines, i, popPair)) {
                out.push_back({"        pop " + popPair, true});
                out.push_back({"        add hl, " + popPair, true});
                i += 4;
                stats.rewrites++;
                stats.removed += 2;
                changed = true;
                continue;
            }

            if (ruleStoreReload(lines, i, a)) {
                out.push_back(line);
                i += 2;
                stats.rewrites++;
                stats.removed++;
                changed = true;
                continue;
            }

            // First of two identical-destination loads is dead.
            if (ruleDeadLoad(lines, i, a)) {
                i += 1;
                stats.rewrites++;
                stats.removed++;
                changed = true;
                continue;
            }

            // "ld l,a; ld a,h; or l" -> "ld l,a; or h".
            if (ruleZeroTestAEqualsL(lines, i, a)) {
                out.push_back(lines[i]);
                out.push_back({"        or h", true});
                i += 3;
                stats.rewrites++;
                stats.removed++;
                changed = true;
                continue;
            }

            // In-place byte update through HL.  A and HL are preserved only
            // when they are still live after the sequence.
            std::string updateMem;
            bool increment = false;
            if (ruleIncDecMemory(lines, i, a, updateMem, increment)) {
                // The rewrite needs HL for the address.  Preserve it only if
                // it is still live after the sequence.
                bool aDead =
                    registerDeadAfter(lines, i + 3, regMaskOf("a"));
                bool hlDead =
                    registerDeadAfter(lines, i + 3, pairMaskOf("hl"));
                if (!hlDead) out.push_back({"        push hl", true});
                out.push_back({"        ld hl, " + updateMem, true});
                out.push_back({"        " + std::string(increment ? "inc" : "dec") +
                                   " (hl)",
                               true});
                if (!aDead)
                    out.push_back({"        ld a, (hl)", true});
                if (!hlDead) out.push_back({"        pop hl", true});
                i += 3;
                stats.rewrites++;
                stats.removed += 3;
                changed = true;
                continue;
            }

            // Dead code after an unconditional transfer, up to the next label.
            if (isUnconditionalTransfer(a)) {
                size_t j = i + 1;
                while (j < lines.size() && lines[j].instruction) ++j;
                if (j > i + 1) {
                    stats.rewrites++;
                    stats.removed += j - i - 1;
                    changed = true;
                }
                out.push_back(line);
                i = j;
                continue;
            }

            out.push_back(line);
            ++i;
        }

        lines.swap(out);

        if (!functionBody)
            while (convertOneJpToJr(lines, stats)) changed = true;
        if (!changed) break;
    }
    // Remove writes whose destination is already dead, so the copy
    // propagation below sees equalities that were hidden by dead overwrites
    // (for example a dead high-byte zeroing between two copies).
    while (removeDeadRegisterWrites(lines, stats)) {}
    while (removeDeadRuntimeHelperSaves(lines, stats)) {}
    removeRedundantRegisterCopies(lines, stats, !functionBody);
    removeRedundantALoads(lines, stats);
    if (!functionBody) {
        while (foldStoreAsmReload(lines, stats, foldableStores)) {}
        while (removeOneDeadTempStore(lines, stats, foldableStores)) {}
        removeDeadSlotStores(lines, removableSlots, stats);
    }
    if (!functionBody)
        while (replacePairCopyWithExchange(lines, stats)) {}
    while (removeDeadRegisterWrites(lines, stats)) {}
    if (!functionBody) {
        pruneUnusedBss(lines, stats);
        stripUnusedIrMarkers(lines);
    }
    return lines;
}

} // namespace c8
