#include "backend/hot_reload.h"

#include "ir/ir_optimizer.h"

#include <algorithm>

namespace azora {
namespace {

template <typename T, typename Equal>
bool same(const std::vector<T>& a, const std::vector<T>& b, Equal equal) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), equal);
}

bool parameter(const IrParam& a, const IrParam& b) {
    return a.first == b.first && irSameStorage(a.second, b.second);
}

bool signature(const IrFunction& a, const IrFunction& b) {
    return same(a.params, b.params, parameter) && irSameStorage(a.returnType, b.returnType) &&
           a.refParams == b.refParams && a.shownParams == b.shownParams && a.exclusiveParams == b.exclusiveParams &&
           a.placeParams == b.placeParams && a.variadicParam == b.variadicParam && a.isTask == b.isTask &&
           a.isReactive == b.isReactive && a.isFailable == b.isFailable && a.isUnsafe == b.isUnsafe &&
           a.isLibrary == b.isLibrary && a.isCopied == b.isCopied && a.isPrecompiled == b.isPrecompiled &&
           a.fillsFirst == b.fillsFirst && a.lendsResult == b.lendsResult && a.heldParams == b.heldParams &&
           a.resultParam == b.resultParam;
}

bool layout(const IrTopLevelStruct& a, const IrTopLevelStruct& b) {
    return a.name == b.name && a.namespace_ == b.namespace_ && a.isUnion == b.isUnion &&
           a.typeParams == b.typeParams && a.typeParamSlots == b.typeParamSlots &&
           same(a.fields, b.fields, [](const IrField& x, const IrField& y) {
               return x.name == y.name && x.mutable_ == y.mutable_ && x.ownsValue == y.ownsValue &&
                      irSameStorage(x.type, y.type) && irSameStorage(x.ownershipType, y.ownershipType);
           });
}

bool variant(const IrVariantShape& a, const IrVariantShape& b) {
    return a.name == b.name && a.typeParams == b.typeParams && a.error == b.error &&
           same(a.cases, b.cases, [](const IrVariantCase& x, const IrVariantCase& y) {
               return x.name == y.name && same(x.payloads, y.payloads, [](const IrVariantPayload& p, const IrVariantPayload& q) {
                   return p.borrowed == q.borrowed && irSameStorage(p.type, q.type) && irSameStorage(p.cell, q.cell);
               });
           });
}

bool spec(const IrSpecTable& a, const IrSpecTable& b) {
    return a.specName == b.specName && same(a.methods, b.methods, [](const IrSpecMethod& x, const IrSpecMethod& y) {
        return x.name == y.name && same(x.paramTypes, y.paramTypes, irSameStorage) &&
               irSameStorage(x.returnType, y.returnType) && x.placeParams == y.placeParams &&
               x.lendsResult == y.lendsResult && x.changesValue == y.changesValue && x.isFailable == y.isFailable;
    }) && same(a.impls, b.impls, [](const IrSpecImpl& x, const IrSpecImpl& y) {
        return x.typeName == y.typeName && x.methodFuncs == y.methodFuncs;
    });
}

// A cell is keyed by owner and lowered name, in a separate store per lifetime.
// Initializers are code: an existing cell must not be initialized again.
struct Slot {
    std::string name;
    IrType type;
    ReactiveLifetime lifetime;
    IrStmtKind binding;
    bool writable;
};
struct State {
    std::vector<Slot> slots;
    std::vector<std::pair<int32_t, IrExpr>> edges;
};

State stateOf(const IrFunction& function) {
    State state;
    IrOptimizer walk;
    walk.statementSink = [&](const IrStmt& stmt) {
        auto slot = [&](const auto& decl, bool writable) {
            if (decl.reactiveLifetime) state.slots.push_back({decl.name, decl.type, *decl.reactiveLifetime, stmt.kind(), writable});
        };
        if (auto* v = as<IrStmtVarDecl>(stmt)) slot(*v, v->valueMutable);
        if (auto* v = as<IrStmtLetDecl>(stmt)) slot(*v, false);
        if (auto* v = as<IrStmtFinDecl>(stmt)) slot(*v, false);
        if (auto* e = as<IrStmtEffect>(stmt); e && e->condition) state.edges.emplace_back(e->id, e->condition);
    };
    walk.referencedNames(function.body);
    return state;
}

bool compatible(const State& a, const State& b) {
    return same(a.slots, b.slots, [](const Slot& x, const Slot& y) {
        return x.name == y.name && x.binding == y.binding && x.writable == y.writable &&
               x.lifetime == y.lifetime && irSameStorage(x.type, y.type);
    }) && same(a.edges, b.edges, [](const auto& x, const auto& y) {
        return x.first == y.first && irExprEquals(x.second, y.second);
    });
}

std::optional<std::string> restartReason(const IrProgram& before, const IrProgram& after) {
    if (before.moduleName != after.moduleName) return "module changed";
    if (!same(before.specTables, after.specTables, spec)) return "spec dispatch changed";
    if (!same(before.variants, after.variants, variant)) return "variant layout changed";
    if (before.ownsTuples != after.ownsTuples || before.ownedSlots != after.ownedSlots ||
        !same(before.described, after.described, [](const auto& x, const auto& y) {
            return x.first == y.first && irSameStorage(x.second, y.second);
        })) return "ownership descriptors changed";

    // Keep even generated items in order. Their positions can determine
    // initialization order, dispatch slots and erased type identities.
    if (before.items.size() != after.items.size()) return "set of declarations changed";
    for (size_t i = 0; i < before.items.size(); ++i) {
        const auto& a = before.items[i];
        const auto& b = after.items[i];
        if (a.kind() != b.kind()) return "declaration order changed";
        switch (a.kind()) {
            case IrTopLevelKind::Func: {
                const auto& x = cast<IrTopLevelFunc>(a).function;
                const auto& y = cast<IrTopLevelFunc>(b).function;
                if (x.name != y.name || !signature(x, y)) return "signature or identity of '" + x.name + "' changed";
                bool unchanged = same(x.body, y.body, irStmtEquals);
                if (!unchanged && x.name == "main") return "entry body changed";
                // IR expression equality is nominal. Always check the full
                // storage types of cells, even when their IR looks unchanged.
                if (unchanged && !x.isReactive) break;
                if (!compatible(stateOf(x), stateOf(y))) return "reactive state of '" + x.name + "' changed";
                break;
            }
            case IrTopLevelKind::Struct:
                if (!layout(cast<IrTopLevelStruct>(a), cast<IrTopLevelStruct>(b)))
                    return "layout of '" + cast<IrTopLevelStruct>(a).name + "' changed";
                break;
            case IrTopLevelKind::Global: {
                const auto& x = cast<IrTopLevelGlobal>(a);
                const auto& y = cast<IrTopLevelGlobal>(b);
                if (x.exportName != y.exportName || !irStmtEquals(x.stmt, y.stmt)) return "global declaration or initializer changed";
                break;
            }
            case IrTopLevelKind::Enum: {
                const auto& x = cast<IrTopLevelEnum>(a);
                const auto& y = cast<IrTopLevelEnum>(b);
                if (x.name != y.name || x.variants != y.variants) return "enum '" + x.name + "' changed";
                break;
            }
            case IrTopLevelKind::Extern: {
                const auto& x = cast<IrTopLevelExtern>(a);
                const auto& y = cast<IrTopLevelExtern>(b);
                if (x.name != y.name || x.foreign != y.foreign || x.refParams != y.refParams ||
                    !same(x.params, y.params, parameter) || !irSameStorage(x.returnType, y.returnType))
                    return "external signature changed";
                break;
            }
            case IrTopLevelKind::Test: return "test blocks require a fresh run";
            case IrTopLevelKind::None: return "unknown declaration";
        }
    }
    return std::nullopt;
}

}  // namespace

std::optional<std::string> HotReload::check(const IrProgram& initial, const IrProgram& next, bool declarationsMatch) {
    if (auto reason = restartReason(initial, next)) return reason;
    // Some spec members, defaults and unused declarations leave no IR.
    if (!declarationsMatch) return "source declarations outside function bodies changed";
    return std::nullopt;
}

std::optional<std::string> HotReload::replace(Program candidate, bool declarationsMatch) {
    if (auto reason = check(*initial, *candidate, declarationsMatch)) return reason;
    decltype(functions) next;
    for (auto* function : candidate->functions()) next[function->name] = function;
    std::lock_guard hold(lock);
    functions.swap(next);
    current.swap(candidate);
    return std::nullopt;
}

const IrFunction& HotReload::resolve(const IrFunction& original, Program& owner) const {
    std::lock_guard hold(lock);
    if (!current) return original;
    owner = current;
    return *functions.at(original.name);
}

}  // namespace azora
