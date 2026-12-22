#pragma once

#include "common.h"

namespace c8 {

enum class Tok {
    End,
    Ident,
    IntLit,
    StrLit,

    KwU8, KwI8, KwU16, KwI16, KwChar, KwBool, KwVoid,
    KwStruct, KwEnum, KwTypedef, KwConst, KwVolatile,
    KwIf, KwElse, KwWhile, KwDo, KwFor,
    KwBreak, KwContinue, KwReturn,
    KwSwitch, KwCase, KwDefault,
    KwGoto, KwSizeof, KwAsm,
    KwTrue, KwFalse, KwNull, KwStatic,

    LParen, RParen, LBrace, RBrace, LBracket, RBracket,
    Semicolon, Comma, Dot, Arrow,
    Plus, Minus, Star, Slash, Percent,
    Amp, Pipe, Caret, Tilde, Bang,
    Assign, Eq, Ne, Lt, Le, Gt, Ge,
    Shl, Shr,
    PlusPlus, MinusMinus,
    PlusEq, MinusEq, StarEq, SlashEq, PercentEq,
    AmpEq, PipeEq, CaretEq, ShlEq, ShrEq,
    AmpAmp, PipePipe,
    Question, Colon,

    Unknown
};

struct Token {
    Tok kind = Tok::End;
    std::string text;
    SourceLoc loc;
    int64_t intVal = 0;
    std::string strVal;
};

// Object-like macro definitions shared by the main file and every #include.
// Bodies are stored as already-tokenized token sequences.
struct MacroState {
    std::unordered_map<std::string, std::vector<Token>> bodies;
};

const char* tokName(Tok t);
bool isTypeKeyword(Tok t);

class Lexer {
public:
    Lexer(std::string file, std::string src, Diagnostics& diag,
          std::vector<std::string> includeDirs = {},
          std::shared_ptr<MacroState> macros = nullptr,
          bool raw = false);
    std::vector<Token> tokenize();
    void addDefine(const std::string& name, const std::string& value,
                   const SourceLoc& loc = {});

private:
    char peek(int n = 0) const;
    char get();
    bool match(char c);
    void skipSpace();
    Token make(Tok kind, const SourceLoc& loc, std::string text = {});
    Token lexNumber(SourceLoc loc, char first);
    Token lexString(SourceLoc loc);
    Token lexChar(SourceLoc loc);
    Token lexIdent(SourceLoc loc);
    void lexDirective(std::vector<Token>& out, const SourceLoc& loc);
    void skipInactiveToken();
    void storeDefine(const std::string& name, const std::string& value,
                     const SourceLoc& loc);
    void expandMacro(const std::string& name, const Token& use,
                     std::vector<Token>& out,
                     const std::unordered_set<std::string>& disabled,
                     int depth);
    bool active() const;
    int escapeChar();

    std::string file_;
    std::string src_;
    size_t pos_ = 0;
    int line_ = 1;
    int col_ = 1;
    Diagnostics& diag_;
    std::vector<std::string> includeDirs_;
    std::vector<std::string> includeStack_;
    std::shared_ptr<MacroState> macros_;
    bool raw_ = false;
    struct Cond {
        bool parentActive = true;
        bool taken = false;
        bool elseSeen = false;
        SourceLoc loc;
    };
    std::vector<Cond> conds_;
    int depth_ = 0;
};

} // namespace c8
