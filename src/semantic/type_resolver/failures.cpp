// TypeResolver: what `T ?! E` promises. A signature says every error set its function may fail with, so whoever calls it
// knows what to handle.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/text.h"
#include "frontend/operators.h"

namespace azora {

namespace {

const std::vector<std::string>* failuresIn(const TypeRef& returned) {
    const TypeRefFailable* failable = returned ? as<TypeRefFailable>(returned) : nullptr;
    return failable ? &failable->errSets : nullptr;
}

}  // namespace

std::string TypeResolver::setName(const std::string& set) {
    size_t at = set.rfind("__");
    return at == std::string::npos ? set : set.substr(at + 2);
}

std::string TypeResolver::declaredFailText() const {
    std::vector<std::string> names;
    for (const std::string& set : *declaredFailSets) names.push_back(setName(set));
    return names.size() == 1 ? "!" + names[0] : "![" + join(names, ", ") + "]";
}

void TypeResolver::checkFailsAsPromised(const TopLevelImpl& item, const FuncDecl& method) {
    const std::vector<std::string>* sets = failuresIn(method.returnType.ref);
    // An operator of some types can fail where the others cannot: a whole number's division, an index out of range.
    if (!sets || !item.traitName || Operators::isMember(method.name)) return;
    const SpecMethodSig* promised = table.lookupSpecMethod(*item.traitName, method.name);
    if (!promised) return;
    const SpecSymbol* spec = table.lookupSpec(*item.traitName);
    TypeRef returned = promised->returnTypeRef;
    if (returned && spec->typeParams.size() == item.traitArgs.size()) {
        Bindings bindings;
        for (size_t i = 0; i < spec->typeParams.size(); i++) bindings.set(spec->typeParams[i], {item.traitArgs[i]});
        returned = substituteTypeParams(returned, bindings);
    }
    const std::vector<std::string>* allowed = failuresIn(returned);
    std::vector<std::string> said;
    if (allowed) {
        for (const std::string& set : *allowed) said.push_back("'" + setName(set) + "'");
    }
    for (const std::string& set : *sets) {
        if (allowed && contains(*allowed, set)) continue;
        errors.push_back("line " + str(method.line) + ": '" + method.name + "' may fail with '" + setName(set) + "', and '" + setName(*item.traitName) +
                         "' says it " +
                         (allowed ? "fails with " + join(said, " or ") + " - fail with that, or handle the failure in it"
                                  : std::string("cannot fail - handle the failure in it")));
        return;
    }
}

TypeRef TypeResolver::failableResult(const Expr& value) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return failableResult(grouping->expr);
    if (const ExprMember* property = as<ExprMember>(value)) return memberReturnRef(property->target, property->name, {});
    return callResultRef(value);
}

void TypeResolver::checkPassesOn(const ExprTryPropagate& attempt) {
    if (failures == Failures::HANDLED) return;
    TypeRef result = failableResult(attempt.expr);
    const std::vector<std::string>* sets = failuresIn(result);
    if (!sets) return;
    for (const std::string& set : *sets) {
        // One a type parameter stands for is known where the function is called.
        if (!table.lookupFail(set)) continue;
        std::string name = setName(set);
        if (failures == Failures::LOST) {
            errors.push_back("line " + str(attempt.line) + ": this may fail with '" + name +
                             "', and a closure cannot pass a failure on - handle it with 'catch'");
            return;
        }
        if (declaredFailSets && contains(*declaredFailSets, set)) continue;
        std::string says = declaredFailSets ? "the function declares '" + declaredFailText() + "' - add '" + name + "' to it"
                                            : "the function does not say it can fail - write '?! " + name + "' after what it returns";
        errors.push_back("line " + str(attempt.line) + ": this may fail with '" + name + "', and " + says + ", or handle the failure with 'catch'");
        return;
    }
}

void TypeResolver::withFailures(Failures where, const std::function<void()>& resolve) {
    Failures saved = std::exchange(failures, where);
    resolve();
    failures = saved;
}

}  // namespace azora
