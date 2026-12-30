// Functions, types, specs, conformances,
// aliases, method tables and the stack of variable scopes, filled by
// SymbolCollector and read by every later semantic pass.
//
// Lookups hand out pointers that must stay valid while the table grows: each
// entry is held by a shared_ptr, so a
// `const T*` a lookup returns stays valid while entries are added (an entry
// replaced - markFunctionReactive - keeps the old value alive only for holders
// of its shared_ptr).
#pragma once

#include "semantic/definitions.h"
#include "semantic/semantic_facts.h"
#include "semantic/stability.h"
#include "base/ordered.h"
#include "frontend/ast.h"
#include "ir/ir_type.h"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace azora {

/** A function signature registered during symbol collection. */
struct FunctionSymbol {
    std::string name;
    std::vector<std::pair<std::string, IrType>> params;
    IrType returnType;
    bool isInline = false;
    std::vector<std::string> typeParams;
    std::vector<std::string> paramNames;
    OrderedMap<int32_t, Expr> defaults;
    bool isVariadic = false;
    bool isTask = false;
    bool isUnsafe = false;
    Visibility visibility = Visibility{};
    MemberCallStyle memberCallStyle = MemberCallStyle::NORMAL;
    /** No Azora body (`bridge func`, `bridge prop`): the backend supplies it. */
    bool isBodyless = false;
    /** Source return type retained for compile-time type-function evaluation. */
    TypeRef returnTypeRef;
    /** Source parameter types before owner type parameters are erased. */
    std::vector<TypeRef> paramTypeRefs;
    Expr whereClause;
    bool isReactive = false;
    /** Indices of parameters declared `x!`. */
    OrderedSet<int32_t> exclusiveParams;
    /** Indices of parameters declared `x&`. */
    OrderedSet<int32_t> sharedParams;
    /** Indices of parameters declared `x: return T`. */
    OrderedSet<int32_t> returnedParams;
    /** How many leading params the call site does not write. */
    int32_t contextualParams = 0;
    /** Declared by `bridge func`. */
    bool isBridge = false;
    /** A bridge to a function outside the compiler (`bridge .C`): its name never means a builtin. */
    bool isForeign = false;
    /** A single return, available even when a package interface precompiled the body. */
    Expr directReturn;
};

/** A variable registered during type resolution (globals during collection). */
struct VariableSymbol {
    std::string name;
    IrType type;
    bool mutable_ = true;
    Visibility visibility = Visibility{};
    bool valueMutable = true;
    bool hasStorageEffects = false;
    bool loopVariable = false;
    bool sharedBorrow = false;
    bool receiver = false;
    bool nonNullGeneric = false;
    TypeRef declaredRef;
    /** What a fixed name shows without owning it: `c.maybe` of `fin seen = c.maybe`, `find(…)` of `fin seen = find(id)`. */
    std::optional<std::string> shownPlace;
    /** The variant enum a `when` branch names a payload of, by its path: `e` of `m` in `when e { .Loaded(m) { … } }`. */
    std::optional<std::string> payloadOf;
    /** What a name declared `Any` holds, where its one value says it: `Int` for `fin a: Any = 3`. */
    IrType holds;
};

/** Two symbols with every field equal (identity aside). */
bool sameVariable(const VariableSymbol& a, const VariableSymbol& b);

struct StructField {
    std::string name;
    IrType type;
    bool mutable_ = false;
    Visibility visibility = Visibility{};
    Expr default_;
    int32_t typeParamIndex = -1;
    bool isUnsafe = false;
    TypeRef typeRef;
};

struct StructType {
    std::string name;
    std::vector<StructField> fields;
    std::vector<std::string> typeParams;
    Visibility visibility = Visibility{};
    bool isBridge = false;
    bool isUnion = false;
    std::optional<std::string> literalKind;

    const StructField* field(const std::string& fieldName) const {
        for (const StructField& f : fields) {
            if (f.name == fieldName) return &f;
        }
        return nullptr;
    }
};

struct SpecMethodSig {
    std::vector<IrType> paramTypes;
    IrType returnType;
    bool isProperty = false;
    std::vector<TypeRef> paramTypeRefs;
    TypeRef returnTypeRef;
    std::string owner;
    std::optional<ParamModifier> receiver;
    std::vector<std::string> typeParams;
    Expr whereClause;
    /** The parameters written `x: T!`, counted without the receiver. */
    OrderedSet<int32_t> exclusiveParams;
};

struct SpecSymbol {
    std::vector<std::string> methodNames;
    std::optional<SpecCallback> callback;
    bool isDecorator = false;
    std::vector<std::string> typeParams;
    OrderedSet<DecoTarget> decoratorTargets;
    std::vector<DecoratorBinding> decoratorBindings;
    OrderedMap<std::string, IrType> propTypes;
    OrderedMap<std::string, SpecMethodSig> methodSigs;
    std::vector<std::string> parentNames;
    std::vector<TypeRef> parents;
    std::vector<std::string> requiredSpecs;
    bool isBridge = false;
    OrderedMap<std::string, TypeRef> typeDefaults;
};

struct TraitConformance {
    std::string typeName;
    std::string contractName;
    std::vector<TypeRef> typeArgs;
    bool isDecorator = false;
    std::vector<std::string> implTypeParams;
    /** `impl Clone for Box<T: Clone>`: what [implTypeParams] must satisfy for the conformance to hold; null when it always does. */
    Expr condition;
};

/** A valued enum's cases: `enum Key: Int { W(87) }` is type `Int` and the case `W` with `87` as written. */
struct EnumValues {
    IrType type;
    std::vector<std::pair<std::string, std::vector<Expr>>> cases;
};

/** An untyped numeric literal operand: which kind of number it is. */
enum class LiteralOperand : uint8_t { INTEGER, REAL };

using SlotVariants = std::vector<std::pair<std::string, std::vector<IrType>>>;
using VariableScope = OrderedMap<std::string, std::shared_ptr<VariableSymbol>>;

struct SymbolTable {
    /** What type resolution resolved, for tooling (enabled only by analysis). */
    SemanticFactRecorder semanticFacts;
    /** What answers the program's `inject`s. */
    Definitions definitions;
    bool isKnownType(const std::string& name) const;
    /** What the analyzed unit's code resolves its members to, for stability warnings. */
    StabilityRecorder stability;

    // -- Functions (global) ---------------------------------------------------
    /** Fails "Function 'name' already defined" for a second definition. */
    void defineFunction(FunctionSymbol symbol);
    /** An additional lookup name for [symbol], keeping its emitted name. */
    void defineFunctionAlias(const std::string& alias, FunctionSymbol symbol);
    /** Lets the static functions of what a type alias names be called through the alias: `Place::at(3)`. */
    void nameStaticsOfAliases();
    /** A member declared on [owner] as a type-scoped constant or function, whatever scope declares the type. */
    const FunctionSymbol* lookupTypeStatic(const std::string& owner, const std::string& name) const;
    const FunctionSymbol* lookupFunction(const std::string& name) const;
    /** The global a static value `Owner::name` is stored as, or none. */
    /** The receiver-free property [name] denotes (`Vec3f::zero`), which is read without parentheses; null when it is none. */
    const FunctionSymbol* staticProperty(const std::string& name) const;
    std::optional<std::string> inferredStaticValue(const std::string& owner, const std::string& name) const;
    std::optional<std::string> inferredStatic(const std::string& owner, const std::string& name) const;
    void markFunctionReactive(const std::string& name);
    /** Takes back a member [defineMethod] gave a type. */
    void forgetMethod(const std::string& typeName, const std::string& methodName) {
        if (OrderedMap<std::string, std::string>* members = methods.get(typeName)) members->remove(methodName);
    }
    /** The generic functions called through copies made for the types of the calls (see TypeResolver::makeTypedCopies). */
    OrderedSet<std::string> copiedFunctions;
    /**
     * The parameters given by value that a function, or a lambda ([lambdaOwner]), changes. The caller goes on owning a
     * `Copy` one, so what is changed is a copy.
     */
    OrderedMap<std::string, OrderedSet<std::string>> changedParameters;
    /** The type parameters, by place, a generic pack that is `Copy` keeps values of: it is copied only where those are `Copy`. */
    OrderedMap<std::string, OrderedSet<int32_t>> keptArguments;
    static std::string lambdaOwner(uint64_t site) { return "{" + std::to_string(site) + "}"; }
    std::vector<std::string> allFunctionNames() const;

    // -- Structs, enums, error sets, slots ------------------------------------
    void defineStruct(StructType structType);
    /** Accepts a scope-qualified name, falling back to the final segment. */
    const StructType* lookupStruct(const std::string& name) const;
    std::vector<std::string> allStructNames() const;
    void defineEnum(const std::string& name, std::vector<std::string> variants);
    const std::vector<std::string>* lookupEnum(const std::string& name) const;
    void defineEnumValues(const std::string& name, EnumValues values);
    const EnumValues* lookupEnumValues(const std::string& name) const;
    void defineFail(const std::string& name, std::vector<std::string> variants);
    const std::vector<std::string>* lookupFail(const std::string& name) const;
    void defineSlot(const std::string& name, SlotVariants variants);
    const SlotVariants* lookupSlot(const std::string& name) const;
    /** The declared name a possibly scope-qualified type reference denotes. */
    std::string canonicalTypeName(const std::string& name) const;

    // -- Impl methods ------------------------------------------------------------
    void defineMethod(const std::string& typeName, const std::string& methodName, const std::string& funcName);
    std::optional<std::string> lookupMethod(const std::string& typeName, const std::string& methodName) const;
    /** The conversion [owner] declares to [target] (`impl Cast<Fahrenheit> for Celsius`); [member] is `operas`, `operas?` or `operas*`. */
    /** Whether `value as? [found]` shows the value it asks about: a number, a text or an enum's case is one of its own. */
    bool castLends(const IrType& found) const;
    std::optional<std::string> castMethod(const std::string& owner, const std::string& member, const std::string& target) const;
    std::vector<std::string> methodOwners() const;
    /** A unary operator's member - the bare name only. */
    std::optional<std::string> lookupUnaryOperator(const std::string& typeName, const std::string& operName) const;
    std::optional<std::string> lookupOperator(const std::string& typeName, const std::string& operName,
                                              const std::optional<std::string>& operandKey,
                                              const std::optional<LiteralOperand>& literal = std::nullopt) const;
    /** An operator declared on a primitive applied to an untyped literal: the primitive and the member. */
    std::optional<std::pair<std::string, std::string>> lookupLiteralReceiverOperator(const std::string& operName,
                                                                                    const std::string& operandKey,
                                                                                    LiteralOperand literal) const;

    // -- Universal infix calls ----------------------------------------------------
    void defineUniversalInfix(const std::string& methodName, const std::string& funcName) { universalInfix.set(methodName, funcName); }
    std::optional<std::string> lookupUniversalInfix(const std::string& methodName) const;

    // -- Specs, decorators, conformances ------------------------------------------
    void defineSpec(const std::string& name, std::vector<std::string> methodNames, std::optional<SpecCallback> callback = std::nullopt,
                    std::vector<std::string> typeParams = {}, OrderedMap<std::string, IrType> propTypes = {},
                    OrderedMap<std::string, SpecMethodSig> methodSigs = {}, std::vector<std::string> parentNames = {},
                    std::vector<std::string> requiredSpecs = {}, bool isBridge = false, std::vector<TypeRef> parents = {},
                    OrderedMap<std::string, TypeRef> typeDefaults = {});
    /** A spec method signature, walking the parent chain. */
    const SpecMethodSig* lookupSpecMethod(const std::string& specName, const std::string& methodName) const;
    /** [specName] and every spec it inherits from, breadth-first, each once. */
    std::vector<std::string> specAndAncestors(const std::string& specName) const;
    const IrType* lookupSpecProp(const std::string& specName, const std::string& propName) const;
    void defineDecorator(const std::string& name, const OrderedSet<DecoTarget>& targets = {},
                         const std::vector<DecoratorBinding>& bindings = {}, bool isBridge = false);
    /** Records a conformance; false when the same one is already recorded. `Order` brings `PartialOrder`. */
    bool defineConformance(const TraitConformance& conformance);
    bool implements(const std::string& typeName, const std::string& contractName, const std::vector<TypeRef>& typeArgs = {}) const;
    bool conformsTo(const std::string& typeName, const std::string& contractName) const;
    /** Whether a value of [type] may be duplicated with the compiler-supplied `clone`. */
    bool isClonable(const IrType& type) const;
    /** Whether [spec] is a spec that extends `Clone`. */
    bool extendsClone(const std::string& spec) const;
    const std::vector<TraitConformance>& allConformances() const { return conformances; }
    std::vector<std::string> specNames() const;
    const SpecSymbol* lookupSpec(const std::string& name) const;

    /** Conditional implementations used as dynamic interfaces must follow the spec's calling convention. */
    std::unordered_set<std::string> conditionalViews;

    // -- What the resolver decided, for lowering -------------------------------------
    void defineInferredMember(const ExprInferredMember& member, const std::string& typeName) { inferredMembers[member.site] = typeName; }
    std::optional<std::string> lookupInferredMember(const ExprInferredMember& member) const;
    void defineInferredConstruction(const ExprInferredMember& member, const TypeRef& type) {
        inferredConstructions[member.site] = type;
        if (declaresDefaults) declaredConstructions[member.site] = type;
    }
    /**
     * A default value is one expression, which every call leaving its argument out
     * checks for types of its own. What it builds is what its declaration says.
     */
    void settleDefaults() {
        for (const auto& [site, type] : declaredConstructions) inferredConstructions[site] = type;
    }
    /** Whether what is being checked is a default value where it is declared. */
    bool declaresDefaults = false;
    TypeRef lookupInferredConstruction(const ExprInferredMember& member) const;
    /** `alloc^ .[n]` where a buffer of slots of [stored] is expected (see IrTypePointer::stored), kept by the site of its `.()`. */
    void defineBufferSlots(const ExprInferredMember& member, const IrType& stored) { bufferSlots[member.site] = stored; }
    IrType lookupBufferSlots(const ExprInferredMember& member) const {
        auto found = bufferSlots.find(member.site);
        return found == bufferSlots.end() ? IrType{} : found->second;
    }
    void defineRangeBounds(const Expr& range, const TypeRef& type) { rangeBounds[structuralKey(range)] = type; }
    TypeRef lookupRangeBounds(const Expr& range) const;
    void defineWalkStride(const Expr& range, const TypeRef& stride) { walkStrides[structuralKey(range)] = stride; }
    TypeRef lookupWalkStride(const Expr& range) const;
    /** `.(args)` as the `Type<…>(args)` call the resolver decided it stands for, or null. */
    ExprCall* inferredConstructionCall(Arena& arena, const ExprInferredMember& expr) const;
    void defineLambdaType(const ExprLambda& lambda, const IrType& type) { lambdaTypes[lambda.site] = type; }
    IrType lookupLambdaType(const ExprLambda& lambda) const;
    void defineLambdaCaptures(const ExprLambda& lambda, const OrderedMap<std::string, CaptureMode>& captures) {
        lambdaCaptures[lambda.site] = captures;
    }
    OrderedMap<std::string, CaptureMode> lookupLambdaCaptures(const ExprLambda& lambda) const;
    /** The member or function an `inline` block is given to: its type (empty for a free function), its name, and its symbol. */
    struct InlineTarget {
        std::string owner;
        std::string name;
        std::string function;
        /** Whether copies of the block, one per instantiation, are given to different callees. */
        bool shared = false;
    };
    /** Records the callee of the `inline` parameter [block] is given to. */
    void defineInlineTarget(const ExprLambda& block, const std::string& owner, const std::string& name, const std::string& function);
    const InlineTarget* lookupInlineTarget(const ExprLambda& block) const;
    bool hasInlineTargets() const { return !inlineTargets.empty(); }
    /** A `break` or `continue` ([word]) that leaves an `inline` block, and the line it is on. */
    struct BlockLeave {
        std::string word;
        int32_t line = 0;
    };
    void defineBlockLeave(uint64_t block, const std::string& word, int32_t line) { blockLeaves.emplace(block, BlockLeave{word, line}); }
    const BlockLeave* lookupBlockLeave(const ExprLambda& block) const;
    bool hasBlockLeaves() const { return !blockLeaves.empty(); }
    /** The spec an `if` whose branches are different packs is, each branch seen as it. */
    void defineBranchSpec(const ExprIfExpr& choice, const IrType& spec) { branchSpecs[&choice] = spec; }
    IrType lookupBranchSpec(const ExprIfExpr& choice) const;
    /** What a binding that starts without a value holds, and how its type is written where that is known. */
    struct LateBinding {
        IrType type;
        TypeRef ref;
        /** Whether it is a borrow of a place, which it does not own. */
        bool lent = false;
    };
    /** What the binding [from] holds, if it is a late one, for its copy [to]. */
    void carryLateBinding(const Stmt& from, const Stmt& to);
    void defineLateBinding(const StmtVarDecl& binding, const LateBinding& holds) { lateBindings[&binding] = holds; }
    const LateBinding* lookupLateBinding(const StmtVarDecl& binding) const;
    /** Says what the variable [symbol], still in scope, holds, once that is known. */
    void settleVariable(const VariableSymbol& symbol, const LateBinding& holds);

    // -- Type aliases ------------------------------------------------------------------
    void defineAlias(const std::string& name, const TypeRef& type) { aliases.set(name, type); }
    const TypeRef* lookupAlias(const std::string& name) const { return aliases.get(name); }
    /** `Alias__member` under the type the alias names, or none. */
    std::optional<std::string> throughTypeAlias(const std::string& name) const;

    // -- Local variable scopes -------------------------------------------------------
    void pushScope() { scopes.emplace_back(); }
    void popScope() { scopes.pop_back(); }
    void defineVariable(VariableSymbol symbol);
    /** Defines the very symbol [symbol], keeping its identity. */
    void defineVariable(const std::shared_ptr<VariableSymbol>& symbol);
    /** An immutable snapshot with the innermost binding winning each spelling, unless it equals the one it shadows. */
    OrderedMap<std::string, std::shared_ptr<VariableSymbol>> visibleVariables() const;
    /** Copies the innermost scope's variables into [target]. */
    void exportCurrentScope(VariableScope& target) const;
    std::vector<std::string> allVariableNames() const;
    /** Every variable name visible from outside the innermost scope. */
    OrderedSet<std::string> enclosingVariableNames() const;
    /** True when [name] is declared only at the outermost scope - a global. */
    bool isGlobalOnly(const std::string& name) const;
    const VariableSymbol* lookupVariableInCurrentScope(const std::string& name) const;
    /** A variable, skipping [depth] scopes from the innermost. */
    const VariableSymbol* lookupVariableInUpperScope(const std::string& name, int32_t depth = 1) const;
    std::optional<int32_t> variableScopeIndexInUpperScope(const std::string& name, int32_t depth = 1) const;
    const VariableSymbol* lookupVariable(const std::string& name) const;
    /** A variable a function's own scopes declare: never a global. */
    const VariableSymbol* lookupLocal(const std::string& name) const;
    /** The scope still open that [symbol] is bound in, shadowed or not. */
    std::optional<int32_t> scopeIndexOf(const VariableSymbol& symbol) const;
    bool isInScope(const VariableSymbol& symbol) const { return scopeIndexOf(symbol).has_value(); }
    int32_t scopeDepth() const { return (int32_t)scopes.size(); }
    std::optional<int32_t> variableScopeIndex(const std::string& name) const;

    // -- State --------------------------------------------------------------------------
    OrderedMap<std::string, std::shared_ptr<FunctionSymbol>> functions;
    /** For each `__…` tail a function's name ends with, the first function defined with it. */
    std::unordered_map<std::string, std::string> functionsByTail;
    std::vector<VariableScope> scopes;
    OrderedMap<std::string, std::shared_ptr<StructType>> structs;
    OrderedMap<std::string, std::shared_ptr<std::vector<std::string>>> enums;
    /** type name -> (method name -> mangled function name). */
    OrderedMap<std::string, OrderedMap<std::string, std::string>> methods;
    OrderedMap<std::string, std::shared_ptr<SpecSymbol>> specs;
    std::vector<TraitConformance> conformances;
    std::unordered_map<uint64_t, IrType> lambdaTypes;
    std::unordered_map<uint64_t, OrderedMap<std::string, CaptureMode>> lambdaCaptures;
    std::unordered_map<uint64_t, InlineTarget> inlineTargets;
    std::unordered_map<uint64_t, BlockLeave> blockLeaves;
    std::unordered_map<const ExprIfExpr*, IrType> branchSpecs;
    std::unordered_map<const StmtVarDecl*, LateBinding> lateBindings;
    OrderedMap<std::string, std::shared_ptr<SlotVariants>> slots;
    /** Import aliases: alias name -> real (mangled) name. */
    OrderedMap<std::string, std::string> aliasMap;
    OrderedMap<std::string, std::shared_ptr<EnumValues>> enumValues;
    OrderedMap<std::string, std::shared_ptr<std::vector<std::string>>> fails;
    OrderedMap<std::string, std::string> universalInfix;
    std::unordered_map<int32_t, std::string> inferredMembers;
    std::unordered_map<int32_t, TypeRef> inferredConstructions;
    std::unordered_map<int32_t, TypeRef> declaredConstructions;
    std::unordered_map<int32_t, IrType> bufferSlots;
    /** Keyed by the node's equality key. */
    std::unordered_map<std::string, TypeRef> rangeBounds;
    std::unordered_map<std::string, TypeRef> walkStrides;
    OrderedMap<std::string, TypeRef> aliases;
    /**
     * Every variable symbol ever defined, kept alive for the table's lifetime:
     * passes key maps by a symbol's identity, and a freed symbol's address reused by a new one would alias a stale entry.
     */
    std::vector<std::shared_ptr<VariableSymbol>> allVariables;

  private:
    void indexTails(const std::string& name);
    bool isDeclaredType(const std::string& name) const;
    std::optional<std::string> literalReading(const std::vector<std::string>& typeNames, LiteralOperand literal) const;
    bool isUnaryMember(const std::string& mangled) const;
};

// Dumps of the symbol table, in the canonical format of base/dump.h.
void dumpValue(Dumper& d, const IrType& v, int ind);
void dumpValue(Dumper& d, const FunctionSymbol& v, int ind);
void dumpValue(Dumper& d, const VariableSymbol& v, int ind);
void dumpValue(Dumper& d, const StructField& v, int ind);
void dumpValue(Dumper& d, const StructType& v, int ind);
void dumpValue(Dumper& d, const SpecMethodSig& v, int ind);
void dumpValue(Dumper& d, const SpecSymbol& v, int ind);
void dumpValue(Dumper& d, const TraitConformance& v, int ind);
void dumpValue(Dumper& d, const EnumValues& v, int ind);
template <class T>
void dumpValue(Dumper& d, const std::shared_ptr<T>& v, int ind) {
    if (v) dumpValue(d, *v, ind);
    else d.nil();
}
/** The table, every entry in declaration order. */
void dumpTable(Dumper& d, const SymbolTable& table, int ind);

}  // namespace azora
