// Lowers a type-checked AST into typed IR.
//
// One struct whose member functions are split by area over
// src/ir/ir_generator/*.cpp (tools/ir-generator-decls.sh generates the member
// declarations between MEMBERS BEGIN/END). The generator's state is gathered
// here, with the generic helpers
// (inWitnessScope, expecting, narrowing, unnarrowed) as header templates.
#pragma once

#include "base/arena.h"
#include "base/ordered.h"
#include "frontend/ast.h"
#include "ir/ir.h"
#include "ir/ownership_cleanup.h"
#include "ir/value_copies.h"
#include "semantic/symbol_table.h"

#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace azora {

/**
 * A program whose generic code cannot be given the descriptor a `Hash` or
 * `Equal` bound asks for. Reported as a compile error, not an internal one
 * (an IllegalState failure of its own type).
 */
struct WitnessError {
    std::string message;
};

struct IrGenerator {
    IrGenerator(Arena& arena, SymbolTable& table, std::vector<std::pair<IrType, OrderedSet<std::string>>> interfaceWitnesses = {},
                OrderedSet<std::string> interfaceWitnessDispatchers = {}, OwnershipCleanup::Facts interfaceOwnership = {},
                SpecViews::Facts interfaceViews = {}, bool open = false)
        : arena(arena),
          table(table),
          interfaceWitnesses(std::move(interfaceWitnesses)),
          interfaceWitnessDispatchers(std::move(interfaceWitnessDispatchers)),
          interfaceOwnership(std::move(interfaceOwnership)),
          interfaceViews(std::move(interfaceViews)),
          open(open) {}
    IrGenerator(const IrGenerator&) = delete;
    IrGenerator& operator=(const IrGenerator&) = delete;

    Arena& arena;
    SymbolTable& table;
    /** The witness descriptors a package interface's code was compiled with, in descriptor order. */
    std::vector<std::pair<IrType, OrderedSet<std::string>>> interfaceWitnesses;
    /** The dispatch functions a package interface's code calls. */
    OrderedSet<std::string> interfaceWitnessDispatchers;
    /** What a package interface's functions do with what they are given and return. */
    OwnershipCleanup::Facts interfaceOwnership;
    /** The spec parameters each of a package interface's functions only looks at (see SpecViews). */
    SpecViews::Facts interfaceViews;
    /** The specs whose values a package interface's code copies (see ValueCopies). */
    OrderedSet<std::string> interfaceCopiedSpecs;
    /** Generating packages for any program, whose code this one does not show (see SpecViews). */
    bool open = false;

    /** The ownership facts of the last generate()'s functions. */
    OwnershipCleanup::Facts ownershipFacts;
    std::vector<TypeFunctionDecl> typeFunctions;
    std::unordered_map<std::string, const FuncDecl*> functionDecls;
    std::vector<IrFunction> generatedTraceFunctions;
    std::vector<IrFunction> generatedFillFunctions;
    OrderedMap<std::string, IrFunction> safeMembers;
    /** The display helpers rendered() wrote, by name. */
    OrderedMap<std::string, IrFunction> generatedRenderFunctions;
    std::string traceLevel = "debug";
    bool traceToStderr = false;
    OrderedMap<std::string, int32_t> traceLambdaIndices;
    OrderedMap<std::string, IrExprEnumLiteral*> knownEnumValues;
    /** The locals, by their IR names, that hold an error a `catch` caught: erased, and shown by its case's name. */
    OrderedSet<std::string> caughtErrors;
    /** The parts a pattern moves out of each local that owns a tuple (takenParts). */
    OrderedMap<std::string, std::vector<bool>> ownedTuples;
    std::optional<std::string> currentTraceOwner;

    /** A value whose members are callable bare, and whether it was opened on purpose. */
    struct ContextFrame {
        std::vector<IrExpr> values;
        bool prefersMembers = false;
        /** The same values as the source writes them, where `values` names a local made for the block; empty where none is. */
        std::vector<IrExpr> written;
    };
    std::deque<ContextFrame> contextualValues;
    OrderedSet<std::string> reactiveNames;
    OrderedMap<std::string, OrderedSet<std::string>> lazyReactiveDependencies;
    int32_t nextEffectId = 0;
    OrderedSet<std::string> currentGenericTypeParams;

    /** Scope stack mapping original variable names to their mangled IR names. */
    std::deque<OrderedMap<std::string, std::string>> nameScopes;
    int32_t mangledCounter = 0;
    /** The locals the function being lowered has declared so far, in any block. */
    OrderedSet<std::string> localNames;
    /** Top-level constants whose initializer is a literal. */
    OrderedMap<std::string, IrExpr> constantLiterals;
    /** Each function's name as lowered -> its canonical IR name, from the last generate(). */
    OrderedMap<std::string, std::string> functionNames;
    /** What each type with another canonical name was declared as, by that name, from the last generate(). */
    OrderedMap<std::string, std::string> declaredTypes;
    /** Types whose impls declare more than one `ctor`. */
    OrderedSet<std::string> ctorOverloadedTypes;
    std::optional<std::string> currentNodeType;
    /** The current impl receiver type (implicit-self field access). */
    std::optional<std::string> currentReceiverType;
    std::optional<std::string> currentMemberName;
    OrderedMap<std::string, std::string>* friendNameScope = nullptr;
    std::vector<IrStmt> pendingBefore;
    std::vector<IrStmt> pendingAfter;
    int32_t returnHoldCounter = 0;
    int32_t usingCounter = 0;
    /** The optional bindings a test proved non-null here. */
    OrderedMap<std::string, const VariableSymbol*> narrowed;
    int32_t walkCounter = 0;
    /** The literals written wider than an `Int`, as lowered before their place typed them, and their lines. */
    std::vector<std::pair<IrExpr, int32_t>> wideLiterals;

    // -- Witnesses ---------------------------------------------------------------------------
    std::unordered_map<std::string, OrderedMap<std::string, OrderedSet<std::string>>> packWitnessBounds;
    /** Pack name -> its type parameters, in order. */
    std::unordered_map<std::string, std::vector<std::string>> packTypeParams;
    /** Pack name -> field name -> the field's declared type. */
    std::unordered_map<std::string, OrderedMap<std::string, TypeRef>> packFieldRefs;
    /** Variant enum name -> its declaration. */
    std::unordered_map<std::string, const TopLevelSlot*> variantDecls;
    /** Function name -> the witness bounds it takes a descriptor for, in parameter order. */
    std::unordered_map<std::string, OrderedMap<std::string, OrderedSet<std::string>>> functionWitnessBounds;
    /** One descriptor a member takes for a bound on its type's parameter. */
    struct MemberWitness {
        std::optional<std::string> param;
        OrderedSet<std::string> needs;
        bool passed = true;
    };
    /** (pack, member) -> the descriptors the member takes after its written parameters, or records. A
     *  ctor is keyed by its factory's name (witnessMemberKey), so each overload keeps its own. */
    std::map<std::pair<std::string, std::string>, std::vector<MemberWitness>> memberWitnesses;
    /** (spec, member) -> what a call through that spec passes for the member's bounds on the spec's parameters. */
    std::map<std::pair<std::string, std::string>, std::vector<std::pair<std::string, OrderedSet<std::string>>>> specMemberWitnesses;
    /** The concrete type each descriptor names, in descriptor order. */
    OrderedMap<std::string, IrType> witnessTypes;
    /** Descriptor -> the operations some use of it needs. */
    std::unordered_map<int32_t, OrderedSet<std::string>> witnessNeeds;
    /** The dispatch functions lowered code calls, emitted even when no type reaches them. */
    OrderedSet<std::string> witnessDispatchers;
    // A user requirement called on a still-erased parameter. Its concrete
    // implementation is selected with the same descriptor as destruction.
    std::map<std::string, std::pair<std::string, std::string>> requiredMembers;
    IrTopLevel memberDispatch(const std::string& name, const std::string& spec, const std::string& member);
    OrderedMap<std::string, OrderedSet<std::string>> requirements;
    void includeRequirements(const std::vector<std::string>& params, const Expr& clause);
    /** Pack name -> the type parameters whose values it stores, itself or inside a pack it holds, each with a drop field. */
    std::unordered_map<std::string, std::vector<std::string>> packDropParams;
    OrderedSet<std::string> dispatchSpecs;
    std::unordered_map<std::string, Expr> packRequirements;
    /**
     * Function name -> the type parameters it takes a drop descriptor for, each
     * a hidden `Int` parameter after its witnesses: every type parameter of a
     * generic function, its callers passing what they know.
     */
    std::unordered_map<std::string, std::vector<std::string>> functionDropParams;
    /** Where the code being lowered reads its own type parameters' drop descriptors. */
    OrderedMap<std::string, IrExpr> dropSources;
    /** How `__witness_drop` destroys a value of one type. */
    enum class DropKind : uint8_t { None, Purge, Cell };

    /** What a generated structural helper does to its value. */
    enum class StructuralKind : uint8_t { EQUAL, HASH, FIND };
    /** A generated `==` or `hash` for one tuple, array or optional type, `==` for one variant enum, or `indexOf` for one array type. */
    struct StructuralHelper {
        std::string name;
        StructuralKind kind = StructuralKind::EQUAL;
        IrType type;
    };
    /** Generated helpers by kind and type, in the order first asked for. */
    OrderedMap<std::string, StructuralHelper> structuralHelpers;
    /** How many of [structuralHelpers] have been built. */
    size_t structuralBuilt = 0;
    /** A generated helper for a valued enum: a case's value (toCase false) or the case a value names. */
    struct EnumValueHelper {
        std::string name;
        std::string enumName;
        bool toCase = false;
    };
    OrderedMap<std::string, EnumValueHelper> enumValueHelpers;
    /** A generated helper that asks whether a value [given] as one type, and known to be a [held], is an [asked]. */
    struct TypeQuestion {
        std::string name;
        IrType given;
        IrType held;
        std::string asked;
        /** The type `as?` finds; none for `is`. */
        IrType found;
    };
    OrderedMap<std::string, TypeQuestion> typeQuestions;

    /** The witness bounds in scope: type parameter -> the specs a descriptor serves. */
    OrderedMap<std::string, OrderedSet<std::string>> witnessBounds;
    /** Where each bounded type parameter's descriptor is read from. */
    OrderedMap<std::string, IrExpr> witnessSources;
    OrderedSet<std::string> scopeTypeParams;
    OrderedMap<std::string, TypeRef> declaredRefs;
    /** The type declared where the next expression lowered stands. */
    TypeRef expectedRef;
    /** What the expression being lowered was expected to be: what a construction that wrote no type arguments builds. */
    TypeRef builtRef;
    TypeRef currentReturnRef;
    std::optional<OrderedMap<std::string, IrExpr>> constructionBindings;

    // -- Generic helpers --------------------------------------------------------------------

    template <class F>
    auto inWitnessScope(const OrderedMap<std::string, OrderedSet<std::string>>& bounds, const OrderedMap<std::string, IrExpr>& sources,
                        const OrderedSet<std::string>& typeParams, const OrderedMap<std::string, TypeRef>& refs, const TypeRef& returnRef,
                        F&& lower) -> decltype(lower()) {
        struct Saved {
            IrGenerator& self;
            OrderedMap<std::string, OrderedSet<std::string>> witnessBounds;
            OrderedMap<std::string, IrExpr> witnessSources;
            OrderedSet<std::string> scopeTypeParams;
            OrderedMap<std::string, TypeRef> declaredRefs;
            TypeRef expectedRef;
            TypeRef currentReturnRef;
            OrderedMap<std::string, OrderedSet<std::string>> requirements;
            ~Saved() {
                self.requirements = std::move(requirements);
                self.witnessBounds = std::move(witnessBounds);
                self.witnessSources = std::move(witnessSources);
                self.scopeTypeParams = std::move(scopeTypeParams);
                self.declaredRefs = std::move(declaredRefs);
                self.expectedRef = expectedRef;
                self.currentReturnRef = currentReturnRef;
            }
        } saved{*this, witnessBounds, witnessSources, scopeTypeParams, declaredRefs, expectedRef, currentReturnRef, std::exchange(requirements, {})};
        witnessBounds = bounds;
        witnessSources = sources;
        scopeTypeParams = typeParams;
        declaredRefs = refs;
        expectedRef = TypeRef{};
        currentReturnRef = returnRef;
        return lower();
    }

    /** Runs [lower] with [ref] as the type a construction without written arguments builds. */
    template <class F>
    auto expecting(const TypeRef& ref, F&& lower) -> decltype(lower()) {
        struct Saved {
            IrGenerator& self;
            TypeRef ref;
            ~Saved() { self.expectedRef = ref; }
        } saved{*this, expectedRef};
        expectedRef = ref;
        return lower();
    }

    /**
     * Runs [lower], a default value declared as [ref] and left out where the code
     * being lowered stands: it is its declaration's own code, whose type
     * parameters [drops] describes.
     */
    template <class F>
    auto defaulting(const TypeRef& ref, const OrderedMap<std::string, IrExpr>& drops, F&& lower) -> decltype(lower()) {
        struct Saved {
            IrGenerator& self;
            OrderedMap<std::string, IrExpr> sources;
            ~Saved() { self.dropSources = std::move(sources); }
        } saved{*this, dropSources};
        dropSources = drops;
        return expecting(ref, lower);
    }

    template <class F>
    auto narrowing(const Expr& condition, bool outcome, F&& block) -> decltype(block()) {
        struct Saved {
            IrGenerator& self;
            OrderedMap<std::string, const VariableSymbol*> narrowed;
            ~Saved() { self.narrowed = std::move(narrowed); }
        } saved{*this, narrowed};
        for (const auto& [name, symbol] : narrowedBy(condition, outcome)) narrowed.set(name, symbol);
        return block();
    }

    /** A lambda's body starts with nothing narrowed and proves nothing outside it. */
    template <class F>
    auto unnarrowed(F&& block) -> decltype(block()) {
        struct Saved {
            IrGenerator& self;
            OrderedMap<std::string, const VariableSymbol*> narrowed;
            ~Saved() { self.narrowed = std::move(narrowed); }
        } saved{*this, std::move(narrowed)};
        narrowed = {};
        return block();
    }

    IrExpr var(const std::string& name, const IrType& type) { return make(arena, IrExprVar{name, type}); }
    IrExpr call(const std::string& name, std::vector<IrExpr> args, const IrType& type, IrExpr receiver = IrExpr{}) {
        if (inlineFunctions.count(name)) calledInlineFunctions.add(name);
        return make(arena, IrExprCall{name, std::move(args), type, receiver});
    }
    IrType named(const std::string& name) {
        IrTypeNamed n;
        n.name = name;
        return make(arena, std::move(n));
    }

    /** The `inline` functions that are functions still, by name: one whose body is more than an expression is called. */
    std::unordered_map<std::string, std::function<IrFunction()>> inlineFunctions;
    OrderedSet<std::string> calledInlineFunctions;

    // MEMBERS BEGIN (generated by tools/member-decls.py)
    // calls.cpp
    IrExpr lowerCall(const ExprCall& expr);
    // display.cpp
    IrExpr literalAtWidth(const ExprCall& expr);
    Expr defaultTraceLevel(int32_t line);
    IrExpr displayed(const IrExpr& value);
    IrExpr rendered(const IrExpr& value);
    IrTemplatePart renderedElement(const IrExpr& value);
    std::string displayTypeName(const IrType& type);
    IrExpr renderTuple(const IrExpr& value, const IrTypeTuple& type);
    std::string renderArrayFunction(const IrTypeArray& type);
    std::string renderOptionalFunction(const IrTypeNullable& type);
    IrStmt lowerWalk(const StmtFor& stmt, const ExprRange* range);
    IrExpr stepStuckText(const Expr& previous);
    IrExpr lowerRangeValue(const ExprRange& expr);
    std::optional<std::string> renderRangeFunction(const IrTypeNamed& type);
    IrExpr stringifyEnum(const IrExpr& expr);
    IrExpr writtenOut(const Expr& expr);
    IrExpr replaceExpr(const IrExpr& expr, const IrExpr& from, const IrExpr& to);
    void collectTraceCaptures(const IrExpr& expr, OrderedMap<std::string, IrType>& captures);
    IrStmt liftTrace(const IrExpr& level, const IrExpr& displayLevel, const IrExpr& message, const std::vector<std::string>& variants);
    // drops.cpp
    void initPackDrops(const Program& program);
    bool heldInside(const TypeRef& ref, const std::string& param);
    void initDropParams(const Program& program);
    IrGenerator::DropKind dropKind(const IrType& type);
    bool declaresEqual(const IrTypeNamed& type);
    bool comparable(const IrType& type);
    bool comparedByValue(const IrType& type);
    static bool heldErased(const IrType& type);
    bool comparedApart(const IrType& type, const TypeRef& written);
    bool dropUnknown(const IrType& type);
    IrExpr dropDescriptor(const IrType& type);
    bool implemented(const std::string& spec);
    int64_t describedAs(int32_t id, const IrType& type);
    IrExpr dropOf(const TypeRef& written);
    IrExpr describedElements(const TypeRef& element);
    OrderedMap<std::string, IrExpr> packDrops(const std::string& pack, const std::vector<TypeRef>& args);
    OrderedMap<std::string, IrExpr> declaredDrops(const Expr& value, const std::string& pack);
    std::vector<TypeRef> constructionArgs(const std::string& pack, const std::vector<TypeRef>& written, const std::optional<std::vector<TypeRef>>& inferred);
    TypeRef builtWith(const std::string& pack, const std::vector<TypeRef>& args, const TypeRef& declared);
    void appendDrops(const OrderedMap<std::string, IrExpr>& drops, std::vector<std::string>& names, std::vector<IrExpr>& values);
    std::optional<std::vector<TypeRef>> builtTypeArgs(const std::string& pack, const std::vector<std::string>& fieldNames, const std::vector<Expr>& supplied);
    TypeRef expectedArgument(const FunctionSymbol& func, const ExprCall& call, size_t index);
    std::vector<IrExpr> dropArgs(const std::string& callee, const ExprCall& callExpr, const std::vector<std::string>& typeParams, const std::vector<IrExpr>& arguments);
    std::vector<IrExpr> factoryDropArgs(const std::string& factory, const IrTypeNamed& target);
    OrderedMap<std::string, IrExpr> dropSourcesOf(const FuncDecl& func, const std::vector<std::string>& typeParams, OrderedMap<std::string, IrExpr> sources);
    OrderedMap<std::string, IrExpr> receiverDropSources(const std::string& typeName, const IrExpr& receiver);
    TypeRef memberCallRefOf(const ExprMethodCall& call);
    void stampDrops(const std::string& binding, const IrType& type, const Expr& initializer);
    std::optional<std::string> droppedResult(const std::string& typeName, const TypeRef& ref);
    std::vector<std::string> droppedArguments(const std::string& typeName, const FuncDecl& method, const FunctionSymbol& symbol);
    std::vector<std::string> heldTypeParams(const FuncDecl& func, const FunctionSymbol& symbol, const OrderedMap<std::string, IrExpr>& drops);
    std::optional<std::string> describedParam(const Expr& operand);
    std::optional<std::string> describedParam(const TypeRef& written);
    IrExpr describedEqual(const Expr& left, const Expr& right, const IrExpr& l, const IrExpr& r);
    IrTopLevel sameDispatch(bool optional);
    IrTopLevel dropDispatch();
    IrTopLevel elementsDispatch();
    // variants.cpp
    const IrTypeNamed* variantEnumOf(const IrType& type);
    std::vector<IrType> payloadsOf(const IrType& type, const std::string& name);
    std::string typeKey(const IrType& type);
    bool heldByValue(const IrType& held);
    IrType comparedAs(const IrType& a, const IrType& b);
    IrExpr valueEqual(const IrExpr& a, const IrExpr& b);
    void answerAbsent(std::vector<IrStmt>& body, const IrExpr& a, const IrExpr& b);
    IrExpr equalAs(std::vector<IrStmt>& body, const IrType& type, const IrExpr& a, const IrExpr& b, const std::string& name);
    IrExpr equalLocals(const IrType& type, const std::string& a, const std::string& b);
    std::vector<IrStmt> optionalEqualBody(const IrTypeNullable& type, const IrExpr& a, const IrExpr& b);
    std::vector<IrStmt> variantEqualBody(const IrTypeNamed& type, const IrExpr& a, const IrExpr& b);
    IrVariantShape variantShape(const TopLevelSlot& slot);
    ValueCopies::Facts copyFacts();
    IrExpr patternAt(const Expr& pattern, const IrType& type);
    IrExpr casePattern(const IrExpr& pattern, const IrType& type);
    IrStmt lowerValueWhen(const IrExpr& scrutinee, const std::vector<IrWhenBranch>& branches, const std::optional<std::vector<IrStmt>>& elseBranch);
    // factories.cpp
    std::string ctorFactoryName(const std::string& typeName, int32_t arity);
    IrExpr lowerEntriesFactoryLiteral(const ExprMapLit& expr, const std::string& factoryName);
    IrExpr lowerFactoryLiteral(const ExprArrayLiteral& expr, const std::string& factoryName);
    Expr bufferPointerTarget(const Expr& target);
    bool isIndexableType(const IrType& type);
    IrType repeatedElementType(const Expr& construct);
    IrExpr lowerRepeatedConstruction(const Expr& construct, const Expr& count);
    IrExpr boundedSelf(const std::string& pack, const std::vector<TypeRef>& typeArgs, int32_t line, const std::optional<std::vector<TypeRef>>& inferred = std::nullopt);
    bool readsPlace(const IrExpr& value);
    std::optional<std::string> aggregateMemberSymbol(const IrType& type, const std::string& name);
    IrExpr iteratorCall(const IrExpr& receiver, const std::string& method, const IrType& fallbackType);
    IrExpr contextualValueOf(const IrType& type);
    IrExpr contextualCall(const ExprCall& expr, bool deliberateOnly = false);
    // generate.cpp
    IrType resolveType(const TypeRef& ref, const OrderedSet<std::string>& typeParams = {});
    TypeRef selfToImplType(const TypeRef& ref);
    void pushNameScope();
    void popNameScope();
    std::vector<IrStmt> lowerScopedBody(const std::vector<Stmt>& stmts);
    IrStmt lowerUsing(const StmtUsingContext& stmt);
    std::string registerName(const std::string& name);
    std::string registerLocal(const std::string& name);
    std::string resolveName(const std::string& name);
    std::string resolveUpperName(const std::string& name, int32_t depth);
    std::vector<IrExpr> contextualArguments(const IrTypeFunction& type, int32_t explicitCount);
    std::vector<Expr> mapNamedArguments(const std::vector<Expr>& args, const std::vector<std::string>& names);
    std::vector<IrExpr> fillArgumentGaps(const std::vector<Expr>& slots, const FunctionSymbol& func, const std::string& callee, const std::function<OrderedMap<std::string, IrExpr>()>& drops, int32_t selfOffset = 0);
    std::optional<std::vector<Expr>> copiedArguments(const std::vector<Expr>& args);
    Expr copiedArgument(const Expr& arg);
    IrExpr lowerKept(const Expr& expr);
    std::vector<IrExpr> lowerMethodArguments(const std::vector<Expr>& rawArgs, const FunctionSymbol& func, const std::string& mangled, const std::function<OrderedMap<std::string, IrExpr>()>& drops);
    std::vector<Expr> bindTrailingLambda(const std::vector<Expr>& args, const std::vector<IrParam>& params, int32_t offset);
    std::optional<std::string> primitiveOwnerName(const IrType& type);
    OrderedSet<std::string> dependencyNames(const Expr& expr);
    OrderedSet<std::string> referencedNames(const std::vector<IrStmt>& body);
    void registerLazyReactiveDependencies(const std::string& name, const IrExpr& initializer);
    OrderedSet<std::string> automaticEffectDependencies(const std::vector<IrStmt>& body);
    void collectReferencedNames(const IrStmt& stmt, OrderedSet<std::string>& names);
    void collectReferencedNames(const IrExpr& expr, OrderedSet<std::string>& names);
    std::vector<IrStmt> lowerEffectStatements(const std::vector<Stmt>& body);
    std::vector<std::pair<IrType, OrderedSet<std::string>>> witnessTable();
    OrderedSet<std::string> witnessDispatcherNames();
    /** What generate() found wrong with the program. */
    std::vector<std::string> errors;
    IrProgram generate(const Program& program);
    void specsIn(const IrType& type, OrderedSet<std::string>& found);
    /** The specs some code sees a value as, collected where a pack may have a member that is only for such a view (see buildSpecTables). */
    OrderedSet<std::string> viewedSpecs;
    bool notesViews = false;
    std::vector<IrSpecTable> buildSpecTables(const std::vector<IrTopLevel>& items);
    IrFunction lowerFunction(const FuncDecl& func);
    std::optional<int32_t> variadicIndex(const std::vector<Param>& params, const std::vector<IrParam>& lowered);
    OrderedSet<int32_t> placesAmong(const std::vector<IrType>& types, const OrderedSet<int32_t>& exclusive);
    bool declaredFailable(const FuncDecl& func);
    // members.cpp
    IrExpr lowerExpr(const Expr& expr);
    IrExpr lowerExprInner(const Expr& expr);
    IrExpr lowerArrayLiteral(const ExprArrayLiteral& expr);
    IrExpr lowerMapLit(const ExprMapLit& expr);
    IrExpr lowerIsolated(const ExprIsolated& expr);
    IrExpr lowerIndex(const ExprIndex& expr);
    IrExpr lowerMember(const ExprMember& expr);
    IrExpr lowerMemberOf(const ExprMember& expr, const IrExpr& receiver);
    IrExpr lowerSafeMember(const ExprSafeMember& expr);
    IrExpr lowerMethodCall(const ExprMethodCall& expr);
    IrExpr lowerStringTemplate(const ExprStringTemplate& expr);
    IrExpr lowerLambda(const ExprLambda& expr);
    // methods.cpp
    IrFunction lowerMethod(const std::string& typeName, const FuncDecl& method);
    IrFunction lowerMethodInternal(const std::string& typeName, const FuncDecl& method);
    void emptyAfterTake(const Expr& target, const IrExpr& value);
    IrExpr takenFromOptional(const Expr& target, const IrExpr& value);
    IrExpr intoNullable(const IrExpr& value, const IrType& declared);
    std::vector<IrStmt> lowerBody(const std::vector<Stmt>& stmts);
    /** What [owner]'s code starts with: a copy of each `Copy` parameter it changes, which the caller goes on owning. */
    std::vector<IrStmt> ownCopies(const std::string& owner);
    std::vector<IrStmt> ctorResultBody(IrStmtVarDecl* fresh, IrExprVar* self, const IrExpr& callExpr, const IrType& declared);
    bool ownsBinding(const TypeAnnotation& annotation, const Expr& source, const IrExpr& lowered);
    bool returnsUnownedPlace(const Expr& value);
    bool leavesPlace(const IrExpr& expr);
    /**
     * [holdsShared]: a `fin` or `let`, which holds the shared borrow a call lends instead of copying it;
     * [holdsMutable]: a `let`, which holds a mutable one too.
     */
    IrExpr withBindingCopy(const TypeAnnotation& annotation, const Expr& source, const IrExpr& lowered, bool holdsShared = false,
                           bool holdsMutable = false);
    bool borrowsResult(const IrExpr& expr);
    /** Whether [expr] reads a part of a tuple that is a mutable borrow. */
    bool lendsPart(const IrExpr& expr);
    static const TypeRefReference* lentRef(const TypeRef& ref);
    static bool choosesBorrow(const Expr& source);
    TypeRef tuplePartRef(const TypeRef& ref, int32_t part);
    /** Whether [expr] is a call whose declared result is a shared borrow (`T&`): a value someone else owns, to read. */
    const TypeRefReference* lentResult(const IrExpr& expr);
    /** The borrow [source] lends when it is a call declared to (`view()`, `list.get(i)`), or null. */
    const TypeRefReference* lendsResult(const Expr& source);
    bool borrowedRef(const TypeRef& ref);
    IrExpr withImplicitCopy(const Expr& source, const IrExpr& lowered);
    bool hasOwner(const IrType& type);
    bool movedOut(const IrType& type);
    std::vector<bool> takenParts(const IrExpr& lowered);
    bool copiedByValue(const IrType& type);
    bool copiedWhereStored(const IrType& type);
    const std::string& declaredTypeName(const std::string& name) const;
    bool copiedPart(const IrType& type);
    IrStmt inPlaceCompound(const std::optional<TokenType>& compoundOp, const Expr& desugared, const IrType& targetType);
    IrExpr operandAt(const IrExpr& operand, const IrTypeNamed& receiver, const FunctionSymbol& func);
    std::optional<std::string> compoundAssignName(TokenType op);
    IrStmt lowerIndexedWalk(const StmtFor& stmt, const IrExpr& iterable, const IrType& element, bool owned);
    std::vector<IrStmt> rewriteContinuesForIndex(const std::vector<IrStmt>& stmts, const std::string& index, const std::optional<std::string>& label, bool nested = false);
    IrStmt rewriteContinueForIndex(const IrStmt& stmt, const std::string& index, const std::optional<std::string>& label, bool nested);
    OrderedMap<std::string, const VariableSymbol*> narrowedBy(const Expr& condition, bool outcome);
    IrExpr lowerUnwrapReceiver(const Expr& target);
    const VariableSymbol* narrowedBinding(const std::string& name);
    IrStmt lowerStmt(const Stmt& stmt);
    OrderedMap<std::string, const VariableSymbol*> narrowedAfter(const StmtIf& stmt);
    // operators.cpp
    IrExpr lowerCast(const ExprCast& expr);
    IrExpr lowerIsCheck(const ExprIsCheck& expr);
    IrType heldType(const Expr& source, const IrExpr& value);
    IrExpr checkedCast(const ExprCast& expr, const IrExpr& value, const IrType& target);
    std::string typeQuestion(const IrType& given, const IrType& held, const std::string& asked, const IrType& found);
    std::vector<IrStmt> typeAnswer(const IrExpr& value, const IrType& held, const TypeQuestion& question);
    std::optional<bool> knownToBe(const IrType& held, const IrType& asked);
    IrExpr isOf(const IrExpr& value, const IrType& held, const std::string& typeName);
    std::vector<IrTopLevel> typeQuestionFunctions();
    std::vector<std::string> namesPassingIs(const IrType& valueType, const std::string& typeName);
    IrExpr lowerInCheck(const ExprInCheck& expr);
    IrExpr lowerNullCoalesce(const ExprNullCoalesce& expr);
    IrExpr lowerIdentifier(const ExprIdentifier& expr);
    IrExpr lowerUnary(const ExprUnary& expr);
    IrExpr lowerIncDec(const ExprIncDec& expr);
    IrExpr lowerBinary(const ExprBinary& expr);
    // statements.cpp
    IrStmt lowerLateBinding(const StmtVarDecl& s);
    IrStmt lowerStmtInner(const Stmt& stmt);
    IrStmt lowerFor(const StmtFor& stmt);
    IrStmt lowerDescribedWhen(const StmtWhen& stmt);
    bool asksKnownType(const StmtWhen& stmt, const IrExpr& scrutinee);
    // support.cpp
    bool typeRefMentionsAny(const TypeRef& ref, const OrderedSet<std::string>& names);
    IrExpr autoDerefMemberTarget(const IrExpr& target, const std::string& name, bool method);
    IrType builtinMethodReturnType(const IrType& receiverType, const std::string& name);
    std::optional<std::string> operandKeyOf(const IrType& type);
    std::optional<std::string> operOverloadName(TokenType op);
    IrType currentReturnType();
    IrType typeAnnotationOrNull(const TypeAnnotation& ann);
    IrExpr asPayload(const IrExpr& value, const IrType& declared);
    IrExpr seenAsBound(const IrExpr& value, const IrType& slot, const IrType& bound);
    IrExpr givenToSpec(const Expr& argument, const SpecMethodSig& declared, const SpecMethodSig& required, size_t index);
    IrType branchJoin(const IrExpr& thenExpr, const IrExpr& elseExpr);
    IrExpr numberAs(const IrExpr& value, const IrType& type);
    bool isNumberLiteral(const IrExpr& e);
    IrExpr tupleAtSlot(const IrExpr& value, const IrType& slot, const IrType& bound);
    std::vector<IrExpr> partsAtSlots(std::vector<IrExpr> parts, const IrTypeTuple& slots, const IrType& bound);
    IrExpr promotedOperand(const IrExpr& expr, const IrType& target);
    IrExpr coerceToFloat(const IrExpr& expr, const IrType& target);
    IrExpr integerConstantAt(const IrExpr& expr, const IrType& target);
    IrExpr realConstantAt(const IrExpr& expr, const IrType& target);
    bool isUntypedIntConstant(const IrExpr& expr);
    /** Reports each literal wider than an `Int` that nothing in [program] gave another type. */
    void refuseWideLiterals(const IrProgram& program);
    bool isUntypedIntegerLiteral(const Expr& expr);
    IrType numericResultType(const IrType& a, const IrType& b);
    IrBinaryOp lowerBinaryOp(TokenType op);
    IrType resolveTypeAnnotation(const TypeAnnotation& ann, const IrExpr& init);
    std::vector<IrExpr> loweredFieldValues(const StructType& structType, const std::vector<Expr>& supplied, const std::vector<TypeRef>& built,
                                           const std::vector<IrType>& typeArgs = {}, const OrderedMap<std::string, IrExpr>& drops = {});
    IrExpr lowerInferredMember(const ExprInferredMember& expr, const std::optional<std::string>& owner);
    IrExpr lowerDefaultArgument(const Expr& defaultValue, const FunctionSymbol& func, size_t parameter, const OrderedMap<std::string, IrExpr>& drops);
    std::optional<std::pair<std::string, IrExpr>> literalConstant(const TopLevel& item);
    IrExpr lowerGlobalInitializer(const Expr& initializer, const TypeRef& declared);
    IrExpr literalAtDeclaredType(const Expr& expr, const IrType& declared);
    IrExpr negatedLiteral(const ExprUnary& expr);
    IrExpr defaultValueForType(const IrType& type);
    // witnesses.cpp
    IrExpr enumCaseValue(const IrExpr& target, const EnumValues& values);
    IrExpr enumCaseOf(const IrExpr& raw, const IrTypeNamed& enumType);
    IrExpr enumValueIr(const std::vector<Expr>& written, const IrType& type);
    std::vector<IrTopLevel> enumValueFunctions();
    bool isStructural(const IrType& type);
    IrExpr structuralCall(StructuralKind kind, const IrType& type, const std::vector<IrExpr>& args, const IrType& result);
    IrExpr witnessCall(const std::string& name, const std::vector<IrExpr>& args, const IrType& type);
    void initWitnesses(const Program& program);
    void initMemberWitnesses(const Program& program);
    std::string witnessMemberKey(const std::string& typeName, const FuncDecl& member);
    std::string typedOperator(const IrTypeNamed& receiver, const std::string& mangled);
    std::vector<IrExpr> memberDescriptorArgs(const IrTypeNamed& receiver, const std::string& member, const Expr& target, int32_t line);
    std::vector<IrExpr> memberDescriptorArgs(const IrTypeNamed& receiver, const std::string& member, const TypeRefNamed* declared, int32_t line);
    std::vector<IrExpr> operatorDescriptorArgs(const IrTypeNamed& receiver, const std::string& mangled, const Expr& target, int32_t line);
    std::vector<IrExpr> specDescriptorArgs(const IrTypeNamed& receiver, const std::string& owner, const std::string& member, const Expr& target, int32_t line);
    std::optional<std::vector<TypeRef>> specArgsAs(const TypeRefNamed& ref, const std::string& owner, OrderedSet<std::string>& seen);
    void declareRef(const std::string& name, const TypeAnnotation& type, const Expr& initializer);
    TypeRef declareAs(const std::string& name, const TypeRef& ref);
    TypeRef stripRef(const TypeRef& ref);
    TypeRef elementRefOf(const TypeRef& ref);
    TypeRef declaredRefOf(const Expr& expr);
    bool numberParamNamed(const TypeRef& ref);
    TypeRef memberRefOf(const Expr& target, const std::string& name);
    TypeRef returnedRefOf(const ExprCall& callExpr);
    TypeRef fieldRefOf(const Expr& target, const std::string& field);
    TypeRef substituteTypeParams(const TypeRef& ref, const OrderedMap<std::string, TypeRef>& by);
    TypeRef arrayForm(const TypeRef& ref);
    std::optional<std::string> witnessParamOf(const Expr& expr);
    std::optional<std::string> elementParamOf(const Expr& expr);
    IrTopLevel cloneAllDispatch();
    IrExpr numberLiteralAs(const Expr& expr, const TypeRef& ref);
    bool isLongLiteral(const Expr& expr);
    bool readsAsNumber(const Expr& expr, const std::string& param);
    TypeRef bindingIn(const TypeRef& pattern, const TypeRef& actual, const std::string& param);
    IrExpr descriptorOf(const IrType& type, const OrderedSet<std::string>& needs, const std::string& what, int32_t line);
    IrExpr descriptorOf(const TypeRef& arg, const OrderedSet<std::string>& needs, const std::string& what, int32_t line);
    std::vector<IrExpr> withDescriptors(const std::string& pack, const std::vector<std::string>& fieldNames, const std::vector<IrExpr>& values, const std::vector<TypeRef>& written, int32_t line, const std::optional<std::vector<TypeRef>>& inferred = std::nullopt);
    TypeRef calledTypeArg(const FuncDecl* decl, const ExprCall& callExpr, const std::vector<std::string>& typeParams, const std::string& param);
    IrType fixedArgumentType(const FuncDecl* decl, const std::string& param, const std::vector<IrExpr>& arguments);
    std::vector<IrExpr> descriptorArgs(const std::string& callee, const ExprCall& callExpr, const std::vector<std::string>& typeParams, const std::vector<IrExpr>& arguments);
    std::vector<IrExpr> factoryDescriptorArgs(const std::string& factory, const IrTypeNamed& target, int32_t line);
    size_t witnessesDescribed();
    std::vector<IrTopLevel> witnessDispatchFunctions();
    std::vector<IrTopLevel> witnessDispatchPass();
    IrTopLevel stepMoveDispatch(const std::string& name, const std::string& member, const IrType& result);
    IrTopLevel numberDispatch();
    IrType strideOf(const IrType& type);
    std::vector<IrTopLevel> structuralFunctions();
    IrTopLevel structuralFunction(const StructuralHelper& helper);
    // vectors.cpp
    IrType vectorCallee(const ExprCall& expr);
    IrExpr lowerVectorConstruction(const ExprCall& expr, const IrType& vector);
    IrExpr splatTo(const IrExpr& value, const IrType& vector);
    IrExpr lowerVectorBinary(TokenType op, const IrExpr& left, const IrExpr& right);
    IrExpr vectorLane(const IrExpr& vector, const IrExpr& index);
    std::optional<int32_t> vectorLaneNamed(const std::string& name);
    IrExpr lowerVectorMember(const IrExpr& target, const std::string& name);
    IrExpr lowerVectorMethod(const IrExpr& target, const std::string& name, const std::vector<Expr>& arguments);
    IrStmt lowerVectorLaneStore(const IrExpr& place, const IrExpr& index, const Expr& value);
    // MEMBERS END
};

}  // namespace azora
