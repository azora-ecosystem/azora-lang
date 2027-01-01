// The LLVM backend: lowers an IrProgram to LLVM IR text (`.ll`).
//
// One struct whose member functions are split by area over
// src/backend/llvm_codegen/*.cpp (tools/llvm-codegen-decls.sh generates the
// member declarations between MEMBERS BEGIN/END). The output buffer `out` is
// swapped out and back by a nested emission (a deferred function, a spec
// dispatcher). IR nodes the codegen builds for itself (the index literal of
// `removeFirst`) live in its own arena.
#pragma once

#include "backend/rounded_math.h"
#include "base/arena.h"
#include "base/ordered.h"
#include "ir/deferred.h"
#include "ir/element_reads.h"
#include "ir/ir.h"
#include "ir/spec_views.h"
#include "ir/text_cleanup.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace azora {

struct LlvmCodegen {
    explicit LlvmCodegen(bool library = false, OrderedMap<std::string, std::string> exports = {},
                         OrderedMap<std::string, int32_t> interfaceTypeIds = {},
                         OrderedMap<std::string, OrderedSet<int32_t>> interfaceElementReads = {},
                         SpecViews::Facts interfaceViews = {}, TextCleanup::Facts interfaceTexts = {},
                         bool open = false)
        : library(library),
          exports(std::move(exports)),
          interfaceTypeIds(std::move(interfaceTypeIds)),
          interfaceElementReads(std::move(interfaceElementReads)),
          interfaceViews(std::move(interfaceViews)),
          interfaceTexts(std::move(interfaceTexts)),
          open(open) {}
    LlvmCodegen(const LlvmCodegen&) = delete;
    LlvmCodegen& operator=(const LlvmCodegen&) = delete;

    /** A shared library for a foreign host (`compile --export`): global initializers run through `llvm.global_ctors`. */
    bool library = false;
    /** Export name -> the IR function it names; when the two differ an alias carries the export name. */
    OrderedMap<std::string, std::string> exports;
    /** The spec type ids a package interface's code was compiled with. */
    OrderedMap<std::string, int32_t> interfaceTypeIds;
    /** What each of a package interface's functions reads of its array parameters (see ElementReads). */
    OrderedMap<std::string, OrderedSet<int32_t>> interfaceElementReads;
    /** The spec parameters each of a package interface's functions only looks at (see SpecViews). */
    SpecViews::Facts interfaceViews;
    /** What each of a package interface's functions does with text. */
    TextCleanup::Facts interfaceTexts;
    /** The program is packages alone, compiled for any program that uses them. */
    bool open = false;

    /** Nodes the codegen builds for itself. */
    Arena arena;

    std::string out;
    int32_t tmpCounter = 0;
    int32_t labelCounter = 0;
    /** The text constants (addTextConstant): each one's global and its value, and by value. */
    std::vector<std::pair<std::string, std::string>> textConstants;
    std::unordered_map<std::string, std::string> textConstantNames;
    /** The names of enum variants (addVariantName): each one's global and the name. */
    OrderedMap<std::string, std::string> variantNames;

    /** A local's storage: its address, its LLVM element type, and its declared type where known. */
    struct LocalVar {
        std::string address;
        std::string type;
        IrType declared = {};
    };
    /** name -> (alloca register, llvm element type). Its order is never observed. */
    std::unordered_map<std::string, LocalVar> localVars;

    /** An entry-block alloca, keyed by (variable name, llvm type). */
    struct AllocaSlot {
        std::string name;
        std::string type;
        std::string reg;
    };
    /** (name, llvm type) -> entry-block alloca register, in insertion order (see slotKey). */
    OrderedMap<std::string, AllocaSlot> allocaSlots;
    int32_t allocaCounter = 0;
    /** Where in [out] the entry block of the function being emitted takes another slot (see emitEntrySlot). */
    size_t entrySlotsEnd = 0;
    int32_t viewCounter = 0;

    /** Struct (pack/solo/node) definitions by name, for field-index lookup. */
    OrderedMap<std::string, const IrTopLevelStruct*> structDefs;

    /** Dynamic dispatch for spec-typed values: spec name -> its table; implementer -> stable non-zero type id. */
    OrderedMap<std::string, const IrSpecTable*> specDispatch;
    OrderedMap<std::string, int32_t> specTypeIds;

    /** What the values of each variant enum are made of. */
    OrderedMap<std::string, const IrVariantShape*> variantShapes;

    /** Declared parameter and return types per function (user functions + bridge externs). */
    std::unordered_map<std::string, IrType> funcReturnTypes;
    std::unordered_map<std::string, std::vector<IrType>> funcParamTypes;

    /** Function -> indices of the parameters it only looks at (`x: T&`). */
    std::unordered_map<std::string, OrderedSet<int32_t>> sharedParams;
    /** Function -> indices of `x!` parameters passed as the address of the caller's storage. */
    std::unordered_map<std::string, OrderedSet<int32_t>> slotParams;
    std::unordered_map<std::string, const IrTopLevelExtern*> nativeExterns;

    /** Functions the program itself defines, as opposed to the library's. */
    std::unordered_set<std::string> programFunctions;
    /** Every function this module defines with a body. */
    std::unordered_set<std::string> emittedFunctions;

    /** LLVM element types for top-level and thread-local variables. */
    std::unordered_map<std::string, std::string> globalVars;

    struct DynamicGlobalInitializer {
        std::string name;
        IrType type;
        IrExpr initializer;
        bool threadLocal = false;
    };
    std::vector<DynamicGlobalInitializer> dynamicGlobalInitializers;

    /** Extra named context structs discovered while outlining async blocks. */
    OrderedSet<std::string> lateTypeDefinitions;

    /** The LLVM intrinsics the vector operations call, declared once each. */
    OrderedSet<std::string> intrinsicDeclarations;

    /** The declaration of each `bridge` function called by its own symbol, by symbol. */
    std::unordered_map<std::string, std::string> bridgeDeclarations;
    /** The C functions the runtime declares, with the C library's prototypes. */
    std::unordered_set<std::string> runtimeDeclared;

    /** Outlined async/task helper functions emitted after source functions. */
    std::vector<std::string> deferredFunctions;

    /** The types `inject` names whose one instance has its variables and `__azora_inject_T`. */
    std::unordered_set<std::string> injectedSingletons;

    /** Function-local structured task scopes; spawned tasks attach to the innermost scope. */
    std::vector<std::string> taskScopeStack;

    int32_t taskContextCounter = 0;

    /** True once the current basic block has a terminator. */
    bool terminated = false;
    /** Declared return type of the function being emitted (none for `main`/tests). */
    IrType currentReturnType;
    /** True while emitting `main` (always lowered as `i32 @main`). */
    bool currentIsMain = false;
    /** True when the function being emitted declares `T ?! E`. */
    bool currentIsFailable = false;

    /** Effects visible at the current point in the function, for static native lowering. */
    std::vector<const IrStmtEffect*> activeReactiveEffects;
    /** Globals holding each conditional effect's last answer; see emitReactiveEffect. */
    OrderedSet<std::string> reactiveEffectEdges;
    bool emittingReactiveEffect = false;
    struct LazyLocal;
    /** A variable a lazy value's initializer reads, where the value is declared. */
    struct LazyInput {
        std::string name;
        LocalVar variable;
        /** Set where the variable is a lazy value itself. */
        std::shared_ptr<const LazyLocal> lazy;
    };
    /** A `lazy` binding: worked out by the first read of it, from the variables of the place it was written in. */
    struct LazyLocal {
        IrType type;
        IrExpr initializer;
        LocalVar slot;
        /** Whether it was worked out: an `i1`, or where tasks may share it an `i8` (0 not yet, 1 being worked out, 2 done). */
        LocalVar flag;
        std::vector<LazyInput> inputs;
        /** The remembered variables, and the lazy values, it was worked out from: a write to one has it worked out again. */
        OrderedSet<std::string> dependencies;
        bool isShared() const { return flag.type != "i1"; }
    };
    OrderedMap<std::string, LazyLocal> lazyLocals;
    /** Whether the program starts tasks, two of which may read one lazy value at once. */
    bool tasksShareLazies = false;
    bool usesLazyClaim = false;
    struct ReactiveStorage {
        std::string valueGlobal;
        std::string initGlobal;
        IrType type;
    };
    /** (owner, name) -> storage, keyed by slotKey(owner, name). */
    OrderedMap<std::string, ReactiveStorage> reactiveStorage;
    std::string currentFunctionName;

    /** Names of functions that can fail; a call to one needs an error check. */
    std::unordered_set<std::string> failableFunctions;
    /** Labels of the enclosing error handlers, innermost last. */
    std::vector<std::string> errorHandlers;
    /** True once anything in this module reads or writes the error slot. */
    bool usesErrorSlot = false;

    // Which libc declarations / runtime helpers are referenced.
    bool usesPuts = false;
    bool usesPrintf = false;
    bool usesDprintf = false;
    bool usesAbort = false;
    bool hasTestChildren = false;
    bool usesMalloc = false;
    bool usesStrlen = false;
    bool usesUsleep = false;
    bool usesStrcpy = false;
    /** A `Cent`/`UCent` written as text. */
    bool usesWideToStr = false;
    bool usesStrcat = false;
    bool usesStrcmp = false;
    bool usesStrncmp = false;
    bool usesStrstr = false;
    bool usesIsCheck = false;
    bool usesMemcpy = false;
    bool usesStackSave = false;
    // std.os / std.filesystem native support.
    bool usesGetenv = false;
    bool usesAccess = false;
    bool usesStdio = false;
    bool usesSystem = false;
    bool usesGetpid = false;
    bool usesClock = false;
    /** Empty when building for the compiler host. */
    std::string targetTriple;
    /** Bare intrinsic name -> the mangled symbol the program called it by. */
    OrderedMap<std::string, std::string> neededIntrinsics;
    bool usesSnprintf = false;
    bool usesStrConcat = false;
    /** A template of one `String` part: it still builds a string of its own. */
    bool usesStrCopy = false;
    /** Text that may be a constant is freed, or copied, somewhere. */
    bool usesTextKeep = false;
    bool usesTextReplace = false;
    bool usesMainArguments = false;
    bool usesStrRepeat = false;
    /** `__azora_nullable_str_eq`, text equality where a side may be null, is referenced. */
    bool usesNullableStrEq = false;
    bool usesStrHash = false;
    bool usesArrayGrow = false;
    bool usesArrayFill = false;
    bool usesElements = false;
    bool usesTags = false;
    bool usesMapGrow = false;
    bool usesIntToStr = false;
    bool usesUintToStr = false;
    bool usesTrunc = false;
    /** Quad arithmetic (QuadRuntime::llvm). */
    bool usesQuad = false;
    /** The UTF-8 runtime (LlvmUtf8Runtime::core()): code-point strings and characters. */
    bool usesUtf8 = false;
    bool usesFree = false;
    bool usesCalloc = false;
    /** `alloc .[n]` reached codegen: emit the zeroing buffer allocator. */
    bool usesZeroedAlloc = false;
    bool usesAllocatorRuntime = false;
    bool usesTaskRuntime = false;
    bool usesDeferList = false;
    bool usesIndexFail = false;

    /** The continue/end labels of an enclosing loop for `break`/`continue`. */
    struct LoopTarget {
        std::string continueLabel;
        std::string endLabel;
        std::optional<std::string> label;
    };
    std::vector<LoopTarget> loopStack;

    /** The `defer`s of the function being emitted. */
    struct Defers {
        Deferred::Plan plan;
        /** For each, the locals its body names, as bound where it was registered; none for one not come to yet. */
        std::vector<std::optional<OrderedMap<std::string, LocalVar>>> bindings;
        /** The loops come to so far, by their places in the plan. */
        OrderedSet<int32_t> begun;
        /** True while deferred bodies are emitted at an exit. */
        bool running = false;
    };
    Defers defers;

    // referencesSymbol's index of the names after each `@` of the module text.
    const std::string* symbolUsesOf = nullptr;
    std::unordered_set<std::string> symbolUses;
    size_t symbolUsesRead = 0;

    std::vector<std::pair<std::string, IrType>> constructionOwners;

    bool usesMemset = false;
    OrderedMap<std::string, std::string> ownershipDrops;
    /** The bits, as LLVM types, of the optionals whose cell functions (optionalCell) were written. */
    OrderedSet<std::string> optionalCells;
    OrderedSet<std::string> ownedSlots;
    /** Whether a tuple's block has an owner, which frees it (IrProgram::ownsTuples). */
    bool ownsTuples = false;

    std::unordered_map<std::string, const IrFunction*> dispatchedSignatures;
    std::vector<std::pair<std::string, IrType>> pendingTemporaries;
    TextCleanup::Facts texts;
    /** The pendingTemporaries that are text (TextCleanup's `__lentText`). */
    std::unordered_set<std::string> lentTexts;
    /** The pendingTemporaries the call may hand back, freed only when it does not. */
    std::unordered_set<std::string> unlessReturned;
    /** Set by `__cellResult` for the call it wraps: that call hands back a cell the caller frees once it is read. */
    bool cellResultPending = false;
    /** The next read answers with a text that gets an owner before what it was read from is let go of. */
    bool keepRead = false;
    /** The last direct call's result as the callee returned it, before it was read as the call's type. */
    std::string lastPhysicalResult;
    IrType lastPhysicalType;

    /** What each function does with the arrays it is given (see checkSharedElements). */
    ElementReads elementReads;
    /** Set while an argument is converted for a parameter whose callee reads only its length. */
    bool lengthOnlyArgument = false;
    /** Which callees are done with a spec view they are given when they return (see emitArgument). */
    SpecViews specViews;

    /** The label of the basic block currently being emitted (for phi nodes). */
    std::string currentBlock = "entry";

    /** One entry of a closure environment; byRef: the environment holds the binding's address. */
    struct Capture {
        std::string name;
        IrType type;
        std::string llvmType;
        bool byRef = false;
        /** The declared type of the binding captured, where known. */
        IrType declared = {};
        /** Where the binding is kept while the closure is made. */
        std::string address = {};
        /** The lazy value a borrowed capture is of. What it takes to work it out is captured along with it. */
        std::shared_ptr<const LazyLocal> lazy = {};
        /** The type stored in the environment struct. */
        std::string fieldType() const { return byRef ? llvmType + "*" : llvmType; }
    };

    /**
     * A value's text, as interpolation writes it, and the allocation built for
     * this one use of it ("" when the text is the value itself or a constant),
     * which whoever is done with the text frees (freeBuilt).
     */
    struct TextPiece {
        std::string text;
        std::string built;
    };

    /** One side of a flagged equality: whether it holds a value, that value and its type. */
    struct EqualitySide {
        std::string present;
        std::string value;
        IrType type;
    };

    /** A field's address, its concrete type and its slot's LLVM type. */
    struct FieldPtr {
        std::string address;
        IrType type;
        std::string llvm;
        /** What an access to it is told to LLVM as: see [dataTag]. */
        std::string tag;
        /** The field is a pack that stands there itself: [address] is that pack. */
        bool inPlace = false;
        /** What the field holds goes with its pack; a union does not know which of its fields it holds. */
        bool owns = false;
        /** The type the field was declared with, which [llvm] is of: a type parameter's is erased. */
        IrType slot{};
        /** The field holds a text, or none. */
        bool text = false;
    };

    // generate(program): the LLVM IR text (`.ll` format) of an IR program (declared below).

    /** The spec type ids the last generate() gave its implementers. */
    OrderedMap<std::string, int32_t> typeIds() const { return specTypeIds; }

    /** What the last generate()'s function [name] reads of its array parameters; none for one it did not define. */
    std::optional<OrderedSet<int32_t>> elementReadsOf(const std::string& name) { return elementReads.readersOf(name); }

    /** What the last generate()'s functions do with text. */
    const TextCleanup::Facts& textFacts() const { return texts; }

    /** The spec parameters the last generate()'s function [name] only looks at; none for one without any. */
    const SpecViews::Facts& viewFacts() const { return specViews.facts(); }

    /** The key of a (first, second) pair in a map keyed by a pair. */
    static std::string slotKey(const std::string& first, const std::string& second) { return first + '\x1f' + second; }
    const std::string* allocaSlot(const std::string& name, const std::string& type) const {
        const AllocaSlot* slot = allocaSlots.get(slotKey(name, type));
        return slot ? &slot->reg : nullptr;
    }
    void setAllocaSlot(const std::string& name, const std::string& type, const std::string& reg) {
        allocaSlots.set(slotKey(name, type), AllocaSlot{name, type, reg});
    }
    /** The storage of local [name], or nullptr. */
    const LocalVar* localVar(const std::string& name) const {
        auto it = localVars.find(name);
        return it == localVars.end() ? nullptr : &it->second;
    }

    /** Runs [convert] for argument [index] of a call to [callee], noting whether the callee reads only the length. */
    template <class F>
    auto asArgument(const std::string& callee, int32_t index, F convert) -> decltype(convert()) {
        bool saved = lengthOnlyArgument;
        lengthOnlyArgument = !elementReads.readsElements(callee, index);
        try {
            auto result = convert();
            lengthOnlyArgument = saved;
            return result;
        } catch (...) {
            lengthOnlyArgument = saved;
            throw;
        }
    }

    // MEMBERS BEGIN
    // aggregates.cc
    int32_t sizeOfScalar(const IrType& type);
    bool isNumericLike(const IrType& t);
    IrType commonNumeric(const IrType& a, const IrType& b);
    int32_t integerBitWidth(const IrType& type);
    bool seenThroughView(const IrType& from, const IrType& to);
    const IrExprNumCast* viewAtErased(const IrExpr& arg, const IrType& parameter);
    void storeSpecView(const std::string& view, const std::string& value, const IrType& from);
    bool isSpecValue(const IrType& type);
    std::string emitSpecIsCheck(const IrExprCall& check);
    std::string emitArgument(const std::string& value, const IrType& from, const IrType& to, bool looksOnly);
    std::string emitArgumentOf(const IrExpr& argument, const IrType& to, bool looksOnly);
    bool viewedInBranches(const IrExpr& value, const IrType& to);
    std::string emitBranchViews(const IrExpr& value, const IrType& to, const std::string& view);
    std::string coerceNumeric(const std::string& value, const IrType& from, const IrType& to);
    std::string foreachIndexName(const std::string& elem);
    std::string indexToI64(const std::string& value, const IrType& type);
    std::string emitStructCtor(const IrExprStructCtor& expr);
    std::string emitSlotCtor(const IrExprStructCtor& expr);
    bool payloadInCell(const IrType& type);
    std::string emitSizeOf(const IrType& type);
    std::string emitPayloadCell(const std::string& value, const IrType& type);
    void registerSlotDrop(const std::string& raw, const IrExprStructCtor& built);
    std::string boxToI64(const std::string& value, const IrType& type);
    std::string unboxFromI64(const std::string& value, const IrType& type);
    std::string emitSlotPayload(const std::string& slotPtr, int32_t index, const IrType& type);
    IrType widestMember(const IrTopLevelStruct& def);
    int32_t byteWidth(const IrType& type);
    std::optional<LlvmCodegen::FieldPtr> emitFieldPtr(const IrExpr& target, const std::string& name);
    IrType concreteFieldType(const IrTopLevelStruct& def, int32_t index, const IrTypeNamed& referring);
    std::string coerceToField(const std::string& raw, const IrType& from, const IrType& fieldType, const IrType& slot);
    std::optional<std::string> osIntrinsicBody(const IrTopLevelExtern& item);
    std::optional<std::string> mathIntrinsicOf(const IrTopLevelExtern& item);
    std::optional<RoundedMath::Function> roundedMathOf(const IrTopLevelExtern& item);
    // calls.cc
    std::string emitCall(const IrExprCall& expr);
    std::string emitForeignCall(const IrExprCall& expr, const IrTypeFunction& type);
    std::string emitCallValue(const IrExprCall& expr);
    std::string emitLentToClosure(const IrExpr& arg, const IrType& type, std::vector<std::function<void()>>& writeBacks);
    std::string emitArgumentSlot(const IrExpr& arg, const IrType& paramType, std::vector<std::function<void()>>& writeBacks);
    std::string nativeType(const IrType& type);
    std::string nativeParameterType(const IrType& type);
    std::string nativeReturnType(const IrType& type);
    std::string emitNativeCallback(const IrExpr& argument, const IrTypeFunction& type);
    std::pair<std::vector<int32_t>, int32_t> tupleOffsets(const std::vector<IrType>& types);
    int32_t tupleSlotWidth(const IrType& type);
    bool isErasedSlot(const IrType& type);
    bool fitsErasedSlot(const IrType& type);
    std::string erasedBits(const std::string& value, const IrType& type);
    std::string fromErasedBits(const std::string& bits, const IrType& type);
    std::string emitTupleLit(const IrExprTupleLit& expr);
    std::string emitTupleAccess(const IrExprTupleAccess& expr);
    void registerTupleDrop(const std::string& raw, const IrExprTupleLit& expr, const std::vector<IrType>& types);
    std::optional<std::string> tupleSlot(const IrExprTupleAccess& expr);
    std::string emitPointerAlloc(const IrExpr& valueExpr, const IrType& pointerType);
    std::string emitPointerBufferAlloc(const IrExprCall& expr);
    std::string emitPointerDeref(const IrExpr& ptrExpr, const IrType& resultType);
    void emitPointerAssign(const IrExpr& ptrExpr, const IrExpr& valueExpr);
    std::string emitPrintln(const IrExprCall& expr, bool newline = true);
    void printChar(const std::string& value, const std::string& nl);
    void printText(const TextPiece& piece, bool newline);
    std::string realText(const std::string& value, const IrType& type);
    std::string callQuad(const std::string& result, const std::string& name, const std::string& args);
    std::string emitRealArithmetic(IrBinaryOp op, const IrType& type, const std::string& left, const std::string& right);
    std::string emitRealComparison(IrBinaryOp op, const IrType& type, const std::string& left, const std::string& right);
    std::string emitRealNegation(const IrType& type, const std::string& operand);
    std::string convertToQuad(const std::string& value, const IrType& from);
    std::string convertFromQuad(const std::string& value, const IrType& to);
    void printReal(const std::string& value, const IrType& type, const std::string& nl);
    void emitPrintHeld(const std::string& pointer, const IrType& inner, const std::string& nl, bool newline);
    void printfFmt(const std::string& fmt, const std::vector<std::string>& args);
    void printNewline();
    std::string coerceToI32(const std::string& value, const IrType& type);
    std::string stringify(const IrExpr& expr);
    std::string stringifyValue(const std::string& raw, const IrType& type);
    TextPiece textOf(const IrExpr& expr);
    TextPiece textOfValue(const std::string& raw, const IrType& type);
    void freeBuilt(const std::string& built);
    void freeBuilt(const TextPiece& piece);
    std::string keptText(const std::string& text);
    bool freeLentText(const std::string& value);
    void releaseTexts(size_t mark);
    std::string wideToString(const std::string& value, const IrType& type);
    std::string widenToI64(const std::string& value, const IrType& type);
    std::string boolToStr(const std::string& value);
    // closures.cc
    std::string emitExpr(const IrExpr& expr);
    std::string emitClosure(const IrExprLambda& lambda);
    void closureLifetimeHelpers();
    std::string copiedCapture(const std::string& value, const Capture& capture);
    void registerClosureContextDrop(const std::string& raw, const std::string& contextType, const std::vector<Capture>& captures, const IrExprLambda& lambda);
    void registerClosureDrop(const std::string& raw);
    std::string isolatedClosureCopy(const std::string& value);
    std::string closureFunctionType(const IrTypeFunction& type);
    void emitClosureBody(const std::string& name, const std::string& contextType, const std::vector<Capture>& captures, const IrExprLambda& lambda);
    std::string emitAwait(const IrExprAwait& expr);
    std::string emitTaskJoin(const std::string& handle, const IrType& resultType);
    std::string emitResultBox(const std::string& value, const IrType& type);
    void emitTaskScopeAttach(const std::string& handle);
    std::string emitIsolatedCopy(const IrExpr& arg);
    std::string isolatedCopy(const std::string& value, const IrType& type);
    bool copiesOnIsolation(const IrType& type);
    std::string isolatedArrayCopy(const std::string& raw, const IrType& element, bool elements = true);
    std::string isolatedSlotsCopy(const std::string& raw, const IrType& element, bool elements);
    std::string emitOwnershipTake(const IrExpr& place);
    std::vector<size_t> ownedFields(const IrTopLevelStruct& def, const IrTypeNamed& type, bool hasDtor);
    bool isOwnedBlock(const IrType& type);
    bool ownsNothing(const IrType& type);
    void registerNamedDrop(const std::string& raw, const IrTypeNamed& type);
    std::string erasedSlotsDrop();
    void dropSlots(const IrExprMember& field, const std::string& raw);
    void registerPointerDrop(const std::string& raw, const IrType& element, const std::string& count, bool cells = false);
    void registerArrayDrop(const std::string& raw, const IrType& element, bool cells = false);
    std::string ownedArrayDrop();
    IrType ownershipFieldType(const IrTopLevelStruct& def, int32_t index, const IrTypeNamed& referring);
    void qualifyConcreteOwnership(const std::string& value, const IrType& type, int32_t depth = 0);
    void inheritPointerDrop(const std::string& value, const std::string& previous);
    std::string emitBlockSlots(const std::string& pointer);
    std::string emitBlockLike(const std::string& pointer, const IrType& slot, bool filled);
    void emitConstructionCleanup();
    std::string emitHeapAlloc(const std::string& size);
    std::string emitLambdaTaskSpawn(const IrExprLambda& lambda, const IrType& resultType, const std::string& prefix);
    void emitLambdaTaskEntry(const std::string& entryName, const std::string& bodyName, const std::string& ctxType, const std::vector<Capture>& captures, const IrType& resultType);
    void emitLambdaTaskBody(const std::string& name, const std::vector<Capture>& captures, const IrType& resultType, const std::vector<IrStmt>& body);
    std::string renderDeferredFunction(const std::function<void()>& block);
    std::vector<LlvmCodegen::Capture> collectCaptures(const IrExprLambda& lambda);
    void collectDeclaredNames(const std::vector<IrStmt>& stmts, OrderedSet<std::string>& names);
    void collectReferencedVars(const std::vector<IrStmt>& stmts, OrderedMap<std::string, IrType>& refs);
    void collectReferencedVars(const IrExpr& expr, OrderedMap<std::string, IrType>& refs);
    // collections.cc
    std::string emitMemberValue(const IrExprMember& expr);
    void releaseTemporaries(size_t mark);
    std::string emitHeld(const IrExprCall& expr);
    std::string emitPayloadTake(const std::string& slotPtr, const std::string& name, const IrType& type);
    void emitMemberAssign(const IrStmtMemberAssign& stmt);
    std::string specDispatcherName(const std::string& spec, const std::string& method);
    std::string renderSpecDispatcher(const IrSpecTable& t, const IrSpecMethod& m);
    std::string emitMethodCall(const IrExprMethodCall& expr);
    std::string emitMethodCallValue(const IrExprMethodCall& expr);
    std::string emitArrayLiteral(const IrExprArrayLiteral& expr, bool slots = false);
    std::string emitSpreadArrayLiteral(const IrExprArrayLiteral& expr);
    std::string emitSetLiteral(const IrExprSetLit& expr);
    std::string emitSetAdd(const IrExpr& target, const IrExpr& valueExpr, const IrType& elementType);
    std::pair<std::string, std::string> emitSetInsertRaw(const std::string& raw, const std::string& value, const IrType& elementType);
    std::string emitArrayRemoveAt(const IrExpr& target, const IrExpr& indexExpr, const IrType& elementType, bool transfer);
    void emitArrayElementDrop(const std::string& array, const std::string& value, const IrType& type, const std::optional<std::string>& replacement = std::nullopt);
    void emitArrayClear(const std::string& raw);
    std::string emitSetRemove(const IrExpr& target, const IrExpr& valueExpr, const IrType& elementType);
    std::string emitMapLiteral(const IrExprMapLit& expr);
    std::pair<std::string, std::string> emitMapPointers(const std::string& raw, const std::string& length, const IrType& keyType, const IrType& valueType);
    std::string emitMapIndexRead(const IrExprIndex& expr, const IrTypeMap& map);
    void emitMapIndexAssign(const IrStmtIndexAssign& stmt, const IrTypeMap& map);
    std::string emitStdlibSequenceFromPacked(const std::string& name, const std::string& packed, const IrType& elementType);
    std::string emitStdlibMapFromPacked(const std::string& name, const std::string& packed, const IrTypeMap& map);
    std::tuple<std::string, std::string, std::string> emitStdlibBufferSizing(const std::string& length);
    std::string emitCopiedBufferFromPacked(const std::string& sourceRaw, const std::string& length, const IrType& elementType, const std::string& capacity64);
    void emitCopyPackedBuffer(const std::string& sourceRaw, const std::string& destinationRaw, const std::string& length, const IrType& elementType);
    std::optional<std::string> emitStructObject(const std::string& name);
    void emitStoreStructField(const std::string& structName, const std::string& ptr, const std::string& fieldName, const std::string& value, const IrType& sourceType);
    void emitBoundsCheck(const std::string& raw, const std::string& index);
    std::string emitArrayLengthI64(const std::string& raw);
    std::string emitArrayEmptyCheck(const IrExpr& target, bool notEmpty);
    std::optional<std::pair<std::string, std::string>> variableStorage(const IrExpr& target);
    /** Where a collection about to grow is held: at an address, or as element [index] of the array [around] holds. */
    struct GrowingPlace {
        std::string address;
        std::string type;
        std::string index;
        /** The array it is an element of, where that is held somewhere itself; else [array] is it. */
        std::shared_ptr<GrowingPlace> around;
        std::string array;
    };
    GrowingPlace growingPlace(const IrExpr& target, const std::string& what);
    std::string heldAt(GrowingPlace& place);
    void emitHold(const GrowingPlace& place, const std::string& grown);
    void emitArrayAdd(const IrExpr& target, const IrExpr& valueExpr, const IrType& elemType);
    void emitArrayInsert(const IrExpr& target, const IrExpr& indexExpr, const IrExpr& valueExpr, const IrType& elemType);
    std::string emitArrayContains(const IrExpr& target, const IrExpr& needleExpr, const IrType& elemType, bool position = false);
    std::string emitArrayElementEq(const IrType& type, const std::string& llvmType, const std::string& left, const std::string& right);
    std::string emitArrayElemPtr(const IrExpr& target, const IrExpr& index, const IrType& elemType);
    std::string emitIndexRead(const IrExprIndex& expr);
    void emitExchange(const IrStmtExchange& stmt);
    void emitIndexAssign(const IrStmtIndexAssign& stmt);
    // elements.cc
    /** How an array holds its elements, asked of its header; nothing was asked where [inPlace] is empty: they are in slots. */
    struct ElementLayout {
        /** An i1: they stand in the array itself. */
        std::string inPlace;
        /** An i16, as the header has it, and an i64: the bytes from one to the next, where they do. */
        std::string width;
        std::string bytes;
        bool asked() const { return !inPlace.empty(); }
    };
    /** A value on its way into an array: in a block or as a slot holds it ([value]), or as a pack's fields ([contents]), or both. */
    struct KeptElement {
        std::string value;
        std::string contents;
        /** The block at [value] goes with this use of it. */
        bool owned = false;
    };
    /** The bytes of each plain pack known so far, and what it is aligned to; no bytes for one that is not plain. */
    std::unordered_map<std::string, std::pair<int32_t, int32_t>> inlineLayouts;
    OrderedSet<std::string> enumNames;
    std::optional<std::pair<int32_t, int32_t>> plainFieldLayout(const IrField& field);
    std::pair<int32_t, int32_t> inlineLayout(const IrType& type);
    int32_t inlineBytes(const IrType& type) { return inlineLayout(type).first; }
    bool standsInPack(const IrTopLevelStruct& def, const IrField& field);
    bool isPlacedField(const IrExpr& value);
    void emitFieldContents(const FieldPtr& field, const KeptElement& kept);
    void releaseKept(const KeptElement& kept, const IrType& element);
    bool erasedElement(const IrType& element);
    std::string shapeTag();
    std::string dataTag(const IrType& type);
    void buildTags(std::string& sb);
    int32_t elementBytes(const IrType& type);
    ElementLayout elementLayout(const std::string& raw, const IrType& element);
    void emitElementWidth(const std::string& raw, const std::string& bytes);
    std::string elementAddress(const std::string& raw, const std::string& index, const std::string& bytes);
    std::string slotAddress(const std::string& raw, const std::string& index, const std::string& type);
    std::string typedAddress(const std::string& address, const std::string& type);
    std::string perLayout(const ElementLayout& layout, const std::string& type, const std::function<std::string()>& inPlace,
                          const std::function<std::string()>& apart);
    std::string emitElement(const std::string& raw, const std::string& index, const IrType& element, const ElementLayout& layout);
    bool readInPlace(const IrExpr& value);
    bool runsCode(const IrExpr& value);
    bool throughElement(const IrExpr& place);
    IrExpr steadyPlace(const IrExpr& place);
    std::string emitPackContents(const IrExprStructCtor& expr);
    void emitContents(const std::string& address, const IrType& element, const std::string& bytes, const KeptElement& kept);
    std::string emitBoxed(const std::string& address, const std::string& bytes, const std::string& type);
    KeptElement emitKept(const IrExpr& value, const IrType& element);
    void emitStoreElement(const std::string& raw, const std::string& index, const IrType& element, const ElementLayout& layout,
                          const KeptElement& kept, bool replaces);
    std::string emitLiftedElement(const IrExprIndex& place);
    std::string emitTakenElement(const std::string& raw, const std::string& index, const IrType& element, const ElementLayout& layout);
    const IrExprIndex* discardedElement(const IrExpr& statement);
    void emitDiscardedElement(const IrExprIndex& place);
    bool discardsPlacedField(const IrExpr& statement);
    std::string emitGrownArray(const std::string& raw, const IrType& element, const ElementLayout& layout);
    std::string emitRemovedElement(const std::string& raw, const std::string& index, const IrType& element, bool transfer);
    std::string emitPlainSpreadLiteral(const IrExprArrayLiteral& expr, const IrType& element);
    void emitCountedLoop(const std::string& name, const std::string& count, const std::function<void(const std::string&)>& body);
    void buildElementRuntime(std::string& sb);
    // generate.cc
    OrderedSet<int32_t> slotsOf(const IrFunction& function);
    std::string emitReplace(const IrExprCall& expr);
    bool isForeign(const std::string& symbol);
    bool callDenotesBuiltin(const std::string& name, const std::string& local);
    std::optional<std::string> stringIntrinsicOf(const std::string& symbol);
    IrProgram copyHostTexts(const IrProgram& source);
    std::string generate(const IrProgram& program);
    void emitGlobal(const IrStmt& stmt);
    void emitGlobalVar(const std::string& name, const IrType& type, const IrExpr& initializer);
    void emitGlobalInitializerFunction(const std::string& name, const std::vector<DynamicGlobalInitializer>& initializers);
    void emitTestFunction(const IrTopLevelTest& test);
    void emitEntryAllocas(const std::vector<IrStmt>& body);
    std::string emitEntrySlot(const std::string& type);
    void collectLocalSlots(const std::vector<IrStmt>& stmts, OrderedMap<std::string, std::pair<std::string, std::string>>& slots);
    void emitFunction(const IrFunction& func, const std::string* reactiveOwnerName = nullptr);
    void emitMainArguments(const IrFunction& func);
    /** Where the function being emitted keeps the arguments the system gave it: only `main`, empty elsewhere. */
    std::string mainArguments;
    std::string precompiledSignature(const IrFunction& func);
    void emitTaskFunction(const IrFunction& func);
    void emitThreadEnd(const std::string& result);
    void emitTaskEntryWrapper(const IrFunction& func, const std::string& bodyName);
    void emitTaskPublicSpawner(const IrFunction& func);
    std::string taskBodyName(const std::string& name);
    std::string taskEntryName(const std::string& name);
    std::string taskContextType(const std::string& name);
    void emitRootTaskScopeIfNeeded();
    void emitFunctionExitCleanup(bool failing = false);
    // defers.cpp
    void prepareDefers(const std::vector<IrStmt>& body);
    void emitDeferRegistration(const IrStmtDefer& stmt);
    void emitDeferredBody(size_t index, bool failing);
    void emitDeferred(bool failing);
    void emitCountedDefers(bool failing);
    void emitListedDefers(bool failing);
    std::vector<LocalVar> keptSlots(const Deferred::Loop& loop);
    static std::string turnType(const std::vector<LocalVar>& slots);
    void copyTurn(const std::string& node, const std::vector<LocalVar>& slots, bool back);
    std::string deferCodeOf(const std::string& node);
    void unlinkDefer(const std::string& link, const std::string& node);
    std::string beginTurns(const std::vector<IrStmt>& body);
    std::string turnEnd(const std::string& mark, const std::string& next);
    void emitTurnEnd(const std::vector<IrStmt>& body, const std::string& mark, const std::string& label, const std::string& next);
    std::string beginTry();
    void letGoOf(const std::vector<IrStmt>& body, const std::string& mark);
    void emitAllTaskScopeCleanups();
    // operators.cc
    std::string emitUnary(const IrExprUnary& expr);
    std::string emitIncDec(const IrExprIncDec& expr);
    std::string emitAbsent(const std::string& value, const IrTypeNullable& type);
    LlvmCodegen::EqualitySide equalitySide(const std::string& value, const IrType& type);
    std::string emitSidesEqual(const EqualitySide& left, const EqualitySide& right);
    std::string emitFlaggedEquality(const IrExprBinary& expr);
    std::string emitBinary(const IrExprBinary& expr);
    std::string emitBinaryValue(const IrExprBinary& expr);
    std::string emitIfExpr(const IrExprIfExpr& expr);
    std::string ownForeignString(const std::string& returned, const std::string& bridge);
    std::string emitInject(const IrExprCall& expr);
    void emitArithmeticFailure(const std::string& invalid, const std::string& message);
    std::string emitShortCircuit(const IrExprBinary& expr);
    std::string emitStringBinary(const IrExprBinary& expr);
    std::string emitNullableTextEq(const std::string& left, const std::string& right);
    std::string emitStringTemplate(const IrExprStringTemplate& expr);
    bool concatenates(const IrExprBinary& expr);
    TextPiece concatText(const IrExprBinary& expr);
    TextPiece templateText(const IrExprStringTemplate& expr);
    // runtime.cc
    std::string buildRuntimeHelpers();
    void buildSmallBlocks(std::string& sb);
    std::string runtimeDeclaration(const std::string& declaration);
    // statements.cc
    void emitStmts(const std::vector<IrStmt>& stmts);
    void emitStmt(const IrStmt& stmt);
    const LlvmCodegen::LoopTarget* findLoopTarget(const std::optional<std::string>& label);
    void emitReactiveEffect(const IrStmtEffect& effect);
    void emitThrow(const IrStmtThrow& stmt);
    std::string emitNullCoalesce(const IrExprCall& expr);
    bool referencesSymbol(const std::string& module, const std::string& symbol);
    bool scansForSymbol(const std::string& module, const std::string& symbol);
    void emitReturnZero();
    void emitTry(const IrStmtTry& stmt);
    void emitErrorCheck();
    void emitFailure();
    std::string emitCatchExpr(const IrExprCatchExpr& expr);
    void emitScope(const IrStmtScope& stmt);
    void emitLocalDecl(const std::string& name, const IrType& type, const IrExpr& initializer, bool lazy = false);
    void collectReactiveStorage(const std::string& owner, const std::vector<IrStmt>& stmts);
    void collectReactiveStorageInExpr(const std::string& owner, const IrExpr& expr);
    void forEachStatementExpr(const IrStmt& stmt, const std::function<void(const IrExpr&)>& visit);
    void registerReactiveStorage(const std::string& owner, const std::string& name, const IrType& type);
    void emitReactiveDecl(const std::string& name, const IrType& type, const IrExpr& initializer);
    static std::string lazyFlagName(const std::string& name);
    std::string lazyFlagType() const { return tasksShareLazies ? "i8" : "i1"; }
    void declareLazy(const std::string& name, const IrType& type, const IrExpr& initializer);
    void ensureLazyInitialized(const std::string& name);
    void emitLazyInitializer(const LazyLocal& lazy);
    void captureLazy(const std::string& path, const LazyLocal& lazy, std::vector<Capture>& captures);
    LazyLocal capturedLazy(const std::string& path, const LazyLocal& lazy) const;
    void bindCapturedLazies(const std::vector<Capture>& captures);
    void lazyClaimHelper();
    static bool startsTasks(const IrProgram& program);
    OrderedSet<std::string> invalidateLazyDependents(const std::string& changed, OrderedSet<std::string>* seen = nullptr);
    std::string emitInitializerForDeclaredType(const IrType& type, const IrExpr& initializer);
    std::optional<std::string> emitStdlibCollectionInitializer(const IrType& type, const IrExpr& initializer);
    void emitIf(const IrStmtIf& stmt);
    void emitWhile(const IrStmtWhile& stmt);
    void emitFor(const IrStmtFor& stmt);
    void emitForEach(const IrStmtForEach& stmt);
    void emitLoop(const IrStmtLoop& stmt);
    std::string emitWhenEq(const IrType& scrutIrType, const std::string& scrutType, const std::string& scrut, const IrExpr& pattern);
    void buildStringIntrinsics(std::string& sb);
    std::string emitSlotTag(const std::string& slot);
    std::string emitSlotTagCheck(const std::string& scrut, const std::string& variantName);
    std::string emitCaughtErrorName(const std::string& error);
    std::string emitHeldSlotTagCheck(const std::string& scrut, const std::string& variantName, bool erased);
    void bindSlotPayloads(const std::string& scrut, const IrExprSlotPattern& pattern);
    void emitWhen(const IrStmtWhen& stmt);
    void emitAssert(const IrStmtAssert& stmt);
    void emitTrace(const IrStmtTrace& stmt);
    // support.cc
    std::string abiReturnType(const IrType& type);
    IrType nullableInner(const IrTypeNullable& type);
    bool isFlagged(const IrType& type);
    bool hasNullNiche(const IrType& type);
    bool mayBeNull(const IrType& type);
    static bool heldInCell(const IrType& concrete, const IrType& stored);
    static bool optionalOfCell(const IrType& concrete, const IrType& stored);
    std::string resultCell(const std::string& raw, const IrType& physical);
    static bool cellSlots(const IrType& element, const IrType& stored);
    std::string nullableBits(const IrTypeNullable& type);
    std::string wrapPresent(const std::string& value, const IrTypeNullable& type);
    std::string presentFlag(const std::string& value, const IrTypeNullable& type);
    std::string heldValue(const std::string& value, const IrTypeNullable& type);
    bool isNullLiteral(const IrExpr& expr);
    bool isNullableText(const IrType& type);
    void checkSharedElements(const IrType& from, const IrType& to);
    std::optional<std::string> coerceNullable(const std::string& value, const IrType& from, const IrType& to);
    std::string optionalCell(const IrTypeNullable& type, bool make);
    std::string readOptionalCell(const std::string& cell, const IrTypeNullable& type);
    std::string makeOptionalCell(const std::string& value, const IrTypeNullable& type);
    std::string coerceCellOptional(const std::string& value, const IrTypeNullable& from, const IrTypeNullable& to);
    std::string mapType(const IrType& type);
    bool isUnsigned(const IrType& type);
    std::string defaultValue(const IrType& type);
    std::string floatConst(double value, const IrType& type, const std::optional<std::string>& text = std::nullopt);
    std::string fp128Const(double value);
    std::string fp128Hex(int64_t high, int64_t low);
    std::string addTextConstant(const std::string& value);
    std::string addVariantName(const std::string& variant);
    std::string sanitizeName(const std::string& name);
    std::string nextTmp();
    std::string nextLabel(const std::string& prefix);
    std::string escapeForLlvm(const std::string& s);
    void startBlock(const std::string& label);
    void emitTerminator(const std::string& text);
    void emit(const std::string& text);
    void line(const std::string& text);
    // vectors.cpp
    std::string vectorSuffix(const IrType& vector);
    std::string vectorBits(const IrType& vector);
    std::string callIntrinsic(const std::string& result, const std::string& name, const std::vector<std::string>& args,
                              const std::vector<std::string>& types);
    std::string emitVectorSplat(const std::string& lane, const IrType& vector);
    void emitLaneCheck(const std::string& index, int32_t lanes);
    std::string emitVectorSpan(const std::string& raw, const std::string& at, int32_t count, const IrType& element, const std::string& vectorType);
    std::string emitLaneCompare(const std::string& predicate, const std::string& left, const std::string& right, const IrType& vector);
    std::string emitVectorBinary(const IrExprBinary& expr);
    std::string emitVectorUnary(const IrExprUnary& expr);
    std::string emitVectorCast(const std::string& value, const IrType& from, const IrType& to);
    std::string emitVectorCall(const IrExprCall& expr);
    std::string emitBitCast(const IrExprCall& expr);
    // MEMBERS END
};

}  // namespace azora
