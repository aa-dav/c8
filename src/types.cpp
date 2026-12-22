#include "types.h"
#include <cstdio>

namespace c8 {

size_t Type::size() const {
    switch (kind) {
        case TypeKind::Void: return 0;
        case TypeKind::Int: return (size_t)(bits / 8);
        case TypeKind::Ptr: return 2;
        case TypeKind::Array: return arrayLen * (base ? base->size() : 0);
        case TypeKind::Struct: return sdef ? sdef->size : 0;
        case TypeKind::Func: return 0;
    }
    return 0;
}

std::string Type::str() const {
    switch (kind) {
        case TypeKind::Void: return "void";
        case TypeKind::Int:
            return (isSigned ? "i" : "u") + std::to_string(bits);
        case TypeKind::Ptr: return (base ? base->str() : "?") + "*";
        case TypeKind::Array:
            return (base ? base->str() : "?") + "[" + std::to_string(arrayLen) + "]";
        case TypeKind::Struct: return "struct " + (sdef ? sdef->name : std::string("?"));
        case TypeKind::Func: {
            std::string s = fsig && fsig->ret ? fsig->ret->str() : "?";
            s += "(";
            for (size_t i = 0; fsig && i < fsig->params.size(); ++i) {
                if (i) s += ", ";
                s += fsig->params[i]->str();
            }
            s += ")";
            return s;
        }
    }
    return "?";
}

Type* TypeArena::voidType() {
    if (!void_) { void_ = make(TypeKind::Void); }
    return void_;
}

Type* TypeArena::intType(int bits, bool isSigned) {
    Type** slot = nullptr;
    if (bits == 8) slot = isSigned ? &i8_ : &u8_;
    else if (bits == 16) slot = isSigned ? &i16_ : &u16_;
    if (!slot) throw std::runtime_error("unsupported integer width");
    if (!*slot) {
        *slot = make(TypeKind::Int);
        (*slot)->bits = bits;
        (*slot)->isSigned = isSigned;
    }
    return *slot;
}

Type* TypeArena::ptrTo(Type* base) {
    // Pointer types are interned structurally by base pointer.
    for (auto& t : types_) {
        if (t->kind == TypeKind::Ptr && t->base == base) return t.get();
    }
    Type* t = make(TypeKind::Ptr);
    t->base = base;
    return t;
}

Type* TypeArena::arrayOf(Type* base, size_t len) {
    for (auto& t : types_) {
        if (t->kind == TypeKind::Array && t->base == base && t->arrayLen == len)
            return t.get();
    }
    Type* t = make(TypeKind::Array);
    t->base = base;
    t->arrayLen = len;
    return t;
}

Type* TypeArena::funcType(Type* ret, const std::vector<Type*>& params) {
    Type* t = make(TypeKind::Func);
    t->fsig = new FuncSig();
    t->fsig->ret = ret;
    t->fsig->params = params;
    return t;
}

Type* TypeArena::structType(StructDef* def) {
    for (auto& t : types_) {
        if (t->kind == TypeKind::Struct && t->sdef == def) return t.get();
    }
    Type* t = make(TypeKind::Struct);
    t->sdef = def;
    return t;
}

} // namespace c8
