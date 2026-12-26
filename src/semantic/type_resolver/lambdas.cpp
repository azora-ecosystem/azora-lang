// TypeResolver: : resolveExprInner's
// `is Expr.Lambda` branch - receivers, captures, implicit `it`, the body with
// its return types collected, and the callable type the lambda gets.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"

#include <algorithm>

namespace azora {

namespace {

/**
 * The indices of the items sharing the first key (by first occurrence) that
 * occurs more than once, or none.
 */
template <class T, class Same>
std::vector<size_t> firstRepeated(const std::vector<T>& items, Same same) {
    for (size_t i = 0; i < items.size(); i++) {
        bool seenBefore = false;
        for (size_t j = 0; j < i && !seenBefore; j++) seenBefore = same(items[j], items[i]);
        if (seenBefore) continue;
        std::vector<size_t> group;
        for (size_t j = i; j < items.size(); j++) {
            if (same(items[i], items[j])) group.push_back(j);
        }
        if (group.size() > 1) return group;
    }
    return {};
}

}  // namespace

IrType TypeResolver::resolveLambda(const ExprLambda& expr) {
    OrderedSet<std::string> savedLambdaTypeParams = currentFuncTypeParams;
    for (const std::string& p : expr.typeParams) currentFuncTypeParams.add(p);
    // Infer the implicit `it` parameter's type from context when available.
    std::optional<std::vector<IrType>> expectedParams = expectedLambdaParamTypes;
    std::optional<std::vector<IrType>> expectedReceivers = expectedLambdaReceiverTypes;
    IrType expectedCallable = expectedLambdaCallable;
    const std::vector<Param>& bracketReceivers = expr.receivers;
    const std::vector<Capture>& bracketCaptures = expr.captures;
    const std::vector<CaptureExclusion>& exclusions = expr.captureExclusions;
    std::vector<size_t> duplicateReceiver = firstRepeated(bracketReceivers, [](const Param& a, const Param& b) { return a.name == b.name; });
    if (!duplicateReceiver.empty()) {
        errors.push_back("line " + str(expr.line) + ": duplicate lambda receiver '" + bracketReceivers[duplicateReceiver[0]].name + "'");
    }
    std::vector<size_t> duplicateCaptureName = firstRepeated(bracketCaptures, [](const Capture& a, const Capture& b) { return a.name == b.name; });
    if (!duplicateCaptureName.empty()) {
        errors.push_back("line " + str(expr.line) + ": duplicate lambda capture name '" + bracketCaptures[duplicateCaptureName[0]].name + "'");
    }
    std::vector<size_t> duplicateCaptureSource =
        firstRepeated(bracketCaptures, [](const Capture& a, const Capture& b) { return a.source == b.source; });
    if (!duplicateCaptureSource.empty()) {
        errors.push_back("line " + str(expr.line) + ": binding '" + bracketCaptures[duplicateCaptureSource[0]].source + "' is captured more than once");
    }
    OrderedSet<std::string> receiverNames;
    for (const Param& receiver : bracketReceivers) receiverNames.add(receiver.name);
    for (const Capture& capture : bracketCaptures) {
        if (receiverNames.contains(capture.name)) {
            errors.push_back("line " + str(capture.line) + ": '" + capture.name + "' cannot be both a receiver and a capture");
            break;
        }
    }
    std::vector<size_t> duplicateExclusion =
        firstRepeated(exclusions, [](const CaptureExclusion& a, const CaptureExclusion& b) { return a.source == b.source; });
    if (!duplicateExclusion.empty()) {
        errors.push_back("line " + str(exclusions[duplicateExclusion[1]].line) + ": '" + exclusions[duplicateExclusion[0]].source +
                         "' is excluded more than once");
    }
    for (const CaptureExclusion& exclusion : exclusions) {
        if (receiverNames.contains(exclusion.source)) {
            errors.push_back("line " + str(exclusion.line) + ": '" + exclusion.source + "' cannot be both a receiver name and a capture exclusion");
            break;
        }
    }
    for (const CaptureExclusion& exclusion : exclusions) {
        std::optional<int32_t> scope = table.variableScopeIndex(exclusion.source);
        if (!scope || *scope == 0) {
            errors.push_back("line " + str(exclusion.line) + ": 'without " + exclusion.source +
                             "' must name a local binding in the scope around this lambda");
        }
    }
    TypeRef anyRef = make(arena, TypeRefNamed{"Any"});
    std::vector<IrType> paramTypes;
    for (size_t i = 0; i < expr.params.size(); i++) {
        IrType expected = expectedParams && i < expectedParams->size() ? (*expectedParams)[i] : IrType{};
        paramTypes.push_back(sameTypeRef(expr.params[i].type, anyRef) && expected ? expected : resolveDeclaredType(expr.params[i].type));
    }
    std::vector<IrType> declaredReceivers;
    for (size_t i = 0; i < bracketReceivers.size(); i++) {
        IrType expected = expectedReceivers && i < expectedReceivers->size() ? (*expectedReceivers)[i] : IrType{};
        declaredReceivers.push_back(sameTypeRef(bracketReceivers[i].type, anyRef) && expected ? expected
                                                                                              : resolveDeclaredType(bracketReceivers[i].type));
    }
    // `sequence { yield(1) }` - a lambda passed where contextual receivers are
    // expected inherits them even though it names none. The body cannot refer
    // to them by name, but a call inside it can take them as its own contextual
    // receivers, which is what the builder APIs rely on.
    bool inheritsReceivers = bracketReceivers.empty() && expectedReceivers && !expectedReceivers->empty();
    std::vector<IrType> receiverTypes = inheritsReceivers ? *expectedReceivers : declaredReceivers;
    std::vector<size_t> repeatedReceiver = firstRepeated(receiverTypes, [](const IrType& a, const IrType& b) { return irEquals(a, b); });
    if (!repeatedReceiver.empty()) {
        errors.push_back("line " + str(expr.line) + ": contextual receiver type '" + toString(receiverTypes[repeatedReceiver[0]]) +
                         "' occurs more than once; wrap each role in a distinct nominal type or make one an ordinary parameter");
    }
    // `{ body }` with no parameter list carries the parser's implicit `it`.
    // Where the expected callable takes no parameters there is nothing for `it`
    // to stand for, so it is dropped rather than reported as an arity mismatch
    // against a lambda the author never gave parameters to.
    bool implicitItOnly = expr.params.size() == 1 && expr.params[0].name == "it" && sameTypeRef(expr.params[0].type, anyRef);
    bool dropsImplicitIt = implicitItOnly && expectedParams && expectedParams->empty();
    // A bare `{ body }` that never reads `it` declares no parameters. If the
    // expected callable takes some, they are its parameters - the body simply
    // ignores them - so they are supplied here rather than reported as an
    // arity mismatch against a list the author never wrote. `it` is the name
    // when there is exactly one, so a body that does read `it` has already been
    // given it by the parser.
    std::vector<Param> suppliedParams;
    if (!expr.paramsWritten && expr.params.empty() && expectedParams && !expectedParams->empty()) {
        for (size_t i = 0; i < expectedParams->size(); i++) {
            Param supplied;
            supplied.name = expectedParams->size() == 1 ? std::string("it") : "__arg" + str((long long)i);
            TypeRefNamed any;
            any.name = "Any";
            any.synthesized = true;
            supplied.type = make(arena, std::move(any));
            suppliedParams.push_back(std::move(supplied));
        }
    }
    std::vector<Param> effectiveParams;
    std::vector<IrType> effectiveParamTypes;
    if (dropsImplicitIt) {
        // neither
    } else if (!suppliedParams.empty()) {
        effectiveParams = suppliedParams;
        effectiveParamTypes = *expectedParams;
    } else {
        effectiveParams = expr.params;
        effectiveParamTypes = paramTypes;
    }
    // Only the outer call seeds these; nested lambdas resolve on their own.
    expectedLambdaParamTypes = std::nullopt;
    expectedLambdaReceiverTypes = std::nullopt;
    expectedLambdaCallable = IrType{};
    // Each capture is resolved against the scope around the lambda, then bound
    // inside it under the name the body uses - the alias where one was
    // written, the source name otherwise.
    std::vector<IrType> captureTypes;
    for (const Capture& capture : bracketCaptures) {
        const VariableSymbol* outer = table.lookupVariable(capture.source);
        if (!outer) {
            errors.push_back("line " + str(capture.line) + ": cannot capture '" + capture.source +
                             "' - no such binding in the scope around this lambda");
        }
        if (outer) checkCaptureMode(capture, outer->type);
        captureTypes.push_back(outer ? outer->type : IrTypes::any());
    }
    table.pushScope();
    // The index of the scope just pushed - the lambda's own bindings live here,
    // and anything below it belongs to the scope around the lambda.
    int32_t captureFloor = table.scopeDepth() - 1;
    for (size_t i = 0; i < bracketCaptures.size(); i++) {
        const Capture& capture = bracketCaptures[i];
        const VariableSymbol* outer = table.lookupVariable(capture.source);
        if (outer) {
            defineCapture(capture, *outer);
        } else {
            VariableSymbol symbol;
            symbol.name = capture.name;
            symbol.type = captureTypes[i];
            table.defineVariable(std::move(symbol));
        }
    }
    const IrTypeFunction* expectedFunction = irAs<IrTypeFunction>(expectedCallable);
    // What the caller only lends stays the caller's, as it does for a named function's borrowed parameter. The position
    // says so for a parameter written without `&` or `!` too: its name is the lambda's to choose, whose it is is not.
    OrderedSet<int32_t> exclusive;
    OrderedSet<int32_t> shared;
    OrderedSet<std::string> lent;
    OrderedSet<std::string> savedBorrowed = borrowedNames;
    OrderedSet<std::string> savedShared = sharedBorrowedNames;
    auto bindParameter = [&](const Param& param, size_t index, size_t expectedIndex) {
        // It hides what the code around the lambda calls so.
        borrowedNames.remove(param.name);
        sharedBorrowedNames.remove(param.name);
        const TypeRefReference* written = as<TypeRefReference>(param.type);
        bool changed = param.modifier == ParamModifier::EXCLUSIVE || (written && written->kind == RefKind::MUTABLE);
        bool shown = isSharedBorrow(param);
        if (!changed && !shown && expectedFunction) {
            changed = expectedFunction->exclusive.contains((int32_t)expectedIndex);
            shown = expectedFunction->shared.contains((int32_t)expectedIndex);
        }
        if (changed) exclusive.add((int32_t)index);
        if (shown) shared.add((int32_t)index);
        if (changed || shown) lent.add(param.name), borrowedNames.add(param.name);
        if (shown) sharedBorrowedNames.add(param.name);
    };
    for (size_t i = 0; i < effectiveParams.size(); i++) bindParameter(effectiveParams[i], i, i);
    for (size_t i = 0; i < receiverTypes.size(); i++) {
        Param inherited;
        inherited.name = receiverTypes.size() == 1 ? std::string("self") : lambdaReceiverName(expr.line, expr.column, (int32_t)i);
        bindParameter(inheritsReceivers ? inherited : azora::at(bracketReceivers, (int64_t)i), effectiveParams.size() + i,
                      (expectedFunction ? expectedFunction->params.size() : 0) + i);
    }
    for (size_t i = 0; i < effectiveParams.size(); i++) {
        VariableSymbol symbol;
        symbol.name = effectiveParams[i].name;
        symbol.type = azora::at(effectiveParamTypes, (int64_t)i);
        symbol.sharedBorrow = shared.contains((int32_t)i);
        symbol.mutable_ = !symbol.sharedBorrow;
        table.defineVariable(std::move(symbol));
        if (!lent.contains(effectiveParams[i].name)) rememberGiven(SymbolTable::lambdaOwner(expr.site), effectiveParams[i].name);
    }
    for (size_t i = 0; i < bracketReceivers.size(); i++) {
        VariableSymbol symbol;
        symbol.name = bracketReceivers[i].name;
        symbol.sharedBorrow = shared.contains((int32_t)(effectiveParams.size() + i));
        symbol.type = azora::at(receiverTypes, (int64_t)i);
        symbol.mutable_ = false;
        table.defineVariable(std::move(symbol));
        if (!lent.contains(bracketReceivers[i].name)) rememberGiven(SymbolTable::lambdaOwner(expr.site), bracketReceivers[i].name);
    }
    if (inheritsReceivers) {
        for (size_t i = 0; i < receiverTypes.size(); i++) {
            VariableSymbol symbol;
            symbol.name = receiverTypes.size() == 1 ? std::string("self") : lambdaReceiverName(expr.line, expr.column, (int32_t)i);
            symbol.type = receiverTypes[i];
            symbol.sharedBorrow = shared.contains((int32_t)(effectiveParams.size() + i));
            symbol.mutable_ = false;
            std::string name = symbol.name;
            table.defineVariable(std::move(symbol));
            if (!lent.contains(name)) rememberGiven(SymbolTable::lambdaOwner(expr.site), name);
        }
        if (receiverTypes.size() > 1) {
            VariableSymbol self;
            self.name = "self";
            self.type = make(arena, IrTypeTuple{receiverTypes});
            self.mutable_ = false;
            table.defineVariable(std::move(self));
        }
    }
    rememberLentParameters(lent, effectiveParams);
    // Resolve the body with locals in scope, capturing return-value types to infer retType.
    std::optional<std::vector<IrType>> savedReturns = std::move(lambdaReturnTypes);
    lambdaReturnTypes = std::vector<IrType>{};
    // A lambda's receivers are in scope for its body the same way `with` makes
    // a value's extensions callable bare, so `[sk: Sink!]{ push(1) }` and an
    // inherited receiver both reach `push` without naming it.
    std::vector<std::pair<Expr, IrType>> bodyContexts;
    for (size_t i = 0; i < receiverTypes.size(); i++) {
        Expr ref = inheritsReceivers ? lambdaReceiverRef(expr, (int32_t)i, (int32_t)receiverTypes.size())
                                     : Expr(make(arena, ExprIdentifier{azora::at(bracketReceivers, (int64_t)i).name, expr.line, expr.column}));
        bodyContexts.emplace_back(ref, receiverTypes[i]);
    }
    bool hasBodyContexts = !bodyContexts.empty();
    if (hasBodyContexts) contextualValues.push_back(ContextFrame{bodyContexts, true});
    LambdaFrame lambdaFrame;
    lambdaFrame.floor = captureFloor;
    // A block passed to an `inline` callable is not a closure: it is
    // substituted where it was written, so it reaches the scope around it the
    // way a loop body does and needs no capture list to say so.
    lambdaFrame.defaultMode = expr.captureDefault ? expr.captureDefault : inlineCallableDefault;
    for (const CaptureExclusion& exclusion : exclusions) lambdaFrame.excluded.set(exclusion.source, exclusion);
    lambdaFrames.push_back(std::move(lambdaFrame));
    bool savedReactive = reactiveContext;
    CallableKind contextualKind = expr.kind;
    if (expr.kind == CallableKind::FUNC && expectedFunction &&
        (expectedFunction->kind == CallableKind::REACT || expectedFunction->kind == CallableKind::REACT_TASK)) {
        contextualKind = CallableKind::REACT;
    }
    // A block given to an `inline` callable runs where it is written, as a loop's body does: reactive where that is.
    bool inPlace = savedReactive && expectedFunction && expectedFunction->isInline;
    reactiveContext = inPlace || contextualKind == CallableKind::REACT || contextualKind == CallableKind::REACT_TASK;
    bool unitResult = expectedFunction && irEquals(expectedFunction->ret, IrTypes::unit());
    std::vector<Stmt> resolvedBody;
    if (unitResult) {
        for (const Stmt& statement : expr.body) {
            const StmtReturn* ret = as<StmtReturn>(statement);
            if (ret && ret->implicit && ret->value) {
                resolvedBody.push_back(make(arena, StmtExprStmt{ret->value, ret->line, ret->column, ret->length}));
            } else {
                resolvedBody.push_back(statement);
            }
        }
    } else {
        resolvedBody = expr.body;
    }
    openLambdas.push_back(OpenLambda{expr.site, expectedFunction && expectedFunction->isInline, 0, {}});
    // What the lambda returns from is itself, and the loops around it are not its own.
    bool endsBefore = std::exchange(pathEnds, false);
    // It may run any number of times, as the body of a loop does.
    held.uses.emplace_back();
    // A block given to an `inline` callable is the function's own code.
    Failures passedOn = expectedFunction && expectedFunction->isInline ? failures : Failures::LOST;
    EndedBorrows ended =
        endedIn([&] { unnarrowed([&] { withFailures(passedOn, [&] { resolveBody(resolvedBody, IrTypes::unit()); }); }); });
    HeldUses uses = std::move(held.uses.back());
    held.uses.pop_back();
    checkNextTurn(ended, uses, captureFloor);
    endBorrows(ended, held.ended);
    pathEnds = endsBefore;
    openLambdas.pop_back();
    checkBorrowedArraysWhole(lent);
    for (const Param& param : effectiveParams) {
        checkChangeIsRead(SymbolTable::lambdaOwner(expr.site), param.name, "change it where it is kept");
    }
    borrowedNames = std::move(savedBorrowed);
    sharedBorrowedNames = std::move(savedShared);
    reactiveContext = savedReactive;
    LambdaFrame frame = std::move(lambdaFrames.back());
    lambdaFrames.pop_back();
    if (hasBodyContexts) contextualValues.pop_back();
    std::vector<IrType> captured = std::move(*lambdaReturnTypes);
    lambdaReturnTypes = std::move(savedReturns);
    table.popScope();
    IrType retType = unitResult ? IrTypes::unit() : (captured.empty() ? IrTypes::unit() : captured.front());
    // Where an optional is expected, a present value is given as one: whoever calls the closure reads it so.
    const IrTypeNullable* optional = expectedFunction && !unitResult ? irAs<IrTypeNullable>(expectedFunction->ret) : nullptr;
    if (optional && !captured.empty() && !irIs<IrTypeAny>(optional->inner) && !namesTypeParameter(optional->inner) &&
        std::all_of(captured.begin(), captured.end(), [&](const IrType& t) { return isCompatible(expectedFunction->ret, t); })) {
        retType = expectedFunction->ret;
    }
    if (unitResult && std::any_of(captured.begin(), captured.end(), [](const IrType& t) { return !irEquals(t, IrTypes::unit()); })) {
        errors.push_back("line " + str(expr.line) + ": a Unit lambda cannot explicitly return a value");
    }
    IrTypeFunction function;
    function.params = effectiveParamTypes;
    function.ret = retType;
    function.variadic = expr.variadic;
    function.receivers = receiverTypes;
    function.kind = contextualKind;
    function.exclusive = std::move(exclusive);
    function.shared = std::move(shared);
    IrType type = make(arena, std::move(function));
    table.defineLambdaType(expr, type);
    OrderedMap<std::string, CaptureMode> resolvedCaptures;
    for (const Capture& capture : bracketCaptures) resolvedCaptures.set(capture.source, capture.mode);
    for (const auto& [name, mode] : frame.inferred) {
        if (!resolvedCaptures.contains(name)) resolvedCaptures.set(name, mode);
    }
    table.defineLambdaCaptures(expr, resolvedCaptures);
    currentFuncTypeParams = std::move(savedLambdaTypeParams);
    return type;
}

}  // namespace azora
