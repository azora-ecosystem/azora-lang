// The typed IR beyond IrType (which is ir/ir_type.h).
//
// As with the AST and IrType, each category (IrExpr, IrStmt, IrTopLevel) is a
// handle holding a std::variant of pointers to one struct per kind, index 0
// being none. Kind structs hold their fields in declaration order, with their
// defaults; a derived property (an expression's fixed type, such as a string
// literal's) is not a field and is answered by typeOf(). Nodes live in a
// compilation's arena (make<T>) and are never changed once built, except where
// a list is built and then wrapped.
#pragma once

#include "base/arena.h"
#include "base/ordered.h"
#include "frontend/ast.h"
#include "ir/ir_type.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace azora {

/** Binary operators in the IR (their order is fixed). */
enum class IrBinaryOp : uint8_t { ADD, SUB, MUL, DIV, MOD, EQ, NEQ, LT, LTE, GT, GTE, AND, OR, BIT_AND, BIT_OR, BIT_XOR, SHL, SHR, USHR };

/** Whether [op] shifts its left operand, whose type it is done at whatever the count's is. */
constexpr bool isShift(IrBinaryOp op) { return op == IrBinaryOp::SHL || op == IrBinaryOp::SHR || op == IrBinaryOp::USHR; }
const char* name(IrBinaryOp op);

/** Unary operators in the IR. */
enum class IrUnaryOp : uint8_t { NEG, NOT, BIT_NOT };
const char* name(IrUnaryOp op);

/** Runtime lifetime of a binding owned by a `react` declaration (IrStmt.ReactiveLifetime). */
enum class ReactiveLifetime : uint8_t { REMEMBER, RETAIN, PRESERVE };
const char* name(ReactiveLifetime lifetime);
const char* spelling(ReactiveLifetime lifetime);

struct IrExprUnitLiteral; struct IrExprIntLiteral; struct IrExprDoubleLiteral; struct IrExprStringLiteral; struct IrExprEnumLiteral;
struct IrExprBoolLiteral; struct IrExprCharLiteral; struct IrExprVar; struct IrExprBinary; struct IrExprUnary; struct IrExprIncDec;
struct IrExprCall; struct IrExprArrayLiteral; struct IrExprMapLit; struct IrExprSetLit; struct IrExprIndex; struct IrExprMember;
struct IrExprMethodCall; struct IrExprStructCtor; struct IrExprStringTemplate; struct IrExprTupleLit; struct IrExprVariantLit;
struct IrExprTupleAccess; struct IrExprCatchExpr; struct IrExprIfExpr; struct IrExprNumCast; struct IrExprEnumToString;
struct IrExprLambda; struct IrExprSlotPattern; struct IrExprAwait; struct IrExprSpread;

enum class IrExprKind : uint8_t {
    None,
    UnitLiteral,
    IntLiteral,
    DoubleLiteral,
    StringLiteral,
    EnumLiteral,
    BoolLiteral,
    CharLiteral,
    Var,
    Binary,
    Unary,
    IncDec,
    Call,
    ArrayLiteral,
    MapLit,
    SetLit,
    Index,
    Member,
    MethodCall,
    StructCtor,
    StringTemplate,
    TupleLit,
    VariantLit,
    TupleAccess,
    CatchExpr,
    IfExpr,
    NumCast,
    EnumToString,
    Lambda,
    SlotPattern,
    Await,
    Spread,
};

struct IrExpr {
    std::variant<std::monostate, IrExprUnitLiteral*, IrExprIntLiteral*, IrExprDoubleLiteral*, IrExprStringLiteral*,
                 IrExprEnumLiteral*, IrExprBoolLiteral*, IrExprCharLiteral*, IrExprVar*, IrExprBinary*, IrExprUnary*,
                 IrExprIncDec*, IrExprCall*, IrExprArrayLiteral*, IrExprMapLit*, IrExprSetLit*, IrExprIndex*, IrExprMember*,
                 IrExprMethodCall*, IrExprStructCtor*, IrExprStringTemplate*, IrExprTupleLit*, IrExprVariantLit*,
                 IrExprTupleAccess*, IrExprCatchExpr*, IrExprIfExpr*, IrExprNumCast*, IrExprEnumToString*, IrExprLambda*,
                 IrExprSlotPattern*, IrExprAwait*, IrExprSpread*>
        v;

    IrExpr() = default;
    IrExpr(std::nullptr_t) {}
    template <class T>
    IrExpr(T* node) {
        if (node) v = node;
    }
    explicit operator bool() const { return v.index() != 0; }
    IrExprKind kind() const { return (IrExprKind)v.index(); }
};

struct IrStmtExchange; struct IrStmtVarDecl; struct IrStmtFinDecl; struct IrStmtLetDecl; struct IrStmtAssignment;
struct IrStmtIndexAssign; struct IrStmtMemberAssign; struct IrStmtReturn; struct IrStmtExprStmt; struct IrStmtIf; struct IrStmtScope;
struct IrStmtAssert; struct IrStmtTrace; struct IrStmtWhile; struct IrStmtFor; struct IrStmtLoop; struct IrStmtBreak;
struct IrStmtContinue; struct IrStmtWhen; struct IrStmtThrow; struct IrStmtTry; struct IrStmtDefer; struct IrStmtEffect;
struct IrStmtYield; struct IrStmtForEach;

enum class IrStmtKind : uint8_t {
    None,
    Exchange,
    VarDecl,
    FinDecl,
    LetDecl,
    Assignment,
    IndexAssign,
    MemberAssign,
    Return,
    ExprStmt,
    If,
    Scope,
    Assert,
    Trace,
    While,
    For,
    Loop,
    Break,
    Continue,
    When,
    Throw,
    Try,
    Defer,
    Effect,
    Yield,
    ForEach,
};

struct IrStmt {
    std::variant<std::monostate, IrStmtExchange*, IrStmtVarDecl*, IrStmtFinDecl*, IrStmtLetDecl*, IrStmtAssignment*,
                 IrStmtIndexAssign*, IrStmtMemberAssign*, IrStmtReturn*, IrStmtExprStmt*, IrStmtIf*, IrStmtScope*,
                 IrStmtAssert*, IrStmtTrace*, IrStmtWhile*, IrStmtFor*, IrStmtLoop*, IrStmtBreak*, IrStmtContinue*,
                 IrStmtWhen*, IrStmtThrow*, IrStmtTry*, IrStmtDefer*, IrStmtEffect*, IrStmtYield*, IrStmtForEach*>
        v;

    IrStmt() = default;
    IrStmt(std::nullptr_t) {}
    template <class T>
    IrStmt(T* node) {
        if (node) v = node;
    }
    explicit operator bool() const { return v.index() != 0; }
    IrStmtKind kind() const { return (IrStmtKind)v.index(); }
};

struct IrTopLevelGlobal; struct IrTopLevelFunc; struct IrTopLevelEnum; struct IrTopLevelTest; struct IrTopLevelStruct;
struct IrTopLevelExtern;

enum class IrTopLevelKind : uint8_t { None, Global, Func, Enum, Test, Struct, Extern };

struct IrTopLevel {
    std::variant<std::monostate, IrTopLevelGlobal*, IrTopLevelFunc*, IrTopLevelEnum*, IrTopLevelTest*, IrTopLevelStruct*,
                 IrTopLevelExtern*>
        v;

    IrTopLevel() = default;
    IrTopLevel(std::nullptr_t) {}
    template <class T>
    IrTopLevel(T* node) {
        if (node) v = node;
    }
    explicit operator bool() const { return v.index() != 0; }
    IrTopLevelKind kind() const { return (IrTopLevelKind)v.index(); }
};

const char* kindName(IrExprKind kind);
const char* kindName(IrStmtKind kind);
const char* kindName(IrTopLevelKind kind);

/** A name with its type, for parameters and lambda parameters. */
using IrParam = std::pair<std::string, IrType>;

// -- Expressions -------------------------------------------------------------------------

/** The sole value of Unit. */
struct IrExprUnitLiteral {};
/** Integer literal; [text] is the exact digits when wider than [value] (Cent, UCent). */
struct IrExprIntLiteral {
    int64_t value = 0;
    IrType type = IrTypes::intType();
    std::optional<std::string> text;
    /** The value is a drop descriptor: it names the type an erased `T` holds, for the `__witness_*` dispatchers. */
    bool descriptor = false;
};
/** Floating-point literal; [text] is what was written, for a backend wider than Double. */
struct IrExprDoubleLiteral {
    double value = 0;
    IrType type = IrTypes::defaultFloat();
    std::optional<std::string> text;
};
struct IrExprStringLiteral {
    std::string value;
};
/** Enum variant literal; its type is `Named(enumName)` (a body property, made when built). */
struct IrExprEnumLiteral {
    std::string enumName;
    std::string variant;
    IrType type_;  // body property: IrType.Named(enumName)
};
struct IrExprBoolLiteral {
    bool value = false;
};
/** A character: the Unicode code point it holds. */
struct IrExprCharLiteral {
    int32_t value = 0;
};
struct IrExprVar {
    std::string name;
    IrType type;
};
struct IrExprBinary {
    IrExpr left;
    IrBinaryOp op = IrBinaryOp::ADD;
    IrExpr right;
    IrType type;
};
struct IrExprUnary {
    IrUnaryOp op = IrUnaryOp::NEG;
    IrExpr operand;
    IrType type;
};
/** C++-style increment/decrement of a variable; its type is the target's. */
struct IrExprIncDec {
    IrExprVar* target = nullptr;
    int32_t delta = 0;
    bool prefix = false;
};
/** A call; non-null [receiver] makes it an indirect value call and [name] is unused. */
struct IrExprCall {
    std::string name;
    std::vector<IrExpr> args;
    IrType type;
    IrExpr receiver;
    /** The text it answers with is whoever asks for it's to free. Set by TextCleanup, and not part of a dump. */
    bool givesText = false;
    /** The closure it calls may be replaced while it runs: what that captured stays until it is done. Set by OwnershipCleanup, and not part of a dump. */
    bool keepsCallee = false;
    /** Owned by this expression until control actually enters the callee. */
    std::vector<bool> transfers;
    bool transfersAt(size_t i) const { return i < transfers.size() && transfers[i]; }
};
struct IrExprArrayLiteral {
    std::vector<IrExpr> elements;
    IrType type;
};
struct IrExprMapLit {
    std::vector<std::pair<IrExpr, IrExpr>> entries;
    IrType type;
};
struct IrExprSetLit {
    std::vector<IrExpr> elements;
    IrType type;
};
struct IrExprIndex {
    IrExpr target;
    IrExpr index;
    IrType type;
};
struct IrExprMember {
    IrExpr target;
    std::string name;
    IrType type;
    /** As a call's: a spec's property is asked of whoever implements it. */
    bool givesText = false;
};
struct IrExprMethodCall {
    IrExpr target;
    std::string name;
    std::vector<IrExpr> args;
    IrType type;
    /** As a call's. */
    bool givesText = false;
};
struct IrExprStructCtor {
    std::string name;
    std::vector<std::string> fieldNames;
    std::vector<IrExpr> args;
    IrType type;
};
/** One segment of a string template: Literal(text) when isLiteral, Expr(expr) otherwise. */
struct IrTemplatePart {
    bool isLiteral = true;
    std::string text;
    IrExpr expr;
};
inline IrTemplatePart irLiteralPart(std::string text) { return IrTemplatePart{true, std::move(text), {}}; }
inline IrTemplatePart irExprPart(IrExpr expr) { return IrTemplatePart{false, {}, expr}; }
struct IrExprStringTemplate {
    std::vector<IrTemplatePart> parts;
};
struct IrExprTupleLit {
    std::vector<IrExpr> elements;
    IrType type;
    /**
     * A bit for each part the tuple was given to own: it goes when the tuple
     * does. Any other part - plain data, or a value some place still holds -
     * is only seen through it. A part past the sixty-fourth is never owned.
     */
    uint64_t owned = 0;

    static constexpr size_t MOST_OWNED = 64;
    bool owns(size_t part) const { return part < MOST_OWNED && (owned >> part & 1); }
    void own(size_t part) {
        if (part < MOST_OWNED) owned |= (uint64_t)1 << part;
    }
};
struct IrExprVariantLit {
    std::vector<IrExpr> elements;
    IrType type;
};
struct IrExprTupleAccess {
    IrExpr target;
    int32_t index = 0;
    IrType type;
};
struct IrExprCatchExpr {
    IrExpr expr;
    IrExpr fallback;
    IrType type;
    bool successOnly = false;  // A standalone try discards its payload and reports success.
};
struct IrExprIfExpr {
    IrExpr condition;
    IrExpr thenExpr;
    IrExpr elseExpr;
    IrType type;
};
/** A numeric conversion `value as Type`; [type] is the target type. */
struct IrExprNumCast {
    IrExpr value;
    IrType type;
    /** Whether arithmetic asked for it, rather than an `as` in the source. */
    bool implied = false;
};
/** The name of an enum value's case, or of the case an erased caught error is. */
struct IrExprEnumToString {
    IrExpr value;
};
/** A lambda/closure. */
struct IrExprLambda {
    std::vector<IrParam> params;
    std::vector<IrStmt> body;
    IrType type;
    /** Names captured by reference (`[n.&]`, `[n.!]`). */
    OrderedSet<std::string> byRefCaptures;
    /** Legacy flag retained for serialized IR compatibility. */
    bool allCapturesByRef = false;
    /** Names captured by value (`[n]`, `[n.clone()]`, `[take n]`). */
    OrderedSet<std::string> valueCaptures;
    /** Subset of valueCaptures requiring an independent `Clone` value. */
    OrderedSet<std::string> cloneCaptures;
    /** Capture-time expressions. */
    OrderedMap<std::string, IrExpr> captureInitializers;
};
/** A slot pattern `SlotName.VariantName(bindings)` in a `when` branch. */
struct IrExprSlotPattern {
    std::string slotName;
    std::string variantName;
    std::vector<std::string> bindings;
    std::vector<IrType> bindingTypes;
};
struct IrExprAwait {
    IrExpr value;
    IrType type = IrTypes::any();
};
/** `arr...` - spread an array's elements as individual call arguments. */
struct IrExprSpread {
    IrExpr array;
};

// -- Statements --------------------------------------------------------------------------

/** Resolve both typed locations before loading/storing either value. */
struct IrStmtExchange {
    IrExpr left;
    IrExpr right;
};
struct IrStmtVarDecl {
    std::string name;
    IrType type;
    IrExpr initializer;
    std::optional<ReactiveLifetime> reactiveLifetime;
    /** False for `val`: the name rebinds, but mutation through it is forbidden. */
    bool valueMutable = true;
    bool lazy = false;
    /** This binding owns its value; checked reference declarations never do. */
    bool ownsValue = false;
    /** How an owning local of erased type T destroys its current value. */
    IrExpr dropDescriptor;
};
struct IrStmtFinDecl {
    std::string name;
    IrType type;
    IrExpr initializer;
    std::optional<ReactiveLifetime> reactiveLifetime;
    bool lazy = false;
    bool ownsValue = false;
};
struct IrStmtLetDecl {
    std::string name;
    IrType type;
    IrExpr initializer;
    std::optional<ReactiveLifetime> reactiveLifetime;
    bool lazy = false;
    bool ownsValue = false;
};
struct IrStmtAssignment {
    std::string name;
    IrExpr value;
};
struct IrStmtIndexAssign {
    IrExpr target;
    IrExpr index;
    IrExpr value;
};
struct IrStmtMemberAssign {
    IrExpr target;
    std::string name;
    IrExpr value;
};
/** Return; none for a void return. */
struct IrStmtReturn {
    IrExpr value;
};
struct IrStmtExprStmt {
    IrExpr expr;
};
struct IrStmtIf {
    IrExpr condition;
    std::vector<IrStmt> thenBranch;
    std::optional<std::vector<IrStmt>> elseBranch;
};
/** A scoped block; [label] names what the scope stands for (a gathered test body). */
struct IrStmtScope {
    std::vector<IrStmt> body;
    std::optional<std::string> label;
};
struct IrStmtAssert {
    IrExpr condition;
    IrExpr message;
};
/** Runtime trace (`trace level { expr }`). */
struct IrStmtTrace {
    IrExpr level;
    IrExpr message;
    std::vector<std::string> variants;
    /** Direct `trace expr`; false means message is a lifted trace-body call. */
    bool direct = false;
    /** Defaults to `!direct`. */
    bool showLevel = true;
    /** Defaults to `level`. */
    IrExpr displayLevel;
    bool toStderr = false;
};
struct IrStmtWhile {
    IrExpr condition;
    std::vector<IrStmt> body;
    std::optional<std::string> label;
};
/** Integer `for` loop lowered from `..`, `..<`, or `>..`. */
struct IrStmtFor {
    std::string counter;
    IrExpr start;
    IrExpr end;
    bool inclusive = false;
    std::vector<IrStmt> body;
    /** Positive Int step, evaluated once with the bounds; none means 1. */
    IrExpr step;
    /** `start>..end`: exclude start, descend to inclusive end. */
    bool descending = false;
    std::optional<std::string> label;
    std::optional<std::string> indexName;
};
struct IrStmtLoop {
    std::vector<IrStmt> body;
    std::optional<std::string> label;
};
struct IrStmtBreak {
    std::optional<std::string> label;
};
struct IrStmtContinue {
    std::optional<std::string> label;
};
/** One branch of an IR `when`: any of [patterns] matches -> run [body]. */
struct IrWhenBranch {
    std::vector<IrExpr> patterns;
    std::vector<IrStmt> body;
};
struct IrStmtWhen {
    IrExpr scrutinee;
    std::vector<IrWhenBranch> branches;
    std::optional<std::vector<IrStmt>> elseBranch;
};
struct IrStmtThrow {
    IrExpr value;
};
struct IrStmtTry {
    std::vector<IrStmt> body;
    std::optional<std::string> catchName;
    std::optional<std::vector<IrStmt>> catchBody;
};
struct IrStmtDefer {
    std::vector<IrStmt> body;
    bool onFail = false;
    bool suppress = false;
    /**
     * Lets go of a local that its block lets go of too where it ends: only what leaves the block early needs it, a failure caught
     * outside it or the function's end. To run it twice does nothing more.
     */
    bool ended = false;
};
/** A reactive effect retained for backend-specific scheduling. */
struct IrStmtEffect {
    int32_t id = 0;
    std::vector<std::string> dependencies;
    std::vector<IrStmt> body;
    bool automatic = false;
    /** `effect done == true { … }`: the rising edge of this; none for the dependency forms. */
    IrExpr condition;
};
struct IrStmtYield {
    IrExpr value;
};
/** `for x in <iterable>` (non-range). */
struct IrStmtForEach {
    std::string elem;
    IrExpr iterable;
    std::vector<IrStmt> body;
    std::optional<std::string> indexName;
    std::optional<std::string> label;
    /** The iterable was made for the loop, and goes with it. */
    bool ownsIterable = false;
};

// -- Top level ---------------------------------------------------------------------------

/** A function in the IR, with fully resolved types. */
struct IrFunction {
    std::string name;
    std::vector<IrParam> params;
    IrType returnType;
    std::vector<IrStmt> body;
    /** Indices of borrowed parameters. */
    OrderedSet<int32_t> refParams;
    /** Indices of parameters declared an optional borrow (`x: Mesh&?`): given as values, they show what stays the caller's. */
    OrderedSet<int32_t> shownParams;
    bool isTask = false;
    bool isUnsafe = false;
    /** Declared `T ?! E`. */
    bool isFailable = false;
    bool isReactive = false;
    /** Lowered from a library's declaration rather than the program's own. */
    bool isLibrary = false;
    /**
     * Generic code that computes with a value of its type parameter: it is called through copies made for the types of the
     * calls, and stays only for a call that knows no types.
     */
    bool isCopied = false;
    /** Indices of `x!` parameters. */
    OrderedSet<int32_t> exclusiveParams;
    /**
     * Those of them the caller's own place must be written for: every type but a pack, which its address already stands for
     * (`__replace` puts a new one's fields there), and a spec, whose view is made for the call.
     */
    OrderedSet<int32_t> placeParams;
    /** Index of the parameter a variadic `...name: T` packs into. */
    std::optional<int32_t> variadicParam;
    /** Compiled into a package interface already: body is empty. */
    bool isPrecompiled = false;
    /** Runs a constructor on its first parameter, the value the construction just built for it, and hands that value back. */
    bool fillsFirst = false;
    /** Declared to return a borrow (`T&`): what it answers with stays where it is. */
    bool lendsResult = false;
    /**
     * The type parameter each by-value parameter holds a value of (`T`), by
     * index, empty for the others: a generic function's own, described by its
     * hidden `__drop_T` parameter, or a member's pack's, described by the
     * receiver's drop field. And for such a member, the one its by-value result
     * is a value of (a `T` or a `T?`).
     */
    std::vector<std::string> heldParams;
    std::optional<std::string> resultParam;
};

/** A field of an IR struct type. */
struct IrField {
    std::string name;
    IrType type;
    bool mutable_ = false;
    bool ownsValue = true;
    /** Ownership-only generic shape. */
    IrType ownershipType;
};

/** One method of a spec, with its erased signature (paramTypes excludes `self`). */
struct IrSpecMethod {
    std::string name;
    std::vector<IrType> paramTypes;
    IrType returnType;
    /** As a function's: the `x!` parameters the caller's own place must be written for. */
    OrderedSet<int32_t> placeParams;
    /** As a function's: it returns a borrow. */
    bool lendsResult = false;
    /** Written `!.name`: it may change the value it is called on. */
    bool changesValue = false;
    /** Declared `T ?! E`: whoever calls it looks whether it failed. */
    bool isFailable = false;
};

/** A concrete implementer of a spec: its type name and, per method, the impl function. */
struct IrSpecImpl {
    std::string typeName;
    /** What each member calls. An operator [typeName] does not have is missing. */
    OrderedMap<std::string, std::string> methodFuncs;
};

/** The dynamic-dispatch table for one spec. */
struct IrSpecTable {
    std::string specName;
    std::vector<IrSpecMethod> methods;
    std::vector<IrSpecImpl> impls;
};

struct IrTopLevelGlobal {
    IrStmt stmt;
    /** Backend-visible export name for bridge storage, if any. */
    std::optional<std::string> exportName;
};
struct IrTopLevelFunc {
    IrFunction function;
};
struct IrTopLevelEnum {
    std::string name;
    std::vector<std::string> variants;
};
struct IrTopLevelTest {
    std::string name;
    std::vector<IrStmt> body;
    TestMethod method = TestMethod::This;
};
struct IrTopLevelStruct {
    std::string name;
    std::vector<IrField> fields;
    std::optional<std::string> namespace_;
    std::vector<std::string> typeParams;
    /** Per field, the index of the type parameter it was declared as, or -1. */
    std::vector<int32_t> typeParamSlots;
    bool isUnion = false;
};
struct IrTopLevelExtern {
    std::string name;
    std::vector<IrParam> params;
    IrType returnType;
    /** Linked or imported from outside (`bridge .C`): its name never means a builtin. */
    bool foreign = false;
    /** The parameters it borrows (`T&`, `T!`). */
    OrderedSet<int32_t> refParams;
};

/** One payload of a variant enum's case. */
struct IrVariantPayload {
    /** Its type as declared, naming the enum's type parameters. */
    IrType type;
    /** Its type as a `when` binds it: a type parameter's is erased. */
    IrType cell;
    /** A payload declared `T&` or `T!`: somebody else's value. */
    bool borrowed = false;
};
struct IrVariantCase {
    std::string name;
    std::vector<IrVariantPayload> payloads;
};
/** What the values of a variant enum are made of. */
struct IrVariantShape {
    std::string name;
    std::vector<std::string> typeParams;
    std::vector<IrVariantCase> cases;
    /** A `variant error`, whose values are raised. */
    bool error = false;

    /** The payload that [built], a value of this enum, takes from its argument [index]; none for the case's name. */
    const IrVariantPayload* payload(const IrExprStructCtor& built, size_t index) const;
};

/** The root of an IR program. */
struct IrProgram {
    std::optional<std::string> moduleName;
    std::vector<IrTopLevel> items;
    std::vector<IrSpecTable> specTables;
    /** The items generated from the source file itself, by name (empty: everything). */
    OrderedSet<std::string> sourceNames;
    /** Tagged variants are allocations too. */
    OrderedSet<std::string> ownedSlots;
    /** Whether a tuple's block has one owner, which frees it: the program knows `Copy`, so a use of another's tuple says how. */
    bool ownsTuples = false;
    /** The variant enums, for the passes that make functions over their cases; not part of a dump. */
    std::vector<IrVariantShape> variants;
    /** The types that own something and can be copied, by the descriptor a generic value may carry; not part of a dump. */
    std::vector<std::pair<int32_t, IrType>> described;

    std::vector<IrStmt> globals() const;
    std::vector<const IrFunction*> functions() const;
    std::vector<const IrTopLevelTest*> tests() const;
    std::string prettyPrint() const;
    /** The program as text, keeping only the items [only] names (empty: everything). */
    std::string prettyPrint(const OrderedSet<std::string>& only) const;
    std::string dumpTree() const;
};

// -- Construction helpers ----------------------------------------------------------------

/** The one UnitLiteral. */
IrExpr irUnit();
/** IrExpr.EnumLiteral(enumName, variant), its type Named(enumName). */
IrExprEnumLiteral* irEnumLiteral(Arena& arena, std::string enumName, std::string variant);
/** IrStmt.Trace with the defaults for showLevel (!direct) and displayLevel (level). */
IrStmtTrace* irTrace(Arena& arena, IrExpr level, IrExpr message, std::vector<std::string> variants, bool direct = false);
/** IrStmt.Exchange, with its constructor's `require` checks (IllegalArgument). */
IrStmtExchange* irExchange(Arena& arena, IrExpr left, IrExpr right);

/** The type of an IR expression. */
IrType typeOf(const IrExpr& expr);

/**
 * Structural equality of IR nodes: same kind, every field
 * equal - types by irEquals, doubles by their bits, sets and maps
 * regardless of order.
 */
bool irExprEquals(const IrExpr& a, const IrExpr& b);
bool irStmtEquals(const IrStmt& a, const IrStmt& b);

/** An IR expression as Azora IR text. */
std::string prettyPrint(const IrExpr& expr);
/** An IR statement as Azora IR text, indented by [indent]. */
void prettyPrint(std::string& sb, const IrStmt& stmt, int indent);
/** An IR function as Azora IR text, indented by [indent]. */
void prettyPrint(std::string& sb, const IrFunction& function, int indent);

// is<K>(h) / as<K>(h) / cast<K>(h) from frontend/ast.h serve the IR categories too.

// -- Dumps (the canonical format of base/dump.h) -------------------------------------------

struct Dumper;
void dumpValue(Dumper& d, const IrExpr& v, int ind);
void dumpValue(Dumper& d, const IrStmt& v, int ind);
void dumpValue(Dumper& d, const IrTopLevel& v, int ind);
void dumpValue(Dumper& d, const IrTemplatePart& v, int ind);
void dumpValue(Dumper& d, const IrWhenBranch& v, int ind);
void dumpValue(Dumper& d, const IrFunction& v, int ind);
void dumpValue(Dumper& d, const IrField& v, int ind);
void dumpValue(Dumper& d, const IrSpecMethod& v, int ind);
void dumpValue(Dumper& d, const IrSpecImpl& v, int ind);
void dumpValue(Dumper& d, const IrSpecTable& v, int ind);
void dumpValue(Dumper& d, const IrProgram& v, int ind);
void dumpValue(Dumper& d, IrBinaryOp v, int ind);
void dumpValue(Dumper& d, IrUnaryOp v, int ind);
void dumpValue(Dumper& d, ReactiveLifetime v, int ind);

}  // namespace azora
