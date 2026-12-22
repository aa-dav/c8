#pragma once

#include "ast.h"

namespace c8 {

class Parser {
public:
    Parser(std::vector<Token> tokens, Diagnostics& diag, AstArena& arena);
    std::vector<TopDecl*> parseProgram();

private:
    const Token& peek(int n = 0) const;
    bool check(Tok t) const;
    bool match(Tok t);
    Token advance();
    Token expect(Tok t, const std::string& what);
    bool isTypeStart(int n = 0) const;
    [[noreturn]] void fail(const SourceLoc& loc, const std::string& msg);

    TypeSpec* parseTypeSpec();
    TypeNode* parseTypeNode(TypeSpec* spec);
    Declarator* parseDeclarator(TypeSpec* base, bool needName, bool allowInit,
                                bool allowFunc);
    std::vector<ParamAst> parseParams();
    Expr* parseInitializer();
    void parseStructBody(TypeSpec* spec);
    void parseEnumBody(TypeSpec* spec);

    Stmt* parseStmt();
    Stmt* parseBlock();
    Stmt* parseDeclarationStmt();
    Stmt* parseAsmStmt();

    Expr* parseExpr();
    Expr* parseAssignment();
    Expr* parseConditional();
    Expr* parseBinary(int minPrec);
    Expr* parseUnary();
    Expr* parsePostfix();
    Expr* parsePrimary();

    Expr* makeBinary(Tok op, Expr* a, Expr* b, const SourceLoc& loc);

    std::vector<Token> toks_;
    size_t pos_ = 0;
    Diagnostics& diag_;
    AstArena& arena_;
    // Names that parse as types in declarations and casts: typedefs and
    // named struct tags.  The latter are added as soon as the tag is parsed.
    std::unordered_set<std::string> typeNames_;
};

} // namespace c8
