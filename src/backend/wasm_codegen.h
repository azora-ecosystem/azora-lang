// The WebAssembly backend: lowers an IrProgram to WebAssembly text (WAT) in
// the folded S-expression syntax.
//
// Value representation (one WebAssembly value per Azora value):
//  - `Int`/`Bool`/`Char`/sized integers up to 32 bits: `i32`
//  - `Long`/`ULong`/`ISize`/`USize`: `i64`; `Cent`/`UCent`: `v128`
//  - `Double`/`Quad`: `f64`; `Float`: `f32`
//  - an erased generic value (`Any`): `i64` holding the value's bits
//  - `String`/arrays/packs: an `i32` address in linear memory. Strings and
//    arrays are laid out as `[len: i32][payload…]` with elements at their own
//    width; a pack's fields each sit at an offset aligned to their width.
//
// Printing goes through host imports (`print_i32`, `print_str`, …); strings,
// allocation and the wide and float routines through a linear-memory runtime
// the module carries. Structured control flow lowers to `block`/`loop`/`br_if`.
// Exceptions lower to an error slot beside the return value; tasks run
// synchronously.
//
// One struct whose member functions are split by area over
// src/backend/wasm_codegen/*.cpp (tools/wasm-codegen-decls.sh generates the
// member declarations between MEMBERS BEGIN/END). IR nodes the codegen builds
// for itself live in its own arena.
#pragma once

#include "backend/rounded_math.h"
#include "base/arena.h"
#include "base/ordered.h"
#include "ir/deferred.h"
#include "ir/element_reads.h"
#include "ir/ir.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace azora {

/** The allocator's size classes: payloads are powers of two from 8 bytes up to 1 GiB. */
inline constexpr int32_t WASM_MIN_CLASS = 3;
inline constexpr int32_t WASM_MAX_CLASS = 30;
inline constexpr int32_t WASM_MAX_ALLOC = 1 << WASM_MAX_CLASS;
/** One free-list head per class, padded to keep the first block 8-aligned. */
inline constexpr int32_t WASM_FREE_LIST_BYTES = (WASM_MAX_CLASS + 2) * 4;
/** A block's tag while it is handed out ("AzoA") and while it is free ("AzoF"). */
/** Set beside a block's size class: the bits above are not how many owners it has, but what the elements it holds are (`$__holds`). */
inline constexpr int32_t WASM_BLOCK_HOLDS = 128;
/** Bit 5 comes after the five size-class bits. An erased row retains its stride through a narrow view. */
inline constexpr int32_t WASM_ARRAY_EIGHT = 1 << 5;
inline constexpr int32_t WASM_BLOCK_LIVE = 0x417A6F41;
inline constexpr int32_t WASM_BLOCK_FREE = 0x417A6F46;

/** The width of an erased `Any` slot: an `i64`, which any scalar's bits fit in. */
inline constexpr int32_t WASM_ERASED_SLOT_BYTES = 8;
/** The `null` literal as an erased value. Its text marks it, so a nullable it fills starts empty. */
inline constexpr const char* WASM_NULL = "(i64.const 0 (; null ;))";
/** A flagged nullable that holds nothing. */
inline constexpr const char* WASM_ABSENT = "(v128.const i64x2 0 0)";

/** The allocator's globals: the free-list table at [heapBase], then the first block. */
std::string wasmHeapGlobals(int32_t heapBase);

/** The allocator's functions: `__heap_take`, `__alloc`, `__free` and `__alloc_buffer`. */
const std::string& wasmAllocatorRuntime();
const std::string& wasmArrayGrowth();
const std::string& wasmDeferRuntime();

// Shared by the watch compiler across successful builds. A literal or a
// closure captured by an old frame must keep its address and its meaning.
struct WasmLiveState {
    OrderedMap<std::string, int32_t> literals;
    int32_t cursor = 0;
    int32_t initialEnd = 0;
    int32_t mathAddress = 0;
    int32_t heapBase = 0;
    int32_t tableSize = 0;
    std::vector<std::string> layout;
};

struct WasmCodegen {
    WasmLiveState* live = nullptr;
    WasmCodegen() = default;
    WasmCodegen(const WasmCodegen&) = delete;
    WasmCodegen& operator=(const WasmCodegen&) = delete;

    // -- Types of state ------------------------------------------------------------------

    struct LazyLocal;
    /** A variable a lazy value's initializer reads, where the value is declared. */
    struct LazyInput {
        std::string name;
        IrType type;
        /** The local that holds its address; none for one no closure borrows. */
        std::optional<std::string> box;
        /** Set where the variable is a lazy value itself. */
        std::shared_ptr<const LazyLocal> lazy;
    };
    /** A `lazy` binding: worked out by the first read of it, from the variables of the place it was written in. */
    struct LazyLocal {
        IrType type;
        IrExpr initializer;
        /** The variable that says whether it was worked out. */
        std::string flag;
        std::vector<LazyInput> inputs;
        /** The remembered variables, and the lazy values, it was worked out from: a write to one has it worked out again. */
        OrderedSet<std::string> dependencies;
    };
    struct ClosureCapture {
        std::string name;
        IrType type;
        int32_t offset = 0;
        bool byRef = false;
        /** The local that holds the address of a borrowed binding while the closure is made. */
        std::string box = {};
        /** The lazy value a borrowed capture is of. What it takes to work it out is captured along with it. */
        std::shared_ptr<const LazyLocal> lazy = {};
    };
    struct ReactiveStorage {
        std::string valueGlobal;
        std::string initGlobal;
        IrType type;
    };
    struct ClosureFunction {
        int32_t index = 0;
        const IrExprLambda* lambda = nullptr;
        std::vector<ClosureCapture> captures;
        std::string typeName;
        OrderedMap<std::string, ReactiveStorage> aliases;
        std::vector<const IrStmtEffect*> effects;
    };
    struct FieldSlot {
        int32_t offset = 0;
        IrType type;
    };
    struct PackLayout {
        OrderedMap<std::string, FieldSlot> fields;
        int32_t size = 0;
    };
    /** What a block of elements holds, for `$__free` to destroy with it: the number its header names it by, and how a slot holds one. */
    struct ElementKind {
        int32_t index = 0;
        IrType element;
        IrType slot;
        bool array = false;
    };
    /** A place `<=>` exchanges: its stored type, how to read it, and how to write a value to it. */
    struct ExchangeLocation {
        IrType type;
        std::string read;
        std::function<std::string(const std::string&)> write;
    };
    /** A nullable held in a temporary: the instruction setting it, its presence and what it holds. */
    struct OpenNullable {
        std::string set;
        std::string present;
        std::string held;
    };
    /**
     * A value's text, as interpolation writes it. When `fresh`, running `text`
     * allocates a string for this one use, which nothing else sees; `built`,
     * once set (heldText), reads that allocation after `text` has run, so
     * whoever is done with the text frees it ("" when it is the value itself
     * or a constant).
     */
    struct TextPiece {
        std::string text;
        bool fresh = false;
        std::string built;
    };
    /** One side of a flagged equality: its set-up, if it needs any, its presence, its value and the value's type. */
    struct EqualitySide {
        std::string set;
        std::string present;
        std::string value;
        IrType type;
    };

    // -- Output --------------------------------------------------------------------------

    /** Nodes the codegen builds for itself. */
    Arena arena;

    std::string out;
    int32_t indent = 0;

    // -- Per-function state --------------------------------------------------------------

    /** name -> wasm type, in declaration order. */
    OrderedMap<std::string, std::string> locals;
    OrderedMap<std::string, IrType> localIrTypes;
    /** Source binding -> local containing its shared closure-cell address. */
    OrderedMap<std::string, std::string> boxedLocals;
    /** The variables of the function a closure in it borrows: they live in memory from where they are declared. */
    OrderedSet<std::string> borrowedLocals;
    OrderedSet<std::string> params;
    // A shadowed binding such as t can already have an IR name like __t0.
    OrderedSet<std::string> reservedLocals;
    int32_t tempCounter = 0;
    std::vector<std::string> wideOwners;
    std::string keepWide(const std::string& value, const IrType& type);
    std::string copyWide(const std::string& value, const IrType& type);
    std::string storeWide(const std::string& address, const std::string& value);
    std::string finishBody(const IrType& result);
    int32_t blockCounter = 0;
    /** (break label, continue label) of each enclosing loop, innermost last. */
    std::vector<std::pair<std::string, std::string>> loopStack;
    std::unordered_map<std::string, std::pair<std::string, std::string>> labelTargets;
    std::vector<const IrStmtEffect*> activeReactiveEffects;
    bool emittingReactiveEffect = false;
    OrderedMap<std::string, LazyLocal> lazyLocals;
    /** (owner function, name) -> its storage; keyed by reactiveKey. */
    OrderedMap<std::string, ReactiveStorage> reactiveStorage;
    OrderedMap<std::string, ReactiveStorage> reactiveAliases;
    std::string currentFunctionName;
    /** Source-level return type; Unit/Nothing both erase from the Wasm ABI. */
    IrType currentReturnType = IrTypes::unit();

    // -- Module state --------------------------------------------------------------------

    std::unordered_map<std::string, const std::vector<IrField>*> structs;
    std::unordered_map<std::string, const IrVariantShape*> variantShapes;
    OrderedMap<std::string, int32_t> variantCleanups;
    bool usesVariantDrop = false;
    /** Generated drops, by the shown type: function name and the type it drops. */
    OrderedMap<std::string, std::pair<std::string, IrType>> ownershipDrops;
    /** Type -> the function that tells a pack's blocks what they hold (knowingElements), and what blocks were told so far. */
    OrderedMap<std::string, std::pair<std::string, IrType>> elementsTold;
    OrderedMap<std::string, ElementKind> elementKinds;
    /** Marks, before the shown type, the copy of an array's block alone. */
    static constexpr const char* BLOCK_ONLY = "block of ";
    static constexpr const char* CLOSURE_RELEASE = "__azora_closure_release";
    /** Generated deep copies (`clone`), by the shown type: function name and the type it copies. */
    OrderedMap<std::string, std::pair<std::string, IrType>> isolatedCopies;
    std::unordered_map<std::string, const IrTopLevelStruct*> structDefinitions;
    std::unordered_map<std::string, PackLayout> layouts;
    /** Names of the `union` types: every member of one sits at offset 0. */
    std::unordered_set<std::string> unions;
    OrderedMap<std::string, IrType> globalTypes;
    /** The types `inject` names, and for each the globals of its one instance and `$__azora_inject_T`. */
    OrderedSet<std::string> injectedSingletons;
    std::string injectedFunctions;
    /** literal -> offset. */
    OrderedMap<std::string, int32_t> stringConsts;
    int32_t constCursor = 0;

    bool usesAlloc = false;
    bool growsArrays = false;
    bool usesDeferList = false;
    bool usesConcat = false;
    /** A host import returns a `String`, which `__str_own_foreign` copies. */
    bool usesOwnForeign = false;
    /** A text is given one owner more somewhere. */
    bool usesTextKeep = false;
    /** A buffer goes by the drop descriptor of the pack it is in. */
    bool usesDescribedSlots = false;
    /** What frees each value made for the operation being written, which has yet to read it (`__temporary`, TextCleanup's `__lentText`). */
    std::vector<std::string> lentValues;
    /** Completed fields and allocations to release if a later argument fails. */
    std::vector<std::function<std::string()>> unfinished;
    /** The values given to the call being written for it to hand back (`__temporaryUnlessReturned`): the address of each, and what frees it. */
    std::vector<std::pair<std::string, std::string>> returnableValues;
    bool usesStrEq = false;
    bool usesTraceSink = false;
    /** `__nullable_str_eq`, text equality where a side may be null, is referenced. */
    bool usesNullableStrEq = false;
    bool usesOptionalCell = false;
    bool usesWideOptionalCell = false;
    /** `__str_cmp`, the code-point order of two strings, is referenced. */
    bool usesStrCmp = false;
    bool usesStrHash = false;
    bool usesRepeat = false;
    /** A float `%`: WebAssembly has no remainder instruction for floats. */
    bool usesFmod = false;
    /** `Cent`/`UCent` arithmetic, conversion or text: the 128-bit runtime. */
    bool usesWide = false;
    bool usesIntToStr = false;
    bool usesLongToStr = false;
    /** The UTF-8 runtime (WasmUtf8Runtime::core): code-point strings and characters. */
    bool usesUtf8 = false;
    /** The correctly rounded routines the module calls, in first-use order. */
    std::vector<RoundedMath::Function> roundedMathUsed;
    bool usesIsCheck = false;
    /**
     * Each string intrinsic the program calls, by its local name, with the
     * symbols the calls used: a library bridge takes its module identity
     * (`__std_core_isDigit`) when the program declares the same name.
     */
    OrderedMap<std::string, OrderedSet<std::string>> neededIntrinsics;
    OrderedMap<std::string, const IrTopLevelExtern*> externs;
    std::unordered_map<std::string, std::vector<IrType>> functionParams;
    /** Each function's `x: T!` parameters whose value goes back to the caller's place. */
    std::unordered_map<std::string, OrderedSet<int32_t>> placeParams;
    /** Function -> its parameters it only looks at. */
    std::unordered_map<std::string, OrderedSet<int32_t>> sharedParams;
    /** The function being written's own, by position, where they arrive as copies: name and type. */
    std::vector<std::pair<size_t, IrParam>> lentParameters;
    /** The globals such parameters are handed back in (lending.cpp). */
    OrderedMap<std::string, IrType> lentGlobals;
    /** Where what a call leaves in [global] goes: a variable, or the field or element at a local holding its [address]. */
    struct LentPlace {
        std::string global;
        IrType param;
        IrType stored;
        std::string variable;
        std::string address;
    };
    std::unordered_map<std::string, IrType> functionResults;
    std::unordered_map<std::string, const IrSpecTable*> specTables;
    /** Whether a tuple's block has an owner, which frees it (IrProgram::ownsTuples). */
    bool ownsTuples = false;
    /** Runtime type id of each spec implementer; 0 is never assigned. */
    std::unordered_map<std::string, int32_t> specTypeIds;
    OrderedMap<std::string, std::pair<const IrSpecTable*, const IrSpecMethod*>> neededDispatchers;
    OrderedSet<std::string> neededExterns;
    /** Each callable type a closure has (keyed by irKey): the type and its `(type …)` name. */
    OrderedMap<std::string, std::pair<IrType, std::string>> closureTypes;

    /** Names of functions that can fail; a call to one checks the failure flag. */
    std::unordered_set<std::string> failableFunctions;
    /**
     * Labels of the enclosing error handlers, innermost last.
     *
     * A failure branches to the top of this stack. When it is empty the error
     * propagates if the current function is itself failable, and traps if it is
     * not - which is what an error nobody can observe means.
     */
    std::vector<std::string> errorHandlers;
    /** True when the function being emitted declares `T ?! E`. */
    bool currentIsFailable = false;
    /** True once anything in this module raises, checks or handles an error. */
    bool usesErrorSlot = false;
    /** The `defer`s of the function being emitted. */
    Deferred::Plan deferPlan;
    /** True while deferred bodies are rendered, so an exit inside one cannot render them again. */
    bool renderingDefers = false;
    std::vector<ClosureFunction> closureFunctions;
    /**
     * All functions emitted with bodies, including those from imported modules.
     * Their qualified names can end in the name of a runtime builtin.
     */
    std::unordered_set<std::string> programFunctions;

    /** What each function does with the arrays it is given (see checkSharedElements). */
    ElementReads elementReads;
    /** Packs, enums, specs and slots: every name a type can have that is not a type parameter. */
    std::unordered_set<std::string> declaredTypeNames;
    /** Set while an argument is converted for a parameter whose callee reads only its length. */
    bool lengthOnlyArgument = false;
    // MEMBERS BEGIN
    // aggregates.cpp
    std::string emitVariantCtor(const IrExprStructCtor& expr, const IrVariantShape& shape);
    std::string renderVariantDrop();
    static int32_t payloadOffset(size_t index);
    std::optional<int32_t> payloadOffset(const IrExprMember& member);
    std::string emitPayload(const std::string& base, int32_t offset, const IrType& type, bool take);
    std::string emitStructCtor(const IrExprStructCtor& expr);
    std::pair<std::vector<int32_t>, int32_t> tupleOffsets(const std::vector<IrType>& types);
    int32_t tupleSlotWidth(const IrType& type);
    static bool heldInCell(const IrType& type);
    bool tupleMayOwn(const std::vector<IrType>& types);
    bool isOwnedBlock(const IrType& type) const;
    bool fitsErasedSlot(const IrType& type);
    std::string emitTupleComponent(const std::string& tuple, const std::vector<IrType>& types, int32_t index, const IrType& result);
    std::string emitTupleLit(const IrExprTupleLit& expr);
    std::string emitArrayLiteral(const IrExprArrayLiteral& expr);
    std::optional<std::string> arrayMethod(const IrExprMethodCall& expr, const IrTypeArray& array);
    std::string readPlace(const IrExpr& arg, LentPlace& place);
    std::string writePlace(const LentPlace& place, const std::string& value);
    std::string emitSpreadArrayLiteral(const IrExprArrayLiteral& expr);
    std::string closureTypeName(const IrType& type);
    std::string emitClosure(const IrExprLambda& lambda);
    std::string emitClosureFunction(const ClosureFunction& closure);
    std::vector<WasmCodegen::ClosureCapture> collectCaptures(const IrExprLambda& lambda);
    std::string emitTemplate(const IrExprStringTemplate& expr);
    std::string stringify(const IrExpr& expr);
    std::string stringifyValue(const std::string& value, const IrType& type);
    TextPiece textOf(const IrExpr& expr);
    TextPiece textOfValue(const std::string& value, const IrType& type);
    TextPiece heldText(const TextPiece& piece);
    TextPiece joinText(const TextPiece& left, const TextPiece& right);
    TextPiece templateText(const IrExprStringTemplate& expr);
    bool concatenates(const IrExprBinary& expr);
    std::string printText(const std::string& operation, const TextPiece& text);
    std::string emitNumCast(const IrExprNumCast& expr);
    // calls.cpp
    bool isForeign(const std::string& symbol);
    bool callDenotesBuiltin(const std::string& name, const std::string& local);
    std::string emitCall(const IrExprCall& expr);
    std::string emitCall(const IrExprCall& expr, bool cellResult);
    std::string emitCallValue(const IrExprCall& expr, bool cellResult);
    std::string freeText(const std::string& text);
    std::string keptText(const std::string& text);
    std::string storeText(const IrType& type, const std::string& address, const std::string& value);
    std::vector<std::string> takeLentValues(size_t mark);
    std::string freeLentValues(const std::string& value, const IrType& type, size_t mark);
    bool isLentCell(const IrExpr& arg, bool readOut);
    std::string emitTemporary(const IrExprCall& expr);
    std::string emitRead(const IrExpr& expr);
    std::string freeLent(const std::string& value, const IrType& type, const std::vector<std::string>& lent, size_t returnable);
    std::string freeUnlessReturned(const std::string& result, const IrType& type, size_t returnable);
    std::string emitInject(const IrExprCall& expr);
    std::string emitNullCoalesce(const IrExprCall& expr);
    std::string printValue(const std::string& operation, const std::string& value, const IrType& type);
    WasmCodegen::OpenNullable openNullable(const std::string& value, const IrType& type);
    bool isUnsignedNumber(const IrType& type);
    static std::string unsignedBits(const std::string& value, const IrType& type);
    std::string callResult(const std::string& call, const IrType& physical, const IrType& expected);
    static std::string wrapCallResult(const IrType& type, const std::string& call);
    std::string emitPointerAlloc(const IrExprCall& expr);
    std::string emitPointerBufferAlloc(const IrExprCall& expr);
    std::string allocateBuffer(const std::string& count, const IrType& element, const IrType& slot);
    std::string emitBlockLike(const std::string& pointer, bool filled);
    int32_t elementKind(const IrType& element, const IrType& slot, bool array);
    std::string emitOwnershipTake(const IrExpr& place);
    std::string emitPurge(const IrExpr& value);
    std::string emitTaskBlock(const IrExprCall& expr);
    bool copiesInIsolation(const IrType& type);
    std::string isolatedCopyName(const IrType& type);
    std::string renderIsolatedCopy(const std::string& name, const IrType& type, bool blockOnly = false);
    std::string ownershipDropName(const IrType& type);
    std::string closureRelease(const IrType& type);
    std::string renderOwnershipDrop(const std::string& name, const IrType& rawType);
    IrType withArguments(const IrTopLevelStruct& definition, const IrTypeNamed& type, const IrType& of);
    std::optional<IrType> ownedElements(const IrTopLevelStruct& definition, size_t index, const IrTypeNamed& type);
    bool knowsElements(const IrType& type, int32_t depth = 0);
    std::string knowingElements(const std::string& value, const IrType& type);
    std::string renderElementsTold(const std::string& name, const IrType& rawType);
    std::string renderElementsDrop(const ElementKind& kind);
    std::string elementDrop(const ElementKind& kind);
    std::string renderElementsDispatch();
    std::string renderDescribedSlots();
    IrType heldFieldType(const IrTopLevelStruct& definition, size_t index, const IrTypeNamed& type);
    // expressions.cpp
    std::string emitExpr(const IrExpr& expr);
    std::string emitRawExpr(const IrExpr& expr);
    WasmCodegen::EqualitySide equalitySide(const std::string& value, const IrType& type);
    WasmCodegen::EqualitySide equalitySide(const IrExpr& e);
    std::string sidesEqual(const EqualitySide& l, const EqualitySide& r);
    std::string emitFlaggedEquality(const IrExprBinary& expr);
    std::string emitBinary(const IrExprBinary& expr);
    std::string emitBinaryValue(const IrExprBinary& expr);
    static bool isWide(const IrType& type);
    std::string emitShiftCount(const IrExpr& count, const IrType& countType, const IrType& opType, int32_t width);
    std::string emitWideBinary(IrBinaryOp op, const IrExpr& l, const IrExpr& r, const IrType& resultType);
    std::string wideConversion(const std::string& value, const IrType& from, const IrType& to);
    static bool isNumericWasm(const IrType& t);
    IrType commonNumericWasm(const IrType& a, const IrType& b);
    bool seenThroughView(const IrType& from, const IrType& to);
    const IrExprNumCast* viewAtErased(const IrExpr& arg, const IrType& parameter);
    std::string coerceWasm(const std::string& value, const IrType& from, const IrType& to);
    std::string erase(const std::string& value, const IrType& from);
    std::string realToInteger(const std::string& value, const IrType& from, const IrType& to);
    std::string unerase(const std::string& value, const IrType& to);
    std::string boxForSpec(const std::string& value, const std::string& implementer);
    bool isSpecValue(const IrType& type);
    std::string specIsCheck(const IrExprCall& check);
    std::optional<std::pair<const IrSpecTable*, const IrSpecMethod*>> specMember(const IrType& type, const std::string& name);
    std::string emitMethodCall(const IrExprMethodCall& expr);
    std::string emitMethodCallValue(const IrExprMethodCall& expr);
    std::string emitDispatch(const IrExpr& target, const std::string& name, const std::vector<IrExpr>& args, const IrType& type);
    std::string renderDispatcher(const std::string& name, const IrSpecTable& table, const IrSpecMethod& method);
    std::string emitAs(const IrExpr& expr, const IrType& type);
    std::string emitBuiltinHash(const IrExpr& target);
    // generate.cpp
    static std::string cat(std::initializer_list<std::string_view> pieces);
    std::string generate(const IrProgram& program);
    std::string emitGlobalInitializer(const std::vector<IrStmt>& globals);
    std::string emitFunction(const IrFunction& func);
    std::string emitMainEntry(const IrFunction& main);
    static bool endsWithTerminator(const std::vector<IrStmt>& body);
    // runtime.cpp
    static const std::string& rtOwnForeign();
    static const std::string& rtTextKeep();
    static const std::string& rtConcat();
    static const std::string& rtStrHash();
    static const std::string& rtStrCmp();
    static const std::string& rtStrEq();
    static const std::string& rtNullableStrEq();
    static const std::string& rtOptionalCell();
    static const std::string& rtWideOptionalCell();
    static const std::string& rtIsCheck();
    static const std::string& rtRepeat();
    static const std::string& rtFmod();
    static const std::string& rtWide();
    static const std::string& rtIntToStr();
    static const std::string& rtLongToStr();
    // defers.cpp
    void prepareDefers(const std::vector<IrStmt>& body);
    void emitDeferRegistration(const IrStmtDefer& stmt);
    void emitDeferredBody(size_t index, bool failing);
    std::string deferredCode(bool failing);
    void emitCountedDefers(bool failing);
    std::vector<std::pair<std::string, IrType>> keptLocals(const Deferred::Loop& loop);
    void emitListedDefers(bool failing);
    std::string beginTurns(const std::vector<IrStmt>& body);
    void emitTurnEnd(const std::vector<IrStmt>& body, const std::string& mark);
    std::string beginTry();
    void letGoOf(const std::vector<IrStmt>& body, const std::string& mark);
    // statements.cpp
    void emitStmt(const IrStmt& stmt);
    bool keepsText(const IrStmtMemberAssign& stmt, const IrType& type);
    void emitThrow(const IrStmtThrow& stmt);
    std::string failureExit();
    std::string lentGlobal(size_t index, const IrType& type);
    bool handsBack(const IrTypeFunction& type, int32_t index);
    std::string exitCode(bool failing);
    std::string emitLent(const IrExpr& arg, size_t index, const IrType& param, std::vector<LentPlace>& places);
    std::string takeBack(const std::string& call, const IrType& physical, const std::vector<LentPlace>& places);
    std::string passOnLent(const IrSpecMethod& method, const std::string& function, const std::vector<IrType>& own);
    std::string emitReplace(const IrExprCall& expr);
    void emitTry(const IrStmtTry& stmt);
    std::string emitCatchExpr(const IrExprCatchExpr& expr);
    std::string checkedCall(const std::string& value, const IrType& type);
    void emitReactiveEffect(const IrStmtEffect& effect);
    std::string storeVariable(const std::string& name, const IrType& type, const std::string& value);
    std::optional<IrType> variableType(const std::string& name);
    void emitLocalDecl(const std::string& name, const IrType& type, const IrExpr& initializer, bool lazy);
    void collectReactiveStorage(const std::string& owner, const std::vector<IrStmt>& stmts);
    static std::string reactiveKey(const std::string& owner, const std::string& name);
    void registerReactiveStorage(const std::string& owner, const std::string& name, const IrType& type);
    void emitReactiveDecl(const std::string& name, const IrType& type, const IrExpr& initializer);
    std::string lazyInitialization(const std::string& name);
    void declareLazy(const std::string& name, const IrType& type, const IrExpr& initializer);
    void captureLazy(const std::string& path, const LazyLocal& lazy, const std::function<void(ClosureCapture)>& capture);
    LazyLocal capturedLazy(const std::string& path, const LazyLocal& lazy) const;
    void gatherBorrowed(const std::vector<IrStmt>& body);
    void declareVariable(const std::string& name, const IrType& type);
    void boxParameter(const IrParam& param);
    std::string loadVariable(const std::string& name, const IrType& type);
    OrderedSet<std::string> invalidateLazyDependents(const std::string& changed);
    OrderedSet<std::string> invalidateLazyDependents(const std::string& changed, std::unordered_set<std::string>& seen);
    void emitIf(const IrStmtIf& stmt);
    void emitTrace(const IrStmtTrace& stmt);
    std::string whenTest(const std::string& scrutinee, const IrType& scrutineeType, const IrExpr& pattern);
    std::string matches(const std::string& scrutinee, const IrType& scrutineeType, const IrExpr& pattern);
    static bool isConstantPattern(const IrExpr& pattern);
    std::string emitBranchTest(const std::string& scrutinee, const IrType& scrutineeType, const std::vector<IrExpr>& patterns);
    void emitWhen(const IrStmtWhen& stmt);
    void emitWhile(const std::optional<std::string>& label, const std::string& cond, const std::vector<IrStmt>& body, bool isFor, const std::function<void()>& bindIteration, const std::function<void()>& forInc);
    void emitForEach(const IrStmtForEach& stmt);
    void emitFor(const IrStmtFor& stmt);
    WasmCodegen::ExchangeLocation exchangeLocation(const IrExpr& place);
    void emitExchange(const IrStmtExchange& stmt);
    // support.cpp
    std::string elemAddr(const IrExpr& target, const IrExpr& index, std::string* arrayLocal = nullptr);
    IrType elementType(const IrExpr& target);
    std::string arrayStride(const std::string& base, const IrType& element);
    std::string fieldAddr(const IrExpr& target, const std::string& field);
    bool isPackTarget(const IrExpr& target);
    WasmCodegen::FieldSlot fieldSlot(const IrExpr& target, const std::string& field);
    const WasmCodegen::PackLayout& layoutOf(const std::string& pack);
    int32_t wasmSize(const IrType& type);
    int32_t wasmAlignment(const IrType& type);
    static int32_t alignTo(int32_t value, int32_t alignment);
    std::string wasmLoad(const IrType& type);
    std::string wasmStore(const IrType& type);
    static std::string wasmAddress(const std::string& base, int32_t offset);
    void declareLocal(const std::string& name, const IrType& type);
    std::string newTemp(const std::string& type);
    IrType closureEnvironment();
    static void collectDeclaredNames(const std::vector<IrStmt>& stmts, OrderedSet<std::string>& names);
    static void collectReferencedVars(const std::vector<IrStmt>& stmts, OrderedSet<std::string>& refs);
    static void collectReferencedVars(const IrExpr& expr, OrderedSet<std::string>& refs);
    std::string breakTarget(const std::optional<std::string>& label);
    std::string continueTarget(const std::optional<std::string>& label);
    int32_t internString(const std::string& s);
    static std::string dataBytes(const std::string& s);
    static int32_t align4(int32_t n);
    static std::optional<RoundedMath::Function> wasmRoundedMathFor(const IrTopLevelExtern& extern_);
    static std::optional<std::string> wasmFloatOpFor(const IrTopLevelExtern& extern_);
    static bool hasFunctionResult(const IrType& type);
    static IrType nullableInner(const IrTypeNullable& type);
    static bool isFlagged(const IrType& type);
    static bool hasNullNiche(const IrType& type);
    static bool mayBeNull(const IrType& type);
    std::string wasmZero(const IrType& type);
    static std::string presentNullable(const std::string& bits);
    static std::string presenceOf(const std::string& value);
    static std::string heldBits(const std::string& value);
    static bool isNullLiteral(const IrExpr& expr);
    static bool isNullableText(const IrType& type);
    std::string textEq(const std::string& left, const std::string& right, bool nullable);
    int32_t sharedWidth(const IrType& type);
    std::string asArgument(const std::string& callee, int32_t index, const std::function<std::string()>& convert);
    void checkSharedElements(const IrType& from, const IrType& to);
    std::string readOptionalCell(const std::string& slot, const IrType& type);
    std::string makeOptionalCell(const std::string& value, const IrType& type);
    std::string optionalCell(const IrType& type);
    std::optional<std::string> coerceNullable(const std::string& value, const IrType& from, const IrType& to);
    static std::string wasmType(const IrType& type);
    static std::string numPrefix(const IrType& type);
    static bool isUnsigned(const IrType& type);
    void line(const std::string& text);
    void useUtf8();
    std::string wasmStringIntrinsics();
    int32_t specTypeId(const std::string& typeName);
    // vectors.cpp
    static bool crossesInCell(const IrType& type);
    static std::optional<IrType> cellOf(const IrType& concrete, const IrType& stored);
    static bool wideOptional(const IrType& type);
    std::string vectorLaneAt(const IrType& type, const std::string& vector, const std::string& index);
    std::string vectorLaneWise(const IrType& type, const std::vector<std::string>& operands,
                               const std::function<std::string(const std::vector<std::string>&, int32_t)>& laneValue, const IrType& result);
    std::string emitVectorBinary(const IrExprBinary& expr);
    std::string emitVectorShift(const IrExprBinary& expr, const IrType& type, const std::string& left);
    std::string emitVectorUnary(const IrExprUnary& expr);
    std::string emitVectorCast(const std::string& value, const IrType& from, const IrType& to);
    std::string emitVectorCall(const IrExprCall& expr);
    std::string emitBitCast(const IrExprCall& expr);
    // MEMBERS END
};

}  // namespace azora
