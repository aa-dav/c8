#include "sema.h"
#include <limits>

namespace c8 {

// Only zero-argument functions, or functions with one scalar 8/16-bit
// argument, can be addressed: those are the signatures whose argument
// registers/slots are fully known.
static bool supportedFuncPtrSig(Type* ret, const std::vector<Type*>& params,
                                Diagnostics& diag, const SourceLoc& loc) {
    if (!ret || (!ret->isVoid() &&
                 (!(ret->isInt() || ret->isPtr()) || ret->size() > 2))) {
        diag.error(loc, "function pointer return type must be void, 8-bit or 16-bit");
        return false;
    }
    if (params.size() > 1) {
        diag.error(loc, "function pointer is only supported for functions with "
                        "no arguments or one 8/16-bit argument");
        return false;
    }
    if (params.size() == 1) {
        Type* p = params[0];
        if (!p || !(p->isInt() || p->isPtr()) || p->size() > 2) {
            diag.error(loc, "function pointer argument must be 8-bit or 16-bit");
            return false;
        }
    }
    return true;
}

// Compute a constant address for an lvalue expression whose location is
// known at compile time (a global/local object, a field thereof, or an
// array element with a constant index).
static bool addrConstExpr(Expr* e, std::string& label, int64_t& off) {
    if (!e) return false;
    switch (e->kind) {
        case ExprKind::Ident:
            if (e->sym && !e->sym->label.empty() &&
                (e->sym->kind == SymKind::Global ||
                 e->sym->kind == SymKind::Local ||
                 e->sym->kind == SymKind::Param)) {
                label = e->sym->label;
                off = 0;
                return true;
            }
            return false;
        case ExprKind::Member: {
            if (e->op != Tok::Dot || !e->field) return false;
            if (!addrConstExpr(e->a, label, off)) return false;
            off += (int64_t)e->field->offset;
            return true;
        }
        case ExprKind::Index: {
            if (!e->b || !e->b->isConst || e->b->isAddrConst) return false;
            Type* bt = e->a ? e->a->type : nullptr;
            if (!bt || !bt->isArray()) return false;
            size_t es = (bt->base && bt->base->size()) ? bt->base->size() : 1;
            if (!addrConstExpr(e->a, label, off)) return false;
            off += e->b->constVal * (int64_t)es;
            return true;
        }
        default:
            return false;
    }
}

Sema::Sema(AstArena& ast, Diagnostics& diag, Options opts)
    : ast_(ast), diag_(diag), opts_(std::move(opts)) {}

// ---------------------------------------------------------------- utilities

Symbol* Sema::newSymbol(const std::string& name, SymKind kind, Type* type,
                        const SourceLoc& loc) {
    auto p = std::make_unique<Symbol>();
    p->name = name;
    p->kind = kind;
    p->type = type;
    p->loc = loc;
    Symbol* s = p.get();
    symbols_.push_back(std::move(p));
    return s;
}

Symbol* Sema::lookup(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto f = it->names.find(name);
        if (f != it->names.end()) return f->second;
    }
    auto g = globals_.find(name);
    return g == globals_.end() ? nullptr : g->second;
}

void Sema::pushScope() { scopes_.emplace_back(); }
void Sema::popScope() { scopes_.pop_back(); }

Object* Sema::newObject(const std::string& label, size_t size, bool isBss,
                        const SourceLoc& loc) {
    auto p = std::make_unique<Object>();
    p->label = label;
    p->size = size;
    p->isBss = isBss;
    p->loc = loc;
    if (!isBss) p->bytes.assign(size, 0);
    Object* o = p.get();
    objects_.push_back(std::move(p));
    return o;
}

std::string Sema::localLabel(const std::string& name) {
    std::string f = currentFunc_ ? currentFunc_->name : "top";
    return "__c8_l_" + f + "_" + name + "_" + std::to_string(localCounter_++);
}

int64_t Sema::normalize(int64_t v, Type* t) {
    if (!t) return v;
    if (t->isInt()) {
        uint64_t mask = (t->bits == 64) ? ~0ULL : ((1ULL << t->bits) - 1);
        uint64_t u = (uint64_t)v & mask;
        if (t->isSigned) {
            uint64_t sign = 1ULL << (t->bits - 1);
            if (u & sign) u |= ~mask;
            return (int64_t)u;
        }
        return (int64_t)u;
    }
    if (t->isPtr()) return (int64_t)((uint64_t)v & 0xFFFF);
    return v;
}

bool Sema::fits(int64_t v, Type* t) {
    if (!t) return true;
    if (t->isInt()) {
        if (t->isSigned) {
            int64_t lo = -(1LL << (t->bits - 1));
            int64_t hi = (1LL << (t->bits - 1)) - 1;
            return v >= lo && v <= hi;
        }
        return v >= 0 && v <= (1LL << t->bits) - 1;
    }
    if (t->isPtr()) return v >= 0 && v <= 0xFFFF;
    return false;
}

bool Sema::isIncomplete(Type* t) {
    if (!t) return true;
    if (t->isVoid()) return true;
    if (t->isStruct()) return !t->sdef || !t->sdef->complete;
    if (t->isArray()) return isIncomplete(t->base);
    return false;
}

// ---------------------------------------------------------------- pass 1

Type* Sema::resolveTypeSpec(TypeSpec* spec) {
    if (!spec) return types_.voidType();
    auto cached = resolvedSpecs_.find(spec);
    if (cached != resolvedSpecs_.end()) return cached->second;

    Type* result = types_.voidType();
    switch (spec->kind) {
        case TypeSpec::Kind::Void: result = types_.voidType(); break;
        case TypeSpec::Kind::U8: result = types_.intType(8, false); break;
        case TypeSpec::Kind::I8: result = types_.intType(8, true); break;
        case TypeSpec::Kind::U16: result = types_.intType(16, false); break;
        case TypeSpec::Kind::I16: result = types_.intType(16, true); break;
        case TypeSpec::Kind::Char: result = types_.intType(8, false); break;
        case TypeSpec::Kind::Bool: result = types_.intType(8, false); break;
        case TypeSpec::Kind::Struct: {
            if (spec->isDefinition) {
                resolveStruct(spec);
                auto it = specStructs_.find(spec);
                if (it != specStructs_.end()) {
                    result = types_.structType(it->second);
                } else {
                    result = types_.structType(nullptr);
                }
            } else {
                auto it = structTags_.find(spec->name);
                if (it == structTags_.end()) {
                    // Create an incomplete tag; a later definition may complete it.
                    auto def = std::make_unique<StructDef>();
                    def->name = spec->name;
                    def->complete = false;
                    StructDef* raw = def.get();
                    structDefs_.push_back(std::move(def));
                    structTags_[spec->name] = raw;
                    result = types_.structType(raw);
                } else {
                    result = types_.structType(it->second);
                }
            }
            break;
        }
        case TypeSpec::Kind::Enum: {
            if (spec->isDefinition) {
                result = resolveEnum(spec);
            } else {
                auto it = enumTypes_.find(spec->name);
                if (it == enumTypes_.end()) {
                    diag_.error(spec->loc, "unknown enum '" + spec->name + "'");
                    result = types_.intType(8, false);
                } else {
                    result = it->second;
                }
            }
            break;
        }
        case TypeSpec::Kind::Named: {
            auto it = typedefs_.find(spec->name);
            if (it != typedefs_.end()) {
                result = it->second;
                break;
            }
            auto st = structTags_.find(spec->name);
            if (st != structTags_.end()) {
                result = types_.structType(st->second);
                break;
            }
            {
                diag_.error(spec->loc, "unknown type name '" + spec->name + "'");
                result = types_.intType(8, false);
            }
            break;
        }
    }
    resolvedSpecs_[spec] = result;
    return result;
}

void Sema::resolveStruct(TypeSpec* spec) {
    StructDef* def = nullptr;
    if (!spec->name.empty()) {
        auto it = structTags_.find(spec->name);
        if (it != structTags_.end()) {
            def = it->second;
            if (def->complete) {
                diag_.error(spec->loc, "struct '" + spec->name + "' already defined");
                return;
            }
        }
    }
    if (!def) {
        auto p = std::make_unique<StructDef>();
        p->name = spec->name.empty()
                      ? ("__anon_struct_" + std::to_string(anonCounter_++))
                      : spec->name;
        def = p.get();
        structDefs_.push_back(std::move(p));
        if (!spec->name.empty()) structTags_[spec->name] = def;
    } else {
        def->fields.clear();
        def->size = 0;
    }
    specStructs_[spec] = def;
    def->complete = false;

    for (Declarator* f : spec->fields) {
        if (f->name.empty()) {
            diag_.error(f->loc, "struct field must have a name");
            continue;
        }
        Type* ft = buildType(f->type, f, false);
        if (ft->isVoid() || ft->isFunc()) {
            diag_.error(f->loc, "field '" + f->name + "' has invalid type");
            continue;
        }
        if (isIncomplete(ft)) {
            diag_.error(f->loc, "field '" + f->name + "' has incomplete type");
            continue;
        }
        for (const Field& old : def->fields) {
            if (old.name == f->name) {
                diag_.error(f->loc, "duplicate field '" + f->name + "'");
            }
        }
        Field field;
        field.name = f->name;
        field.type = ft;
        field.offset = def->size;
        field.loc = f->loc;
        def->fields.push_back(field);
        def->size += ft->size();
    }
    def->complete = true;
}

Type* Sema::resolveEnum(TypeSpec* spec) {
    int64_t next = 0;
    int64_t lo = 0, hi = 0;
    bool first = true;
    for (const EnumItemAst& item : spec->items) {
        int64_t val = next;
        if (item.value) {
            if (!tryConstInt(item.value, val)) {
                diag_.error(item.loc, "enum value must be a constant integer");
                val = next;
            }
        }
        if (globals_.count(item.name)) {
            diag_.error(item.loc, "redefinition of '" + item.name + "'");
        } else {
            Symbol* s = newSymbol(item.name, SymKind::EnumConst, nullptr, item.loc);
            s->isConst = true;
            s->constKnown = true;
            s->constVal = val;
            globals_[item.name] = s;
        }
        if (first) { lo = hi = val; first = false; }
        else { lo = std::min(lo, val); hi = std::max(hi, val); }
        next = val + 1;
    }
    Type* et = (lo >= 0 && hi <= 255) ? types_.intType(8, false)
             : (lo >= 0 && hi <= 65535) ? types_.intType(16, false)
             : types_.intType(16, true);
    if (!spec->name.empty()) enumTypes_[spec->name] = et;
    return et;
}

int64_t Sema::inferArraySize(Expr* init, Type* elem, bool singleDim) {
    if (!init) return -1;
    if (init->kind == ExprKind::String && singleDim && elem->isInt() &&
        elem->bits == 8) {
        return (int64_t)init->str.size() + 1;
    }
    if (init->kind == ExprKind::InitList) return (int64_t)init->args.size();
    return -1;
}

Type* Sema::buildType(TypeNode* tn, Declarator* d, bool inferArray) {
    if (!tn) return types_.voidType();
    Type* base = resolveTypeSpec(tn->spec);
    if (tn->funcPtr) {
        // RET (*name)(params): the declarator names a pointer to a function
        // type; the function signature is encoded in the pointer type.
        std::vector<Type*> params;
        for (ParamAst& p : tn->funcParams) {
            Type* pt = buildType(p.type, nullptr, false);
            if (pt->isArray()) pt = types_.ptrTo(pt->base);
            params.push_back(pt);
        }
        supportedFuncPtrSig(base, params, diag_, tn->loc);
        return types_.ptrTo(types_.funcType(base, params));
    }
    for (int i = 0; i < tn->ptrs; ++i) base = types_.ptrTo(base);
    for (int i = (int)tn->dims.size() - 1; i >= 0; --i) {
        Expr* dim = tn->dims[i];
        int64_t len = -1;
        if (dim) {
            if (!tryConstInt(dim, len)) {
                diag_.error(dim->loc, "array size must be a constant integer");
                len = 1;
            }
        } else if (inferArray && i == 0 && d) {
            len = inferArraySize(d->init, base, tn->dims.size() == 1);
            if (len < 0) {
                diag_.error(tn->loc, "cannot infer array size without an initializer");
                len = 1;
            }
        } else {
            diag_.error(tn->loc, "array size is required");
            len = 1;
        }
        if (len <= 0) {
            diag_.error(dim ? dim->loc : tn->loc, "array size must be positive");
            len = 1;
        }
        base = types_.arrayOf(base, (size_t)len);
    }
    return base;
}

void Sema::declareGlobal(Declarator* d, Type* type, bool isConst) {
    if (d->name.empty()) {
        diag_.error(d->loc, "declaration needs a name");
        return;
    }
    if (globals_.count(d->name)) {
        diag_.error(d->loc, "redefinition of '" + d->name + "'");
        return;
    }
    if (type->isVoid() || type->isFunc()) {
        diag_.error(d->loc, "variable '" + d->name + "' has invalid type");
        return;
    }
    if (isIncomplete(type)) {
        diag_.error(d->loc, "variable '" + d->name + "' has incomplete type");
        return;
    }
    Symbol* s = newSymbol(d->name, SymKind::Global, type, d->loc);
    s->label = "__c8_g_" + d->name;
    s->isConst = isConst;
    globals_[d->name] = s;
    d->symbol = s;

    size_t size = type->size();
    if (size == 0) {
        diag_.error(d->loc, "variable '" + d->name + "' has zero size");
        size = 1;
    }
    Object* obj = newObject(s->label, size, d->init == nullptr, d->loc);
    s->object = obj;

    if (isConst && d->init) {
        int64_t v = 0;
        if (tryConstInt(d->init, v)) {
            s->constVal = normalize(v, type);
            s->constKnown = true;
        }
    }
}

void Sema::declareFunction(TopDecl* td, Declarator* d) {
    if (d->name.empty()) {
        diag_.error(d->loc, "function needs a name");
        return;
    }
    Type* ret = buildType(d->type, d, false);
    if (ret->isArray() || ret->isFunc()) {
        diag_.error(d->loc, "invalid function return type");
        ret = types_.voidType();
    }
    if (ret->isStruct()) {
        diag_.error(d->loc, "returning structs by value is not supported; use a pointer");
        ret = types_.voidType();
    }

    std::vector<Type*> params;
    for (ParamAst& p : d->params) {
        Type* pt = buildType(p.type, nullptr, false);
        if (pt->isArray()) pt = types_.ptrTo(pt->base);
        if (pt->isVoid()) {
            diag_.error(p.loc, "parameter cannot have type void");
            pt = types_.intType(8, false);
        }
        if (pt->isStruct()) {
            diag_.error(p.loc, "struct parameters by value are not supported; use a pointer");
            pt = types_.ptrTo(pt);
        }
        if (isIncomplete(pt)) {
            diag_.error(p.loc, "parameter has incomplete type");
        }
        params.push_back(pt);
    }

    FuncSig* sig = new FuncSig();
    sig->ret = ret;
    sig->params = std::move(params);
    Type* ft = types_.funcType(ret, sig->params);

    Symbol* sym = nullptr;
    auto it = globals_.find(d->name);
    if (it != globals_.end()) {
        sym = it->second;
        if (sym->kind != SymKind::Func) {
            diag_.error(d->loc, "'" + d->name + "' already declared as a variable");
            return;
        }
        if (!sameType(sym->type, ft)) {
            diag_.error(d->loc, "conflicting declaration of function '" + d->name + "'");
            return;
        }
        if (td->body && sym->defined) {
            diag_.error(d->loc, "redefinition of function '" + d->name + "'");
            return;
        }
    } else {
        sym = newSymbol(d->name, SymKind::Func, ft, d->loc);
        sym->label = "__c8_f_" + d->name;
        sym->sig = sym->type->fsig;
        globals_[d->name] = sym;
    }
    sym->type = ft;
    sym->sig = ft->fsig;
    if (td->isNaked) sym->isNaked = true;
    if (td->body) sym->defined = true;
    d->symbol = sym;
    if (d->name == "main") main_ = sym;
}

void Sema::collectDecl(TopDecl* td) {
    switch (td->kind) {
        case TopKind::Typedef: {
            for (Declarator* d : td->decls) {
                if (d->name.empty()) {
                    diag_.error(d->loc, "typedef needs a name");
                    continue;
                }
                Type* t = buildType(d->type, d, false);
                if (typedefs_.count(d->name)) {
                    diag_.error(d->loc, "redefinition of typedef '" + d->name + "'");
                } else {
                    typedefs_[d->name] = t;
                }
            }
            break;
        }
        case TopKind::Struct:
        case TopKind::Enum:
        case TopKind::Var: {
            if (td->spec->isDefinition) resolveTypeSpec(td->spec);
            bool isConst = td->spec->isConst;
            for (Declarator* d : td->decls) {
                if (d->isFunc) {
                    diag_.error(d->loc, "function declaration not allowed here");
                    continue;
                }
                Type* t = buildType(d->type, d, true);
                if (td->spec->kind == TypeSpec::Kind::Enum &&
                    td->spec->isDefinition) {
                    // enum variable: no extra action beyond type resolution
                }
                declareGlobal(d, t, isConst);
            }
            break;
        }
        case TopKind::Func:
            for (Declarator* d : td->decls) declareFunction(td, d);
            break;
    }
}

void Sema::collect(const std::vector<TopDecl*>& tops) {
    for (TopDecl* td : tops) collectDecl(td);
}

// ---------------------------------------------------------------- pass 2

void Sema::declareLocal(Declarator* d, Type* type, bool isConst, bool isStatic,
                        bool isVolatile) {
    if (d->name.empty()) {
        diag_.error(d->loc, "declaration needs a name");
        return;
    }
    if (!scopes_.empty() && scopes_.back().names.count(d->name)) {
        diag_.error(d->loc, "redefinition of '" + d->name + "'");
        return;
    }
    if (type->isVoid() || type->isFunc()) {
        diag_.error(d->loc, "variable '" + d->name + "' has invalid type");
        return;
    }
    if (isIncomplete(type)) {
        diag_.error(d->loc, "variable '" + d->name + "' has incomplete type");
        return;
    }
    Symbol* s = newSymbol(d->name, SymKind::Local, type, d->loc);
    s->label = localLabel(d->name);
    s->isConst = isConst;
    s->isStatic = isStatic;
    s->isVolatile = isVolatile;
    scopes_.back().names[d->name] = s;
    d->symbol = s;

    size_t size = type->size();
    if (size == 0) {
        diag_.error(d->loc, "variable '" + d->name + "' has zero size");
        size = 1;
    }
    // A static local is initialised once at load time; an automatic local
    // always lives in BSS and is initialised by code at its declaration.
    bool isBss = !isStatic || d->init == nullptr;
    Object* obj = newObject(s->label, size, isBss, d->loc);
    s->object = obj;
    if (!isStatic && !isVolatile) {
        droppableStoreSlots_.insert(s->label);
        foldableStoreSlots_.insert(s->label);
    }

    if (isConst && d->init) {
        int64_t v = 0;
        if (tryConstInt(d->init, v)) {
            s->constVal = normalize(v, type);
            s->constKnown = true;
        }
    }
}

void Sema::markAddressTaken(Symbol* s) {
    if (!s || (s->kind != SymKind::Local && s->kind != SymKind::Param)) return;
    s->addressTaken = true;
    if (s->kind == SymKind::Param && !s->object && !s->label.empty() &&
        s->type) {
        s->object = newObject(s->label, s->type->size(), true, s->loc);
    }
    // Address arithmetic from the escaped object can reach other locals of
    // the same function, so none of them may have their stores dropped.
    std::string prefix = s->kind == SymKind::Local ? "__c8_l_" : "__c8_p_";
    prefix += currentFunc_ ? currentFunc_->name : "top";
    prefix += "_";
    for (auto it = droppableStoreSlots_.begin();
         it != droppableStoreSlots_.end();) {
        if (it->compare(0, prefix.size(), prefix) == 0)
            it = droppableStoreSlots_.erase(it);
        else
            ++it;
    }
}

void Sema::analyzeDeclStmt(Stmt* s) {
    bool isStatic = s->spec && s->spec->isStatic;
    bool isConst = s->spec && s->spec->isConst;
    bool isVolatile = s->spec && s->spec->isVolatile;
    for (Declarator* d : s->decls) {
        Type* t = buildType(d->type, d, true);
        declareLocal(d, t, isConst, isStatic, isVolatile);
        if (!d->symbol) continue;
        if (!d->init) continue;

        if (isStatic) {
            // Static local: constant initializer, written into the image.
            if (d->symbol->object) initObject(t, d->init, d->symbol->object, 0);
            continue;
        }

        // Automatic local: the initializer runs each time the declaration is
        // executed.
        Expr* init = d->init;
        if (t->isArray() || t->isStruct()) {
            // Aggregates keep a constant copy in .data and copy it into the
            // slot at run time.
            Object* tmpl = newObject("__c8_init_" + std::to_string(initCounter_++),
                                     t->size(), false, d->loc);
            initObject(t, init, tmpl, 0);
            d->symbol->initTemplate = tmpl->label;
            d->symbol->hasInit = true;
            continue;
        }
        if (init->kind == ExprKind::InitList) {
            if (init->args.empty()) continue;
            if (init->args.size() > 1) {
                diag_.error(init->loc, "too many elements in scalar initializer");
                continue;
            }
            init = init->args[0];
            d->init = init;
        }
        analyzeAs(init, t);
        d->symbol->hasInit = true;
    }
}

void Sema::analyzeFunction(TopDecl* td, Declarator* d) {
    if (!td->body) return;
    Symbol* fn = d->symbol;
    if (!fn) return;

    if (fn->params.size() != d->params.size()) {
        // Should not happen; signature mismatch is diagnosed earlier.
    }
    for (size_t i = 0; i < d->params.size(); ++i) {
        ParamAst& p = d->params[i];
        if (p.name.empty()) {
            diag_.error(p.loc, "function definition parameters need names");
            continue;
        }
        for (Symbol* old : fn->params) {
            if (old->name == p.name) {
                diag_.error(p.loc, "duplicate parameter '" + p.name + "'");
            }
        }
        Type* pt = (i < fn->sig->params.size()) ? fn->sig->params[i]
                                                : types_.intType(8, false);
        Symbol* ps = newSymbol(p.name, SymKind::Param, pt, p.loc);
        ps->label = "__c8_p_" + fn->name + "_" + p.name;
        ps->isVolatile = p.type && p.type->spec && p.type->spec->isVolatile;
        p.symbol = ps;
        fn->params.push_back(ps);
        if (!ps->isVolatile) foldableStoreSlots_.insert(ps->label);
        if (!scopes_.empty()) scopes_.back().names[p.name] = ps;

        // A lone 1- or 2-byte parameter is passed in A or HL instead of a
        // global slot; codegen materializes it into a local temp only when
        // the body really needs to keep it.
        bool singleRegParam =
            d->params.size() == 1 &&
            (pt->size() == 1 || pt->size() == 2);
        // A naked function always receives its first argument in A/HL, even
        // when it has more parameters; only the remaining parameters have
        // static slots.
        bool nakedFirst = fn->isNaked && i == 0 &&
                          (pt->size() == 1 || pt->size() == 2);
        if (nakedFirst)
            singleRegParam = true;
        if (!singleRegParam || (ps->isVolatile && !nakedFirst)) {
            Object* obj = newObject(ps->label, pt->size(), true, p.loc);
            ps->object = obj;
            // The caller rewrites every parameter slot before each call, so a
            // final store into one is not observable after the call returns.
            if (!ps->isVolatile) droppableStoreSlots_.insert(ps->label);
        }
    }

    currentFunc_ = fn;
    currentLabels_.clear();
    currentGotos_.clear();
    loopDepth_ = switchDepth_ = 0;
    callGraph_[fn];

    pushScope();
    for (Symbol* p : fn->params) {
        scopes_.back().names[p->name] = p;
    }
    analyzeStmt(td->body);
    popScope();

    for (auto& g : currentGotos_) {
        if (!currentLabels_.count(g.first)) {
            diag_.error(g.second, "unknown label '" + g.first + "'");
        }
    }
    currentFunc_ = nullptr;
}

void Sema::analyzeStmt(Stmt* s) {
    if (!s) return;
    switch (s->kind) {
        case StmtKind::Empty:
            break;
        case StmtKind::Expr:
            if (s->expr) {
                analyzeExpr(s->expr);
                defaultUntyped(s->expr);
            }
            break;
        case StmtKind::Decl:
            analyzeDeclStmt(s);
            break;
        case StmtKind::Block:
            pushScope();
            for (Stmt* st : s->stmts) analyzeStmt(st);
            popScope();
            break;
        case StmtKind::If:
            analyzeCondition(s->cond);
            analyzeStmt(s->then);
            analyzeStmt(s->els);
            break;
        case StmtKind::While:
            analyzeCondition(s->cond);
            ++loopDepth_;
            analyzeStmt(s->body);
            --loopDepth_;
            break;
        case StmtKind::Do:
            ++loopDepth_;
            analyzeStmt(s->body);
            --loopDepth_;
            analyzeCondition(s->cond);
            break;
        case StmtKind::For:
            pushScope();
            analyzeStmt(s->init);
            if (s->cond) analyzeCondition(s->cond);
            if (s->step) {
                analyzeExpr(s->step);
                defaultUntyped(s->step);
            }
            ++loopDepth_;
            analyzeStmt(s->body);
            --loopDepth_;
            popScope();
            break;
        case StmtKind::Return: {
            Type* ret = currentFunc_ && currentFunc_->sig
                            ? currentFunc_->sig->ret
                            : types_.voidType();
            if (ret->isVoid()) {
                if (s->expr)
                    diag_.error(s->expr->loc, "void function cannot return a value");
            } else {
                if (!s->expr) {
                    diag_.error(s->loc, "function must return a value");
                } else {
                    analyzeAs(s->expr, ret);
                }
            }
            break;
        }
        case StmtKind::Break:
            if (loopDepth_ == 0 && switchDepth_ == 0)
                diag_.error(s->loc, "'break' outside loop or switch");
            break;
        case StmtKind::Continue:
            if (loopDepth_ == 0)
                diag_.error(s->loc, "'continue' outside loop");
            break;
        case StmtKind::Switch:
            analyzeExpr(s->expr);
            defaultUntyped(s->expr);
            ++switchDepth_;
            analyzeStmt(s->body);
            --switchDepth_;
            break;
        case StmtKind::Case: {
            if (switchDepth_ == 0) {
                diag_.error(s->loc, "'case' outside switch");
                break;
            }
            int64_t v = 0;
            if (!tryConstInt(s->expr, v)) {
                diag_.error(s->expr->loc, "case value must be a constant integer");
            }
            s->expr->isConst = true;
            s->expr->constVal = v;
            s->expr->type = types_.intType(16, false);
            break;
        }
        case StmtKind::Default:
            if (switchDepth_ == 0)
                diag_.error(s->loc, "'default' outside switch");
            break;
        case StmtKind::Goto:
            currentGotos_.push_back({s->name, s->loc});
            break;
        case StmtKind::Label:
            if (!currentLabels_.insert(s->name).second)
                diag_.error(s->loc, "duplicate label '" + s->name + "'");
            break;
        case StmtKind::Asm: {
            std::function<bool(Expr*, Expr*)> sameAsmExpr;
            sameAsmExpr = [&](Expr* a, Expr* b) -> bool {
                if (a == b) return true;
                if (!a || !b || a->kind != b->kind || a->op != b->op ||
                    a->sym != b->sym || a->field != b->field ||
                    a->ival != b->ival || a->str != b->str)
                    return false;
                if (!sameAsmExpr(a->a, b->a) ||
                    !sameAsmExpr(a->b, b->b) ||
                    !sameAsmExpr(a->c, b->c) ||
                    a->args.size() != b->args.size())
                    return false;
                for (size_t ai = 0; ai < a->args.size(); ++ai)
                    if (!sameAsmExpr(a->args[ai], b->args[ai]))
                        return false;
                return true;
            };
            for (size_t ai = 0; ai < s->asmOperands.size(); ++ai) {
                AsmOperand& op = s->asmOperands[ai];
                Type* t = op.expr ? analyzeExpr(op.expr) : nullptr;
                if (!t && op.expr && op.expr->isUntyped) {
                    // Integer literals stay untyped until a context asks for
                    // a width; the operand register supplies that context.
                    Type* want = types_.intType(op.width == 1 ? 8 : 16,
                                                false);
                    t = analyzeAs(op.expr, want, false);
                }
                if (!t) continue;
                if (op.kind != AsmOperandKind::In &&
                    !op.expr->isLvalue) {
                    diag_.error(op.loc,
                                "inout/out asm operand requires an lvalue");
                }
                if (op.kind != AsmOperandKind::In &&
                    op.expr->isConstObj) {
                    diag_.error(op.loc,
                                "inout/out asm operand cannot be const");
                }
                if (!t->isScalar()) {
                    diag_.error(op.loc,
                                "asm operand must have scalar type");
                } else if ((int)t->size() != op.width) {
                    diag_.error(
                        op.loc,
                        "asm operand width does not match register '" +
                            op.reg + "'");
                }
                for (size_t aj = 0; aj < ai; ++aj) {
                    if (sameAsmExpr(s->asmOperands[aj].expr, op.expr)) {
                        diag_.error(
                            op.loc,
                            "the same variable cannot appear in two asm "
                            "operands; use inout");
                        break;
                    }
                }
            }
            if (currentFunc_ && !s->asmPure) {
                currentFunc_->hasAsm = true;
                for (const std::string& line : s->asmLines) {
                    std::string t;
                    for (char c : line) {
                        if (std::isalpha((unsigned char)c))
                            t += (char)std::tolower((unsigned char)c);
                        else
                            t += ' ';
                    }
                    std::string padded = " " + t + " ";
                    if (padded.find(" ret ") != std::string::npos)
                        currentFunc_->asmHasRet = true;
                }
            }
            // Any symbol mentioned inside an asm block is used by address,
            // so a store into it may be observable after the function.
            for (const std::string& line : s->asmLines) {
                size_t pos = 0;
                while ((pos = line.find('{', pos)) != std::string::npos) {
                    size_t close = line.find('}', pos + 1);
                    if (close == std::string::npos) break;
                    std::string name = line.substr(pos + 1, close - pos - 1);
                    size_t b = name.find_first_not_of(" \t");
                    size_t e = name.find_last_not_of(" \t");
                    if (b != std::string::npos) name = name.substr(b, e - b + 1);
                    else name.clear();
                    Symbol* sym = name.empty() ? nullptr : lookup(name);
                    if (sym && (sym->kind == SymKind::Local ||
                                sym->kind == SymKind::Param)) {
                        markAddressTaken(sym);
                    }
                    if (s->asmNoMem && sym && sym->kind != SymKind::Func &&
                        sym->kind != SymKind::EnumConst &&
                        !sym->label.empty()) {
                        diag_.error(s->loc,
                                    "nomem asm block cannot reference memory "
                                    "object '" + name + "'");
                    }
                    if (sym && sym->kind == SymKind::Func && currentFunc_) {
                        // An asm block may call a function by its label.
                        callGraph_[currentFunc_].push_back(sym);
                    }
                    pos = close + 1;
                }
            }
            break;
        }
    }
}

void Sema::analyzeBodies(const std::vector<TopDecl*>& tops) {
    for (TopDecl* td : tops) {
        for (Declarator* d : td->decls) {
            if (!d->symbol || !d->init || !d->symbol->object) continue;
            if (td->kind == TopKind::Func) continue;
            initObject(d->symbol->type, d->init, d->symbol->object, 0);
        }
        if (td->kind == TopKind::Func) {
            for (Declarator* d : td->decls) {
                if (td->body) analyzeFunction(td, d);
            }
        }
    }
}

// ---------------------------------------------------------------- expressions

void Sema::checkScalar(Expr* e, const char* what) {
    if (!e) return;
    if (e->isUntyped) return;
    Type* t = e->type;
    if (!t) return;
    if (t->isArray()) {
        decayArray(e);
        return;
    }
    if (!t->isScalar()) {
        diag_.error(e->loc, std::string(what) + " must be a scalar value");
    }
}

Type* Sema::decayArray(Expr* e) {
    if (!e || !e->type || !e->type->isArray()) return e ? e->type : nullptr;
    if (!e->origType) e->origType = e->type;
    Type* p = types_.ptrTo(e->type->base);
    e->type = p;
    e->isLvalue = false;
    e->isArrayDecayed = true;
    if (e->kind == ExprKind::Ident && e->sym) {
        e->isAddrConst = true;
        e->constLabel = e->sym->label;
        e->constVal = 0;
        e->isConst = true;
    } else if (e->kind == ExprKind::String && e->stringId >= 0) {
        e->isAddrConst = true;
        e->constLabel = strings_[e->stringId].label;
        e->constVal = 0;
        e->isConst = true;
    }
    return p;
}

void Sema::defaultUntyped(Expr* e) {
    if (!e || !e->isUntyped) return;
    int64_t v = e->constVal;
    Type* t = nullptr;
    if (v >= 0 && v <= 255) t = types_.intType(8, false);
    else if (v >= -128 && v <= 127) t = types_.intType(8, true);
    else if (v >= 0 && v <= 65535) t = types_.intType(16, false);
    else if (v >= -32768 && v <= 32767) t = types_.intType(16, true);
    else {
        diag_.error(e->loc, "constant " + std::to_string(v) + " does not fit in 16 bits");
        t = types_.intType(16, true);
    }
    coerce(e, t, false);
}

void Sema::coerce(Expr* e, Type* target, bool explicitCast) {
    if (!e || !target) return;
    if (target->isVoid()) return;
    if (e->type && !e->origType) e->origType = e->type;

    // A function designator decays to a pointer in a function-pointer
    // context (e.g. "cb = foo;"), just like an array decays to a pointer.
    if (target->isPtr() && target->base && target->base->isFunc() &&
        e->type && e->type->isFunc() && e->kind == ExprKind::Ident &&
        e->sym && e->sym->kind == SymKind::Func) {
        Symbol* f = e->sym;
        if (!f->sig || !supportedFuncPtrSig(f->sig->ret, f->sig->params,
                                            diag_, e->loc)) {
        }
        if (!sameType(target->base, e->type))
            diag_.error(e->loc, "incompatible function pointer conversion");
        e->type = target;
        e->isAddrConst = true;
        e->constLabel = f->label;
        e->constVal = 0;
        e->isConst = true;
        e->isLvalue = false;
        if (currentFunc_) callGraph_[currentFunc_].push_back(f);
        return;
    }

    if (e->isUntyped || !e->type) {
        if (target->isInt()) {
            if (!explicitCast && !fits(e->constVal, target)) {
                // Implicit narrowing of an untyped constant is allowed and
                // wraps; only warn when the value cannot be represented.
                diag_.warning(e->loc, "constant " + std::to_string(e->constVal) +
                                          " is truncated to " + target->str());
            }
            e->type = target;
            e->constVal = normalize(e->constVal, target);
            e->isUntyped = false;
            return;
        }
        if (target->isPtr()) {
            if (e->constVal == 0) {
                e->type = target;
                e->constVal = 0;
                e->isUntyped = false;
                return;
            }
            if (!explicitCast) {
                diag_.error(e->loc, "integer to pointer conversion requires an explicit cast");
            }
            e->type = target;
            e->constVal = normalize(e->constVal, target);
            e->isUntyped = false;
            return;
        }
        diag_.error(e->loc, "cannot convert constant to " + target->str());
        return;
    }

    Type* src = e->type;

    if (src->isArray() && target->isPtr()) {
        Type* elem = src->base;
        if (!sameType(elem, target->base) && !target->base->isVoid()) {
            diag_.error(e->loc, "incompatible array-to-pointer conversion");
        }
        e->type = target;
        e->isLvalue = false;
        e->isArrayDecayed = true;
        if (e->kind == ExprKind::Ident && e->sym) {
            e->isAddrConst = true;
            e->constLabel = e->sym->label;
            e->constVal = 0;
            e->isConst = true;
        } else if (e->kind == ExprKind::String && e->stringId >= 0) {
            e->isAddrConst = true;
            e->constLabel = strings_[e->stringId].label;
            e->constVal = 0;
            e->isConst = true;
        }
        return;
    }

    if (target->isInt() && src->isInt()) {
        if (target->bits < src->bits) {
            if (opts_.warnConversion && !explicitCast) {
                diag_.warning(e->loc, "implicit narrowing from " + src->str() +
                                         " to " + target->str());
            }
        }
        e->type = target;
        if (e->isConst && !e->isAddrConst) e->constVal = normalize(e->constVal, target);
        return;
    }

    if (target->isPtr() && src->isPtr()) {
        if (!explicitCast && !sameType(src, target) &&
            !src->base->isVoid() && !target->base->isVoid()) {
            diag_.error(e->loc, "incompatible pointer conversion");
        }
        e->type = target;
        return;
    }

    if (target->isPtr() && src->isInt()) {
        if (!explicitCast) {
            diag_.error(e->loc, "integer to pointer conversion requires an explicit cast");
        }
        e->type = target;
        if (e->isConst) e->constVal = normalize(e->constVal, target);
        return;
    }

    if (target->isInt() && src->isPtr()) {
        if (!explicitCast) {
            diag_.error(e->loc, "pointer to integer conversion requires an explicit cast");
        }
        if (target->bits < 16) {
            diag_.error(e->loc, "pointer does not fit in " + target->str());
        }
        e->type = target;
        return;
    }

    if (target->isStruct() && src->isStruct() && sameType(target, src)) {
        return;
    }

    if (!sameType(target, src)) {
        diag_.error(e->loc, "cannot convert " + src->str() + " to " + target->str());
    }
}

Type* Sema::analyzeAs(Expr* e, Type* target, bool explicitCast) {
    analyzeExpr(e);
    coerce(e, target, explicitCast);
    return target;
}

Type* Sema::analyzeCondition(Expr* e) {
    if (!e) return types_.intType(8, false);
    analyzeExpr(e);
    if (e->isUntyped) {
        coerce(e, types_.intType(8, false), false);
    }
    if (e->type && e->type->isArray()) decayArray(e);
    if (e->type && !e->type->isScalar()) {
        diag_.error(e->loc, "condition must be a scalar value");
        e->type = types_.intType(8, false);
    }
    return e->type;
}

Type* Sema::commonType(Type* a, Type* b, const SourceLoc& loc) {
    if (!a || !b) return types_.intType(8, false);
    if (a->isInt() && b->isInt()) {
        int bits = std::max(a->bits, b->bits);
        bool s = a->isSigned && b->isSigned;
        return types_.intType(bits, s);
    }
    if (a->isPtr() && b->isPtr()) {
        if (sameType(a, b)) return a;
        if (a->base->isVoid()) return b;
        if (b->base->isVoid()) return a;
        diag_.error(loc, "incompatible pointer types");
        return a;
    }
    diag_.error(loc, "incompatible operand types: " + a->str() + " and " + b->str());
    return a;
}

static bool isComparison(Tok t) {
    return t == Tok::Lt || t == Tok::Le || t == Tok::Gt || t == Tok::Ge ||
           t == Tok::Eq || t == Tok::Ne;
}

static bool isLogical(Tok t) { return t == Tok::AmpAmp || t == Tok::PipePipe; }

static bool isShift(Tok t) { return t == Tok::Shl || t == Tok::Shr; }

void Sema::foldUnary(Expr* e) {
    if (!e->a || !e->a->isConst || e->a->isAddrConst) return;
    int64_t v = e->a->constVal;
    switch (e->op) {
        case Tok::Plus: e->constVal = v; break;
        case Tok::Minus:
            e->constVal = e->type ? normalize(-v, e->type) : -v;
            break;
        case Tok::Tilde:
            if (e->type && e->type->isInt()) {
                e->constVal = normalize(~v, e->type);
            } else {
                e->constVal = ~v;
            }
            break;
        case Tok::Bang:
            e->constVal = (v == 0) ? 1 : 0;
            break;
        default: return;
    }
    e->isConst = true;
}

void Sema::foldBinary(Expr* e, Type* resultType) {
    if (!e->a || !e->b) return;
    if (!e->a->isConst || !e->b->isConst) return;
    if (e->a->isAddrConst || e->b->isAddrConst) return;
    bool ok = true;
    int64_t v = evalBinaryOp(e->op, e->a->constVal, e->b->constVal, resultType, ok);
    if (!ok) return;
    e->constVal = (resultType ? normalize(v, resultType) : v);
    e->isConst = true;
}

int64_t Sema::evalBinaryOp(Tok op, int64_t a, int64_t b, Type* type, bool& ok) {
    ok = true;
    auto isSigned = [&]() { return type && type->isInt() && type->isSigned; };
    switch (op) {
        case Tok::Plus: return a + b;
        case Tok::Minus: return a - b;
        case Tok::Star: return a * b;
        case Tok::Slash:
            if (b == 0) { ok = false; return 0; }
            if (isSigned()) return a / b;
            return (int64_t)((uint64_t)a / (uint64_t)b);
        case Tok::Percent:
            if (b == 0) { ok = false; return 0; }
            if (isSigned()) return a % b;
            return (int64_t)((uint64_t)a % (uint64_t)b);
        case Tok::Amp: return a & b;
        case Tok::Pipe: return a | b;
        case Tok::Caret: return a ^ b;
        case Tok::Shl:
        case Tok::Shr: {
            int width = (type && type->isInt()) ? type->bits : 64;
            if (b < 0) { ok = false; return 0; }
            if (b >= width) {
                if (op == Tok::Shr && isSigned() && a < 0) return -1;
                return 0;
            }
            if (op == Tok::Shl) return (int64_t)((uint64_t)a << b);
            if (isSigned()) return a >> b;
            return (int64_t)((uint64_t)a >> b);
        }
        case Tok::Eq: return a == b;
        case Tok::Ne: return a != b;
        case Tok::Lt: return isSigned() ? (a < b) : ((uint64_t)a < (uint64_t)b);
        case Tok::Le: return isSigned() ? (a <= b) : ((uint64_t)a <= (uint64_t)b);
        case Tok::Gt: return isSigned() ? (a > b) : ((uint64_t)a > (uint64_t)b);
        case Tok::Ge: return isSigned() ? (a >= b) : ((uint64_t)a >= (uint64_t)b);
        case Tok::AmpAmp: return (a != 0 && b != 0);
        case Tok::PipePipe: return (a != 0 || b != 0);
        default: ok = false; return 0;
    }
}

Type* Sema::analyzeExpr(Expr* e) {
    if (!e) return types_.voidType();
    switch (e->kind) {
        case ExprKind::Int:
            e->type = nullptr;
            e->isUntyped = true;
            e->isConst = true;
            e->constVal = e->ival;
            return nullptr;

        case ExprKind::String: {
            auto it = stringIds_.find(e->str);
            int id;
            if (it == stringIds_.end()) {
                id = (int)strings_.size();
                StringLit s;
                s.label = "__c8_s_" + std::to_string(id);
                s.bytes.assign(e->str.begin(), e->str.end());
                s.bytes.push_back(0);
                strings_.push_back(s);
                stringIds_[e->str] = id;
            } else {
                id = it->second;
            }
            e->stringId = id;
            Type* ch = types_.intType(8, false);
            e->type = types_.arrayOf(ch, strings_[id].bytes.size());
            e->isLvalue = true;
            e->isConst = true;
            e->isAddrConst = true;
            e->constLabel = strings_[id].label;
            e->constVal = 0;
            return e->type;
        }

        case ExprKind::Ident: {
            Symbol* s = lookup(e->str);
            if (!s) {
                diag_.error(e->loc, "use of undeclared identifier '" + e->str + "'");
                e->type = types_.intType(8, false);
                return e->type;
            }
            s->used = true;
            e->sym = s;
            if (s->kind == SymKind::Func) {
                e->type = s->type;
                e->isLvalue = false;
                return e->type;
            }
            if (s->kind == SymKind::EnumConst) {
                e->type = nullptr;
                e->isUntyped = true;
                e->isConst = true;
                e->constVal = s->constVal;
                return nullptr;
            }
            e->type = s->type;
            e->isLvalue = true;
            e->isConstObj = s->isConst;
            e->isConst = s->constKnown;
            e->constVal = s->constVal;
            return e->type;
        }

        case ExprKind::Unary: {
            Type* t = analyzeExpr(e->a);
            switch (e->op) {
                case Tok::Amp: {
                    if (e->a->kind == ExprKind::Ident && e->a->sym &&
                        e->a->sym->kind == SymKind::Func) {
                        Symbol* f = e->a->sym;
                        if (!f->sig ||
                            !supportedFuncPtrSig(f->sig->ret, f->sig->params,
                                                 diag_, e->loc)) {
                            // Keep a usable type after the diagnostic.
                        }
                        e->type = types_.ptrTo(f->type);
                        e->isLvalue = false;
                        e->isAddrConst = true;
                        e->constLabel = f->label;
                        e->constVal = 0;
                        e->isConst = true;
                        if (currentFunc_)
                            callGraph_[currentFunc_].push_back(f);
                        return e->type;
                    }
                    if (!e->a->isLvalue) {
                        diag_.error(e->loc, "cannot take address of a non-lvalue");
                    }
                    if (t && t->isArray()) {
                        e->type = types_.ptrTo(t->base);
                    } else {
                        e->type = types_.ptrTo(t ? t : types_.intType(8, false));
                    }
                    e->isLvalue = false;
                    if (e->a->kind == ExprKind::Ident && e->a->sym) {
                        Symbol* as = e->a->sym;
                        if (as->kind == SymKind::Local ||
                            as->kind == SymKind::Param) {
                            markAddressTaken(as);
                        }
                        e->isAddrConst = true;
                        e->constLabel = e->a->sym->label;
                        e->constVal = 0;
                        e->isConst = true;
                    } else if (e->a->kind == ExprKind::String && e->a->stringId >= 0) {
                        e->isAddrConst = true;
                        e->constLabel = strings_[e->a->stringId].label;
                        e->constVal = 0;
                        e->isConst = true;
                    } else {
                        std::string alabel;
                        int64_t aoff = 0;
                        if (addrConstExpr(e->a, alabel, aoff)) {
                            e->isAddrConst = true;
                            e->constLabel = alabel;
                            e->constVal = aoff;
                            e->isConst = true;
                        }
                    }
                    return e->type;
                }
                case Tok::Star: {
                    if (t && t->isArray()) t = decayArray(e->a);
                    if (!t || !t->isPtr()) {
                        diag_.error(e->loc, "dereference of a non-pointer");
                        e->type = types_.intType(8, false);
                        return e->type;
                    }
                    if (t->base->isVoid()) {
                        diag_.error(e->loc, "cannot dereference void*");
                        e->type = types_.intType(8, false);
                        return e->type;
                    }
                    e->type = t->base;
                    e->isLvalue = true;
                    return e->type;
                }
                case Tok::Plus: {
                    if (!e->a->isUntyped && (!t || !t->isInt())) {
                        diag_.error(e->loc, "unary + requires an integer");
                    }
                    e->type = e->a->isUntyped ? nullptr : t;
                    e->isUntyped = e->a->isUntyped;
                    e->isConst = e->a->isConst;
                    e->constVal = e->a->constVal;
                    return e->type;
                }
                case Tok::Minus: {
                    if (!e->a->isUntyped && (!t || !t->isInt())) {
                        diag_.error(e->loc, "unary - requires an integer");
                    }
                    e->type = e->a->isUntyped ? nullptr : t;
                    e->isUntyped = e->a->isUntyped;
                    foldUnary(e);
                    return e->type;
                }
                case Tok::Tilde: {
                    if (e->a->isUntyped) {
                        defaultUntyped(e->a);
                        t = e->a->type;
                    }
                    if (!t || !t->isInt()) {
                        diag_.error(e->loc, "operator ~ requires an integer");
                        e->type = types_.intType(8, false);
                        return e->type;
                    }
                    e->type = t;
                    foldUnary(e);
                    return e->type;
                }
                case Tok::Bang: {
                    checkScalar(e->a, "operand of !");
                    e->type = types_.intType(8, false);
                    e->isConst = e->a->isConst && !e->a->isAddrConst;
                    e->constVal = (e->a->constVal == 0) ? 1 : 0;
                    return e->type;
                }
                case Tok::PlusPlus:
                case Tok::MinusMinus: {
                    if (!e->a->isLvalue) diag_.error(e->loc, "operand is not an lvalue");
                    if (e->a->isConst || e->a->isConstObj)
                        diag_.error(e->loc, "cannot modify a const object");
                    if (!t || !(t->isInt() || t->isPtr())) {
                        diag_.error(e->loc, "increment requires an integer or pointer");
                        e->type = types_.intType(8, false);
                        return e->type;
                    }
                    e->type = t;
                    e->isLvalue = false;
                    return e->type;
                }
                default:
                    diag_.error(e->loc, "unsupported unary operator");
                    e->type = types_.intType(8, false);
                    return e->type;
            }
        }

        case ExprKind::Binary: {
            Type* ta = analyzeExpr(e->a);
            Type* tb = analyzeExpr(e->b);
            // Arrays decay to pointers in every binary operator context.
            if (ta && ta->isArray()) ta = decayArray(e->a);
            if (tb && tb->isArray()) tb = decayArray(e->b);

            if (isLogical(e->op)) {
                if (e->a->isUntyped) defaultUntyped(e->a);
                if (e->b->isUntyped) defaultUntyped(e->b);
                ta = e->a->type;
                tb = e->b->type;
                if (ta && ta->isArray()) ta = decayArray(e->a);
                if (tb && tb->isArray()) tb = decayArray(e->b);
                if (!e->a->isUntyped) checkScalar(e->a, "operand of logical operator");
                if (!e->b->isUntyped) checkScalar(e->b, "operand of logical operator");
                e->type = types_.intType(8, false);
                if (e->a->isConst && e->b->isConst &&
                    !e->a->isAddrConst && !e->b->isAddrConst) {
                    bool av = e->a->constVal != 0;
                    bool bv = e->b->constVal != 0;
                    e->constVal = (e->op == Tok::AmpAmp) ? (av && bv) : (av || bv);
                    e->isConst = true;
                }
                return e->type;
            }

            if (isComparison(e->op)) {
                if (e->a->isUntyped && e->b->isUntyped) {
                    bool ok = true;
                    Type* et = (e->a->constVal < 0 || e->b->constVal < 0)
                                   ? types_.intType(16, true)
                                   : types_.intType(16, false);
                    int64_t v = evalBinaryOp(e->op, e->a->constVal, e->b->constVal,
                                             et, ok);
                    e->type = types_.intType(8, false);
                    e->constVal = v ? 1 : 0;
                    e->isConst = ok;
                    return e->type;
                }
                if (e->a->isUntyped) coerce(e->a, tb, false);
                else if (e->b->isUntyped) coerce(e->b, ta, false);
                else if (ta->isPtr() && tb->isPtr()) {
                    if (!sameType(ta, tb) && !ta->base->isVoid() && !tb->base->isVoid())
                        diag_.error(e->loc, "comparison of incompatible pointers");
                } else if (ta->isInt() && tb->isInt()) {
                    Type* c = commonType(ta, tb, e->loc);
                    coerce(e->a, c, false);
                    coerce(e->b, c, false);
                } else if (ta->isPtr() || tb->isPtr()) {
                    diag_.error(e->loc, "invalid pointer comparison");
                }
                e->type = types_.intType(8, false);
                if (e->a->isConst && e->b->isConst &&
                    !e->a->isAddrConst && !e->b->isAddrConst) {
                    Type* ct = e->a->type ? e->a->type : e->b->type;
                    bool ok = true;
                    int64_t v = evalBinaryOp(e->op, e->a->constVal, e->b->constVal,
                                             ct, ok);
                    if (ok) { e->constVal = v ? 1 : 0; e->isConst = true; }
                }
                return e->type;
            }

            if (isShift(e->op)) {
                if (e->a->isUntyped) defaultUntyped(e->a);
                ta = e->a->type;
                if (!ta || !ta->isInt()) {
                    diag_.error(e->loc, "left operand of shift must be an integer");
                    ta = types_.intType(8, false);
                    e->a->type = ta;
                }
                if (e->b->isUntyped) {
                    if (e->b->constVal < 0 || e->b->constVal > 255) {
                        diag_.error(e->b->loc, "shift count must be in 0..255");
                    }
                    coerce(e->b, types_.intType(8, false), false);
                } else if (!e->b->type->isInt()) {
                    diag_.error(e->b->loc, "shift count must be an integer");
                }
                e->type = ta;
                foldBinary(e, e->type);
                return e->type;
            }

            // Pointer arithmetic.
            if ((ta && ta->isPtr()) || (tb && tb->isPtr())) {
                if (e->op == Tok::Plus) {
                    Expr* ptr = nullptr;
                    Expr* idx = nullptr;
                    Type* pt = nullptr;
                    if (ta && ta->isPtr()) { ptr = e->a; idx = e->b; pt = ta; }
                    else { ptr = e->b; idx = e->a; pt = tb; }
                    if (!pt->base || pt->base->isVoid()) {
                        diag_.error(e->loc, "pointer arithmetic on void*");
                    }
                    if (idx->isUntyped) coerce(idx, types_.intType(16, true), false);
                    else if (!idx->type->isInt())
                        diag_.error(e->loc, "pointer arithmetic requires an integer");
                    e->type = pt;
                    e->isLvalue = false;
                    if (ptr->isAddrConst && idx->isConst) {
                        size_t es = pt->base ? pt->base->size() : 1;
                        e->isAddrConst = true;
                        e->constLabel = ptr->constLabel;
                        e->constVal = ptr->constVal + idx->constVal * (int64_t)es;
                        e->isConst = true;
                    }
                    return e->type;
                }
                if (e->op == Tok::Minus) {
                    if (ta && tb && ta->isPtr() && tb->isPtr()) {
                        if (!sameType(ta, tb) && !ta->base->isVoid() && !tb->base->isVoid())
                            diag_.error(e->loc, "subtraction of incompatible pointers");
                        e->type = types_.intType(16, true);
                        e->isLvalue = false;
                        return e->type;
                    }
                    bool taPtr = ta && ta->isPtr();
                    Expr* ptr = taPtr ? e->a : e->b;
                    Expr* idx = taPtr ? e->b : e->a;
                    Type* pt = taPtr ? ta : tb;
                    if (idx->isUntyped) coerce(idx, types_.intType(16, true), false);
                    else if (!idx->type->isInt())
                        diag_.error(e->loc, "pointer arithmetic requires an integer");
                    e->type = pt;
                    e->isLvalue = false;
                    if (ptr->isAddrConst && idx->isConst) {
                        size_t es = pt->base ? pt->base->size() : 1;
                        e->isAddrConst = true;
                        e->constLabel = ptr->constLabel;
                        e->constVal = ptr->constVal - idx->constVal * (int64_t)es;
                        e->isConst = true;
                    }
                    return e->type;
                }
                diag_.error(e->loc, "invalid operator on pointer");
                e->type = types_.intType(16, false);
                return e->type;
            }

            if (e->a->isUntyped && e->b->isUntyped) {
                bool ok = true;
                Type* et = (e->a->constVal < 0 || e->b->constVal < 0)
                               ? types_.intType(16, true)
                               : types_.intType(16, false);
                int64_t v = evalBinaryOp(e->op, e->a->constVal, e->b->constVal,
                                         et, ok);
                if (!ok) {
                    diag_.error(e->loc, "invalid constant expression");
                    v = 0;
                }
                e->type = nullptr;
                e->isUntyped = true;
                e->isConst = true;
                e->constVal = v;
                return nullptr;
            }
            if (e->a->isUntyped) coerce(e->a, tb, false);
            else if (e->b->isUntyped) coerce(e->b, ta, false);
            ta = e->a->type;
            tb = e->b->type;
            if (!ta || !tb || !ta->isInt() || !tb->isInt()) {
                diag_.error(e->loc, "invalid operands to binary operator");
                e->type = types_.intType(16, false);
                return e->type;
            }
            Type* c = commonType(ta, tb, e->loc);
            coerce(e->a, c, false);
            coerce(e->b, c, false);
            e->type = c;
            foldBinary(e, c);
            return e->type;
        }

        case ExprKind::Assign: {
            Type* lt = analyzeExpr(e->a);
            if (!lt) lt = types_.intType(8, false);
            if (!e->a->isLvalue) diag_.error(e->loc, "assignment target is not an lvalue");
            if (e->a->isConst || e->a->isConstObj)
                diag_.error(e->loc, "cannot assign to a const object");
            if (lt && lt->isArray()) {
                diag_.error(e->loc, "cannot assign to an array");
                analyzeExpr(e->b);
                e->type = lt;
                return e->type;
            }
            if (lt && lt->isStruct()) {
                analyzeAs(e->b, lt);
                e->type = lt;
                return e->type;
            }
            if (e->op == Tok::Assign) {
                analyzeAs(e->b, lt);
                e->type = lt;
                return e->type;
            }
            // Compound assignment: type-check as lhs = lhs op rhs.
            analyzeExpr(e->b);
            Tok bop = Tok::Plus;
            switch (e->op) {
                case Tok::PlusEq: bop = Tok::Plus; break;
                case Tok::MinusEq: bop = Tok::Minus; break;
                case Tok::StarEq: bop = Tok::Star; break;
                case Tok::SlashEq: bop = Tok::Slash; break;
                case Tok::PercentEq: bop = Tok::Percent; break;
                case Tok::AmpEq: bop = Tok::Amp; break;
                case Tok::PipeEq: bop = Tok::Pipe; break;
                case Tok::CaretEq: bop = Tok::Caret; break;
                case Tok::ShlEq: bop = Tok::Shl; break;
                case Tok::ShrEq: bop = Tok::Shr; break;
                default: break;
            }
            if (lt && lt->isPtr()) {
                if (bop != Tok::Plus && bop != Tok::Minus) {
                    diag_.error(e->loc, "invalid compound assignment on pointer");
                }
                if (e->b->isUntyped) coerce(e->b, types_.intType(16, true), false);
                else if (!e->b->type->isInt())
                    diag_.error(e->b->loc, "pointer arithmetic requires an integer");
                e->type = lt;
                return e->type;
            }
            if (!lt || !lt->isInt()) {
                diag_.error(e->loc, "invalid compound assignment target");
                analyzeExpr(e->b);
                e->type = lt ? lt : types_.intType(8, false);
                return e->type;
            }
            if (e->b->isUntyped) coerce(e->b, lt, false);
            else if (!e->b->type->isInt())
                diag_.error(e->b->loc, "invalid compound assignment operand");
            e->type = lt;
            return e->type;
        }

        case ExprKind::Call: {
            Type* ct = analyzeExpr(e->a);
            Symbol* fn = nullptr;
            if (e->a->kind == ExprKind::Ident && e->a->sym &&
                e->a->sym->kind == SymKind::Func)
                fn = e->a->sym;
            FuncSig* sig = nullptr;
            if (ct && ct->isFunc()) {
                sig = ct->fsig;
            } else if (ct && ct->isPtr() && ct->base && ct->base->isFunc()) {
                sig = ct->base->fsig;
            }
            if (!sig) {
                diag_.error(e->loc, "called object is not a function");
                for (Expr* a : e->args) analyzeExpr(a);
                e->type = types_.voidType();
                return e->type;
            }
            if (e->args.size() != sig->params.size()) {
                std::string what = (fn && fn->kind == SymKind::Func)
                                       ? ("function '" + fn->name + "'")
                                       : std::string("function pointer");
                diag_.error(e->loc, what + " expects " +
                                        std::to_string(sig->params.size()) +
                                        " arguments, got " +
                                        std::to_string(e->args.size()));
            }
            for (size_t i = 0; i < e->args.size(); ++i) {
                Type* want = (i < sig->params.size()) ? sig->params[i]
                                                      : types_.intType(8, false);
                analyzeAs(e->args[i], want);
            }
            if (currentFunc_ && fn && fn->kind == SymKind::Func &&
                !fn->isBuiltin) {
                callGraph_[currentFunc_].push_back(fn);
            }
            e->type = sig->ret;
            return e->type;
        }

        case ExprKind::Index: {
            Type* bt = analyzeExpr(e->a);
            analyzeExpr(e->b);
            Type* elem = nullptr;
            if (bt && bt->isArray()) elem = bt->base;
            else if (bt && bt->isPtr()) elem = bt->base;
            else {
                diag_.error(e->loc, "subscripted value is not an array or pointer");
                e->type = types_.intType(8, false);
                return e->type;
            }
            if (e->b->isUntyped) {
                Type* it = (e->b->constVal < 0) ? types_.intType(16, true)
                                                : types_.intType(16, false);
                coerce(e->b, it, false);
            } else if (!e->b->type || !e->b->type->isInt()) {
                diag_.error(e->b->loc, "array index must be an integer");
            }
            if (elem->isVoid()) {
                diag_.error(e->loc, "cannot index void*");
                elem = types_.intType(8, false);
            }
            e->type = elem;
            e->isLvalue = true;
            e->isConstObj = e->a->isConstObj;
            return e->type;
        }

        case ExprKind::Member: {
            Type* bt = analyzeExpr(e->a);
            Type* st = nullptr;
            if (e->op == Tok::Arrow) {
                if (!bt || !bt->isPtr()) {
                    diag_.error(e->loc, "operator -> requires a pointer to struct");
                    e->type = types_.intType(8, false);
                    return e->type;
                }
                st = bt->base;
            } else {
                if (bt && bt->isPtr()) {
                    st = bt->base;
                } else {
                    st = bt;
                }
            }
            if (!st || !st->isStruct()) {
                diag_.error(e->loc, "member access on a non-struct");
                e->type = types_.intType(8, false);
                return e->type;
            }
            if (!st->sdef || !st->sdef->complete) {
                diag_.error(e->loc, "member access on an incomplete struct");
                e->type = types_.intType(8, false);
                return e->type;
            }
            Field* found = nullptr;
            for (Field& f : st->sdef->fields) {
                if (f.name == e->str) { found = &f; break; }
            }
            if (!found) {
                diag_.error(e->loc, "struct '" + st->sdef->name +
                                        "' has no member '" + e->str + "'");
                e->type = types_.intType(8, false);
                return e->type;
            }
            e->field = found;
            e->type = found->type;
            e->isLvalue = (e->op == Tok::Arrow) ? true : e->a->isLvalue;
            e->isConstObj = (e->op == Tok::Arrow) ? false : e->a->isConstObj;
            return e->type;
        }

        case ExprKind::Cast: {
            Type* target = buildType(e->typeNode, nullptr, false);
            Type* src = analyzeExpr(e->a);
            if (target->isVoid()) {
                e->type = target;
                return e->type;
            }
            if (target->isArray() || target->isStruct() || target->isFunc()) {
                diag_.error(e->loc, "invalid cast target");
                e->type = src ? src : types_.intType(8, false);
                return e->type;
            }
            coerce(e->a, target, true);
            e->type = target;
            e->isConst = e->a->isConst;
            e->constVal = e->a->constVal;
            e->isAddrConst = e->a->isAddrConst;
            e->constLabel = e->a->constLabel;
            return e->type;
        }

        case ExprKind::SizeofExpr: {
            Type* t = analyzeExpr(e->a);
            if (!t) {
                diag_.error(e->loc, "sizeof cannot be applied to an untyped constant");
                e->type = types_.intType(16, false);
                e->isConst = true;
                e->constVal = 1;
                return e->type;
            }
            if (t->isVoid() || t->isFunc()) {
                diag_.error(e->loc, "sizeof applied to an incomplete type");
            }
            e->type = types_.intType(16, false);
            e->isConst = true;
            e->constVal = (int64_t)t->size();
            return e->type;
        }

        case ExprKind::SizeofType: {
            Type* t = buildType(e->typeNode, nullptr, false);
            if (t->isVoid() || t->isFunc() || isIncomplete(t)) {
                diag_.error(e->loc, "sizeof applied to an incomplete type");
            }
            e->type = types_.intType(16, false);
            e->isConst = true;
            e->constVal = (int64_t)t->size();
            return e->type;
        }

        case ExprKind::Cond: {
            analyzeCondition(e->a);
            Type* tb = analyzeExpr(e->b);
            Type* tc = analyzeExpr(e->c);
            Type* result = nullptr;
            if (e->b->isUntyped && e->c->isUntyped) {
                // A runtime ?: whose value is an untyped constant still
                // needs a concrete type; default both arms before taking
                // their common type.
                defaultUntyped(e->b);
                defaultUntyped(e->c);
                tb = e->b->type;
                tc = e->c->type;
                result = commonType(tb, tc, e->loc);
                coerce(e->b, result, false);
                coerce(e->c, result, false);
            } else if (e->b->isUntyped) {
                coerce(e->b, tc, false);
                result = tc;
            } else if (e->c->isUntyped) {
                coerce(e->c, tb, false);
                result = tb;
            } else if (tb->isInt() && tc->isInt()) {
                result = commonType(tb, tc, e->loc);
                coerce(e->b, result, false);
                coerce(e->c, result, false);
            } else if (tb->isPtr() && tc->isPtr()) {
                result = commonType(tb, tc, e->loc);
                coerce(e->b, result, false);
                coerce(e->c, result, false);
            } else {
                diag_.error(e->loc, "incompatible branches of ?:");
                result = tb ? tb : types_.intType(8, false);
            }
            e->type = result;
            if (result && e->a->isConst && e->b->isConst && e->c->isConst &&
                !e->a->isAddrConst) {
                Expr* chosen = e->a->constVal != 0 ? e->b : e->c;
                if (!chosen->isAddrConst) {
                    e->isConst = true;
                    e->constVal = normalize(chosen->constVal, result);
                }
            }
            return e->type;
        }

        case ExprKind::PostInc:
        case ExprKind::PostDec: {
            Type* t = analyzeExpr(e->a);
            if (!e->a->isLvalue) diag_.error(e->loc, "operand is not an lvalue");
            if (e->a->isConst || e->a->isConstObj)
                diag_.error(e->loc, "cannot modify a const object");
            if (!t || !(t->isInt() || t->isPtr())) {
                diag_.error(e->loc, "increment requires an integer or pointer");
                e->type = types_.intType(8, false);
                return e->type;
            }
            e->type = t;
            e->isLvalue = false;
            return e->type;
        }

        case ExprKind::InitList:
            diag_.error(e->loc, "initializer list is only allowed in a declaration");
            e->type = types_.intType(8, false);
            return e->type;
    }
    return types_.voidType();
}

// ---------------------------------------------------------------- constants

bool Sema::tryConstInt(Expr* e, int64_t& out) {
    if (!e) return false;
    if (e->isConst && !e->isAddrConst) { out = e->constVal; return true; }
    switch (e->kind) {
        case ExprKind::Int:
            out = e->ival;
            return true;
        case ExprKind::Ident: {
            Symbol* s = lookup(e->str);
            if (s && s->constKnown && !s->isAddrConst) { out = s->constVal; return true; }
            return false;
        }
        case ExprKind::Unary: {
            int64_t v;
            if (!tryConstInt(e->a, v)) return false;
            switch (e->op) {
                case Tok::Plus: out = v; return true;
                case Tok::Minus: out = -v; return true;
                case Tok::Tilde: out = ~v; return true;
                case Tok::Bang: out = (v == 0) ? 1 : 0; return true;
                default: return false;
            }
        }
        case ExprKind::Binary: {
            int64_t a, b;
            if (!tryConstInt(e->a, a) || !tryConstInt(e->b, b)) return false;
            if (e->op == Tok::AmpAmp) { out = (a != 0 && b != 0); return true; }
            if (e->op == Tok::PipePipe) { out = (a != 0 || b != 0); return true; }
            bool ok = true;
            Type* et = (a < 0 || b < 0) ? types_.intType(16, true)
                                        : types_.intType(16, false);
            out = evalBinaryOp(e->op, a, b, et, ok);
            return ok;
        }
        case ExprKind::Cast: {
            int64_t v;
            if (!tryConstInt(e->a, v)) return false;
            Type* t = buildType(e->typeNode, nullptr, false);
            if (t->isInt() || t->isPtr()) {
                out = normalize(v, t);
                return true;
            }
            return false;
        }
        case ExprKind::Cond: {
            int64_t c;
            if (!tryConstInt(e->a, c)) return false;
            return tryConstInt(c ? e->b : e->c, out);
        }
        case ExprKind::SizeofType: {
            Type* t = buildType(e->typeNode, nullptr, false);
            out = (int64_t)t->size();
            return true;
        }
        case ExprKind::SizeofExpr: {
            Type* t = analyzeExpr(e->a);
            if (!t) return false;
            out = (int64_t)t->size();
            return true;
        }
        default:
            return false;
    }
}

Sema::ConstVal Sema::evalConst(Expr* e) {
    ConstVal cv;
    if (!e) return cv;
    if (e->isAddrConst) {
        cv.isAddr = true;
        cv.label = e->constLabel;
        cv.val = e->constVal;
        return cv;
    }
    if (e->isConst) {
        cv.val = e->constVal;
        return cv;
    }
    if (e->kind == ExprKind::String && e->stringId >= 0) {
        cv.isAddr = true;
        cv.label = strings_[e->stringId].label;
        cv.val = 0;
        return cv;
    }
    diag_.error(e->loc, "initializer is not a constant expression");
    return cv;
}

void Sema::writeScalar(Object* obj, size_t offset, Type* type, Expr* init) {
    analyzeAs(init, type);
    ConstVal cv = evalConst(init);
    size_t sz = type->size();
    if (sz == 1) {
        if (cv.isAddr) {
            diag_.error(init->loc, "address does not fit in an 8-bit object");
            return;
        }
        int64_t v = normalize(cv.val, type);
        if (offset < obj->bytes.size()) obj->bytes[offset] = (uint8_t)(v & 0xFF);
    } else if (sz == 2) {
        if (cv.isAddr) {
            obj->relocs.push_back({offset, cv.label, cv.val});
        } else {
            int64_t v = normalize(cv.val, type);
            if (offset + 1 < obj->bytes.size()) {
                obj->bytes[offset] = (uint8_t)(v & 0xFF);
                obj->bytes[offset + 1] = (uint8_t)((v >> 8) & 0xFF);
            }
        }
    } else {
        diag_.error(init->loc, "unsupported scalar size");
    }
}

void Sema::initObject(Type* type, Expr* init, Object* obj, size_t offset) {
    if (!init || !obj) return;
    if (type->isArray()) {
        Type* elem = type->base;
        if (init->kind == ExprKind::String && elem->isInt() && elem->bits == 8) {
            analyzeExpr(init);
            const std::vector<uint8_t>& bytes = strings_[init->stringId].bytes;
            if (bytes.size() > type->arrayLen) {
                diag_.error(init->loc, "string literal is too long for array");
            } else {
                for (size_t i = 0; i < bytes.size(); ++i) {
                    if (offset + i < obj->bytes.size())
                        obj->bytes[offset + i] = bytes[i];
                }
            }
            return;
        }
        if (init->kind != ExprKind::InitList) {
            diag_.error(init->loc, "array initializer must be a brace list or string");
            return;
        }
        if (init->args.size() > type->arrayLen) {
            diag_.error(init->loc, "too many elements in array initializer");
        }
        size_t n = std::min(init->args.size(), type->arrayLen);
        size_t es = elem->size();
        for (size_t i = 0; i < n; ++i) {
            initObject(elem, init->args[i], obj, offset + i * es);
        }
        return;
    }
    if (type->isStruct()) {
        if (init->kind != ExprKind::InitList) {
            diag_.error(init->loc, "struct initializer must be a brace list");
            return;
        }
        if (!type->sdef || !type->sdef->complete) {
            diag_.error(init->loc, "initializer for incomplete struct");
            return;
        }
        if (init->args.size() > type->sdef->fields.size()) {
            diag_.error(init->loc, "too many elements in struct initializer");
        }
        size_t n = std::min(init->args.size(), type->sdef->fields.size());
        for (size_t i = 0; i < n; ++i) {
            const Field& f = type->sdef->fields[i];
            initObject(f.type, init->args[i], obj, offset + f.offset);
        }
        return;
    }
    if (init->kind == ExprKind::InitList) {
        if (init->args.empty()) return;
        if (init->args.size() == 1) {
            initObject(type, init->args[0], obj, offset);
        } else {
            diag_.error(init->loc, "too many elements in scalar initializer");
        }
        return;
    }
    writeScalar(obj, offset, type, init);
}

// ---------------------------------------------------------------- recursion

void Sema::dfsRec(Symbol* f, std::unordered_map<Symbol*, int>& state,
                  std::vector<Symbol*>& stack) {
    state[f] = 1;
    stack.push_back(f);
    for (Symbol* g : callGraph_[f]) {
        if (!g) continue;
        if (state[g] == 1) {
            // Found a cycle. Warn once per function on the stack.
            bool inCycle = false;
            std::vector<Symbol*> cycle;
            for (Symbol* s : stack) {
                if (s == g) inCycle = true;
                if (inCycle) cycle.push_back(s);
            }
            for (Symbol* s : cycle) {
                if (s->defined) {
                    diag_.warning(s->loc, "function '" + s->name +
                                              "' participates in a call cycle; "
                                              "parameters and locals are static");
                }
            }
        } else if (state[g] == 0) {
            dfsRec(g, state, stack);
        }
    }
    stack.pop_back();
    state[f] = 2;
}

void Sema::checkRecursion() {
    if (!opts_.warnRecursion) return;
    std::unordered_map<Symbol*, int> state;
    std::vector<Symbol*> stack;
    for (auto& p : globals_) {
        Symbol* s = p.second;
        if (s->kind == SymKind::Func && state[s] == 0) {
            dfsRec(s, state, stack);
        }
    }
}

bool Sema::run(const std::vector<TopDecl*>& tops) {
    collect(tops);
    // Compiler intrinsics look like normal function calls in C8, but CodeGen
    // lowers them to inline IR/platform instructions.  A user definition of
    // the same name (if present) keeps precedence.
    auto addBuiltin = [&](const std::string& name, Type* ret,
                          std::vector<Type*> params) {
        if (globals_.count(name)) return;
        Type* fnType = types_.funcType(ret, params);
        Symbol* bi = newSymbol(name, SymKind::Func, fnType, {});
        bi->sig = fnType->fsig;
        bi->isBuiltin = true;
        globals_[name] = bi;
    };
    {
        Type* voidType = types_.voidType();
        Type* byteType = types_.intType(8, false);
        Type* wordType = types_.intType(16, false);
        Type* voidPtr = types_.ptrTo(voidType);
        addBuiltin("c8_memcpy", voidType,
                   {voidPtr, voidPtr, wordType});
        addBuiltin("c8_di", voidType, {});
        addBuiltin("c8_ei", voidType, {});
        addBuiltin("c8_halt", voidType, {});
        addBuiltin("c8_out8", voidType, {wordType, byteType});
        addBuiltin("c8_in8", byteType, {wordType});
    }
    analyzeBodies(tops);
    if (!main_) {
        diag_.error({}, "no 'main' function found");
    } else if (!main_->defined) {
        diag_.error(main_->loc, "'main' is declared but not defined");
    } else if (!main_->sig->params.empty()) {
        diag_.error(main_->loc, "'main' must not take parameters");
    }
    checkRecursion();
    return diag_.errors() == 0;
}

std::unordered_set<Symbol*> Sema::reachableFunctions() const {
    std::unordered_set<Symbol*> seen;
    if (!main_) return seen;
    std::vector<Symbol*> work;
    auto addWork = [&](Symbol* f) {
        if (f && seen.insert(f).second) work.push_back(f);
    };
    addWork(main_);
    // Function addresses stored in data (global function-pointer
    // initializers) keep their targets reachable too.
    for (const auto& obj : objects_) {
        for (const auto& rel : obj->relocs) {
            for (const auto& kv : globals_) {
                Symbol* sym = kv.second;
                if (sym && sym->kind == SymKind::Func &&
                    sym->label == rel.label)
                    addWork(sym);
            }
        }
    }
    while (!work.empty()) {
        Symbol* fn = work.back();
        work.pop_back();
        auto it = callGraph_.find(fn);
        if (it == callGraph_.end()) continue;
        for (Symbol* callee : it->second) addWork(callee);
    }
    return seen;
}

} // namespace c8
