#pragma once

#include "common.h"
#include "lexer.h"

namespace c8 {

struct Type;
struct Symbol;
struct Field;
struct StructDef;
struct Expr;
struct Stmt;
struct TypeSpec;
struct TypeNode;
struct Declarator;
struct TopDecl;

struct EnumItemAst {
    std::string name;
    Expr* value = nullptr;
    SourceLoc loc;
};

struct TypeSpec {
    enum class Kind {
        Void, U8, I8, U16, I16, Char, Bool, Struct, Enum, Named
    };
    Kind kind = Kind::Void;
    SourceLoc loc;
    std::string name;
    bool isConst = false;
    bool isVolatile = false;
    bool isStatic = false;
    bool isDefinition = false;
    bool isAnonymous = false;
    std::vector<Declarator*> fields;
    std::vector<EnumItemAst> items;
};

struct ParamAst {
    TypeNode* type = nullptr;
    std::string name;
    SourceLoc loc;
    Symbol* symbol = nullptr;
};

// Base spec + pointer prefixes + array suffixes.  funcPtr represents a
// restricted function-pointer type: RET (*name)(params).
struct TypeNode {
    TypeSpec* spec = nullptr;
    int ptrs = 0;
    std::vector<Expr*> dims;
    bool funcPtr = false;
    std::vector<ParamAst> funcParams;
    SourceLoc loc;
};

struct Declarator {
    std::string name;
    TypeNode* type = nullptr;
    Expr* init = nullptr;
    bool isFunc = false;
    std::vector<ParamAst> params;
    SourceLoc loc;
    Symbol* symbol = nullptr;
};

enum class ExprKind {
    Int,
    String,
    Ident,
    Unary,
    Binary,
    Assign,
    Call,
    Index,
    Member,
    Cast,
    SizeofExpr,
    SizeofType,
    Cond,
    PostInc,
    PostDec,
    InitList
};

struct Expr {
    ExprKind kind = ExprKind::Int;
    SourceLoc loc;
    Tok op = Tok::Unknown;
    int64_t ival = 0;
    std::string str;
    Expr* a = nullptr;
    Expr* b = nullptr;
    Expr* c = nullptr;
    std::vector<Expr*> args;
    TypeNode* typeNode = nullptr;

    // Filled by semantic analysis.
    Type* type = nullptr;
    Type* origType = nullptr;
    Symbol* sym = nullptr;
    Field* field = nullptr;
    int64_t constVal = 0;
    bool isConst = false;
    bool isUntyped = false;
    bool isConstObj = false;
    bool isAddrConst = false;
    std::string constLabel;
    bool isArrayDecayed = false;
    bool isLvalue = false;
    int stringId = -1;
};

enum class AsmOperandKind { In, InOut, Out };

struct AsmOperand {
    AsmOperandKind kind = AsmOperandKind::In;
    Expr* expr = nullptr;
    std::string reg;       // canonical upper-case register name
    int width = 0;         // 1 or 2 bytes
    SourceLoc loc;
};

enum class StmtKind {
    Empty,
    Expr,
    Decl,
    Block,
    If,
    While,
    Do,
    For,
    Return,
    Break,
    Continue,
    Switch,
    Case,
    Default,
    Goto,
    Label,
    Asm
};

struct Stmt {
    StmtKind kind = StmtKind::Empty;
    SourceLoc loc;
    Expr* expr = nullptr;
    TypeSpec* spec = nullptr;
    std::vector<Declarator*> decls;

    Stmt* init = nullptr;   // for/if init
    Expr* cond = nullptr;   // if/while/for/do
    Expr* step = nullptr;   // for
    Stmt* then = nullptr;   // if
    Stmt* els = nullptr;    // if
    Stmt* body = nullptr;   // loop/switch
    std::vector<Stmt*> stmts;

    std::string name;       // goto/label
    std::vector<std::string> asmLines;
    bool asmPure = false;   // asm () { ... }: no registers/memory clobbered
    bool asmHadParen = false;
    bool asmNoMem = false;
    bool asmExplicit = false; // an explicit operand/clobber/nomem spec was given
    std::vector<AsmOperand> asmOperands;
    std::vector<std::string> asmClobbers;
};

enum class TopKind { Var, Func, Struct, Enum, Typedef };

struct TopDecl {
    TopKind kind = TopKind::Var;
    SourceLoc loc;
    TypeSpec* spec = nullptr;
    std::vector<Declarator*> decls;
    Stmt* body = nullptr;
    bool isNaked = false;
};

class AstArena {
public:
    Expr* expr(ExprKind k, const SourceLoc& loc) {
        auto p = std::make_unique<Expr>();
        p->kind = k;
        p->loc = loc;
        Expr* r = p.get();
        exprs_.push_back(std::move(p));
        return r;
    }
    Stmt* stmt(StmtKind k, const SourceLoc& loc) {
        auto p = std::make_unique<Stmt>();
        p->kind = k;
        p->loc = loc;
        Stmt* r = p.get();
        stmts_.push_back(std::move(p));
        return r;
    }
    TypeSpec* typeSpec() {
        auto p = std::make_unique<TypeSpec>();
        TypeSpec* r = p.get();
        typeSpecs_.push_back(std::move(p));
        return r;
    }
    TypeNode* typeNode() {
        auto p = std::make_unique<TypeNode>();
        TypeNode* r = p.get();
        typeNodes_.push_back(std::move(p));
        return r;
    }
    Declarator* declarator() {
        auto p = std::make_unique<Declarator>();
        Declarator* r = p.get();
        decls_.push_back(std::move(p));
        return r;
    }
    TopDecl* topDecl() {
        auto p = std::make_unique<TopDecl>();
        TopDecl* r = p.get();
        tops_.push_back(std::move(p));
        return r;
    }

private:
    std::vector<std::unique_ptr<Expr>> exprs_;
    std::vector<std::unique_ptr<Stmt>> stmts_;
    std::vector<std::unique_ptr<TypeSpec>> typeSpecs_;
    std::vector<std::unique_ptr<TypeNode>> typeNodes_;
    std::vector<std::unique_ptr<Declarator>> decls_;
    std::vector<std::unique_ptr<TopDecl>> tops_;
};

} // namespace c8
