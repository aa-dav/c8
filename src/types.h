#pragma once

#include "common.h"

namespace c8 {

struct Type;
struct StructDef;
struct FuncSig;

enum class TypeKind { Void, Int, Ptr, Array, Struct, Func };

struct Field {
    std::string name;
    Type* type = nullptr;
    size_t offset = 0;
    SourceLoc loc;
};

struct StructDef {
    std::string name;
    std::vector<Field> fields;
    size_t size = 0;
    bool complete = false;
};

struct FuncSig {
    Type* ret = nullptr;
    std::vector<Type*> params;
};

struct Type {
    TypeKind kind = TypeKind::Void;
    int bits = 0;
    bool isSigned = false;
    Type* base = nullptr;
    size_t arrayLen = 0;
    StructDef* sdef = nullptr;
    FuncSig* fsig = nullptr;

    bool isVoid() const { return kind == TypeKind::Void; }
    bool isInt() const { return kind == TypeKind::Int; }
    bool isPtr() const { return kind == TypeKind::Ptr; }
    bool isArray() const { return kind == TypeKind::Array; }
    bool isStruct() const { return kind == TypeKind::Struct; }
    bool isFunc() const { return kind == TypeKind::Func; }
    bool isScalar() const { return isInt() || isPtr(); }
    size_t size() const;
    std::string str() const;
};

class TypeArena {
public:
    Type* voidType();
    Type* intType(int bits, bool isSigned);
    Type* ptrTo(Type* base);
    Type* arrayOf(Type* base, size_t len);
    Type* funcType(Type* ret, const std::vector<Type*>& params);
    Type* structType(StructDef* def);

private:
    Type* make(TypeKind k) {
        auto p = std::make_unique<Type>();
        p->kind = k;
        Type* t = p.get();
        types_.push_back(std::move(p));
        return t;
    }
    Type* void_ = nullptr;
    Type* u8_ = nullptr;
    Type* i8_ = nullptr;
    Type* u16_ = nullptr;
    Type* i16_ = nullptr;
    std::vector<std::unique_ptr<Type>> types_;
};

inline bool sameType(const Type* a, const Type* b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
        case TypeKind::Void: return true;
        case TypeKind::Int: return a->bits == b->bits && a->isSigned == b->isSigned;
        case TypeKind::Ptr: return sameType(a->base, b->base);
        case TypeKind::Array:
            return a->arrayLen == b->arrayLen && sameType(a->base, b->base);
        case TypeKind::Struct: return a->sdef == b->sdef;
        case TypeKind::Func:
            if (!sameType(a->fsig->ret, b->fsig->ret)) return false;
            if (a->fsig->params.size() != b->fsig->params.size()) return false;
            for (size_t i = 0; i < a->fsig->params.size(); ++i)
                if (!sameType(a->fsig->params[i], b->fsig->params[i])) return false;
            return true;
    }
    return false;
}

} // namespace c8
