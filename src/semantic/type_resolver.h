// Semantic pass 2 - type resolution and
// checking of every body (assignments, returns, call arguments, borrows,
// moves, captures), on the CTCE-stabilized AST.
//
// One struct whose member functions are split by area over
// src/semantic/type_resolver/*.cpp (see tools/type-resolver-decls.sh, which
// generates the member declarations between MEMBERS BEGIN/END). The
// resolver's state is gathered here.
#pragma once

#include "base/ordered.h"
#include "frontend/ast.h"
#include "ir/ir_type.h"
#include "semantic/constraints.h"
#include "semantic/pack_specializer.h"
#include "semantic/semantic_pipeline.h"
#include "semantic/symbol_table.h"

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace azora {

/** A node's identity: the address of its kind struct. */
template <class H>
const void* nodeId(const H& h) {
    return std::visit(
        [](auto node) -> const void* {
            if constexpr (std::is_same_v<decltype(node), std::monostate>) {
                return nullptr;
            } else {
                return node;
            }
        },
        h.v);
}

struct TypeResolver {
    explicit TypeResolver(Arena& arena, SymbolTable& table) : arena(arena), table(table) {}
    TypeResolver(const TypeResolver&) = delete;
    TypeResolver& operator=(const TypeResolver&) = delete;

    Arena& arena;
    SymbolTable& table;

    /** A closure's borrow of [source] through [mode] (none: a non-escaping callable parameter). */
    struct ClosureBorrow {
        std::string source;
        std::optional<CaptureMode> mode;
        int32_t line = 0;
        bool operator==(const ClosureBorrow&) const = default;
    };

    /** A `using` frame or a member's receiver: the values a contextual parameter may take. */
    struct ContextFrame {
        std::vector<std::pair<Expr, IrType>> values;
        bool prefersMembers = false;
    };

    /** Saved suspension state, so a nested body restores what enclosed it. */
    struct SuspensionState {
        OrderedSet<std::string> borrows;
        bool past = false;
        OrderedSet<std::string> reported;
    };

    /** One open lambda body and what it may see of the scope around it. */
    struct LambdaFrame {
        int32_t floor = 0;
        std::optional<CaptureMode> defaultMode;
        OrderedMap<std::string, CaptureExclusion> excluded;
        OrderedMap<std::string, CaptureMode> inferred;
    };

    /** A borrow that is still live: the binding borrowed from, `x.!` (exclusive) or `x.&`, and where. */
    struct ActiveBorrow {
        std::string owner;
        bool exclusive = false;
        int32_t line = 0;
        bool operator==(const ActiveBorrow&) const = default;
    };

    /**
     * An argument a call borrows for its length - by its parameter (`p!`, `p&`)
     * or by what is written (`x.!`, `x.&`) - or is given (`take x`, `lend x`),
     * and the parameter it fills (none: the receiver).
     */
    struct CallBorrow {
        Expr value;
        std::optional<std::string> parameter;
        bool exclusive = false;
        /** `take` or `lend`: the callee owns the value for the call, which no other argument may then reach. */
        std::optional<OwnershipOp> gives;
        /** How many of the changes in [held] came before it. */
        size_t changesBefore = 0;
    };

    /** A written argument and the parameter type it fills, for the passed-on bound check. */
    struct PassedArgument {
        TypeRef parameter;
        Expr argument;
        /** None when the argument did not resolve. */
        IrType type;
    };

    /** Type-parameter bindings a call or construction made. */
    using Bindings = OrderedMap<std::string, std::vector<TypeRef>>;

    // -- State ------------------------------------------------------------------------------
    bool unsafeContext = false;
    std::optional<std::string> currentReceiverType;
    /** The module the impl under resolution was written in, for the privacy check. */
    std::optional<std::string> currentModule;
    /** Where each pack was declared. */
    std::unordered_map<std::string, std::optional<std::string>> packModules;
    bool reactiveContext = false;
    /** True while resolving an `async func` body. */
    bool asyncContext = false;
    /** Only the call immediately under `await` finishes before the enclosing expression continues. */
    const ExprCall* awaitedCall = nullptr;
    /** A prefix star immediately to the right of a multiplication. */
    const ExprDeref* multipliedDeref = nullptr;
    /** True while resolving an `annot` field's default. */
    bool inDecoratorFieldDefault = false;

    std::vector<std::string> errors;
    /** The declaration being resolved when each diagnostic was issued. */
    std::unordered_map<size_t, std::string> errorOwners;
    /** Literal arithmetic and the integer width the place it lands in asked for, by node identity. */
    std::unordered_map<const void*, IrType> literalWidths;
    /** Arithmetic on whole numbers in which only literals are real, by node identity: `count * 0.5`. */
    std::unordered_set<const void*> realOverWholes;
    /**
     * Member calls and tuple parts that lend a borrow, by node identity, and that
     * borrow as the member instantiated for its receiver declares it.
     */
    std::unordered_map<const void*, TypeRef> lentResults;
    /**
     * Calls whose result is a borrow, by node identity, and the arguments it
     * may borrow from (the receiver included): the parameters its origin fence
     * names, or every borrowed one when it names none.
     */
    std::unordered_map<const void*, std::vector<Expr>> lenders;
    /** Proven stored-field steps from the sole lender. Absent for opaque calls. */
    std::unordered_map<const void*, std::vector<std::string>> lentFields;
    /**
     * Calls whose result is no borrow but may hold one, by node identity, and
     * their arguments (the receiver included) with whether each is lent.
     */
    std::unordered_map<const void*, std::vector<std::pair<Expr, bool>>> givenTo;
    std::vector<SemanticUnresolvedSymbol> unresolved;
    /** What [makeTypedCopies] made: functions the program does not write, for lowering alone. */
    std::vector<TopLevel> typedCopies;
    /** Keyed by line, column, length and variant. */
    OrderedMap<std::string, SemanticRedundantVariantQualifier> redundantQualifiers;
    const Program* program = nullptr;

    /** [program]'s functions by name, the first declared of each name. */
    const Program* functionsByNameOf = nullptr;
    std::unordered_map<std::string, const FuncDecl*> functionsByName;

    std::vector<std::pair<const VariableSymbol*, int64_t>> stableArraySizes;
    /** Keyed by the binding's identity; the table keeps every symbol alive. */
    std::unordered_map<const VariableSymbol*, std::vector<ClosureBorrow>> closureBorrows;

    /** A parameter given by value: whose it is, a function's or a lambda's, and its name. */
    struct GivenParameter {
        std::string owner;
        const VariableSymbol* whole = nullptr;
    };
    /** The names of a parameter given by value and of parts of it. */
    std::unordered_map<const VariableSymbol*, GivenParameter> givenParameters;
    /** The line each is first changed at, by whose they are. */
    OrderedMap<std::string, OrderedMap<std::string, int32_t>> changedLines;
    /** Those of them the code reads other than to change them, by whose they are. */
    OrderedMap<std::string, OrderedSet<std::string>> readParameters;
    /** What the statement being resolved changes. */
    const VariableSymbol* changing = nullptr;

    /** The program's own scope members by bare name, each with the qualified spelling that reaches it. */
    OrderedMap<std::string, std::vector<std::string>> scopeMembers;
    /** Names of every declared type property. */
    std::vector<std::string> typePropertyNames;

    /** Error sets declared by the function being resolved (none: not failable). */
    std::optional<std::vector<std::string>> declaredFailSets;
    /** Where a failure passed on with `try` goes: to a `catch` around it or out of `main`, to who called the function, or - out of a
     *  closure, whose type has no place for one - nowhere. */
    enum class Failures : uint8_t { HANDLED, CALLER, LOST };
    Failures failures = Failures::HANDLED;
    /** Checks that [method] fails with nothing the spec [item] implements does not declare. */
    void checkFailsAsPromised(const TopLevelImpl& item, const FuncDecl& method);
    /** What the call or property [value] is declared to answer, where that is known. */
    TypeRef failableResult(const Expr& value);
    /** Checks that the function declares what [attempt] passes on. */
    void checkPassesOn(const ExprTryPropagate& attempt);
    /** Resolves code whose failures go to [where]. */
    void withFailures(Failures where, const std::function<void()>& resolve);
    /** The borrow origins the current function's return type names. */
    std::optional<std::vector<std::string>> declaredOrigins;
    /** Names bound to a borrow by the current signature. */
    OrderedSet<std::string> borrowedNames;
    /** The subset of [borrowedNames] bound by a shared borrow. */
    OrderedSet<std::string> sharedBorrowedNames;
    /** Parameters lent to the current function (`name: lend T`), which it must give back. */
    OrderedSet<std::string> lentNames;
    /** Borrowed parameters of the suspendable function being resolved. */
    OrderedSet<std::string> suspendableBorrows;
    bool pastSuspension = false;
    OrderedSet<std::string> reportedSuspended;

    /** Type parameters of the function being resolved (erased to `Any` in types). */
    OrderedSet<std::string> currentFuncTypeParams;
    /** Whether the function being resolved is an `inline func`, whose body is worked out per call. */
    bool inInlineFunction = false;
    /** The specs each type parameter in scope is declared to conform to, with what they imply. */
    OrderedMap<std::string, Bounds::BoundSet> currentTypeParamBounds;
    /** The optional bindings a test has proven non-null here, each with the binding it was proven for. */
    OrderedMap<std::string, const VariableSymbol*> narrowed;
    /** Receivers of `.require()` / `.take()`: never narrowed. */
    std::vector<const ExprIdentifier*> unwrapReceivers;
    bool nonNullGenericReturn = false;
    /** Whether the function being resolved declares a borrowed result (`T&|self|`), so a returned place is lent, not given. */
    bool returnsBorrow = false;
    /** The result the function being resolved declares. */
    TypeRef returnRef;
    /** True while resolving something a test-scope declaration may be used from. */
    bool testContext = false;
    /** The program has a `main` or a test of its own, so everything it needs is in it. */
    bool runs = false;
    std::vector<LambdaFrame> lambdaFrames;

    std::optional<std::vector<IrType>> expectedLambdaParamTypes;
    std::optional<std::vector<IrType>> expectedLambdaReceiverTypes;
    IrType expectedLambdaCallable;
    /** The type the place a call's result lands in asks for (`fin x: Double = same(0.1)`), from `seedExpectedValue`. */
    std::unordered_map<const ExprCall*, IrType> expectedCallResults;
    /** The variant enum the place a case is built for (`Maybe.Some(3)`) expects. */
    std::unordered_map<const ExprMethodCall*, IrType> expectedCases;
    /** The type the place an `if` expression's value lands in asks for, from `seedExpectedValue`. */
    std::unordered_map<const ExprIfExpr*, IrType> expectedBranchTypes;
    /** The types of the two branches of an `if` that sees them as a spec. */
    std::unordered_map<const ExprIfExpr*, std::pair<IrType, IrType>> specBranchTypes;
    /** The return types an open lambda body has produced so far (none: not in a lambda). */
    std::optional<std::vector<IrType>> lambdaReturnTypes;
    /** The capture default a lambda passed to an `inline` callable parameter gets. */
    std::optional<CaptureMode> inlineCallableDefault;
    /** The lambda whose body is being resolved, and the loops open inside it: what `break` and `continue` can reach. */
    struct OpenLambda {
        uint64_t site = 0;
        /** Whether it is given to an `inline` parameter, so it may leave the call it is given to. */
        bool isInlineBlock = false;
        int32_t loops = 0;
        std::vector<std::string> labels;
    };
    std::vector<OpenLambda> openLambdas;
    /** An array an open `for` walks: where it is, whose variable that is, and what was open where the loop began. */
    struct WalkedArray {
        std::vector<std::string> place;
        const VariableSymbol* root = nullptr;
        int32_t line = 0;
        size_t lambdas = 0;
        int32_t leaving = 0;
        /** The loop itself takes out what it gives away, and leaves: `kept = take x`, `xs.removeAt(i)`, `break`. */
        bool mended = false;
        /** The variable of the loop, and the line it is given away at, or 0. */
        const VariableSymbol* row = nullptr;
        int32_t taken = 0;
        /** Whether the function may be left from inside the loop. */
        bool returns = false;
    };
    std::vector<WalkedArray> walkedArrays;
    /** The arrays, among [movedBindings], that are still there but whose elements a loop took. */
    OrderedSet<std::string> emptiedArrays;
    /** How many of the open blocks go on to `break`, `return` or fail after the statement being resolved. */
    int32_t leavingBlocks = 0;
    std::deque<ContextFrame> contextualValues;
    /**
     * Borrows held by the bindings of the body being resolved, keyed by the
     * binding's identity: another binding of the same name holds none of them,
     * and one whose scope has closed holds its own no longer.
     */
    OrderedMap<const VariableSymbol*, ActiveBorrow> activeBorrows;
    /** Borrows created while resolving the current expression, dropped after it. */
    std::vector<ActiveBorrow> pendingBorrows;
    /** Locals declared with a borrow type (`var x: T& = …`), by identity: assigning one re-points it. */
    std::vector<const VariableSymbol*> borrowBindings;
    std::optional<std::string> currentMemberName;
    std::optional<std::string> undeclaredReturnOf;
    OrderedMap<std::string, int32_t> movedBindings;
    /** The members `impl … for Tuple<...T>` declare. */
    std::unordered_set<std::string> tupleTemplateMembers;
    /** Tuple shapes whose impl members were asked for before they were specialized (a list-keyed ordered set). */
    OrderedMap<std::string, std::vector<TypeRef>> tupleDemands;
    /** Generic applications already validated, so a repeated use costs one set lookup. */
    std::unordered_set<std::string> validatedSpecializations;
    /** Pack declarations by name (the last of each name), computed on first use. */
    std::unordered_map<std::string, const TopLevelPack*> genericDeclarations;
    bool genericDeclarationsBuilt = false;
    /** `variant enum` and `variant error` declarations by name (the last of each name), computed on first use. */
    std::unordered_map<std::string, const TopLevelSlot*> slotDeclarations;
    bool slotDeclarationsBuilt = false;
    /** One specializer per resolver, made on first use, so its cache spans the whole resolution. */
    std::unique_ptr<PackSpecializer> packSpecializerStorage;
    PackSpecializer& packSpecializer() {
        if (!packSpecializerStorage) packSpecializerStorage = std::make_unique<PackSpecializer>(arena, table);
        return *packSpecializerStorage;
    }

    /** Runs [block] with what [condition] proves for [outcome] added to [narrowed]. */
    template <class F>
    auto narrowing(const Expr& condition, bool outcome, F&& block) -> decltype(block()) {
        OrderedMap<std::string, const VariableSymbol*> saved = narrowed;
        for (const auto& [name, symbol] : narrowedBy(condition, outcome)) narrowed.set(name, symbol);
        struct Restore {
            TypeResolver& self;
            OrderedMap<std::string, const VariableSymbol*> saved;
            ~Restore() { self.narrowed = std::move(saved); }
        } restore{*this, std::move(saved)};
        return block();
    }

    /** Runs [block] with nothing narrowed - a lambda's body. */
    template <class F>
    auto unnarrowed(F&& block) -> decltype(block()) {
        struct Restore {
            TypeResolver& self;
            OrderedMap<std::string, const VariableSymbol*> saved;
            ~Restore() { self.narrowed = std::move(saved); }
        } restore{*this, std::move(narrowed)};
        narrowed = {};
        return block();
    }

    // -- The borrows bindings hold, and what ends them (held_borrows.cpp) ------------------------------
    /**
     * A place: a variable and the fields and elements from it on, or only somewhere inside of that, when a call lent it. The
     * value named may only hold the borrow of the place, in the field that [through] leads to.
     */
    struct HeldPlace {
        const VariableSymbol* root = nullptr;
        std::vector<std::string> steps;
        bool inside = false;
        std::vector<std::string> through;
    };
    /** What a binding that starts without a value has been given so far. */
    struct LateValue {
        struct Given {
            Expr value;
            IrType type;
            TypeRef ref;
        };
        const StmtVarDecl* binding = nullptr;
        std::vector<Given> given;
        /** What any of them borrows. */
        std::vector<HeldPlace> places;
        bool lent = false;
        /** Something about a value was reported already. */
        bool failed = false;
    };
    std::unordered_map<const VariableSymbol*, LateValue> lateValues;
    /** What a binding borrows: the places it may be, what it is there, and the scope the binding is in. */
    struct HeldBorrow {
        std::vector<HeldPlace> places;
        IrType type;
        int32_t scope = 0;
        /** The original call when a compound assignment saves its receiver. */
        std::string spelling;
    };
    /** What ended a borrow, as a message goes on after "line 4", and that line. */
    struct EndedBorrow {
        std::string what;
        int32_t line = 0;
    };
    using EndedBorrows = OrderedMap<const VariableSymbol*, EndedBorrow>;
    /** An array changed its length; another value was put in a place, or none; a call was given a place it may change. */
    enum class ChangeKind { RESIZED, REPLACED, PASSED };
    /** A change of what is at [places], the names of one place; [type] is what is there, or an element of it. */
    struct PlaceChanged {
        ChangeKind kind;
        std::vector<HeldPlace> places;
        IrType type;
        EndedBorrow ended;
    };
    /** Where the borrows of outer bindings are used in code that may run again, and which of them it borrowed anew first. */
    struct HeldUses {
        OrderedMap<const VariableSymbol*, int32_t> lines;
        std::set<const VariableSymbol*> renewed;
    };
    /** All of that for the body being resolved. */
    struct HeldState {
        OrderedMap<const VariableSymbol*, HeldBorrow> borrows;
        EndedBorrows ended;
        /** Borrows a `defer` uses, which runs after what follows it. */
        OrderedMap<const VariableSymbol*, int32_t> deferred;
        std::vector<HeldUses> uses;
        std::vector<PlaceChanged> changes;
        /** The variable around a lambda each captured one is. */
        std::unordered_map<const VariableSymbol*, const VariableSymbol*> capturedFrom;
    };
    HeldState held;
    /** Calls that build a pack or a case with `T&` or `T!` fields, by node identity, and what those fields are given. */
    std::unordered_map<const void*, std::vector<std::pair<std::string, Expr>>> borrowingFields;
    /** What a value borrows that ends before the value might: locals, by name, and temporaries, which have none. */
    struct Passing {
        bool temporary = false;
        std::vector<const VariableSymbol*> locals;
        void add(const Passing& more);
    };
    /** What ends when the place a binding names does - itself, for an owner - and what the value in it borrows. */
    struct BindingShows {
        Passing place;
        Passing held;
    };
    std::unordered_map<const VariableSymbol*, BindingShows> bindingShows;
    /** Calls that build a case of a variant enum, by node identity. */
    std::unordered_set<const void*> builtCases;
    /** The types of calls and of parts read off a value, by node identity. */
    std::unordered_map<const void*, IrType> partTypes;
    /** What is at the places calls and indexing lend, by node identity. */
    std::unordered_map<const void*, IrType> lentTypes;

    // MEMBERS BEGIN (generated by tools/member-decls.py)
    // borrows.cpp
    /** The borrow the binding [name] means here holds; none when it holds none. */
    const ActiveBorrow* borrowHeldBy(const std::string& name);
    std::vector<TypeResolver::ActiveBorrow> liveBorrowsOf(const std::string& owner);
    void checkBorrowConflict(const std::string& owner, bool exclusive, int32_t line);
    void checkNotMutablyBorrowed(const std::string& name, int32_t line);
    std::optional<TypeResolver::CallBorrow> callBorrow(const Expr& arg, int32_t index, const FunctionSymbol& func, bool receiver = false);
    bool lendsMutably(const Expr& value);
    void rememberLenders(const void* call, const FunctionSymbol& func, const std::vector<std::pair<int32_t, Expr>>& passed);
    std::vector<std::vector<std::string>> borrowedPlaces(const Expr& value);
    bool samePlaceMayBeReached(const std::vector<std::string>& a, const std::vector<std::string>& b);
    bool refusedAsAPendingBorrow(const Expr& earlier, const Expr& later);
    void checkCallBorrowsApart(const std::vector<CallBorrow>& borrows, const std::string& callee, int32_t line, const std::vector<ActiveBorrow>& before);
    void checkImplicitBorrowsFree(const std::vector<CallBorrow>& borrows, const std::vector<std::vector<std::vector<std::string>>>& places, const std::string& callee, int32_t line, const std::vector<ActiveBorrow>& before);
    // -- What is given away, and where that is known (moves.cpp) --------------------------------------
    /** What one of several ways through the code moved, and whether that way goes on after them. */
    struct Branch {
        OrderedMap<std::string, int32_t> moved;
        EndedBorrows ended;
        bool ends = false;
    };
    /** A loop whose body is being resolved: what is moved where it goes on to its next turn, and where it is left. */
    struct OpenLoop {
        std::optional<std::string> label;
        OrderedMap<std::string, int32_t> again;
        OrderedMap<std::string, int32_t> left;
        EndedBorrows endedAgain;
        EndedBorrows endedLeft;
    };
    std::vector<OpenLoop> openLoops;
    /** Whether nothing after the statement just resolved runs: it left the block. */
    bool pathEnds = false;
    /** The scope the name of each entry of [movedBindings] was found in. */
    OrderedMap<std::string, int32_t> movedScopes;
    /** Runs [body], one of several ways; [movedBindings] is left as it was. Names of scopes from [outer] on end with it. */
    Branch inBranch(const std::function<void()>& body, std::optional<int32_t> outer = std::nullopt);
    /** After [branches], all the ways there are where [all] says so: what any that goes on moved may be gone. */
    void goOnFrom(const std::vector<Branch>& branches, bool all);
    /** `break` or `continue` of the loop [label]: what is moved here is moved there. */
    void jumps(bool leaves, const std::optional<std::string>& label);
    /** Answers what [body], the turns of a loop, moved: names of its own too. */
    OrderedMap<std::string, int32_t> inLoop(const std::optional<std::string>& label, const std::function<void()>& body, const Expr& condition = Expr{});
    /** Runs [body], the turns of a loop over the array [walked], by its variable [row] of an [element] each. */
    void walking(const Expr& walked, const std::string& row, const IrType& element, int32_t line,
                 const std::function<OrderedMap<std::string, int32_t>()>& body);
    /** Runs [body], the turns of a loop by its variable [row]; answers the line [row] is given away at, or 0. */
    int32_t takenOf(const std::string& row, const std::function<void()>& body);
    /** Whether giving away a [type] leaves its place empty: a number or a text is still there. */
    static bool leavesItsPlace(const IrType& type);
    void markMoved(const std::string& place, const std::string& root, int32_t line);
    /** [name], a place taken from, is whole again. */
    void placeRestored(const std::string& name);
    /** Refuses to give back, at the end of a body, an array of the caller's, one of [borrowed], whose elements a loop took. */
    void checkBorrowedArraysWhole(const OrderedSet<std::string>& borrowed);
    /** Refuses a change ([verb]: "add to") of how many elements the array [changed] has, while a loop around it walks it. */
    void checkNotWalked(const Expr& changed, const std::string& verb, int32_t line);
    void checkNotWalked(const std::vector<std::string>& place, const std::string& verb, int32_t line);
    /** Checks that the loop a `break` or `continue` ([word]) leaves is one it can reach from a lambda. */
    void checkLeavesLoop(const std::string& word, const std::optional<std::string>& label, int32_t line);
    void checkNotGivenToBorrow(const Expr& arg, int32_t index, const FunctionSymbol& func, const std::string& callee, int32_t line);
    bool isLend(const Expr& arg);
    void checkLend(const Expr& arg, int32_t index, const FunctionSymbol& func, const std::string& callee, int32_t line);
    void recordMove(const Expr& target, int32_t line);
    std::optional<std::string> movablePath(const Expr& target);
    const ExprIdentifier* pathRoot(const Expr& target);
    void checkFieldMoveAccess(const Expr& target, OwnershipOp op, int32_t line);
    std::optional<std::string> movableRootName(const Expr& target);
    bool isBoundInsideCurrentLambda(const std::string& name);
    void checkCaptureMode(const Capture& capture, const IrType& type);
    void checkNotMoved(const std::string& name, int32_t line);
    std::optional<std::string> ownedPlaceSpelling(const Expr& value);
    /** [value] as it is written, where it is a place that may only be looked at: what a call lends, or a part of a shared borrow. */
    std::optional<std::string> onlyLentPlace(const Expr& value);
    IrType storedPlaceType(const Expr& value);
    bool isComputedMember(const ExprMember& member);
    std::string borrowSpelling(const Expr& value);
    bool rootIsBorrowed(const std::string& spelling);
    /** Whether [func] only borrows what its parameter [index] is given: `p: T&`, `p: T!`, or either as an optional. */
    bool borrowsParameter(const FunctionSymbol& func, int32_t index);
    /** Refuses a value just made as what the `var` [name], [declared] an optional borrow, is to show: nothing would own it. */
    void checkOnlyShown(const Expr& value, const TypeRef& declared, const std::string& name, int32_t line);
    /**
     * The borrow [value] lends when it is a call whose declared result is one
     * (`view()` of `func view(): Box&`) or a reference cast (`x as Box&`): what
     * someone else owns, to read or change in place, never to own.
     */
    const TypeRefReference* lentBorrow(const Expr& value);
    /** The borrow a call or a computed property lends where that may also be absent or fail: `find(id)` of `func find(id: Int): Mesh&?`. */
    const TypeRefReference* lentIfThere(const Expr& value);
    /** Whether [value] reads a part of a tuple: `row.1`. */
    bool isTuplePart(const Expr& value);
    /** The place an optional [value] of [type] is seen in when a fixed name is bound to it, which leaves it there; none for a value of its own. */
    std::optional<std::string> shownBy(const Expr& value, const IrType& type);
    /** Why the name [name] has nothing to give away: it only shows what someone else owns. */
    std::optional<std::string> showsOnly(const std::string& name);
    /** The declared result of the call [value] is; none for anything else. */
    bool isInstance(const Expr& value);
    TypeRef callResultRef(const Expr& value);
    /** The call or cast at the root of [target]'s path that lends a borrow; none when nothing does. */
    Expr lendingRoot(const Expr& target);
    /** `view()`, `holder.peek()`, `shared as Box&`: a lending expression as a message shows it. */
    std::string lentSpelling(const Expr& value);
    /** The borrow [lender] lends as its caller sees it: `Slot<Int>&`, not the declared `Slot<T>&`. */
    std::string lentTypeSpelling(const Expr& lender);
    // builtins.cpp
    const IrTypeNamed* userDerefType(const IrTypeNamed& type);
    std::string sourcePackTypeName(const std::string& internalName, const OrderedSet<std::string>& visiting = {});
    std::string sourceTypeName(const IrType& type, const OrderedSet<std::string>& visiting);
    IrType resolveStringMethod(const std::string& name, const std::vector<Expr>& args, int32_t line);
    IrType resolveArrayMethod(const std::string& name, const std::vector<Expr>& args, const IrTypeArray& arrType, int32_t line);
    IrType resolveBuiltinMethod(const Expr& receiver, const IrType& receiverType, const std::string& name, const std::vector<Expr>& args, int32_t line);
    bool resolveLookup(const Expr& value, const IrTypeArray& array, int32_t line);
    IrType resolveElement(const Expr& value, const IrType& element, const char* verb, const char* into, int32_t line);
    IrType resolveSetMethod(const std::string& name, const std::vector<Expr>& args, const IrTypeSet& set, int32_t line);
    IrType resolveMapMethod(const std::string& name, const std::vector<Expr>& args, const IrTypeMap& map, int32_t line);
    void checkOperatorUse(const std::string& name, const std::string& mangled, const IrType& operand, int32_t line, const Expr& operandExpr = Expr{}, const IrType& receiver = IrType{}, const Expr& receiverExpr = Expr{});
    void checkSpecOwnerBound(const std::string& name, const IrTypeNamed& receiver, const Expr& clause, const Expr& receiverExpr, int32_t line);
    void checkOwnerBound(const std::string& name, const IrTypeNamed& receiver, const FunctionSymbol& func, const Expr& receiverExpr, int32_t line);
    // calls.cpp
    IrType resolveCall(ExprCall& expr);
    IrType resolveConstruction(ExprCall& expr, const StructType& structType, const std::string& calleeName);
    IrType resolveFunctionCall(ExprCall& expr);
    IrType resolveNamedClosure(const VariableSymbol& v, const std::string& name, ExprCall& expr);
    std::optional<IrType> resolveGenericCall(ExprCall& expr, const FunctionSymbol& func, const FuncDecl& funcDecl, const std::vector<Expr>& effectiveArgs, const std::vector<IrType>& argTypes, const OrderedMap<int32_t, std::optional<int64_t>>& spreadSizes, const OrderedMap<std::string, TypeRef>& fromResult);
    bool takesItsTypeFromContext(const Expr& arg);
    // typed_copies.cpp
    /** A call of generic [callee] whose types are known. */
    struct GenericCall {
        /** Where the call keeps the name of the copy it is to call. */
        std::optional<std::string>* copy = nullptr;
        /** The function, or the symbol of the member. */
        std::string callee;
        std::vector<TypeRef> arguments;
    };
    std::vector<GenericCall> genericCalls;
    /** Copies that would hold one buffer as typed slots and as erased ones: their calls reach the generic code (see copyKey). */
    OrderedSet<std::string> refusedCopies;
    bool mixesBuffers = false;
    /** The function being checked, or the symbol of the member. */
    std::string checkedFunction;
    /** The functions and members whose bodies compute with a value of a type parameter of theirs. */
    OrderedSet<std::string> computingFunctions;
    /** Each generic function and the generic functions that call it at types of their own parameters. */
    OrderedMap<std::string, OrderedSet<std::string>> genericCallers;
    IrType seenHere(const IrType& type);
    void noteComputed();
    void noteTypeAsked(const IrType& source);
    bool takesAny(const std::string& callee);
    IrType heldType(const Expr& value, const IrType& type);
    void rememberCheckedCast(const Expr& expr, const IrType& source, const IrType& target);
    void noteReturnedClosure(const TypeRef& result);
    void noteErasedCase(const IrType& type);
    void noteErasedCopy(const IrType& type);
    std::vector<TypeRef> heldByAnys(const std::string& symbol, const FuncDecl& callee, const std::vector<Expr>& given, const std::vector<IrType>& types);
    void rememberGenericCall(ExprCall& call, const FuncDecl& callee, const std::vector<TypeRef>& arguments, const std::vector<Expr>& given,
                             const std::vector<IrType>& givenTypes);
    void rememberMemberCall(std::optional<std::string>& copy, const Expr& target, const IrTypeNamed& receiver, const FunctionSymbol& member,
                            const Bindings& own, const std::vector<Expr>& given = {}, const std::vector<IrType>& givenTypes = {});
    void rememberOperator(const Expr& target, const IrTypeNamed& receiver, const FunctionSymbol& member);
    std::deque<std::optional<std::string>> operatorCopies;
    void passOnTypes(const std::string& callee);
    void rememberTypedCall(std::optional<std::string>& copy, const std::string& callee, std::vector<TypeRef> arguments,
                           const std::vector<TypeRef>& held);
    /** A member of a generic type, or a generic member. */
    struct GenericMember {
        const TopLevelImpl* item = nullptr;
        const FuncDecl* method = nullptr;
    };
    std::optional<GenericMember> declaredMember(const std::string& symbol);
    std::vector<std::string> typeParamsOf(const std::string& name) const;
    std::unordered_map<std::string, GenericMember> genericMembers;
    const Program* genericMembersOf = nullptr;
    std::optional<std::string> makeTypedCopy(const GenericCall& request);
    std::vector<std::string> makeTypedCopies();
    TypeRef parameterTypeAfter(const FunctionSymbol& func, const FuncDecl* decl, size_t index, const std::vector<IrType>& earlier);
    OrderedMap<std::string, TypeRef> literalBindingsFromResult(const ExprCall& expr, const FunctionSymbol& func, const FuncDecl& decl, const std::vector<Expr>& args);
    // checks.cpp
    void checkIntegerLiteral(const Expr& expr, const IrType& type);
    std::optional<std::string> integerLiteralText(const Expr& expr);
    bool isUntypedDoubleLiteral(const Expr& expr);
    bool isUntypedIntLiteral(const Expr& expr);
    std::optional<int64_t> untypedIntLiteral(const Expr& expr);
    bool isLiteralArithmetic(const Expr& expr);
    bool isLiteralOperand(const Expr& expr);
    bool isRealLiteralArithmetic(const Expr& expr);
    bool isRealOperand(const Expr& expr);
    bool isUntypedReal(const Expr& expr);
    void noteRealOverWholes(const Expr& whole, const IrType& left, const IrType& right);
    bool isLiteralValue(const Expr& expr);
    bool isUntypedLiteral(const Expr& expr);
    bool isLiteralBoundCall(const Expr& expr);
    std::vector<Expr> literalLeaves(const Expr& expr);
    void seedLiteralWidth(const Expr& expr, const IrType& width);
    const VariableSymbol* writeRoot(const Expr& target);
    void resolveExchange(const StmtExchange& stmt);
    std::string loopVariableWrite(const std::string& name, int32_t line);
    bool checkValueMutable(const Expr& target, int32_t line, const std::string& what);
    /** Reports, and answers true, when [target]'s path starts at a call that lends a shared borrow (`view().n = 5`). */
    bool refusesLentWrite(const Expr& target, int32_t line, const std::string& what);
    std::optional<std::string> sharedBorrowOf(const VariableSymbol& root);
    /** Reports, and answers true, when [root] is the owner and a shared borrow of it is still live. */
    bool frozenBySharedBorrow(const VariableSymbol& root, int32_t line, const std::string& what);
    IrType readonlyPointerOnWritePath(const Expr& target);
    bool writesThroughPointer(const Expr& target);
    IrType pathType(const Expr& expr);
    void requireUnsafeForUnion(const std::string& name, int32_t line);
    IrType resolveUnionCtor(const ExprCall& expr, const StructType& unionType);
    // compat.cpp
    bool isCompatible(const IrType& declared, const IrType& actual);
    bool typeArgumentsConflict(const IrType& declared, const IrType& actual);
    void unifyTypeArguments(const TypeRef& pattern, const IrType& actual, const OrderedSet<std::string>& params, Bindings& bindings);
    bool mentionsUnbound(const TypeRef& ref, const OrderedSet<std::string>& params, const Bindings& bindings);
    bool namesTypeParameter(const IrType& type);
    TypeRef substituteTypeParams(const TypeRef& ref, const Bindings& bindings);
    bool sameTypeName(const std::string& written, const std::string& resolved);
    const IrTypeNamed* seenAsSpec(const IrTypeNamed& actual, const std::string& spec);
    IrType subscriptArgument(const Expr& operand, const IrType& expected, const IrType& owner, int32_t line, const std::string& role = "index", IrType resolved = {});
    std::string unmetCondition(const IrTypeNamed& actual, const std::string& spec);
    std::string conformanceNote(const IrType& expected, const IrType& actual);
    bool conformsAsSpec(const IrTypeNamed& declared, const IrTypeNamed& actual);
    bool typeArgumentsAgree(const IrType& declared, const IrType& actual);
    IrType literalAdopting(const Expr& branch, const IrType& type, const IrType& other);
    IrType joinExpressionTypes(const IrType& first, const IrType& second, int32_t /*line*/, const std::string& /*construct*/);
    IrType joinBranches(const ExprIfExpr& choice, const IrType& first, const IrType& second);
    IrType promote(const IrType& a, const IrType& b);
    std::optional<std::string> operandKeyOf(const IrType& type);
    void checkReplacedParameter(const StmtAssignment& stmt, const IrType& type);
    bool resolvesInPlace(const std::optional<TokenType>& compoundOp, const Expr& desugared, const IrType& targetType);
    std::optional<std::string> compoundAssignMemberName(TokenType op);
    bool comparesEqual(const std::string& typeName);
    IrType resolveBinaryType(TokenType op, const IrType& leftIn, const IrType& rightIn, int32_t line, const Expr& operand = Expr{}, const Expr& receiverExpr = Expr{});
    // expressions.cpp
    IrType resolveExpr(const Expr& expr);
    IrType resolveExprInner(const Expr& expr);
    IrType resolveIdentifier(const ExprIdentifier& expr);
    IrType resolveUpperScopeAccess(const ExprUpperScopeAccess& expr);
    IrType resolveUnary(const ExprUnary& expr);
    IrType resolveIncDec(const ExprIncDec& expr);
    IrType resolveBinary(const Expr& whole);
    IrType resolveMapLiteral(ExprMapLit& expr);
    // held_borrows.cpp
    /** The borrow a call of a function returning [type] lends, also where it may be absent or fail; none when it lends none. */
    const TypeRefReference* lentOrNone(const TypeRef& type);
    /** The variable [symbol] is: the one around the lambda, for one it captured. */
    const VariableSymbol* ownerOf(const VariableSymbol* symbol);
    /** Goes on from [place] by [step]; false when the borrow it stands for is not on that way. */
    bool stepInto(HeldPlace& place, const std::string& step);
    /** Where [value] is, once for each thing it may be: what a binding borrows counts beside the binding. */
    std::vector<TypeResolver::HeldPlace> placesOf(const Expr& value);
    /** Whether [value] is what a call lends, where that may also be absent or fail. */
    bool lendsFrom(const Expr& value);
    /** What a binding that is given [value] borrows, [borrowed] when it borrows [value] itself. */
    std::vector<TypeResolver::HeldPlace> placesHeldBy(const Expr& value, bool borrowed);
    /** Whether a borrow of a [type] is one of a place: a number, a text or a bare enum is read when it is borrowed. */
    bool holdsPlace(const IrType& type);
    /** The binding [name] borrows [places] from here on, whatever it did before. */
    void holdBorrow(const std::string& name, std::vector<HeldPlace> places);
    /** Checks that what [name] borrows, if it does, is still where it was. */
    void checkHeldBorrow(const std::string& name, int32_t line);
    void reportEnded(const std::string& name, const EndedBorrow& ended, int32_t line);
    /** Whether [change] may move or free the [type] at [place]; with [whereItIs] the borrow is of the place an array is held in, which stays when the array moves. */
    bool endsBorrowOf(const HeldPlace& place, const IrType& type, const PlaceChanged& change, bool whereItIs = false);
    void placeChanged(ChangeKind kind, const Expr& place, const IrType& type, const std::string& what, int32_t line);
    void collectionChanged(const ExprMethodCall& call, const IrType& element);
    void variableReplaced(const std::string& name, const IrType& type, int32_t line);
    void elementReplaced(const StmtIndexAssign& stmt, const IrType& element);
    void fieldReplaced(const Expr& target, const std::string& field, const IrType& type, int32_t line);
    /** What a call to [callee] with [borrows] may change. */
    void callChanges(const std::vector<CallBorrow>& borrows, const std::string& callee, int32_t line);
    void placeChanged(PlaceChanged change);
    /** An argument is borrowed where it is written, and the ones after it are worked out before the call begins: checks that none of those moved it. */
    void checkArgumentsStillThere(const std::vector<CallBorrow>& borrows, int32_t line);
    /** `list.edit(0).x = value`: checks that [value], which changed all after the first [since] changes, left where it is what a call lent for [target]. */
    void checkLentTarget(const Expr& target, const IrType& type, size_t since, int32_t line);
    /** What a call of the function value [name] with [args] may change: what it is given to change, and what [closure] captured so. */
    void closureChanges(const VariableSymbol* closure, const std::string& name, const IrTypeFunction& type, const std::vector<Expr>& args, int32_t line);
    /** Checks that no change after the first [since] ones moved or freed [value], a [type] borrowed before them. */
    void checkStillThere(const Expr& value, const IrType& type, size_t since, int32_t line, bool whereItIs = false);
    /** Whether an [outer] may have an [inner] in it. */
    bool mayHold(const IrType& outer, const IrType& inner);
    /** Whether the type [outer] tells of an array, a set or a map of [inner] values in it. */
    bool keepsArrayOf(const IrType& outer, const IrType& inner);
    /** Whether [is] holds for [outer] or a type a value of it owns, an element of a collection or not. */
    bool typeHas(const IrType& outer, const std::function<bool(const IrType& type, bool element)>& is);
    /** Runs [body], one of several ways; answers what it ended, which is left as it was. */
    TypeResolver::EndedBorrows endedIn(const std::function<void()>& body);
    void endBorrows(const EndedBorrows& ended, EndedBorrows& into);
    void noteHeldUses(const Expr& condition);
    /** Checks what was [ended] in code that runs again against how that code [uses] borrows from outside scope [outer]. */
    void checkNextTurn(const EndedBorrows& ended, const HeldUses& uses, int32_t outer);
    // inferred.cpp
    ExprInferredMember* inferredHead(const Expr& expr);
    void seedInferredReceiver(const Expr& argument, const IrType& expected);
    void seedExpectedValue(const Expr& expr, const IrType& expected);
    bool isExplicitVariantReference(const Expr& expr);
    void recordRedundantVariantQualifier(const Expr& expr, const IrType& expected);
    std::optional<std::string> elementOwnerName(const IrType& type);
    IrType resolveInferredMember(const ExprInferredMember& expr, const IrType& expected);
    std::optional<std::string> inferredStatic(const std::string& owner, const std::string& name);
    TypeRef constructionTypeOf(const IrType& type);
    bool requireReactiveCaller(const FunctionSymbol& function, int32_t line);
    IrType substituteFieldType(const StructType& structType, const std::string& fieldName, const IrTypeNamed& referring, const IrType& declared);
    IrType fieldTypeIn(const StructType& structType, const IrTypeNamed& owner, const StructField& field);
    bool canAccessMember(const std::string& ownerType, const std::string& name, const Visibility& visibility);
    bool inOwningModule(const std::string& ownerType);
    void reportInaccessible(int32_t line, const std::string& kind, const std::string& ownerType, const std::string& name, const Visibility& /*visibility*/);
    std::optional<std::string> undeclaredReturnName(const FuncDecl& decl);
    Expr lambdaReceiverRef(const ExprLambda& lambda, int32_t index, int32_t count);
    std::optional<std::vector<std::pair<Expr, IrType>>> inferredContexts(const std::vector<IrType>& expected);
    IrType resolveCallableArguments(const std::string& label, const IrTypeFunction& function, const std::vector<Expr>& args, int32_t line, const std::vector<IrType>& explicitReceivers = {});
    std::optional<std::vector<Expr>> bindCtorArguments(const ExprCall& expr, const FunctionSymbol& factory);
    TypeRef withStatedTypeArgs(const TypeRef& ref, const OrderedMap<std::string, TypeRef>& stated);
    IrType resolveContextualArgument(const Expr& argument, const IrType& expected);
    /** Records the callee a block is given to, where [expected] is an `inline` parameter. */
    void recordInlineTarget(const Expr& argument, const IrType& expected, const std::string& owner, const std::string& name,
                            const std::string& function);
    bool isUnboundTypeParam(const IrType& type);
    std::optional<std::string> failSetOf(const Expr& expr);
    /** The function's `?!` sets as a diagnostic writes them: `!E` or `![A, B]`. */
    std::string declaredFailText() const;
    /** The name an error set was declared with, without the module that declares it. */
    static std::string setName(const std::string& set);
    // lambdas.cpp
    IrType resolveLambda(const ExprLambda& expr);
    // literals.cpp
    IrType resolveArrayLiteral(ExprArrayLiteral& expr);
    /**
     * Whose the elements of [expr], an array of [element], are. An array owns them, so each is given away or made for it -
     * also one that is only looped over or asked something, for it destroys them when it goes. Written as borrows (`[a.&, b.&]`)
     * they stay where they are, and the answer is how. [given]: the elements' own types. [free]: nothing around the literal
     * says what it holds.
     */
    std::optional<RefKind> judgeElements(const ExprArrayLiteral& expr, const IrType& element, const std::vector<IrType>& given, bool free);
    bool integerLiteralFits(int64_t value, const IrTypeInteger& type);
    IrType resolveFactoryLiteral(ExprArrayLiteral& expr, const IrType& target);
    /** Asks an [element] of a literal that builds a collection to be given away: the collection owns it. */
    void checkHeldByLiteral(const Expr& element, const IrType& type);
    IrType standardMapTarget(const IrType& key, const IrType& value);
    bool takesEntries(const FunctionSymbol& factory);
    IrType resolveEntriesFactoryLiteral(ExprMapLit& expr, const IrType& target);
    void checkCallConstraints(const ExprCall& expr, const FunctionSymbol& func, const Bindings& bindings, const std::optional<std::string>& variadicParam, const std::vector<IrType>& argTypes, const OrderedMap<int32_t, std::optional<int64_t>>& spreadSizes);
    void checkMemberConstraints(const std::string& name, const std::vector<std::string>& typeParams, const Expr& whereClause, const Bindings& bindings, int32_t line);
    void checkPassedOn(const std::string& callee, const std::vector<std::string>& typeParams, const Expr& clause, const std::vector<PassedArgument>& arguments, const OrderedSet<std::string>& decided, int32_t line, bool writable);
    bool mentionsAny(const TypeRef& ref, const OrderedSet<std::string>& names);
    bool isWitnessSpec(const std::string& spec);
    bool isErased(const IrType& type);
    bool bindsBare(const TypeRef& pattern, const std::string& param);
    TypeRef unborrowed(const TypeRef& ref);
    TypeRef declaredRefOf(const Expr& expr);
    TypeRef fieldRefOf(const Expr& target, const std::string& field);
    TypeRef memberReturnRef(const Expr& target, const std::string& name, const std::vector<Expr>& args);
    bool mentionsAny(const TypeRef& ref, const std::vector<std::string>& names);
    TypeRef returnedRefOf(const ExprCall& call);
    TypeRef bindRef(const TypeRef& pattern, const TypeRef& actual, const std::string& param);
    const IrTypeArray* resolveSpreadArray(const ExprSpread& expr);
    std::optional<int64_t> knownSpreadSize(const Expr& source, const IrTypeArray& type);
    void rememberArraySize(const VariableSymbol& variable, const Expr& initializer, const IrType& type);
    std::optional<ConstraintEvaluator::Binding> concreteConstraintBinding(const TypeRef& ref);
    bool factoryConstraintHolds(const IrTypeNamed& target, const FunctionSymbol& factory, int32_t line);
    bool constructorConstraintHolds(const IrTypeNamed& owner, const Expr& clause, int32_t line);
    bool literalElementCompatible(const IrType& expected, const IrType& actual);
    IrType adoptLiteralType(const Expr& expr, const IrType& own, const IrType& wanted);
    // members.cpp
    IrType resolveIndex(const ExprIndex& expr);
    IrType resolveMember(const Expr& whole);
    IrType resolveMemberOf(const Expr& whole, const IrType& resolvedTarget);
    IrType tuplePart(const Expr& access, const IrTypeTuple& tuple, int32_t index);
    bool canLendTuplePart(const Expr& value, RefKind kind);
    IrType resolveNamedMember(const ExprMember& expr, const IrTypeNamed& named, const IrType& targetType);
    IrType resolveMethodCall(const ExprMethodCall& expr);
    std::optional<IrType> resolveNamedMethodCall(const ExprMethodCall& expr, const IrTypeNamed& named);
    bool mentionsOwnTypeParameter(const TypeRef& ref, const OrderedSet<std::string>& typeParams);
    TypeRef boundParameterType(const TypeRef& written, const OrderedSet<std::string>& params, const Bindings& found);
    OrderedMap<std::string, TypeRef> receiverTypes(const IrTypeNamed& receiver, const OrderedSet<std::string>& own);
    TypeRef boundMemberParameter(const TypeRef& ref, const IrTypeNamed& receiver, const OrderedSet<std::string>& params, const Bindings& found);
    IrType memberResult(const ExprMethodCall& expr, const TypeRef& ref, const IrType& declared, const IrTypeNamed& receiver,
                        const OrderedSet<std::string>& params, const Bindings& found);
    Bindings checkGenericMemberArguments(const std::string& name, const OrderedSet<std::string>& typeParams, const std::vector<TypeRef>& typeArgs,
                                     Bindings bindings, const std::vector<TypeRef>& paramRefs, const std::vector<Expr>& args,
                                     const std::vector<IrType>& argTypes, int32_t line);
    // ownership.cpp
    void checkByValueTransfer(const Expr& arg, const IrType& argType, int32_t line, bool construction = false, const std::optional<std::string>& storeInto = std::nullopt, const std::optional<std::string>& bindTo = std::nullopt, bool returned = false, bool annotated = false, bool rebound = false, bool shows = false);
    /** An [argument] of [func] given by value: a parameter `p: T&?` only borrows what an optional holds, any other owns it. */
    void checkArgumentTransfer(const Expr& argument, const IrType& type, const FunctionSymbol& func, int32_t parameter, int32_t line, bool construction = false);
    /** A `return` of [branch] by value: an owned local or parameter is given away; any other place is checked as a by-value transfer. */
    void checkReturnedPlace(const Expr& branch, const IrType& type, int32_t line);
    /** The type parameter a place holds, read off its declared type, through raw storage (`K^`) too. */
    std::optional<std::string> placeTypeParam(const Expr& value);
    IrType resolveDefaultClone(const ExprMethodCall& expr);
    /** Whether a [type] is a tuple, or an optional one, with a part that is not `Copy`: it has one owner. */
    bool ownedTuple(const IrType& type);
    /** Whether a by-value use of a [type] copies it: a tuple is copied where each of its parts is. */
    bool copiedByValue(const IrType& type);
    std::optional<std::string> conformanceName(const IrType& type);
    bool declaredAggregateProperty(const IrType& type, const std::string& name);
    bool aggregateFieldIsUnsafe(const IrType& type, const std::string& name);
    IrType declaredAggregateMember(const IrType& type, const std::string& name);
    std::optional<std::string> undisplayable(const IrType& type);
    std::optional<std::string> unshownParameter(const Expr& expr);
    std::string tupleMemberOwner(const IrTypeTuple& type);
    bool demandTupleMember(const IrTypeTuple& tuple, const std::string& name);
    std::optional<std::string> cloneConformanceName(const IrType& type);
    IrType resolveOwnershipOp(const ExprIsolated& expr);
    IrType loopRowType(const StmtFor& stmt, const IrType& walked);
    void resolveBinding(const std::string& name, const TypeAnnotation& typeAnn, const Expr& initializer, int32_t line, bool mutable_, bool valueMutable = true, bool hasStorageEffects = false, bool synthesized = false);
    void bindPendingBorrow(const std::string& name);
    IrType tryResolveType(const TypeRef& ref, int32_t line);
    IrType resolveDeclaredType(const TypeRef& ref);
    IrType resolveDeclaredType(const TypeRef& ref, const OrderedSet<std::string>& typeParams);
    bool specializedLayoutHasField(const IrTypeNamed& targetType, const std::string& name);
    void validateGenericInstantiation(const TypeRef& ref, const OrderedSet<std::string>& typeParams, int32_t line = 0);
    void checkEnumValues(const TopLevelEnum& item);
    bool writtenAsLiteral(const IrType& type);
    std::optional<std::string> enumValueKey(const Expr& value, const IrType& type);
    Expr unsignedNumber(const Expr& value);
    int32_t numberSign(const Expr& value);
    bool packCastAllowed(const ExprCast& expr, const IrType& source, const IrType& target);
    bool enumCastAllowed(const ExprCast& expr, const IrType& source, const IrType& target);
    // passing_borrows.cpp
    /** What ends when the place [symbol] names does, or - not [borrowed] - what the value in it borrows. */
    Passing passingOf(const VariableSymbol* symbol, bool borrowed);
    /** What ends early of what [value] shows: where it is, when [borrowed], or what the borrows in it do. */
    Passing passingIn(const Expr& value, bool borrowed);
    Passing passingInCall(const Expr& call, bool borrowed);
    /** `store.first`, worked out by a property: a call that is lent its receiver alone. */
    Passing passingInProperty(const ExprMember& property, bool borrowed);
    /** What a borrow that [value] holds may show, whoever owns [value] itself. */
    Passing passingHeldBy(const Expr& value);
    /** Whether [value] reads a part - of a tuple, or a field - that is declared a borrow. */
    bool isLentPart(const Expr& value);
    /** The pack [value] is, as far as declarations tell. */
    const StructType* packAt(const Expr& value);
    /** The type [value] resolved to; none when it is not known. */
    IrType typeAt(const Expr& value);
    /** What the borrows in a value of [type] show; [stated] is its type as a declaration spells it, which tells of the `T&`s of an array. */
    std::vector<IrType> borrowsIn(const IrType& type, const TypeRef& stated);
    /** Whether a borrow of [inner] may be one of something in a value of [outer], which raw memory does not tell. */
    bool mayLend(const IrType& outer, const IrType& inner);
    /** [name], bound already, is given [value], to look at when [borrowed]. */
    void boundAgain(const std::string& name, const Expr& value, bool borrowed, int32_t line);
    /** [name] is a part of [whole]: a payload, or an element a loop walks. [lent]: a borrow that [whole] holds. */
    void rememberPart(const std::string& name, const Expr& whole, bool lent);
    /** The variable [name], just declared, is a parameter [owner] is given by value. */
    void rememberGiven(const std::string& owner, const std::string& name);
    /** [part] names the value [whole] does, or a part of it. */
    void rememberGivenPart(const VariableSymbol* part, const VariableSymbol* whole);
    /**
     * Whether [type], [written] so where that is known, is a `Copy` pack given a type that is not where it keeps values of
     * it: `Box<Mesh>`, or `Box<T>` of any `T`.
     */
    bool keepsUncopied(const IrType& type, const TypeRef& written);
    /** The value [variable] names is changed, a parameter's too where it names one. */
    void noteChanged(const VariableSymbol* variable, int32_t line);
    /** Resolves a statement that changes [target]: what it reads of that is read for the change. */
    void changesOnly(const Expr& target, const std::function<void()>& resolve);
    /** The value [variable] names is read, unless that is for the statement that changes it. */
    void noteRead(const VariableSymbol* variable);
    /** Warns that [owner] changes its copy of the parameter [name], in scope still, and nothing reads it; [instead]: what to write. */
    void checkChangeIsRead(const std::string& owner, const std::string& name, const std::string& instead);
    /** What the caller lends the body being resolved - [names], and every `T&?` of [params] - is there after it. */
    void rememberLentParameters(const OrderedSet<std::string>& names, const std::vector<Param>& params);
    /** Whether [local] ends with the body - of a function, or of the lambda in it - that is being resolved. */
    bool endsWithBody(const VariableSymbol& local);
    void checkReturnedBorrow(const Expr& value, const IrType& type, int32_t line);
    /** Something that borrows [shown] was stored in [target], a place that was there before it. */
    void storedIn(const Expr& target, const Passing& shown, int32_t line);
    /** What a call may have stored in the places it was given to change: the borrows its other arguments hold. */
    void storedByCall(const FunctionSymbol& func, const std::vector<std::pair<int32_t, Expr>>& passed, int32_t line);
    /** A use of [name]: what it borrows is still there. */
    void checkShownStillThere(const std::string& name, int32_t line);
    // resolve.cpp
    const FuncDecl* declaredFunction(const std::string& name);
    std::vector<TypeResolver::ClosureBorrow> closureBorrowsOf(const VariableSymbol* symbol);
    void rememberClosureBorrows(const VariableSymbol* symbol, const Expr& value, bool merge = false);
    /** [value] is kept by [target]: a borrow it captured must outlive that place. */
    void keepClosure(const Expr& target, const Expr& value);
    std::vector<TypeResolver::ClosureBorrow> escapingBorrows(const Expr& value);
    bool mayStoreClosure(const IrType& type);
    void checkEscapingValue(const Expr& value, const std::string& what);
    void reportUndefined(const std::string& internalName, SemanticSymbolNamespace namespace_, int32_t line, int32_t column, int32_t length);
    OrderedMap<std::string, std::vector<std::string>> collectScopeMembers(const Program& source);
    std::vector<std::string> resolve(const Program& source);
    void resolveMethod(const TopLevelImpl& item, const FuncDecl& method, bool overloadedCtors);
    IrType resolveInject(const ExprInject& expr);
    const FunctionSymbol* staticPropertyRead(const std::string& name);
    std::string selfToReceiver(const std::string& name);
    IrType inferredTargetType(const Expr& expr);
    std::optional<std::string> unionNameOf(const IrType& type);
    bool isTypeProperty(const TypeRefNamed& type);
    bool validateSignatureType(const TypeRef& ref, int32_t line, const OrderedSet<std::string>& typeParams);
    void resolveFunction(const FuncDecl& func);
    void checkParameterDefaults(const std::vector<Param>& params, const std::vector<std::pair<std::string, IrType>>& resolved,
                                const std::vector<std::string>& settled = {});
    std::optional<std::vector<std::string>> returnedBorrowOrigins(const TypeRef& ref);
    /** Whether a declared result is a borrow (`T&`, `T&|self|?`, a failable one). */
    bool borrowedResult(const TypeRef& ref);
    std::vector<std::string> allBorrowOrigins(const TypeRef& ref);
    void checkBorrowOrigins(const FuncDecl& decl, const std::optional<std::string>& receiver);
    std::optional<std::string> borrowRoot(const Expr& expr);
    void checkReturnedOrigin(const Expr& value, int32_t line);
    void noteSuspension();
    void checkBorrowAcrossSuspension(const std::string& name, int32_t line);
    TypeResolver::SuspensionState enterSuspendable(const FuncDecl& decl);
    void leaveSuspendable(const SuspensionState& saved);
    OrderedSet<std::string> sharedBorrowedNamesOf(const FuncDecl& decl, const std::optional<std::string>& receiver);
    bool isSharedBorrow(const Param& param);
    /** [checkChangeIsRead] for each of [params]. */
    void checkChangesAreRead(const std::string& owner, const std::vector<Param>& params);
    /** Whether a call gives [param] a value, and not a borrow of one or one lent. */
    bool givenByValue(const Param& param);
    OrderedSet<std::string> borrowedNamesOf(const FuncDecl& decl, const std::optional<std::string>& receiver);
    static OrderedSet<std::string> lentNamesOf(const FuncDecl& decl);
    /** The lent parameter that [target] is, or is a field or an element of. */
    std::optional<std::string> lentRoot(const Expr& target);
    OrderedSet<std::string> suspendableBorrowsOf(const FuncDecl& decl);
    std::vector<Expr> returnedBranches(const Expr& value);
    std::vector<std::pair<Expr, IrType>> typedBranches(const Expr& value, const IrType& type);
    OrderedMap<std::string, const VariableSymbol*> narrowedBy(const Expr& condition, bool outcome);
    OrderedMap<std::string, Bounds::BoundSet> declaredBounds(const std::vector<std::string>& typeParams, const Expr& clause);
    ConstraintEvaluator::Assumed assumedTypeParams();
    bool isNonNullGenericPosition(const TypeRef& ref);
    IrType typeMetaMember(const std::string& name);
    IrType typeMetaMemberFallback(const std::string& name);
    const ExprCall* parameterQuery(const Expr& expr, const char* query);
    IrType decoratorFieldType(const ExprCall& query, const std::string& field);
    std::optional<CaptureMode> checkCapture(const std::string& name, int32_t line);
    /** Binds [capture] of [outer] in the innermost scope, with the borrow [outer] holds unless the closure gets a value of its own. */
    void defineCapture(const Capture& capture, const VariableSymbol& outer);
    /** Whether [capture] makes a value of its own rather than sharing or taking over what [outer] holds. */
    bool captureOwnsItsValue(const Capture& capture, const VariableSymbol& outer);
    VariableSymbol capturedSymbol(const Capture& capture, const VariableSymbol& outer);
    /** Refuses the use at [line] of [name], [written] there, when a `test scope` declares it and no test uses it. */
    bool requireTestCaller(const std::string& name, int32_t line, const std::string& written = {});
    /** Runs [resolve] on the declaration [name]: one written in a `test scope`, or for a use of generic code, may use what tests may. */
    void asDeclared(const std::string& name, const std::function<void()>& resolve);
    std::vector<Expr> bindTrailingLambda(const std::vector<Expr>& args, const std::vector<std::pair<std::string, IrType>>& params, int32_t offset);
    std::optional<std::vector<Expr>> positionMethodArguments(const ExprMethodCall& expr, const FunctionSymbol& func, int32_t declared);
    const TopLevelPack* genericDeclaration(const std::string& name);
    const TopLevelSlot* slotDeclaration(const std::string& name);
    const SlotVariant* slotCase(const std::string& slot, const std::string& name);
    IrType resolveCase(const ExprMethodCall& expr, const std::string& slot, const std::vector<IrType>& payloads);
    TypeRef payloadIn(const TopLevelSlot& declaration, const SlotVariant& declared, size_t i, const IrTypeNamed& type, const TypeRef& stated);
    // statements.cpp
    void resolveBody(const std::vector<Stmt>& stmts, const IrType& returnType);
    /** Resolves [stmts] one after another, knowing which of them run only on the way out of the block. */
    void resolveInOrder(const std::vector<Stmt>& stmts, const IrType& returnType);
    void resolveStmt(const Stmt& stmt, const IrType& returnType);
    OrderedMap<std::string, const VariableSymbol*> narrowedAfter(const StmtIf& stmt);
    void resolveStmtInner(const Stmt& stmt, const IrType& returnType);
    void resolveFor(const StmtFor& stmt, const IrType& returnType);
    void resolveIndexAssign(const StmtIndexAssign& stmt);
    void resolveMemberAssign(const StmtMemberAssign& stmt);
    void resolveWhenStmt(const StmtWhen& stmt, const IrType& returnType);
    // late_bindings.cpp
    void resolveLateBinding(const StmtVarDecl& stmt);
    IrType resolveLateValue(LateValue& late, const VariableSymbol& symbol, const Expr& value);
    const LateValue* lateValueRead(const Expr& value);
    void settleWritten(const Expr& value, const IrType& wanted);
    bool checkGivenOut(LateValue& late, const StmtAssignment& stmt);
    bool comparesWith(const IrType& subject, const Expr& pattern);
    void checkCases(const ExprIfExpr& choice);
    void checkCovers(const std::vector<Expr>& patterns, const IrType& subject, int32_t line, bool isValue);
    IrType literalWidthOf(const ExprCall& expr);
    Expr defaultTraceLevel(int32_t line);
    IrType resolveRepeatedConstruction(const Expr& construct, const Expr& count, int32_t /*line*/);
    IrType bufferPointerType(const Expr& target);
    bool isIndexableType(const IrType& type);
    IrType repeatedElementType(const Expr& construct);
    IrType elementTypeNamed(const std::string& name);
    // vectors.cpp
    IrType laneOrSelf(const IrType& type);
    IrType vectorCallee(const ExprCall& expr);
    IrType resolveVectorConstruction(const ExprCall& expr, const IrType& vector);
    IrType resolveVectorBinary(TokenType op, const IrType& left, const IrType& right, int32_t line);
    IrType resolveVectorUnary(TokenType op, const IrType& operand, int32_t line);
    std::optional<int32_t> vectorLaneNamed(const std::string& name);
    IrType resolveVectorLane(const IrType& vector, int32_t lane, const std::string& spelled, int32_t line);
    IrType resolveVectorIndex(const ExprIndex& expr, const IrType& vector);
    void resolveVectorLaneStore(const Expr& target, const IrType& vector, const Expr& index, std::optional<int32_t> lane, const Expr& value, int32_t line);
    // walks.cpp
    IrType resolveRangeValue(const Expr& whole);
    IrType boundMemberType(const ExprMethodCall& expr);
    IrType resolveWalk(const StmtFor& stmt, const Expr& rangeExpr);
    std::optional<TypeRef> walkStride(const StmtFor& stmt, const IrType& row, const std::optional<std::string>& param);
    std::optional<std::string> typeParamOf(const Expr& expr);
    /** Whether the bounds of [param] in scope give it [capability] (`Copy`, `Clone`), directly or through a spec that requires it. */
    bool typeParamBoundBy(const std::string& param, const std::string& capability);
    std::optional<std::pair<IrType, std::optional<std::string>>> resolveRangeValueWalk(const StmtFor& stmt, const IrType& bound);
    IrType strideOfType(const IrType& type);
    bool isOrdered(const IrType& type);
    bool clauseMentions(const Expr& clause, const std::string& param);
    OrderedSet<std::string> concretelyBound(const std::vector<std::string>& typeParams, const Bindings& bindings);
    std::optional<std::string> incomparablePart(const IrType& type);
    std::optional<std::string> hashRefusal(const IrType& type);
    std::optional<std::string> operOverloadName(TokenType op);
    std::optional<std::string> extractVariantName(const Expr& pattern, const SymbolTable& /*table*/);
    // MEMBERS END
};

}  // namespace azora
