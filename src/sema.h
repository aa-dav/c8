#pragma once

#include "ast.h"
#include "types.h"
#include <set>
#include <functional>

namespace c8 {

struct Options {
    bool warnConversion = true;
    bool warnRecursion = true;
    bool verbose = false;
    bool optimize = false;
    bool optimize2 = false;
    bool dropUnused = false;
    // Load address of the program image.  The default leaves the BASIC
    // loader in place with its 300-byte reserve; -O XXXX overrides it.
    int origin = 0x5E20;
};

struct DataReloc {
    size_t offset = 0;
    std::string label;
    int64_t addend = 0;
};

struct Object {
    std::string label;
    size_t size = 0;
    std::vector<uint8_t> bytes;
    std::vector<DataReloc> relocs;
    bool isBss = false;
    SourceLoc loc;
};

struct StringLit {
    std::string label;
    std::vector<uint8_t> bytes;
};

enum class SymKind { Global, Local, Param, Func, EnumConst };

struct Symbol {
    std::string name;
    SymKind kind = SymKind::Global;
    Type* type = nullptr;
    std::string label;
    SourceLoc loc;
    bool isConst = false;
    bool isStatic = false;     // static local: keeps its value between calls
    bool isVolatile = false;   // never register-cached
    bool hasInit = false;      // automatic local with a runtime initializer
    std::string initTemplate;  // aggregate initializer copied from .data
    bool addressTaken = false;
    bool hasAsm = false;
    bool asmHasRet = false;
    bool isNaked = false;
    bool isBuiltin = false;
    bool constKnown = false;
    int64_t constVal = 0;
    bool isAddrConst = false;
    std::string constLabel;
    bool used = false;
    bool defined = false;
    Object* object = nullptr;
    FuncSig* sig = nullptr;
    std::vector<Symbol*> params;
};

class Sema {
public:
    Sema(AstArena& ast, Diagnostics& diag, Options opts);
    bool run(const std::vector<TopDecl*>& tops);

    TypeArena& types() { return types_; }
    const std::vector<std::unique_ptr<Object>>& objects() const { return objects_; }
    const std::vector<StringLit>& strings() const { return strings_; }
    Symbol* mainSymbol() const { return main_; }
    const std::unordered_map<std::string, Symbol*>& globals() const { return globals_; }
    // Functions reachable from main through calls (including calls written in
    // asm blocks); used by the -D option.
    std::unordered_set<Symbol*> reachableFunctions() const;
    // Labels of locals/params whose value is not observable after the
    // function returns (no address taken, not mentioned in asm); a final
    // store to one of them right before "ret" can be dropped.
    const std::unordered_set<std::string>& droppableStoreSlots() const {
        return droppableStoreSlots_;
    }
    // Non-volatile automatic locals and parameters.  The optimizer may drop
    // stores into these slots once the final assembly has no other mention of
    // the label, including after folding an inline-asm reload.  This is wider
    // than droppableStoreSlots: address-taken/asm-mentioned labels are
    // included, but stores are removed only when no mention remains.
    const std::unordered_set<std::string>& foldableStoreSlots() const {
        return foldableStoreSlots_;
    }

private:
    struct Scope {
        std::unordered_map<std::string, Symbol*> names;
    };

    // Pass 1
    void collect(const std::vector<TopDecl*>& tops);
    void collectDecl(TopDecl* td);
    Type* resolveTypeSpec(TypeSpec* spec);
    Type* buildType(TypeNode* tn, Declarator* d, bool inferArray);
    void resolveStruct(TypeSpec* spec);
    Type* resolveEnum(TypeSpec* spec);
    void declareGlobal(Declarator* d, Type* type, bool isConst);
    void declareFunction(TopDecl* td, Declarator* d);
    int64_t inferArraySize(Expr* init, Type* elem, bool singleDim);

    // Pass 2
    void analyzeBodies(const std::vector<TopDecl*>& tops);
    void analyzeFunction(TopDecl* td, Declarator* d);
    void analyzeStmt(Stmt* s);
    void analyzeDeclStmt(Stmt* s);
    Type* analyzeExpr(Expr* e);
    Type* analyzeAs(Expr* e, Type* target, bool explicitCast = false);
    Type* analyzeCondition(Expr* e);
    Type* commonType(Type* a, Type* b, const SourceLoc& loc);
    void coerce(Expr* e, Type* target, bool explicitCast);
    void defaultUntyped(Expr* e);
    void foldUnary(Expr* e);
    void foldBinary(Expr* e, Type* resultType);
    void checkScalar(Expr* e, const char* what);

    // Initializers / constants
    void initObject(Type* type, Expr* init, Object* obj, size_t offset);
    void writeScalar(Object* obj, size_t offset, Type* type, Expr* init);
    struct ConstVal {
        bool isAddr = false;
        int64_t val = 0;
        std::string label;
    };
    ConstVal evalConst(Expr* e);
    bool tryConstInt(Expr* e, int64_t& out);
    bool isConstInitializer(Expr* e);

    // Helpers
    Symbol* newSymbol(const std::string& name, SymKind kind, Type* type,
                      const SourceLoc& loc);
    Symbol* lookup(const std::string& name);
    void pushScope();
    void popScope();
    void declareLocal(Declarator* d, Type* type, bool isConst, bool isStatic,
                      bool isVolatile);
    void markAddressTaken(Symbol* s);
    std::string localLabel(const std::string& name);
    Object* newObject(const std::string& label, size_t size, bool isBss,
                      const SourceLoc& loc);
    Type* decayArray(Expr* e);
    bool isIncomplete(Type* t);
    int64_t normalize(int64_t v, Type* t);
    bool fits(int64_t v, Type* t);

    int64_t evalBinaryOp(Tok op, int64_t a, int64_t b, Type* type, bool& ok);

    void checkRecursion();
    void dfsRec(Symbol* f, std::unordered_map<Symbol*, int>& state,
                std::vector<Symbol*>& stack);

    AstArena& ast_;
    Diagnostics& diag_;
    Options opts_;
    TypeArena types_;

    std::unordered_map<std::string, Type*> typedefs_;
    std::unordered_map<std::string, StructDef*> structTags_;
    std::unordered_map<std::string, Type*> enumTypes_;
    std::unordered_map<TypeSpec*, Type*> resolvedSpecs_;
    std::unordered_map<TypeSpec*, StructDef*> specStructs_;
    std::unordered_map<std::string, Symbol*> globals_;
    std::vector<std::unique_ptr<Symbol>> symbols_;
    std::vector<std::unique_ptr<StructDef>> structDefs_;
    std::vector<std::unique_ptr<Object>> objects_;
    std::vector<StringLit> strings_;
    std::unordered_map<std::string, int> stringIds_;
    std::vector<Scope> scopes_;

    Symbol* currentFunc_ = nullptr;
    Symbol* main_ = nullptr;
    int anonCounter_ = 0;
    int localCounter_ = 0;

    std::unordered_map<Symbol*, std::vector<Symbol*>> callGraph_;
    std::unordered_set<std::string> currentLabels_;
    std::vector<std::pair<std::string, SourceLoc>> currentGotos_;
    std::unordered_set<std::string> droppableStoreSlots_;
    std::unordered_set<std::string> foldableStoreSlots_;
    int loopDepth_ = 0;
    int switchDepth_ = 0;
    int initCounter_ = 0;
};

} // namespace c8
