#include "lexer.h"

#include <cctype>
#include <filesystem>

namespace c8 {

static const std::unordered_map<std::string, Tok> kKeywords = {
    {"u8", Tok::KwU8}, {"i8", Tok::KwI8}, {"u16", Tok::KwU16}, {"i16", Tok::KwI16},
    {"char", Tok::KwChar}, {"bool", Tok::KwBool}, {"void", Tok::KwVoid},
    {"struct", Tok::KwStruct}, {"enum", Tok::KwEnum}, {"typedef", Tok::KwTypedef},
    {"const", Tok::KwConst}, {"volatile", Tok::KwVolatile},
    {"if", Tok::KwIf}, {"else", Tok::KwElse}, {"while", Tok::KwWhile},
    {"do", Tok::KwDo}, {"for", Tok::KwFor}, {"break", Tok::KwBreak},
    {"continue", Tok::KwContinue}, {"return", Tok::KwReturn},
    {"switch", Tok::KwSwitch}, {"case", Tok::KwCase}, {"default", Tok::KwDefault},
    {"goto", Tok::KwGoto}, {"sizeof", Tok::KwSizeof}, {"asm", Tok::KwAsm},
    {"true", Tok::KwTrue}, {"false", Tok::KwFalse}, {"null", Tok::KwNull},
    {"static", Tok::KwStatic},
};

bool isTypeKeyword(Tok t) {
    switch (t) {
        case Tok::KwU8: case Tok::KwI8:
        case Tok::KwU16: case Tok::KwI16:
        case Tok::KwChar: case Tok::KwBool: case Tok::KwVoid:
        case Tok::KwStruct: case Tok::KwEnum:
            return true;
        default:
            return false;
    }
}

const char* tokName(Tok t) {
    switch (t) {
        case Tok::End: return "end of file";
        case Tok::Ident: return "identifier";
        case Tok::IntLit: return "integer literal";
        case Tok::StrLit: return "string literal";
        case Tok::KwU8: return "u8"; case Tok::KwI8: return "i8";
        case Tok::KwU16: return "u16"; case Tok::KwI16: return "i16";
        case Tok::KwChar: return "char"; case Tok::KwBool: return "bool";
        case Tok::KwVoid: return "void"; case Tok::KwStruct: return "struct";
        case Tok::KwEnum: return "enum"; case Tok::KwTypedef: return "typedef";
        case Tok::KwConst: return "const"; case Tok::KwVolatile: return "volatile";
        case Tok::KwIf: return "if"; case Tok::KwElse: return "else";
        case Tok::KwWhile: return "while"; case Tok::KwDo: return "do";
        case Tok::KwFor: return "for"; case Tok::KwBreak: return "break";
        case Tok::KwContinue: return "continue"; case Tok::KwReturn: return "return";
        case Tok::KwSwitch: return "switch"; case Tok::KwCase: return "case";
        case Tok::KwDefault: return "default"; case Tok::KwGoto: return "goto";
        case Tok::KwSizeof: return "sizeof"; case Tok::KwAsm: return "asm";
        case Tok::KwTrue: return "true"; case Tok::KwFalse: return "false";
        case Tok::KwNull: return "null"; case Tok::KwStatic: return "static";
        case Tok::LParen: return "("; case Tok::RParen: return ")";
        case Tok::LBrace: return "{"; case Tok::RBrace: return "}";
        case Tok::LBracket: return "["; case Tok::RBracket: return "]";
        case Tok::Semicolon: return ";"; case Tok::Comma: return ",";
        case Tok::Dot: return "."; case Tok::Arrow: return "->";
        case Tok::Plus: return "+"; case Tok::Minus: return "-";
        case Tok::Star: return "*"; case Tok::Slash: return "/";
        case Tok::Percent: return "%"; case Tok::Amp: return "&";
        case Tok::Pipe: return "|"; case Tok::Caret: return "^";
        case Tok::Tilde: return "~"; case Tok::Bang: return "!";
        case Tok::Assign: return "="; case Tok::Eq: return "==";
        case Tok::Ne: return "!="; case Tok::Lt: return "<";
        case Tok::Le: return "<="; case Tok::Gt: return ">";
        case Tok::Ge: return ">="; case Tok::Shl: return "<<";
        case Tok::Shr: return ">>"; case Tok::PlusPlus: return "++";
        case Tok::MinusMinus: return "--"; case Tok::PlusEq: return "+=";
        case Tok::MinusEq: return "-="; case Tok::StarEq: return "*=";
        case Tok::SlashEq: return "/="; case Tok::PercentEq: return "%=";
        case Tok::AmpEq: return "&="; case Tok::PipeEq: return "|=";
        case Tok::CaretEq: return "^="; case Tok::ShlEq: return "<<=";
        case Tok::ShrEq: return ">>="; case Tok::AmpAmp: return "&&";
        case Tok::PipePipe: return "||"; case Tok::Question: return "?";
        case Tok::Colon: return ":"; case Tok::Unknown: return "?";
    }
    return "?";
}

Lexer::Lexer(std::string file, std::string src, Diagnostics& diag,
             std::vector<std::string> includeDirs,
             std::shared_ptr<MacroState> macros, bool raw)
    : file_(std::move(file)), src_(std::move(src)), diag_(diag),
      includeDirs_(std::move(includeDirs)), macros_(std::move(macros)),
      raw_(raw) {
    if (!macros_) macros_ = std::make_shared<MacroState>();
    std::error_code ec;
    std::string canon = std::filesystem::weakly_canonical(file_, ec).string();
    includeStack_.push_back(ec ? file_ : canon);
}

char Lexer::peek(int n) const {
    size_t p = pos_ + (size_t)n;
    return p < src_.size() ? src_[p] : '\0';
}

char Lexer::get() {
    if (pos_ >= src_.size()) return '\0';
    char c = src_[pos_++];
    if (c == '\n') { ++line_; col_ = 1; }
    else { ++col_; }
    return c;
}

bool Lexer::match(char c) {
    if (peek() == c) { get(); return true; }
    return false;
}

Token Lexer::make(Tok kind, const SourceLoc& loc, std::string text) {
    Token t;
    t.kind = kind;
    t.loc = loc;
    t.text = std::move(text);
    return t;
}

void Lexer::skipSpace() {
    for (;;) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
            get();
            continue;
        }
        if (c == '/' && peek(1) == '/') {
            while (peek() != '\0' && peek() != '\n') get();
            continue;
        }
        if (c == '/' && peek(1) == '*') {
            SourceLoc loc{file_, line_, col_};
            get(); get();
            bool closed = false;
            while (peek() != '\0') {
                if (peek() == '*' && peek(1) == '/') { get(); get(); closed = true; break; }
                get();
            }
            if (!closed) diag_.error(loc, "unterminated block comment");
            continue;
        }
        break;
    }
}

int Lexer::escapeChar() {
    // Called after the backslash.
    char c = get();
    switch (c) {
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case '0': return '\0';
        case 'a': return '\a';
        case 'b': return '\b';
        case 'f': return '\f';
        case 'v': return '\v';
        case '\\': return '\\';
        case '\'': return '\'';
        case '"': return '"';
        case 'x': {
            int value = 0;
            int n = 0;
            while (n < 2) {
                char h = peek();
                int d;
                if (h >= '0' && h <= '9') d = h - '0';
                else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                else break;
                get();
                value = value * 16 + d;
                ++n;
            }
            if (n == 0) diag_.error({file_, line_, col_}, "expected hex digits after \\x");
            return value & 0xFF;
        }
        case '\0':
            diag_.error({file_, line_, col_}, "unterminated escape sequence");
            return 0;
        default:
            return (unsigned char)c;
    }
}

Token Lexer::lexNumber(SourceLoc loc, char first) {
    std::string text;
    text.push_back(first);
    int64_t value = 0;
    bool overflow = false;

    auto addDigit = [&](int base, int d) {
        if (value > (INT64_MAX - d) / base) overflow = true;
        else value = value * base + d;
    };

    if (first == '$') {
        int n = 0;
        while (true) {
            char c = peek();
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else break;
            get();
            text.push_back(c);
            addDigit(16, d);
            ++n;
        }
        if (n == 0) diag_.error(loc, "expected hex digits after '$'");
    } else {
        bool hex = false, bin = false;
        if (first == '0' && (peek() == 'x' || peek() == 'X')) {
            hex = true;
            text.push_back(get());
        } else if (first == '0' && (peek() == 'b' || peek() == 'B')) {
            bin = true;
            text.push_back(get());
        }
        int base = hex ? 16 : (bin ? 2 : 10);
        int n = 0;
        if (!hex && !bin && first >= '0' && first <= '9') {
            addDigit(base, first - '0');
            ++n;
        }
        while (true) {
            char c = peek();
            int d = -1;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (hex && c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (hex && c >= 'A' && c <= 'F') d = c - 'A' + 10;
            if (d < 0 || d >= base) break;
            get();
            text.push_back(c);
            addDigit(base, d);
            ++n;
        }
        if ((hex || bin) && n == 0)
            diag_.error(loc, bin ? "expected binary digits" : "expected hex digits");
    }
    if (overflow || value > 0x7FFFFFFF) {
        diag_.error(loc, "integer literal too large");
        value = 0;
    }
    Token t = make(Tok::IntLit, loc, text);
    t.intVal = value;
    return t;
}

Token Lexer::lexString(SourceLoc loc) {
    std::string out;
    if (peek() == '"') { /* empty string */ }
    while (peek() != '"' && peek() != '\0') {
        char c = get();
        if (c == '\\') out.push_back((char)escapeChar());
        else if (c == '\n') {
            diag_.error(loc, "newline in string literal");
            break;
        } else out.push_back(c);
    }
    if (peek() == '"') get();
    else diag_.error(loc, "unterminated string literal");
    Token t = make(Tok::StrLit, loc, "\"" + out + "\"");
    t.strVal = out;
    return t;
}

Token Lexer::lexChar(SourceLoc loc) {
    if (peek() == '\0') {
        diag_.error(loc, "unterminated character literal");
        return make(Tok::IntLit, loc, "0");
    }
    int value = 0;
    if (peek() == '\\') {
        get();
        value = escapeChar();
    } else {
        value = (unsigned char)get();
    }
    if (peek() != '\'') {
        diag_.error(loc, "character literal must contain exactly one character");
        while (peek() != '\'' && peek() != '\0' && peek() != '\n') get();
    }
    if (peek() == '\'') get();
    Token t = make(Tok::IntLit, loc, "'" + std::string(1, (char)value) + "'");
    t.intVal = value;
    return t;
}

Token Lexer::lexIdent(SourceLoc loc) {
    std::string text;
    while (true) {
        char c = peek();
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_') {
            text.push_back(get());
        } else break;
    }
    auto it = kKeywords.find(text);
    if (it != kKeywords.end()) {
        if (it->second == Tok::KwTrue || it->second == Tok::KwFalse ||
            it->second == Tok::KwNull) {
            Token t = make(Tok::IntLit, loc, text);
            t.intVal = (it->second == Tok::KwTrue) ? 1 : 0;
            return t;
        }
        return make(it->second, loc, text);
    }
    return make(Tok::Ident, loc, text);
}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> out;
    for (;;) {
        skipSpace();
        SourceLoc loc{file_, line_, col_};
        char c = peek();
        if (c == '\0') {
            if (!raw_ && !conds_.empty())
                diag_.error(conds_.back().loc,
                            "unterminated #ifdef/#ifndef");
            out.push_back(make(Tok::End, loc));
            break;
        }

        if (c == '#' && !raw_) {
            lexDirective(out, loc);
            continue;
        }
        if (!raw_ && !active()) {
            skipInactiveToken();
            continue;
        }

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            Token id = lexIdent(loc);
            if (!raw_ && id.kind == Tok::Ident &&
                macros_->bodies.count(id.text)) {
                std::unordered_set<std::string> disabled;
                expandMacro(id.text, id, out, disabled, 0);
            } else {
                out.push_back(std::move(id));
            }
            continue;
        }
        if (c >= '0' && c <= '9') {
            get();
            out.push_back(lexNumber(loc, c));
            continue;
        }
        if (c == '$') {
            get();
            out.push_back(lexNumber(loc, '$'));
            continue;
        }
        if (c == '%' && (peek(1) == '0' || peek(1) == '1')) {
            get();
            out.push_back(lexNumber(loc, '%'));
            continue;
        }
        if (c == '"') {
            get();
            out.push_back(lexString(loc));
            continue;
        }
        if (c == '\'') {
            get();
            out.push_back(lexChar(loc));
            continue;
        }

        get();
        switch (c) {
            case '(': out.push_back(make(Tok::LParen, loc, "(")); break;
            case ')': out.push_back(make(Tok::RParen, loc, ")")); break;
            case '{': out.push_back(make(Tok::LBrace, loc, "{")); break;
            case '}': out.push_back(make(Tok::RBrace, loc, "}")); break;
            case '[': out.push_back(make(Tok::LBracket, loc, "[")); break;
            case ']': out.push_back(make(Tok::RBracket, loc, "]")); break;
            case ';': out.push_back(make(Tok::Semicolon, loc, ";")); break;
            case ',': out.push_back(make(Tok::Comma, loc, ",")); break;
            case '.': out.push_back(make(Tok::Dot, loc, ".")); break;
            case '?': out.push_back(make(Tok::Question, loc, "?")); break;
            case ':': out.push_back(make(Tok::Colon, loc, ":")); break;
            case '~': out.push_back(make(Tok::Tilde, loc, "~")); break;
            case '+':
                if (match('+')) out.push_back(make(Tok::PlusPlus, loc, "++"));
                else if (match('=')) out.push_back(make(Tok::PlusEq, loc, "+="));
                else out.push_back(make(Tok::Plus, loc, "+"));
                break;
            case '-':
                if (match('-')) out.push_back(make(Tok::MinusMinus, loc, "--"));
                else if (match('=')) out.push_back(make(Tok::MinusEq, loc, "-="));
                else if (match('>')) out.push_back(make(Tok::Arrow, loc, "->"));
                else out.push_back(make(Tok::Minus, loc, "-"));
                break;
            case '*':
                if (match('=')) out.push_back(make(Tok::StarEq, loc, "*="));
                else out.push_back(make(Tok::Star, loc, "*"));
                break;
            case '/':
                if (match('=')) out.push_back(make(Tok::SlashEq, loc, "/="));
                else out.push_back(make(Tok::Slash, loc, "/"));
                break;
            case '%':
                if (match('=')) out.push_back(make(Tok::PercentEq, loc, "%="));
                else out.push_back(make(Tok::Percent, loc, "%"));
                break;
            case '&':
                if (match('&')) out.push_back(make(Tok::AmpAmp, loc, "&&"));
                else if (match('=')) out.push_back(make(Tok::AmpEq, loc, "&="));
                else out.push_back(make(Tok::Amp, loc, "&"));
                break;
            case '|':
                if (match('|')) out.push_back(make(Tok::PipePipe, loc, "||"));
                else if (match('=')) out.push_back(make(Tok::PipeEq, loc, "|="));
                else out.push_back(make(Tok::Pipe, loc, "|"));
                break;
            case '^':
                if (match('=')) out.push_back(make(Tok::CaretEq, loc, "^="));
                else out.push_back(make(Tok::Caret, loc, "^"));
                break;
            case '!':
                if (match('=')) out.push_back(make(Tok::Ne, loc, "!="));
                else out.push_back(make(Tok::Bang, loc, "!"));
                break;
            case '=':
                if (match('=')) out.push_back(make(Tok::Eq, loc, "=="));
                else out.push_back(make(Tok::Assign, loc, "="));
                break;
            case '<':
                if (match('<')) {
                    if (match('=')) out.push_back(make(Tok::ShlEq, loc, "<<="));
                    else out.push_back(make(Tok::Shl, loc, "<<"));
                } else if (match('=')) out.push_back(make(Tok::Le, loc, "<="));
                else out.push_back(make(Tok::Lt, loc, "<"));
                break;
            case '>':
                if (match('>')) {
                    if (match('=')) out.push_back(make(Tok::ShrEq, loc, ">>="));
                    else out.push_back(make(Tok::Shr, loc, ">>"));
                } else if (match('=')) out.push_back(make(Tok::Ge, loc, ">="));
                else out.push_back(make(Tok::Gt, loc, ">"));
                break;
            default:
                diag_.error(loc, std::string("unexpected character '") + c + "'");
                out.push_back(make(Tok::Unknown, loc, std::string(1, c)));
                break;
        }
    }
    return out;
}

bool Lexer::active() const {
    if (conds_.empty()) return true;
    const Cond& c = conds_.back();
    bool branch = c.elseSeen ? !c.taken : c.taken;
    return c.parentActive && branch;
}

// Skip a single token in an inactive #ifdef branch without diagnosing its
// contents.  Comments and whitespace were already handled by skipSpace().
void Lexer::skipInactiveToken() {
    char c = peek();
    if (c == '\0') return;
    if (c == '"' || c == '\'') {
        char quote = get();
        while (peek() != '\0') {
            char d = get();
            if (d == '\\') {
                if (peek() != '\0') get();
                continue;
            }
            if (d == quote) break;
        }
        return;
    }
    if (std::isalnum((unsigned char)c) || c == '_' || c == '$') {
        while (std::isalnum((unsigned char)peek()) || peek() == '_' ||
               peek() == '$')
            get();
        return;
    }
    get();
}

void Lexer::storeDefine(const std::string& name, const std::string& value,
                        const SourceLoc& loc) {
    SourceLoc at = loc.valid() ? loc : SourceLoc{"<command-line>", 1, 1};
    Lexer raw("", value, diag_, {}, nullptr, true);
    raw.file_ = at.file;
    raw.line_ = at.line;
    raw.col_ = at.col;
    std::vector<Token> tokens = raw.tokenize();
    if (!tokens.empty() && tokens.back().kind == Tok::End) tokens.pop_back();
    for (Token& t : tokens) t.loc = at;
    macros_->bodies[name] = std::move(tokens);
}

void Lexer::addDefine(const std::string& name, const std::string& value,
                      const SourceLoc& loc) {
    storeDefine(name, value, loc);
}

void Lexer::expandMacro(const std::string& name, const Token& use,
                        std::vector<Token>& out,
                        const std::unordered_set<std::string>& disabled,
                        int depth) {
    if (depth > 128) {
        diag_.error(use.loc, "macro expansion too deep for '" + name + "'");
        return;
    }
    auto it = macros_->bodies.find(name);
    if (it == macros_->bodies.end()) {
        out.push_back(use);
        return;
    }
    std::unordered_set<std::string> next = disabled;
    next.insert(name);
    for (Token tok : it->second) {
        tok.loc = use.loc;
        if (tok.kind == Tok::Ident) {
            auto jt = macros_->bodies.find(tok.text);
            if (jt != macros_->bodies.end() && !next.count(tok.text)) {
                expandMacro(tok.text, tok, out, next, depth + 1);
                continue;
            }
        }
        out.push_back(std::move(tok));
    }
}

// Process one preprocessor directive.  #include and #define are handled at
// lex time, so there is no separate preprocessing pass.  Conditional
// directives are tracked per file; macros are shared with included files.
void Lexer::lexDirective(std::vector<Token>& out, const SourceLoc& loc) {
    get();  // '#'

    std::string rest;
    for (;;) {
        char ch = peek();
        if (ch == '\0') break;
        if (ch == '\n') {
            get();
            break;
        }
        if (ch == '\r') {
            get();
            if (peek() == '\n') get();
            break;
        }
        if (ch == '\\') {
            if (peek(1) == '\n') {
                get();
                get();
                continue;
            }
            if (peek(1) == '\r' && peek(2) == '\n') {
                get();
                get();
                get();
                continue;
            }
        }
        ch = get();
        rest += ch;
    }

    size_t i = 0;
    auto skipWs = [&]() {
        while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) ++i;
    };
    skipWs();
    size_t wordStart = i;
    while (i < rest.size() &&
           (std::isalnum((unsigned char)rest[i]) || rest[i] == '_'))
        ++i;
    std::string word = rest.substr(wordStart, i - wordStart);

    if (word == "ifdef" || word == "ifndef") {
        skipWs();
        size_t nameStart = i;
        while (i < rest.size() &&
               (std::isalnum((unsigned char)rest[i]) || rest[i] == '_'))
            ++i;
        std::string name = rest.substr(nameStart, i - nameStart);
        bool valid = !name.empty() &&
                     (std::isalpha((unsigned char)name[0]) || name[0] == '_');
        if (!valid)
            diag_.error(loc, "#" + word + " needs a macro name");
        bool defined = valid && macros_->bodies.count(name) != 0;
        Cond c;
        c.parentActive = active();
        c.taken = (word == "ifdef") ? defined : (valid && !defined);
        c.elseSeen = false;
        c.loc = loc;
        conds_.push_back(c);
        return;
    }
    if (word == "else") {
        if (conds_.empty()) {
            diag_.error(loc, "#else without matching #ifdef/#ifndef");
        } else if (conds_.back().elseSeen) {
            diag_.error(loc, "duplicate #else");
        } else {
            conds_.back().elseSeen = true;
        }
        return;
    }
    if (word == "endif") {
        if (conds_.empty())
            diag_.error(loc, "#endif without matching #ifdef/#ifndef");
        else
            conds_.pop_back();
        return;
    }

    if (!active()) return;

    if (word == "undef") {
        skipWs();
        if (i >= rest.size() ||
            !(std::isalpha((unsigned char)rest[i]) || rest[i] == '_')) {
            diag_.error(loc, "#undef needs a macro name");
            return;
        }
        size_t nameStart = i;
        while (i < rest.size() &&
               (std::isalnum((unsigned char)rest[i]) || rest[i] == '_'))
            ++i;
        macros_->bodies.erase(rest.substr(nameStart, i - nameStart));
        return;
    }

    if (word == "define") {
        skipWs();
        if (i >= rest.size() ||
            !(std::isalpha((unsigned char)rest[i]) || rest[i] == '_')) {
            diag_.error(loc, "#define needs a macro name");
            return;
        }
        size_t nameStart = i;
        while (i < rest.size() &&
               (std::isalnum((unsigned char)rest[i]) || rest[i] == '_'))
            ++i;
        std::string name = rest.substr(nameStart, i - nameStart);
        if (i < rest.size() && rest[i] == '(') {
            diag_.error(loc, "function-like macros are not supported");
            return;
        }
        skipWs();
        std::string value = rest.substr(i);
        while (!value.empty() &&
               std::isspace((unsigned char)value.back()))
            value.pop_back();
        storeDefine(name, value, loc);
        return;
    }

    if (word != "include") {
        diag_.error(loc, "unknown preprocessor directive '#" + word + "'");
        return;
    }

    skipWs();
    std::string name;
    if (i < rest.size() && rest[i] == '"') {
        ++i;
        size_t b = i;
        while (i < rest.size() && rest[i] != '"') ++i;
        name = rest.substr(b, i - b);
        if (i < rest.size()) ++i;
    } else if (i < rest.size() && rest[i] == '<') {
        ++i;
        size_t b = i;
        while (i < rest.size() && rest[i] != '>') ++i;
        name = rest.substr(b, i - b);
        if (i < rest.size()) ++i;
    } else {
        size_t b = i;
        while (i < rest.size() && !std::isspace((unsigned char)rest[i])) ++i;
        name = rest.substr(b, i - b);
    }

    if (name.empty()) {
        diag_.error(loc, "#include needs a file name");
        return;
    }
    if (depth_ >= 32) {
        diag_.error(loc, "#include nested too deeply");
        return;
    }

    bool absolute = name[0] == '/' || name[0] == '\\' ||
                    (name.size() > 1 && name[1] == ':');
    std::string found;
    std::string text;
    bool ok = false;

    if (absolute) {
        text = readFile(name, ok);
        if (ok) found = name;
    } else {
        std::vector<std::string> dirs;
        size_t slash = file_.find_last_of("/\\");
        if (slash != std::string::npos)
            dirs.push_back(file_.substr(0, slash));
        for (const std::string& d : includeDirs_) dirs.push_back(d);
        if (dirs.empty()) dirs.push_back(".");
        for (const std::string& dir : dirs) {
            std::string candidate = dir;
            if (!candidate.empty() && candidate.back() != '/' &&
                candidate.back() != '\\')
                candidate += "/";
            candidate += name;
            text = readFile(candidate, ok);
            if (ok) {
                found = candidate;
                break;
            }
        }
    }

    if (!ok) {
        diag_.error(loc, "cannot open include file '" + name + "'");
        return;
    }

    std::error_code ec;
    std::string canon = std::filesystem::weakly_canonical(found, ec).string();
    if (ec) canon = found;
    for (const std::string& parent : includeStack_) {
        if (parent == canon) {
            diag_.error(loc, "recursive include of '" + name + "'");
            return;
        }
    }

    Lexer sub(found, text, diag_, includeDirs_, macros_);
    sub.depth_ = depth_ + 1;
    sub.includeStack_ = includeStack_;
    sub.includeStack_.push_back(canon);
    std::vector<Token> tokens = sub.tokenize();
    if (!tokens.empty() && tokens.back().kind == Tok::End) tokens.pop_back();
    out.insert(out.end(), tokens.begin(), tokens.end());
}

} // namespace c8
