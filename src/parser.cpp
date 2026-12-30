#include "parser.h"

namespace c8 {

static std::string asmUpper(std::string s) {
    for (char& c : s) c = (char)std::toupper((unsigned char)c);
    return s;
}

// Base-register bits used only to detect overlapping specifications:
// A,B,C,D,E,H,L, and a separate IX bit.  BC/DE/HL share the bits of their
// constituent byte registers.
static bool asmRegisterBits(const std::string& raw, int& width,
                            uint32_t& bits) {
    std::string r = asmUpper(raw);
    width = 0;
    bits = 0;
    if (r == "A") { width = 1; bits = 1u << 0; return true; }
    if (r == "B") { width = 1; bits = 1u << 1; return true; }
    if (r == "C") { width = 1; bits = 1u << 2; return true; }
    if (r == "D") { width = 1; bits = 1u << 3; return true; }
    if (r == "E") { width = 1; bits = 1u << 4; return true; }
    if (r == "H") { width = 1; bits = 1u << 5; return true; }
    if (r == "L") { width = 1; bits = 1u << 6; return true; }
    if (r == "BC") { width = 2; bits = (1u << 1) | (1u << 2); return true; }
    if (r == "DE") { width = 2; bits = (1u << 3) | (1u << 4); return true; }
    if (r == "HL") { width = 2; bits = (1u << 5) | (1u << 6); return true; }
    if (r == "IX") { width = 2; bits = 1u << 7; return true; }
    return false;
}

Parser::Parser(std::vector<Token> tokens, Diagnostics& diag, AstArena& arena)
    : toks_(std::move(tokens)), diag_(diag), arena_(arena) {}

const Token& Parser::peek(int n) const {
    size_t p = pos_ + (size_t)n;
    if (p >= toks_.size()) return toks_.back();
    return toks_[p];
}

bool Parser::check(Tok t) const { return peek().kind == t; }

bool Parser::match(Tok t) {
    if (!check(t)) return false;
    ++pos_;
    return true;
}

Token Parser::advance() {
    Token t = peek();
    if (pos_ < toks_.size() - 1) ++pos_;
    return t;
}

Token Parser::expect(Tok t, const std::string& what) {
    if (!check(t)) {
        SourceLoc loc = peek().loc;
        std::string msg = "expected " + what + ", got " + tokName(peek().kind);
        if (!peek().text.empty()) msg += " '" + peek().text + "'";
        diag_.error(loc, msg);
        // Return a synthetic token; parser keeps going.
        Token fake;
        fake.kind = t;
        fake.loc = loc;
        return fake;
    }
    return advance();
}

void Parser::fail(const SourceLoc& loc, const std::string& msg) {
    diag_.error(loc, msg);
    throw std::runtime_error("parse error");
}

bool Parser::isTypeStart(int n) const {
    Tok t = peek(n).kind;
    switch (t) {
        case Tok::KwU8: case Tok::KwI8: case Tok::KwU16: case Tok::KwI16:
        case Tok::KwChar: case Tok::KwBool: case Tok::KwVoid:
        case Tok::KwStruct: case Tok::KwEnum:
        case Tok::KwConst: case Tok::KwVolatile: case Tok::KwStatic:
            return true;
        case Tok::Ident:
            return typeNames_.count(peek(n).text) != 0;
        default:
            return false;
    }
}

TypeSpec* Parser::parseTypeSpec() {
    SourceLoc loc = peek().loc;
    bool isConst = false, isVolatile = false, isStatic = false;
    while (check(Tok::KwConst) || check(Tok::KwVolatile) || check(Tok::KwStatic)) {
        if (match(Tok::KwConst)) isConst = true;
        else if (match(Tok::KwVolatile)) isVolatile = true;
        else { advance(); isStatic = true; }
    }

    TypeSpec* spec = arena_.typeSpec();
    spec->loc = loc;
    spec->isConst = isConst;
    spec->isVolatile = isVolatile;
    spec->isStatic = isStatic;

    Tok t = peek().kind;
    switch (t) {
        case Tok::KwVoid: advance(); spec->kind = TypeSpec::Kind::Void; break;
        case Tok::KwU8: advance(); spec->kind = TypeSpec::Kind::U8; break;
        case Tok::KwI8: advance(); spec->kind = TypeSpec::Kind::I8; break;
        case Tok::KwU16: advance(); spec->kind = TypeSpec::Kind::U16; break;
        case Tok::KwI16: advance(); spec->kind = TypeSpec::Kind::I16; break;
        case Tok::KwChar: advance(); spec->kind = TypeSpec::Kind::Char; break;
        case Tok::KwBool: advance(); spec->kind = TypeSpec::Kind::Bool; break;
        case Tok::KwStruct: {
            advance();
            spec->kind = TypeSpec::Kind::Struct;
            if (check(Tok::Ident)) spec->name = advance().text;
            if (!spec->name.empty()) typeNames_.insert(spec->name);
            if (check(Tok::LBrace)) {
                spec->isDefinition = true;
                spec->isAnonymous = spec->name.empty();
                parseStructBody(spec);
            } else if (spec->name.empty()) {
                diag_.error(loc, "expected struct name or body");
            }
            break;
        }
        case Tok::KwEnum: {
            advance();
            spec->kind = TypeSpec::Kind::Enum;
            if (check(Tok::Ident)) spec->name = advance().text;
            if (check(Tok::LBrace)) {
                spec->isDefinition = true;
                spec->isAnonymous = spec->name.empty();
                parseEnumBody(spec);
            } else if (spec->name.empty()) {
                diag_.error(loc, "expected enum name or body");
            }
            break;
        }
        case Tok::Ident:
            if (!typeNames_.count(peek().text)) {
                diag_.error(loc, "unknown type name '" + peek().text + "'");
            }
            spec->kind = TypeSpec::Kind::Named;
            spec->name = advance().text;
            break;
        default:
            diag_.error(loc, std::string("expected type, got ") + tokName(t));
            spec->kind = TypeSpec::Kind::Void;
            break;
    }

    while (check(Tok::KwConst) || check(Tok::KwVolatile) || check(Tok::KwStatic)) {
        if (match(Tok::KwConst)) spec->isConst = true;
        else if (match(Tok::KwVolatile)) spec->isVolatile = true;
        else { advance(); spec->isStatic = true; }
    }
    return spec;
}

void Parser::parseStructBody(TypeSpec* spec) {
    expect(Tok::LBrace, "'{'");
    size_t lastPos = (size_t)-1;
    while (!check(Tok::RBrace) && !check(Tok::End)) {
        if (pos_ == lastPos) advance();
        lastPos = pos_;
        if (match(Tok::Semicolon)) continue;
        TypeSpec* fs = parseTypeSpec();
        do {
            Declarator* d = parseDeclarator(fs, true, false, false);
            spec->fields.push_back(d);
        } while (match(Tok::Comma));
        expect(Tok::Semicolon, "';' after struct field");
    }
    expect(Tok::RBrace, "'}'");
}

void Parser::parseEnumBody(TypeSpec* spec) {
    expect(Tok::LBrace, "'{'");
    if (check(Tok::RBrace)) {
        advance();
        return;
    }
    do {
        EnumItemAst item;
        item.loc = peek().loc;
        item.name = expect(Tok::Ident, "enum constant name").text;
        if (match(Tok::Assign)) item.value = parseConditional();
        spec->items.push_back(item);
    } while (match(Tok::Comma) && !check(Tok::RBrace));
    expect(Tok::RBrace, "'}'");
}

TypeNode* Parser::parseTypeNode(TypeSpec* spec) {
    TypeNode* tn = arena_.typeNode();
    tn->spec = spec;
    tn->loc = spec->loc;
    while (match(Tok::Star)) {
        ++tn->ptrs;
        while (check(Tok::KwConst) || check(Tok::KwVolatile)) advance();
    }
    while (match(Tok::LBracket)) {
        Expr* dim = nullptr;
        if (!check(Tok::RBracket)) dim = parseConditional();
        expect(Tok::RBracket, "']'");
        tn->dims.push_back(dim);
    }
    return tn;
}

std::vector<ParamAst> Parser::parseParams() {
    std::vector<ParamAst> out;
    expect(Tok::LParen, "'('");
    if (match(Tok::RParen)) return out;
    // special case: (void)
    if (check(Tok::KwVoid) && peek(1).kind == Tok::RParen) {
        advance(); advance();
        return out;
    }
    for (;;) {
        TypeSpec* ps = parseTypeSpec();
        Declarator* d = parseDeclarator(ps, false, false, false);
        ParamAst p;
        p.type = d->type;
        p.name = d->name;
        p.loc = d->loc;
        out.push_back(p);
        if (!match(Tok::Comma)) break;
    }
    expect(Tok::RParen, "')'");
    return out;
}

Declarator* Parser::parseDeclarator(TypeSpec* base, bool needName, bool allowInit,
                                    bool allowFunc) {
    Declarator* d = arena_.declarator();
    d->loc = peek().loc;

    // Restricted function pointer: RET (*name)(params).  Only one level of
    // pointer is accepted; names inside the parameter list are optional.
    if (check(Tok::LParen) && peek(1).kind == Tok::Star) {
        advance();  // '('
        advance();  // '*'
        if (check(Tok::Ident)) d->name = advance().text;
        else if (needName) diag_.error(peek().loc, "expected declarator name");
        expect(Tok::RParen, "')'");
        TypeNode* tn = arena_.typeNode();
        tn->spec = base;
        tn->loc = d->loc;
        tn->funcPtr = true;
        tn->funcParams = parseParams();
        d->type = tn;
        if (allowInit && match(Tok::Assign)) d->init = parseInitializer();
        return d;
    }

    int ptrs = 0;
    while (match(Tok::Star)) {
        ++ptrs;
        while (check(Tok::KwConst) || check(Tok::KwVolatile)) advance();
    }
    if (check(Tok::Ident)) {
        d->name = advance().text;
    } else if (needName) {
        diag_.error(peek().loc, "expected declarator name");
    }

    TypeNode* tn = arena_.typeNode();
    tn->spec = base;
    tn->ptrs = ptrs;
    tn->loc = d->loc;

    if (allowFunc && check(Tok::LParen)) {
        d->isFunc = true;
        d->params = parseParams();
    } else {
        while (match(Tok::LBracket)) {
            Expr* dim = nullptr;
            if (!check(Tok::RBracket)) dim = parseConditional();
            expect(Tok::RBracket, "']'");
            tn->dims.push_back(dim);
        }
    }
    d->type = tn;

    if (allowInit && match(Tok::Assign)) {
        d->init = parseInitializer();
    }
    return d;
}

Expr* Parser::parseInitializer() {
    if (!check(Tok::LBrace)) return parseAssignment();
    SourceLoc loc = peek().loc;
    Expr* e = arena_.expr(ExprKind::InitList, loc);
    expect(Tok::LBrace, "'{'");
    if (match(Tok::RBrace)) return e;
    for (;;) {
        e->args.push_back(parseInitializer());
        if (!match(Tok::Comma)) break;
        if (check(Tok::RBrace)) break;
    }
    expect(Tok::RBrace, "'}'");
    return e;
}

Stmt* Parser::parseBlock() {
    Stmt* s = arena_.stmt(StmtKind::Block, peek().loc);
    expect(Tok::LBrace, "'{'");
    size_t lastPos = (size_t)-1;
    while (!check(Tok::RBrace) && !check(Tok::End)) {
        if (pos_ == lastPos) advance();
        lastPos = pos_;
        s->stmts.push_back(parseStmt());
    }
    expect(Tok::RBrace, "'}'");
    return s;
}

Stmt* Parser::parseDeclarationStmt() {
    Stmt* s = arena_.stmt(StmtKind::Decl, peek().loc);
    s->spec = parseTypeSpec();
    do {
        s->decls.push_back(parseDeclarator(s->spec, true, true, false));
    } while (match(Tok::Comma));
    expect(Tok::Semicolon, "';' after declaration");
    return s;
}

Stmt* Parser::parseAsmStmt() {
    SourceLoc loc = peek().loc;
    expect(Tok::KwAsm, "'asm'");
    bool pure = false;
    bool hadParen = false;
    bool noMem = false;
    std::vector<AsmOperand> operands;
    std::vector<std::string> clobbers;
    std::vector<std::pair<SourceLoc, uint32_t>> regUse;
    auto noteReg = [&](const SourceLoc& rloc, const std::string& raw,
                       int& width) -> std::string {
        uint32_t bits = 0;
        if (!asmRegisterBits(raw, width, bits)) {
            diag_.error(rloc, "invalid asm register '" + raw +
                                 "' (allowed: A,B,C,D,E,H,L,BC,DE,HL,IX)");
            return "";
        }
        std::string name = asmUpper(raw);
        for (const auto& prev : regUse) {
            if (prev.second & bits) {
                diag_.error(rloc, "asm register '" + name +
                                     "' overlaps a register already listed");
                break;
            }
        }
        regUse.push_back({rloc, bits});
        return name;
    };
    if (match(Tok::LParen)) {
        hadParen = true;
        while (!check(Tok::RParen) && !check(Tok::End)) {
            if (!check(Tok::Ident)) {
                diag_.error(peek().loc, "expected asm specification item");
                advance();
                continue;
            }
            Token kwTok = advance();
            std::string kw = asmUpper(kwTok.text);
            if (kw == "IN" || kw == "INOUT" || kw == "OUT") {
                AsmOperand op;
                op.loc = kwTok.loc;
                op.kind = kw == "IN" ? AsmOperandKind::In
                         : kw == "INOUT" ? AsmOperandKind::InOut
                                         : AsmOperandKind::Out;
                op.expr = parseExpr();
                expect(Tok::Colon, "':' before asm operand register");
                Token rt = expect(Tok::Ident, "asm operand register");
                int width = 0;
                op.reg = noteReg(rt.loc, rt.text, width);
                op.width = width;
                operands.push_back(op);
            } else if (kw == "CLOBBER") {
                while (true) {
                    Token rt = expect(Tok::Ident, "asm clobber register");
                    int width = 0;
                    std::string name = noteReg(rt.loc, rt.text, width);
                    if (!name.empty()) clobbers.push_back(name);
                    if (!check(Tok::Comma)) break;
                    // The comma belongs to the next item if it does not start
                    // another bare register name.
                    int dummyWidth = 0;
                    uint32_t dummyBits = 0;
                    if (peek(1).kind != Tok::Ident ||
                        !asmRegisterBits(peek(1).text, dummyWidth, dummyBits))
                        break;
                    advance();
                }
            } else if (kw == "NOMEM") {
                noMem = true;
            } else {
                diag_.error(kwTok.loc, "unknown asm specification item '" +
                                           kwTok.text + "'");
            }
            if (match(Tok::Comma)) continue;
            break;
        }
        expect(Tok::RParen, "')' after asm specification");
        pure = operands.empty() && clobbers.empty() && !noMem;
    }
    expect(Tok::LBrace, "'{'");
    std::vector<Token> body;
    int depth = 1;
    while (depth > 0 && !check(Tok::End)) {
        Token t = advance();
        if (t.kind == Tok::LBrace) {
            ++depth;
        } else if (t.kind == Tok::RBrace) {
            --depth;
            if (depth == 0) break;
        }
        body.push_back(t);
    }
    if (depth > 0) diag_.error(loc, "unterminated 'asm' block");
    match(Tok::Semicolon);

    Stmt* s = arena_.stmt(StmtKind::Asm, loc);
    s->asmPure = pure;
    s->asmHadParen = hadParen;
    s->asmNoMem = noMem;
    s->asmExplicit = hadParen && !pure;
    s->asmOperands = std::move(operands);
    s->asmClobbers = std::move(clobbers);
    std::string line;
    int lastLine = -1;
    auto flush = [&]() {
        if (line.empty()) return;
        std::string trimmed = line;
        size_t i = 0;
        while (i < trimmed.size() && trimmed[i] == ' ') ++i;
        if (i < trimmed.size() && trimmed.back() == ':') {
            s->asmLines.push_back(trimmed.substr(i));
        } else {
            s->asmLines.push_back("    " + trimmed.substr(i));
        }
        line.clear();
    };
    for (size_t i = 0; i < body.size(); ++i) {
        const Token& t = body[i];
        if (t.loc.line != lastLine) {
            flush();
            lastLine = t.loc.line;
        } else if (!line.empty()) {
            Tok prev = body[i - 1].kind;
            bool noSpaceBefore = (t.kind == Tok::Comma || t.kind == Tok::RParen ||
                                  t.kind == Tok::RBracket || t.kind == Tok::Colon ||
                                  t.kind == Tok::Dot);
            bool noSpaceAfter = (prev == Tok::LParen || prev == Tok::LBracket ||
                                 prev == Tok::Dot);
            if (!noSpaceBefore && !noSpaceAfter) line += " ";
        }
        line += t.text;
    }
    flush();
    return s;
}

Stmt* Parser::parseStmt() {
    SourceLoc loc = peek().loc;
    if (check(Tok::LBrace)) return parseBlock();
    if (match(Tok::Semicolon)) return arena_.stmt(StmtKind::Empty, loc);

    if (check(Tok::KwIf)) {
        advance();
        Stmt* s = arena_.stmt(StmtKind::If, loc);
        expect(Tok::LParen, "'('");
        s->cond = parseExpr();
        expect(Tok::RParen, "')'");
        s->then = parseStmt();
        if (match(Tok::KwElse)) s->els = parseStmt();
        return s;
    }
    if (check(Tok::KwWhile)) {
        advance();
        Stmt* s = arena_.stmt(StmtKind::While, loc);
        expect(Tok::LParen, "'('");
        s->cond = parseExpr();
        expect(Tok::RParen, "')'");
        s->body = parseStmt();
        return s;
    }
    if (check(Tok::KwDo)) {
        advance();
        Stmt* s = arena_.stmt(StmtKind::Do, loc);
        s->body = parseStmt();
        expect(Tok::KwWhile, "'while'");
        expect(Tok::LParen, "'('");
        s->cond = parseExpr();
        expect(Tok::RParen, "')'");
        expect(Tok::Semicolon, "';'");
        return s;
    }
    if (check(Tok::KwFor)) {
        advance();
        Stmt* s = arena_.stmt(StmtKind::For, loc);
        expect(Tok::LParen, "'('");
        if (match(Tok::Semicolon)) {
            s->init = nullptr;
        } else if (isTypeStart()) {
            s->init = parseDeclarationStmt();
        } else {
            Stmt* init = arena_.stmt(StmtKind::Expr, peek().loc);
            init->expr = parseExpr();
            expect(Tok::Semicolon, "';'");
            s->init = init;
        }
        if (!check(Tok::Semicolon)) s->cond = parseExpr();
        expect(Tok::Semicolon, "';'");
        if (!check(Tok::RParen)) s->step = parseExpr();
        expect(Tok::RParen, "')'");
        s->body = parseStmt();
        return s;
    }
    if (check(Tok::KwReturn)) {
        advance();
        Stmt* s = arena_.stmt(StmtKind::Return, loc);
        if (!check(Tok::Semicolon)) s->expr = parseExpr();
        expect(Tok::Semicolon, "';'");
        return s;
    }
    if (match(Tok::KwBreak)) {
        expect(Tok::Semicolon, "';'");
        return arena_.stmt(StmtKind::Break, loc);
    }
    if (match(Tok::KwContinue)) {
        expect(Tok::Semicolon, "';'");
        return arena_.stmt(StmtKind::Continue, loc);
    }
    if (check(Tok::KwSwitch)) {
        advance();
        Stmt* s = arena_.stmt(StmtKind::Switch, loc);
        expect(Tok::LParen, "'('");
        s->expr = parseExpr();
        expect(Tok::RParen, "')'");
        s->body = parseStmt();
        return s;
    }
    if (check(Tok::KwCase)) {
        advance();
        Stmt* s = arena_.stmt(StmtKind::Case, loc);
        s->expr = parseConditional();
        expect(Tok::Colon, "':'");
        return s;
    }
    if (check(Tok::KwDefault)) {
        advance();
        expect(Tok::Colon, "':'");
        return arena_.stmt(StmtKind::Default, loc);
    }
    if (check(Tok::KwGoto)) {
        advance();
        Stmt* s = arena_.stmt(StmtKind::Goto, loc);
        s->name = expect(Tok::Ident, "label name").text;
        expect(Tok::Semicolon, "';'");
        return s;
    }
    if (check(Tok::KwAsm)) return parseAsmStmt();
    if (check(Tok::Ident) && peek(1).kind == Tok::Colon) {
        Stmt* s = arena_.stmt(StmtKind::Label, loc);
        s->name = advance().text;
        advance(); // ':'
        return s;
    }
    if (isTypeStart()) return parseDeclarationStmt();

    Stmt* s = arena_.stmt(StmtKind::Expr, loc);
    s->expr = parseExpr();
    expect(Tok::Semicolon, "';'");
    return s;
}

Expr* Parser::makeBinary(Tok op, Expr* a, Expr* b, const SourceLoc& loc) {
    Expr* e = arena_.expr(ExprKind::Binary, loc);
    e->op = op;
    e->a = a;
    e->b = b;
    return e;
}

static int binPrec(Tok t) {
    switch (t) {
        case Tok::Star: case Tok::Slash: case Tok::Percent: return 10;
        case Tok::Plus: case Tok::Minus: return 9;
        case Tok::Shl: case Tok::Shr: return 8;
        case Tok::Lt: case Tok::Le: case Tok::Gt: case Tok::Ge: return 7;
        case Tok::Eq: case Tok::Ne: return 6;
        case Tok::Amp: return 5;
        case Tok::Caret: return 4;
        case Tok::Pipe: return 3;
        case Tok::AmpAmp: return 2;
        case Tok::PipePipe: return 1;
        default: return -1;
    }
}

Expr* Parser::parseBinary(int minPrec) {
    Expr* left = parseUnary();
    for (;;) {
        int p = binPrec(peek().kind);
        if (p < minPrec) break;
        Tok op = advance().kind;
        Expr* right = parseBinary(p + 1);
        left = makeBinary(op, left, right, left->loc);
    }
    return left;
}

Expr* Parser::parseConditional() {
    Expr* cond = parseBinary(1);
    if (match(Tok::Question)) {
        Expr* e = arena_.expr(ExprKind::Cond, cond->loc);
        e->a = cond;
        e->b = parseAssignment();
        expect(Tok::Colon, "':'");
        e->c = parseAssignment();
        return e;
    }
    return cond;
}

Expr* Parser::parseAssignment() {
    Expr* left = parseConditional();
    Tok t = peek().kind;
    switch (t) {
        case Tok::Assign: case Tok::PlusEq: case Tok::MinusEq:
        case Tok::StarEq: case Tok::SlashEq: case Tok::PercentEq:
        case Tok::AmpEq: case Tok::PipeEq: case Tok::CaretEq:
        case Tok::ShlEq: case Tok::ShrEq: {
            advance();
            Expr* e = arena_.expr(ExprKind::Assign, left->loc);
            e->op = t;
            e->a = left;
            e->b = parseAssignment();
            return e;
        }
        default:
            return left;
    }
}

Expr* Parser::parseUnary() {
    SourceLoc loc = peek().loc;
    Tok t = peek().kind;
    if (t == Tok::Plus || t == Tok::Minus || t == Tok::Bang ||
        t == Tok::Tilde || t == Tok::Star || t == Tok::Amp ||
        t == Tok::PlusPlus || t == Tok::MinusMinus) {
        advance();
        Expr* e = arena_.expr(ExprKind::Unary, loc);
        e->op = t;
        e->a = parseUnary();
        return e;
    }
    if (t == Tok::KwSizeof) {
        advance();
        if (check(Tok::LParen) && isTypeStart(1)) {
            advance();
            TypeSpec* spec = parseTypeSpec();
            TypeNode* tn = parseTypeNode(spec);
            expect(Tok::RParen, "')'");
            Expr* e = arena_.expr(ExprKind::SizeofType, loc);
            e->typeNode = tn;
            return e;
        }
        Expr* e = arena_.expr(ExprKind::SizeofExpr, loc);
        e->a = parseUnary();
        return e;
    }
    if (t == Tok::LParen && isTypeStart(1)) {
        advance();
        TypeSpec* spec = parseTypeSpec();
        TypeNode* tn = parseTypeNode(spec);
        expect(Tok::RParen, "')'");
        Expr* e = arena_.expr(ExprKind::Cast, loc);
        e->typeNode = tn;
        e->a = parseUnary();
        return e;
    }
    return parsePostfix();
}

Expr* Parser::parsePostfix() {
    Expr* e = parsePrimary();
    for (;;) {
        if (match(Tok::LParen)) {
            Expr* call = arena_.expr(ExprKind::Call, e->loc);
            call->a = e;
            if (!check(Tok::RParen)) {
                do {
                    call->args.push_back(parseAssignment());
                } while (match(Tok::Comma));
            }
            expect(Tok::RParen, "')'");
            e = call;
            continue;
        }
        if (match(Tok::LBracket)) {
            Expr* idx = arena_.expr(ExprKind::Index, e->loc);
            idx->a = e;
            idx->b = parseExpr();
            expect(Tok::RBracket, "']'");
            e = idx;
            continue;
        }
        if (check(Tok::Dot) || check(Tok::Arrow)) {
            Tok op = advance().kind;
            Expr* m = arena_.expr(ExprKind::Member, e->loc);
            m->op = op;
            m->a = e;
            m->str = expect(Tok::Ident, "member name").text;
            e = m;
            continue;
        }
        if (check(Tok::PlusPlus) || check(Tok::MinusMinus)) {
            Tok op = advance().kind;
            Expr* p = arena_.expr(op == Tok::PlusPlus ? ExprKind::PostInc
                                                      : ExprKind::PostDec, e->loc);
            p->a = e;
            e = p;
            continue;
        }
        break;
    }
    return e;
}

Expr* Parser::parsePrimary() {
    SourceLoc loc = peek().loc;
    if (check(Tok::IntLit)) {
        Token t = advance();
        Expr* e = arena_.expr(ExprKind::Int, loc);
        e->ival = t.intVal;
        return e;
    }
    if (check(Tok::StrLit)) {
        std::string s;
        while (check(Tok::StrLit)) s += advance().strVal;
        Expr* e = arena_.expr(ExprKind::String, loc);
        e->str = s;
        return e;
    }
    if (check(Tok::Ident)) {
        Token t = advance();
        Expr* e = arena_.expr(ExprKind::Ident, loc);
        e->str = t.text;
        return e;
    }
    if (match(Tok::LParen)) {
        Expr* e = parseExpr();
        expect(Tok::RParen, "')'");
        return e;
    }
    diag_.error(loc, std::string("expected expression, got ") + tokName(peek().kind));
    throw std::runtime_error("parse error");
}

Expr* Parser::parseExpr() { return parseAssignment(); }

std::vector<TopDecl*> Parser::parseProgram() {
    std::vector<TopDecl*> out;
    size_t lastPos = (size_t)-1;
    while (!check(Tok::End)) {
        // Error recovery: if a malformed construct made no progress, skip a
        // token instead of printing the same diagnostic forever.
        if (pos_ == lastPos) advance();
        lastPos = pos_;
        if (match(Tok::Semicolon)) continue;
        SourceLoc loc = peek().loc;
        try {
            if (check(Tok::KwTypedef)) {
                advance();
                TopDecl* td = arena_.topDecl();
                td->kind = TopKind::Typedef;
                td->loc = loc;
                td->spec = parseTypeSpec();
                do {
                    Declarator* d = parseDeclarator(td->spec, true, false, false);
                    td->decls.push_back(d);
                    if (!d->name.empty()) typeNames_.insert(d->name);
                } while (match(Tok::Comma));
                expect(Tok::Semicolon, "';'");
                out.push_back(td);
                continue;
            }

            TopDecl* td = arena_.topDecl();
            td->loc = loc;
            td->spec = parseTypeSpec();

            if (td->spec->isDefinition && check(Tok::Semicolon)) {
                advance();
                td->kind = (td->spec->kind == TypeSpec::Kind::Enum) ? TopKind::Enum
                                                                    : TopKind::Struct;
                out.push_back(td);
                continue;
            }

            Declarator* first = parseDeclarator(td->spec, true, true, true);
            td->decls.push_back(first);
            if (first->isFunc) {
                td->kind = TopKind::Func;
                if (check(Tok::KwAsm)) {
                    td->body = parseAsmStmt();
                    td->isNaked = true;
                    if (td->body->asmHadParen) {
                        diag_.error(td->body->loc,
                                    "asm function body must be asm { ... } without operands");
                    }
                } else if (check(Tok::LBrace)) {
                    td->body = parseBlock();
                } else {
                    expect(Tok::Semicolon, "';' after function declaration");
                }
                out.push_back(td);
                continue;
            }

            while (match(Tok::Comma)) {
                Declarator* d = parseDeclarator(td->spec, true, true, true);
                if (d->isFunc) {
                    diag_.error(d->loc, "function declaration cannot be mixed with variables");
                }
                td->decls.push_back(d);
            }
            expect(Tok::Semicolon, "';'");
            td->kind = (td->spec->kind == TypeSpec::Kind::Enum) ? TopKind::Enum
                       : (td->spec->kind == TypeSpec::Kind::Struct) ? TopKind::Struct
                                                                    : TopKind::Var;
            out.push_back(td);
        } catch (const std::runtime_error&) {
            // Skip to the next semicolon or brace to keep diagnosing.
            while (!check(Tok::End) && !check(Tok::Semicolon) &&
                   !check(Tok::RBrace)) {
                advance();
            }
            match(Tok::Semicolon);
        }
    }
    return out;
}

} // namespace c8
