// LlvmCodegen: generate(), globals, functions, task wrappers and
// the `defer` machinery.
#include "backend/llvm_codegen.h"

#include "backend/native_abi.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"
#include "backend/bit_ops.h"
#include "ir/text_cleanup.h"

namespace azora {

namespace {

/** Floating-point functions the compiler provides itself, mapped to their arity; -1 for none. */
int libmArity(const std::string& name) {
    static const OrderedMap<std::string, int> table = [] {
        OrderedMap<std::string, int> m;
        for (const char* n : {"sin", "cos", "tan", "asin", "acos", "atan"}) m.set(n, 1);
        m.set("atan2", 2);
        for (const char* n : {"sinh", "cosh", "tanh", "sqrt", "cbrt"}) m.set(n, 1);
        m.set("hypot", 2);
        for (const char* n : {"log", "log2", "log10", "exp", "exp2"}) m.set(n, 1);
        m.set("pow", 2);
        for (const char* n : {"floor", "ceil", "trunc", "round", "fabs"}) m.set(n, 1);
        for (const char* n : {"fmod", "fmin", "fmax"}) m.set(n, 2);
        return m;
    }();
    const int* arity = table.get(name);
    return arity ? *arity : -1;
}

/** Removes the whole line [text] from [module]. */
void eraseLine(std::string& module, const std::string& text) {
    std::string whole = text + "\n";
    for (size_t at = module.find(whole); at != std::string::npos; at = module.find(whole, at + 1)) {
        if (at > 0 && module[at - 1] != '\n') continue;
        module.erase(at, whole.size());
        return;
    }
}

}  // namespace

/** Which of [function]'s parameters its callers pass by the address of their storage. */
OrderedSet<int32_t> LlvmCodegen::slotsOf(const IrFunction& function) {
    return function.isTask || function.name == "main" ? OrderedSet<int32_t>{} : function.placeParams;
}

/** Whether [symbol] is linked from outside (`bridge .C`), whatever it is named. */
bool LlvmCodegen::isForeign(const std::string& symbol) {
    auto found = nativeExterns.find(symbol);
    return found != nativeExterns.end() && found->second->foreign;
}

/** True when a call to [name] is the compiler's builtin [local]. */
bool LlvmCodegen::callDenotesBuiltin(const std::string& name, const std::string& local) {
    return !programFunctions.count(name) && !isForeign(name) && symbolDenotes(name, local);
}

/** The string intrinsic [symbol] denotes, or none. */
std::optional<std::string> LlvmCodegen::stringIntrinsicOf(const std::string& symbol) {
    if (isForeign(symbol)) return std::nullopt;
    // `trim`, `split`, `replace`, `toUpper` and `toLower` are written in Azora.
    static const char* const stringIntrinsics[] = {"stringLength", "charAt", "ord", "chr", "isDigit", "isAlpha", "substring",
                                                   "startsWith", "endsWith", "contains", "indexOf", "toChars", "fromChars"};
    for (const char* intrinsic : stringIntrinsics) {
        if (symbolDenotes(symbol, intrinsic)) return std::string(intrinsic);
    }
    return std::nullopt;
}

/**
 * [source], where a text a foreign host gives an exported function is copied
 * for it: the host's own is the host's again after the call, and has no room to
 * count owners in. The function's code moves to one of another name, which the
 * exported one calls.
 */
IrProgram LlvmCodegen::copyHostTexts(const IrProgram& source) {
    OrderedSet<std::string> given;
    for (const auto& [_, function] : exports) given.add(function);
    IrProgram result = source;
    result.items.clear();
    for (const IrTopLevel& item : source.items) {
        const IrTopLevelFunc* f = as<IrTopLevelFunc>(item);
        bool text = f && std::any_of(f->function.params.begin(), f->function.params.end(), [](const IrParam& p) { return irIs<IrTypeString>(p.second); });
        if (!text || !given.contains(f->function.name) || f->function.isPrecompiled) {
            result.items.push_back(item);
            continue;
        }
        IrTopLevelFunc body = *f;
        body.function.name = "__exported_" + f->function.name;
        std::vector<IrExpr> arguments;
        for (const auto& [name, type] : f->function.params) {
            IrExpr argument = make(arena, IrExprVar{name, type});
            if (irIs<IrTypeString>(type)) argument = make(arena, IrExprCall{TextCleanup::COPY_TEXT, {argument}, type});
            arguments.push_back(argument);
        }
        IrExpr call = make(arena, IrExprCall{body.function.name, arguments, f->function.returnType});
        IrTopLevelFunc entry = *f;
        entry.function.body = {irIs<IrTypeUnit>(f->function.returnType) ? IrStmt(make(arena, IrStmtExprStmt{call})) : IrStmt(make(arena, IrStmtReturn{call}))};
        result.items.push_back(make(arena, std::move(body)));
        result.items.push_back(make(arena, std::move(entry)));
    }
    return result;
}

std::string LlvmCodegen::generate(const IrProgram& source) {
    TextCleanup::Lowered cleaned = TextCleanup::lower(arena, exports.empty() ? source : copyHostTexts(source), interfaceTexts, open);
    texts = std::move(cleaned.facts);
    const IrProgram program = std::move(cleaned.program);
    out.clear();
    tmpCounter = 0;
    labelCounter = 0;
    textConstants.clear();
    textConstantNames.clear();
    variantNames.clear();
    lentTexts.clear();
    usesPuts = false;
    usesPrintf = false;
    usesAbort = false;
    usesMalloc = false;
    usesStrlen = false;
    usesUsleep = false;
    usesStrncmp = false;
    usesStrstr = false;
    neededIntrinsics.clear();
    usesStrcpy = false;
    usesWideToStr = false;
    usesStrcat = false;
    usesStrcmp = false;
    usesMemcpy = false;
    usesStackSave = false;
    usesGetenv = false;
    usesAccess = false;
    usesStdio = false;
    usesSystem = false;
    usesGetpid = false;
    usesClock = false;
    usesSnprintf = false;
    usesStrConcat = false;
    usesStrCopy = false;
    usesTextKeep = false;
    usesTextReplace = false;
    usesMainArguments = false;
    usesStrRepeat = false;
    usesNullableStrEq = false;
    usesStrHash = false;
    usesArrayGrow = false;
    usesArrayFill = false;
    usesElements = false;
    usesTags = false;
    usesMapGrow = false;
    usesIntToStr = false;
    usesUintToStr = false;
    usesTrunc = false;
    usesUtf8 = false;
    usesFree = false;
    usesAllocatorRuntime = false;
    usesCalloc = false;
    usesZeroedAlloc = false;
    usesLazyClaim = false;
    tasksShareLazies = startsTasks(program);
    // Every function needs to know before its body is written: the one that starts a task waits for it and frees it.
    usesTaskRuntime = tasksShareLazies;
    usesIndexFail = false;
    loopStack.clear();
    taskScopeStack.clear();
    taskContextCounter = 0;

    structDefs.clear();
    enumNames.clear();
    inlineLayouts.clear();
    funcParamTypes.clear();
    sharedParams.clear();
    funcReturnTypes.clear();
    nativeExterns.clear();
    programFunctions.clear();
    emittedFunctions.clear();
    failableFunctions.clear();
    errorHandlers.clear();
    usesErrorSlot = false;
    globalVars.clear();
    dynamicGlobalInitializers.clear();
    reactiveStorage.clear();
    reactiveEffectEdges.clear();
    lateTypeDefinitions.clear();
    intrinsicDeclarations.clear();
    bridgeDeclarations.clear();
    runtimeDeclared.clear();
    deferredFunctions.clear();
    injectedSingletons.clear();
    ownershipDrops.clear();
    optionalCells.clear();
    ownedSlots = program.ownedSlots;
    ownsTuples = program.ownsTuples;
    constructionOwners.clear();
    usesMemset = false;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) structDefs.set(s->name, s);
        if (const IrTopLevelEnum* e = as<IrTopLevelEnum>(item)) enumNames.add(e->name);
    }

    // Spec dynamic dispatch: index the tables and assign each concrete
    // implementer a stable non-zero type id (used as the fat-pointer tag).
    specDispatch.clear();
    specTypeIds.clear();
    for (const IrSpecTable& t : program.specTables) specDispatch.set(t.specName, &t);
    variantShapes.clear();
    for (const IrVariantShape& shape : program.variants) variantShapes.set(shape.name, &shape);
    for (const auto& [name, id] : interfaceTypeIds) specTypeIds.set(name, id);
    std::optional<int32_t> maxId;
    for (const auto& [_, id] : interfaceTypeIds) {
        if (!maxId || id > *maxId) maxId = id;
    }
    int32_t nextTypeId = (maxId ? *maxId : 0) + 1;
    for (const IrSpecTable& t : program.specTables) {
        for (const IrSpecImpl& impl : t.impls) {
            if (!specTypeIds.contains(impl.typeName)) specTypeIds.set(impl.typeName, nextTypeId++);
        }
    }
    std::vector<const IrFunction*> functions;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) functions.push_back(&f->function);
    }
    dispatchedSignatures.clear();
    for (const IrFunction* f : functions) dispatchedSignatures[f->name] = f;
    for (const auto& [_, t] : specDispatch) {
        for (const IrSpecMethod& m : t->methods) deferredFunctions.push_back(renderSpecDispatcher(*t, m));
    }
    elementReads = ElementReads(functions, interfaceElementReads);
    specViews = SpecViews(program, interfaceLookedAt, open);
    for (const IrTopLevel& item : program.items) {
        switch (item.kind()) {
        case IrTopLevelKind::Func: {
            const IrFunction& function = cast<IrTopLevelFunc>(item).function;
            std::vector<IrType> params;
            for (const IrParam& p : function.params) params.push_back(p.second);
            funcParamTypes[function.name] = std::move(params);
            OrderedSet<int32_t> looked;
            for (int32_t index : function.refParams) {
                if (!function.exclusiveParams.contains(index)) looked.add(index);
            }
            if (!looked.empty()) sharedParams[function.name] = std::move(looked);
            if (!function.isLibrary) programFunctions.insert(function.name);
            if (!(function.isLibrary && Intrinsics::isRuntime(function.name))) emittedFunctions.insert(function.name);
            if (OrderedSet<int32_t> bySlot = slotsOf(function); !bySlot.empty()) slotParams[function.name] = std::move(bySlot);
            // A task's public symbol is its spawner, not its payload body.
            funcReturnTypes[function.name] = function.isTask && function.name != "main" ? IrType(make(arena, IrTypeTask{function.returnType}))
                                                                                        : function.returnType;
            if (function.isFailable) failableFunctions.insert(function.name);
            if (function.isTask && function.name != "main") usesTaskRuntime = true;
            break;
        }
        case IrTopLevelKind::Extern: {
            const IrTopLevelExtern& e = cast<IrTopLevelExtern>(item);
            std::vector<IrType> params;
            for (const IrParam& p : e.params) params.push_back(p.second);
            funcParamTypes[e.name] = std::move(params);
            funcReturnTypes[e.name] = e.returnType;
            nativeExterns[e.name] = &e;
            break;
        }
        case IrTopLevelKind::Global: {
            const IrStmt& stmt = cast<IrTopLevelGlobal>(item).stmt;
            if (const IrStmtVarDecl* s = as<IrStmtVarDecl>(stmt)) {
                globalVars[s->name] = mapType(s->type);
            } else if (const IrStmtFinDecl* s = as<IrStmtFinDecl>(stmt)) {
                globalVars[s->name] = mapType(s->type);
            } else if (const IrStmtLetDecl* s = as<IrStmtLetDecl>(stmt)) {
                globalVars[s->name] = mapType(s->type);
            }
            break;
        }
        default:
            break;
        }
    }

    std::string body;
    // A new module text: referencesSymbol's index of the previous one does not apply.
    symbolUsesOf = nullptr;

    for (const IrFunction* f : functions) collectReactiveStorage(f->name, f->body);

    // Struct type definitions. Structs are heap-allocated and passed by
    // pointer (`%struct.T*`).
    std::vector<const IrTopLevelStruct*> structs;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) structs.push_back(s);
    }
    if (!structs.empty()) {
        body += "; Struct types\n";
        for (const IrTopLevelStruct* s : structs) {
            // A union is one slot as wide as its widest member.
            std::string fieldTypes;
            if (s->isUnion) {
                fieldTypes = mapType(widestMember(*s));
            } else {
                for (size_t i = 0; i < s->fields.size(); i++) {
                    if (i > 0) fieldTypes += ", ";
                    std::string held = mapType(s->fields[i].type);
                    fieldTypes += standsInPack(*s, s->fields[i]) ? removeSuffix(held, "*") : held;
                }
            }
            body += "%struct." + sanitizeName(s->name) + " = type { " + fieldTypes + " }\n";
        }
        body += "\n";
    }

    // Global variables
    std::vector<const IrTopLevelGlobal*> globals;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) globals.push_back(g);
    }
    if (!globals.empty()) {
        body += "; Global variables\n";
        for (const IrTopLevelGlobal* global : globals) {
            out.clear();
            emitGlobal(global->stmt);
            body += out;
        }
        body += "\n";
    }

    if (!reactiveStorage.empty()) {
        body += "; Reactive owner storage\n";
        std::unordered_set<std::string> seen;
        for (const auto& [_, storage] : reactiveStorage) {
            if (!seen.insert(storage.valueGlobal).second) continue;
            body += "@" + storage.valueGlobal + " = internal global " + mapType(storage.type) + " zeroinitializer\n";
            body += "@" + storage.initGlobal + " = internal global i1 false\n";
        }
        body += "\n";
    }

    if (!reactiveEffectEdges.empty()) {
        // False to begin with, so a condition that is already true the first
        // time anyone looks still counts as having become true.
        body += "; Conditional effect edges\n";
        for (const std::string& edge : reactiveEffectEdges) body += edge + " = internal global i1 false\n";
        body += "\n";
    }

    std::vector<DynamicGlobalInitializer> normalGlobalInitializers;
    std::vector<DynamicGlobalInitializer> threadLocalInitializers;
    for (const DynamicGlobalInitializer& d : dynamicGlobalInitializers) {
        (d.threadLocal ? threadLocalInitializers : normalGlobalInitializers).push_back(d);
    }
    if (!normalGlobalInitializers.empty()) {
        out.clear();
        emitGlobalInitializerFunction("__azora_init_globals", normalGlobalInitializers);
        body += out;
        body += "\n";
    }
    if (!threadLocalInitializers.empty()) {
        out.clear();
        emitGlobalInitializerFunction("__azora_init_threadlocals", threadLocalInitializers);
        body += out;
        body += "\n";
    }
    // An export declared in a sibling module keeps its qualified name inside
    // the module and is given the plain one the host asks for.
    for (const auto& [name, function] : exports) {
        if (name == function) continue;
        const IrFunction* target = nullptr;
        for (const IrFunction* f : functions) {
            if (f->name == function) {
                target = f;
                break;
            }
        }
        if (!target) continue;
        std::string params;
        for (size_t i = 0; i < target->params.size(); i++) {
            if (i > 0) params += ", ";
            params += mapType(target->params[i].second);
        }
        std::string signature = abiReturnType(target->returnType) + " (" + params + ")";
        body += "@" + name + " = alias " + signature + ", " + signature + "* @" + function + "\n";
    }
    bool hasMain = false;
    for (const IrFunction* f : functions) hasMain = hasMain || f->name == "main";
    if (library && !hasMain && !dynamicGlobalInitializers.empty()) {
        body += "define internal void @__azora_library_init() {\n";
        body += "entry:\n";
        if (!normalGlobalInitializers.empty()) body += "  call void @__azora_init_globals()\n";
        if (!threadLocalInitializers.empty()) body += "  call void @__azora_init_threadlocals()\n";
        body += "  ret void\n";
        body += "}\n";
        body +=
            "@llvm.global_ctors = appending global [1 x { i32, void ()*, i8* }] [{ i32, void ()*, i8* } { i32 65535, void ()* "
            "@__azora_library_init, i8* null }]\n";
        body += "\n";
    }

    // Functions (skip runtime intrinsics - their stdlib bodies are dead
    // placeholders; each call is intercepted and lowered to native code).
    for (const IrFunction* f : functions) {
        if (f->isLibrary && Intrinsics::isRuntime(f->name)) continue;
        out.clear();
        if (f->isPrecompiled) {
            // Its code is in a package interface's objects: callers here
            // need only its signature, spelled as its definition spells it.
            body += "declare " + precompiledSignature(*f) + "\n";
            body += "\n";
            continue;
        }
        if (f->isTask && f->name != "main") {
            emitTaskFunction(*f);
        } else {
            emitFunction(*f);
        }
        body += out;
        body += "\n";
    }
    size_t deferredIndex = 0;
    while (deferredIndex < deferredFunctions.size()) {
        body += deferredFunctions[deferredIndex];
        body += "\n";
        deferredIndex++;
    }

    // Extern (`bridge`) function declarations.
    std::vector<const IrTopLevelExtern*> externs;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelExtern* e = as<IrTopLevelExtern>(item)) externs.push_back(e);
    }
    OrderedSet<std::string> mathIntrinsicsUsed;
    std::vector<RoundedMath::Function> roundedMathUsed;
    for (const IrTopLevelExtern* e : externs) {
        std::optional<std::string> libm = mathIntrinsicOf(*e);
        if (!libm) continue;
        // The correctly rounded functions are defined below, from the routine
        // every backend runs: libm's would round differently.
        if (std::optional<RoundedMath::Function> rounded = roundedMathOf(*e)) {
            bool listed = false;
            for (RoundedMath::Function function : roundedMathUsed) listed = listed || function == *rounded;
            if (!listed) roundedMathUsed.push_back(*rounded);
            continue;
        }
        mathIntrinsicsUsed.add(*libm);
    }
    for (const std::string& libm : mathIntrinsicsUsed) {
        int arity = libmArity(libm);
        if (arity < 0) failWith(FailureKind::NoSuchElement, "Key " + libm + " is missing in the map.");
        std::string params;
        for (int i = 0; i < arity; i++) params += i > 0 ? ", double" : "double";
        body += "declare double @" + libm + "(" + params + ")\n";
    }
    for (const IrTopLevelExtern* item : externs) {
        if (stringIntrinsicOf(item->name)) continue;
        // `scope std { bridge func sqrt(…) }` mangles to `__std_math_sqrt`: the
        // compiler declares the libm function and defines the mangled name as a call to it.
        std::optional<std::string> libm = mathIntrinsicOf(*item);
        if (libm) {
            // An unmangled bridge already names the external symbol, or is
            // called as the correctly rounded routine.
            if (item->name == *libm) continue;
            std::optional<RoundedMath::Function> rounded = roundedMathOf(*item);
            std::string callee = rounded ? std::string("rm.") + RoundedMath::nameOf(*rounded) : *libm;
            std::string ps;
            std::string args;
            for (size_t i = 0; i < item->params.size(); i++) {
                if (i > 0) ps += ", ";
                ps += mapType(item->params[i].second) + " %a" + str((int)i);
            }
            for (size_t i = 0; i < item->params.size(); i++) {
                if (i > 0) args += ", ";
                args += mapType(item->params[i].second) + " %a" + str((int)i);
            }
            std::string ret = abiReturnType(item->returnType);
            body += "define " + ret + " @" + item->name + "(" + ps + ") {\n";
            body += "entry:\n";
            body += "  %r = call " + ret + " @" + callee + "(" + args + ")\n";
            body += "  ret " + ret + " %r\n";
            body += "}\n";
            continue;
        }
        // `std.math`'s bit counts are one instruction each.
        if (std::optional<BitOp> op = bitOpOf(*item)) {
            const char* intrinsic = *op == BitOp::TrailingZeros ? "cttz" : *op == BitOp::LeadingZeros ? "ctlz" : "ctpop";
            bool answersZero = *op != BitOp::BitCount;
            intrinsicDeclarations.add(std::string("declare i64 @llvm.") + intrinsic + ".i64(i64" + (answersZero ? ", i1)" : ")"));
            body += "define i32 @" + item->name + "(i64 %a0) {\n";
            body += "entry:\n";
            body += std::string("  %wide = call i64 @llvm.") + intrinsic + ".i64(i64 %a0" + (answersZero ? ", i1 false)" : ")") + "\n";
            body += "  %r = trunc i64 %wide to i32\n";
            body += "  ret i32 %r\n";
            body += "}\n";
            continue;
        }
        // `std.os` / `std.filesystem` bridges: defined here for the same reason.
        // The clock hooks are declared for whoever imports `std.time`; only who reads one needs its body.
        if (startsWith(item->name, "azoraTime") && !referencesSymbol(body, item->name)) continue;
        std::optional<std::string> osBody = osIntrinsicBody(*item);
        if (osBody) {
            body += *osBody;
            continue;
        }
        // A bridge the compiler lowers where it is called is never called by
        // its own name, and a declaration for it would name a symbol nothing provides.
        if (!referencesSymbol(body, item->name)) continue;
        NativeAbi::checkSignature(*item);
        std::string params;
        for (size_t i = 0; i < item->params.size(); i++) {
            if (i > 0) params += ", ";
            params += nativeParameterType(item->params[i].second);
        }
        std::string declaration = "declare " + nativeReturnType(item->returnType) + " @" + item->name + "(" + params + ")";
        bridgeDeclarations[item->name] = declaration;
        body += declaration + "\n";
    }
    if (!roundedMathUsed.empty()) {
        body += RoundedMath::llvmRuntime(roundedMathUsed);
        // The routines' intrinsics (`@llvm.sqrt.f64`), declared once with the module's own.
        for (const std::string& declaration : RoundedMath::llvmDeclarations(roundedMathUsed)) intrinsicDeclarations.add(declaration);
    }

    // Tests
    for (const IrTopLevel& item : program.items) {
        const IrTopLevelTest* test = as<IrTopLevelTest>(item);
        if (!test) continue;
        out.clear();
        emitTestFunction(*test);
        body += out;
        body += "\n";
    }

    // A test body can contain a lambda too, and emitting it queues the
    // closure's body the same way a function's does.
    while (deferredIndex < deferredFunctions.size()) {
        body += deferredFunctions[deferredIndex];
        body += "\n";
        deferredIndex++;
    }

    // Runtime helpers (appended after the body so string-constant ids are stable).
    if (usesTaskRuntime) usesAllocatorRuntime = true;
    std::string helpers = buildRuntimeHelpers();

    // The error slot for `T ?! E`.
    std::string errSlot;
    if (usesErrorSlot) {
        errSlot += "; Error transport\n";
        errSlot += "@__azora_err = global i8* null\n";
    }

    // String constants
    std::string strConsts;
    auto constant = [&](const std::string& name, const char* linkage, const std::string& value) {
        std::string array = "[" + str((long long)utf8BytesReplacingLoneSurrogates(value).size() + 1) + " x i8]";
        strConsts += name + " = " + linkage + " constant <{ i8, " + array + " }> <{ i8 0, " + array + " c\"" + escapeForLlvm(value) + "\\00\" }>, align 2\n";
    };
    if (!textConstants.empty()) strConsts += "; String constants, each at an odd address\n";
    for (const auto& [name, value] : textConstants) constant(name, "private unnamed_addr", value);
    if (!variantNames.empty()) strConsts += "; The names of enum variants, each once in the whole program\n";
    for (const auto& [name, value] : variantNames) constant(name, "linkonce_odr hidden", value);

    // Assemble final output.
    out.clear();
    line("; LLVM IR generated by Azora compiler");
    line("");
    // External declarations: the C functions the runtime calls, with the C
    // library's own prototypes.
    auto declare = [&](const char* declaration) { line(runtimeDeclaration(declaration)); };
    if (usesPuts) declare("declare i32 @puts(i8*)");
    if (usesPrintf) declare("declare i32 @printf(i8*, ...)");
    if (usesSnprintf) declare("declare i32 @snprintf(i8*, i64, i8*, ...)");
    if (usesTrunc) declare("declare double @trunc(double)");
    if (usesAbort) {
        declare("declare void @abort() noreturn");
        declare("declare i32 @fflush(i8*)");
    }
    if (usesMalloc) declare("declare i8* @malloc(i64)");
    if (usesFree) declare("declare void @free(i8*)");
    if (usesCalloc) declare("declare i8* @calloc(i64, i64)");
    if (usesStrlen) declare("declare i64 @strlen(i8*)");
    if (usesUsleep) declare("declare i32 @usleep(i32)");
    if (usesStrcpy) declare("declare i8* @strcpy(i8*, i8*)");
    if (usesStrcat) declare("declare i8* @strcat(i8*, i8*)");
    if (usesStrcmp) declare("declare i32 @strcmp(i8*, i8*)");
    if (usesStrncmp) declare("declare i32 @strncmp(i8*, i8*, i64)");
    if (usesStrstr) declare("declare i8* @strstr(i8*, i8*)");
    if (usesMemcpy) declare("declare i8* @memcpy(i8*, i8*, i64)");
    if (usesStackSave) {
        line("declare i8* @llvm.stacksave()");
        line("declare void @llvm.stackrestore(i8*)");
    }
    if (usesMemset) declare("declare i8* @memset(i8*, i32, i64)");
    if (usesGetenv) declare("declare i8* @getenv(i8*)");
    if (usesAccess) declare("declare i32 @access(i8*, i32)");
    if (usesSystem) declare("declare i32 @system(i8*)");
    if (usesGetpid) declare("declare i32 @getpid()");
    if (usesClock) declare("declare i32 @clock_gettime(i32, { i64, i64 }*)");
    if (usesStdio) {
        declare("declare i8* @fopen(i8*, i8*)");
        declare("declare i32 @fclose(i8*)");
        declare("declare i32 @fseek(i8*, i64, i32)");
        declare("declare i64 @ftell(i8*)");
        declare("declare i64 @fread(i8*, i64, i64, i8*)");
        declare("declare i32 @fputs(i8*, i8*)");
    }
    for (const std::string& declaration : intrinsicDeclarations) line(declaration);
    if (usesTaskRuntime) {
        declare("declare i32 @pthread_create(i8**, i8*, i8* (i8*)*, i8*)");
        declare("declare i32 @pthread_join(i8*, i8**)");
        declare("declare i32 @pthread_cancel(i8*)");
    }
    line("");
    if (usesTaskRuntime || !lateTypeDefinitions.empty()) {
        line("%azora.task = type { i8*, i8*, i1, i1 }");
        line("%azora.scope = type { i64, i64, %azora.task** }");
    }
    for (const std::string& typeDef : lateTypeDefinitions) line(typeDef);
    if (usesTaskRuntime || !lateTypeDefinitions.empty()) line("");
    // A bridge to a C function the runtime calls too is not declared again: the
    // runtime's declaration, the C library's prototype, is the symbol's only
    // one. Each call names its own function type, so a bridge whose signature
    // differs still calls the symbol with the signature it was given.
    for (const std::string& symbol : runtimeDeclared) {
        auto bridged = bridgeDeclarations.find(symbol);
        if (bridged != bridgeDeclarations.end()) eraseLine(body, bridged->second);
    }
    out += body;
    if (!helpers.empty()) out += helpers;
    out += errSlot;
    out += strConsts;
    if (usesTags) buildTags(out);

    // Trailing whitespace is dropped (by UTF-16 unit).
    size_t end = out.size();
    while (end > 0) {
        unsigned char c = (unsigned char)out[end - 1];
        if (c >= 0x80) break;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r' || (c >= 0x1C && c <= 0x1F)) {
            end--;
        } else {
            break;
        }
    }
    if (end > 0 && (unsigned char)out[end - 1] >= 0x80) return trimEnd(std::string_view(out).substr(0, end));
    return out.substr(0, end);
}

// -----------------------------------------------------------------------
// Globals
// -----------------------------------------------------------------------

void LlvmCodegen::emitGlobal(const IrStmt& stmt) {
    if (const IrStmtVarDecl* s = as<IrStmtVarDecl>(stmt)) {
        emitGlobalVar(s->name, s->type, s->initializer);
    } else if (const IrStmtFinDecl* s = as<IrStmtFinDecl>(stmt)) {
        emitGlobalVar(s->name, s->type, s->initializer);
    } else if (const IrStmtLetDecl* s = as<IrStmtLetDecl>(stmt)) {
        emitGlobalVar(s->name, s->type, s->initializer);
    } else {
        // The IR generator puts only declarations at the top level; anything
        // else is named by its kind and left out.
        line(std::string("; unsupported global statement: ") + kindName(stmt.kind()));
    }
}

void LlvmCodegen::emitGlobalVar(const std::string& name, const IrType& type, const IrExpr& initializer) {
    std::string llvmType = mapType(type);
    std::string value;
    switch (initializer.kind()) {
    case IrExprKind::UnitLiteral:
        value = "0";
        break;
    // A 128-bit literal is wider than a Long, so its digits travel with it.
    case IrExprKind::IntLiteral: {
        const IrExprIntLiteral& e = cast<IrExprIntLiteral>(initializer);
        value = e.text ? *e.text : str((long long)e.value);
        break;
    }
    case IrExprKind::DoubleLiteral: {
        const IrExprDoubleLiteral& e = cast<IrExprDoubleLiteral>(initializer);
        value = floatConst(e.value, type, e.text);
        break;
    }
    case IrExprKind::CharLiteral:
        value = str(cast<IrExprCharLiteral>(initializer).value);
        break;
    case IrExprKind::BoolLiteral:
        value = cast<IrExprBoolLiteral>(initializer).value ? "1" : "0";
        break;
    case IrExprKind::StringLiteral: value = addTextConstant(cast<IrExprStringLiteral>(initializer).value); break;
    case IrExprKind::EnumLiteral: {
        value = addVariantName(cast<IrExprEnumLiteral>(initializer).variant);
        break;
    }
    default:
        dynamicGlobalInitializers.push_back(DynamicGlobalInitializer{name, type, initializer, startsWith(name, "__tl_")});
        value = "zeroinitializer";
        break;
    }
    std::string storage = startsWith(name, "__tl_") ? "thread_local global" : "global";
    line("@" + name + " = " + storage + " " + llvmType + " " + value);
}

void LlvmCodegen::emitGlobalInitializerFunction(const std::string& name, const std::vector<DynamicGlobalInitializer>& initializers) {
    localVars.clear();
    allocaSlots.clear();
    loopStack.clear();
    taskScopeStack.clear();
    terminated = false;
    currentBlock = "entry";
    currentReturnType = IrTypes::unit();
    currentIsMain = false;

    line("define void @" + name + "() {");
    line("entry:");
    emitEntryAllocas({});
    for (const DynamicGlobalInitializer& init : initializers) {
        std::string value = emitInitializerForDeclaredType(init.type, init.initializer);
        std::string llvmType = mapType(init.type);
        emit("  store " + llvmType + " " + value + ", " + llvmType + "* @" + init.name);
    }
    emitTerminator("  ret void");
    line("}");
}

// -----------------------------------------------------------------------
// Functions
// -----------------------------------------------------------------------

void LlvmCodegen::emitTestFunction(const IrTopLevelTest& test) {
    localVars.clear();
    loopStack.clear();
    taskScopeStack.clear();
    tmpCounter = 0;
    labelCounter = 0;
    terminated = false;
    currentReturnType = nullptr;
    currentIsMain = false;
    currentBlock = "entry";

    std::string safeName = sanitizeName(replaceAll(test.name, " ", "_"));
    line("define void @test_" + safeName + "() {");
    line("entry:");
    emitEntryAllocas(test.body);
    prepareDefers(test.body);
    emitRootTaskScopeIfNeeded();
    emitStmts(test.body);
    emitFunctionExitCleanup();
    emitTerminator("  ret void");
    line("}");
}

/** Emits one entry-block alloca per local declared anywhere in [body] (see allocaSlots). */
void LlvmCodegen::emitEntryAllocas(const std::vector<IrStmt>& body) {
    allocaSlots.clear();
    allocaCounter = 0;
    OrderedMap<std::string, std::pair<std::string, std::string>> slots;
    collectLocalSlots(body, slots);
    for (const auto& [_, slot] : slots) {
        const auto& [name, type] = slot;
        std::string reg = "%loc" + str(allocaCounter++) + "." + sanitizeName(name);
        emit("  " + reg + " = alloca " + type);
        setAllocaSlot(name, type, reg);
    }
    entrySlotsEnd = out.size();
    viewCounter = 0;
}

/** Another slot of [type] for one value at a time, in the entry block: a call in a loop does not grow the stack. */
std::string LlvmCodegen::emitEntrySlot(const std::string& type) {
    std::string reg = "%view" + str(viewCounter++);
    std::string slot = "  " + reg + " = alloca " + type + "\n";
    out.insert(entrySlotsEnd, slot);
    entrySlotsEnd += slot.size();
    return reg;
}

/** Collects every (name, llvm type) local slot declared in [stmts], recursively. */
void LlvmCodegen::collectLocalSlots(const std::vector<IrStmt>& stmts, OrderedMap<std::string, std::pair<std::string, std::string>>& slots) {
    auto add = [&](const std::string& name, const std::string& type) {
        std::string key = slotKey(name, type);
        if (!slots.contains(key)) slots.set(key, {name, type});
    };
    for (const IrStmt& stmt : stmts) {
        switch (stmt.kind()) {
        case IrStmtKind::VarDecl: {
            const IrStmtVarDecl& s = cast<IrStmtVarDecl>(stmt);
            if (!irIs<IrTypeNothing>(s.type)) add(s.name, mapType(s.type));
            if (s.lazy) add(lazyFlagName(s.name), lazyFlagType());
            break;
        }
        case IrStmtKind::FinDecl: {
            const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
            if (!irIs<IrTypeNothing>(s.type)) add(s.name, mapType(s.type));
            if (s.lazy) add(lazyFlagName(s.name), lazyFlagType());
            break;
        }
        case IrStmtKind::LetDecl: {
            const IrStmtLetDecl& s = cast<IrStmtLetDecl>(stmt);
            if (!irIs<IrTypeNothing>(s.type)) add(s.name, mapType(s.type));
            if (s.lazy) add(lazyFlagName(s.name), lazyFlagType());
            break;
        }
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            collectLocalSlots(s.thenBranch, slots);
            if (s.elseBranch) collectLocalSlots(*s.elseBranch, slots);
            break;
        }
        case IrStmtKind::Scope: collectLocalSlots(cast<IrStmtScope>(stmt).body, slots); break;
        case IrStmtKind::While: collectLocalSlots(cast<IrStmtWhile>(stmt).body, slots); break;
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            add(s.counter, mapType(typeOf(s.start)));
            if (s.indexName) add(*s.indexName, mapType(IrTypes::intType()));
            collectLocalSlots(s.body, slots);
            break;
        }
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
            IrType iterable = typeOf(s.iterable);
            IrType elemType = IrTypes::any();
            if (const IrTypeArray* a = irAs<IrTypeArray>(iterable)) {
                elemType = a->element;
            } else if (const IrTypeSet* set = irAs<IrTypeSet>(iterable)) {
                elemType = set->element;
            }
            add(s.elem, mapType(elemType));
            add(foreachIndexName(s.elem), "i64");
            if (s.indexName) add(*s.indexName, mapType(IrTypes::intType()));
            collectLocalSlots(s.body, slots);
            break;
        }
        case IrStmtKind::Loop: collectLocalSlots(cast<IrStmtLoop>(stmt).body, slots); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            for (const IrWhenBranch& branch : s.branches) {
                // Slot-pattern payload bindings become locals holding the unboxed payloads.
                for (const IrExpr& pattern : branch.patterns) {
                    const IrExprSlotPattern* sp = as<IrExprSlotPattern>(pattern);
                    if (!sp) continue;
                    for (size_t i = 0; i < sp->bindings.size(); i++) {
                        add(sp->bindings[i], mapType(i < sp->bindingTypes.size() ? sp->bindingTypes[i] : IrTypes::any()));
                    }
                }
                collectLocalSlots(branch.body, slots);
            }
            if (s.elseBranch) collectLocalSlots(*s.elseBranch, slots);
            break;
        }
        case IrStmtKind::Defer: collectLocalSlots(cast<IrStmtDefer>(stmt).body, slots); break;
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            collectLocalSlots(s.body, slots);
            // The caught error is held as the slot holds it: erased.
            if (s.catchName) add(*s.catchName, mapType(IrTypes::any()));
            if (s.catchBody) collectLocalSlots(*s.catchBody, slots);
            break;
        }
        case IrStmtKind::Effect: collectLocalSlots(cast<IrStmtEffect>(stmt).body, slots); break;
        default:
            break;
        }
    }
}

void LlvmCodegen::emitFunction(const IrFunction& func, const std::string* reactiveOwnerName /*= nullptr*/) {
    localVars.clear();
    loopStack.clear();
    taskScopeStack.clear();
    tmpCounter = 0;
    labelCounter = 0;
    terminated = false;
    currentBlock = "entry";
    currentFunctionName = reactiveOwnerName ? *reactiveOwnerName : func.name;
    activeReactiveEffects.clear();
    emittingReactiveEffect = false;
    lazyLocals.clear();

    // The program entry point is always emitted as `i32 @main` returning 0.
    bool isMain = func.name == "main";
    currentIsMain = isMain;
    currentIsFailable = func.isFailable;
    errorHandlers.clear();
    currentReturnType = isMain ? IrType() : func.returnType;
    std::string retType = isMain ? "i32" : abiReturnType(func.returnType);
    // The C runtime calls `main` with argc and argv; `...args` is made from them.
    bool mainTakesArguments = isMain && !func.params.empty();

    const OrderedSet<int32_t>* bySlotFound = nullptr;
    if (auto it = slotParams.find(func.name); it != slotParams.end()) bySlotFound = &it->second;
    OrderedSet<int32_t> bySlot = bySlotFound && !mainTakesArguments ? *bySlotFound : OrderedSet<int32_t>{};
    std::string params;
    for (size_t index = 0; index < func.params.size(); index++) {
        const auto& [name, type] = func.params[index];
        if (index > 0) params += ", ";
        params += bySlot.contains((int32_t)index) ? mapType(type) + "* %arg." + name : mapType(type) + " %arg." + name;
    }
    if (mainTakesArguments) params = "i32 %argc, i8** %argv";

    line("define " + retType + " @" + func.name + "(" + params + ") {");
    line("entry:");
    mainArguments.clear();
    if (mainTakesArguments) emitMainArguments(func);

    // Spill parameters to the stack so they can be referenced (and reassigned).
    // A parameter passed by slot already is the caller's storage.
    for (size_t index = 0; index < func.params.size(); index++) {
        const auto& [name, type] = func.params[index];
        std::string t = mapType(type);
        if (bySlot.contains((int32_t)index)) {
            localVars[name] = LocalVar{"%arg." + name, t, type};
            continue;
        }
        std::string alloca = nextTmp();
        emit("  " + alloca + " = alloca " + t);
        emit("  store " + t + " %arg." + name + ", " + t + "* " + alloca);
        localVars[name] = LocalVar{alloca, t, type};
        if (mainTakesArguments) mainArguments = alloca;
    }

    // All local allocas live in the entry block (never inside loops).
    emitEntryAllocas(func.body);
    prepareDefers(func.body);
    emitRootTaskScopeIfNeeded();

    bool anyNormal = false;
    bool anyThreadLocal = false;
    for (const DynamicGlobalInitializer& d : dynamicGlobalInitializers) {
        anyNormal = anyNormal || !d.threadLocal;
        anyThreadLocal = anyThreadLocal || d.threadLocal;
    }
    if (isMain && anyNormal) emit("  call void @__azora_init_globals()");
    if (isMain && anyThreadLocal) emit("  call void @__azora_init_threadlocals()");

    emitStmts(func.body);

    // Guarantee the final block has a terminator.
    if (isMain) {
        emitFunctionExitCleanup();
        emitTerminator("  ret i32 0");
    } else if (irIs<IrTypeUnit>(func.returnType)) {
        emitFunctionExitCleanup();
        emitTerminator("  ret void");
    } else if (irIs<IrTypeNothing>(func.returnType)) {
        emitFunctionExitCleanup();
        emitTerminator("  unreachable");
    } else {
        emitFunctionExitCleanup();
        emitTerminator("  ret " + mapType(func.returnType) + " " + defaultValue(func.returnType));
    }

    line("}");
}

/**
 * `main`'s `...args` as `%arg.<name>`: an `Array<String>` of argc and argv's
 * arguments after the program's own name, as `azora run` gives them. The
 * texts are copies and the array an allocation like any other, which the
 * program may take, and `main` frees at its end when it did not.
 */
void LlvmCodegen::emitMainArguments(const IrFunction& func) {
    const IrTypeArray* array = func.params.size() == 1 ? irAs<IrTypeArray>(func.params[0].second) : nullptr;
    if (!array || !irIs<IrTypeString>(array->element)) {
        fail("LLVM gives main its arguments only as an Array<String>, not " + toString(func.params[0].second));
    }
    std::string args = "%arg." + func.params[0].first;
    usesMainArguments = true;
    emit("  " + args + " = call i8* @__azora_main_arguments(i32 %argc, i8** %argv)");
    registerArrayDrop(args, array->element);
}

/** What [func]'s definition says of it after `define`: return type, name and parameter types. */
std::string LlvmCodegen::precompiledSignature(const IrFunction& func) {
    if (func.isTask && func.name != "main") {
        std::string params;
        for (size_t i = 0; i < func.params.size(); i++) {
            if (i > 0) params += ", ";
            params += mapType(func.params[i].second);
        }
        return "%azora.task* @" + func.name + "(" + params + ")";
    }
    if (func.name == "main" && !func.params.empty()) return "i32 @main(i32, i8**)";
    std::string retType = func.name == "main" ? "i32" : abiReturnType(func.returnType);
    OrderedSet<int32_t> bySlot;
    if (auto it = slotParams.find(func.name); it != slotParams.end()) bySlot = it->second;
    std::string params;
    for (size_t index = 0; index < func.params.size(); index++) {
        if (index > 0) params += ", ";
        params += bySlot.contains((int32_t)index) ? mapType(func.params[index].second) + "*" : mapType(func.params[index].second);
    }
    return retType + " @" + func.name + "(" + params + ")";
}

void LlvmCodegen::emitTaskFunction(const IrFunction& func) {
    usesTaskRuntime = true;
    usesAllocatorRuntime = true;

    std::string bodyName = taskBodyName(func.name);
    IrFunction body = func;
    body.name = bodyName;
    body.isTask = false;
    emitFunction(body, &func.name);
    line("");
    emitTaskEntryWrapper(func, bodyName);
    line("");
    emitTaskPublicSpawner(func);
}

/** Ends a task's thread with [result]: the memory it kept for its next blocks goes to the next thread. */
void LlvmCodegen::emitThreadEnd(const std::string& result) {
    usesAllocatorRuntime = true;
    emit("  call void @__azora_cache_leave()");
    emitTerminator("  ret i8* " + result);
}

void LlvmCodegen::emitTaskEntryWrapper(const IrFunction& func, const std::string& bodyName) {
    localVars.clear();
    loopStack.clear();
    taskScopeStack.clear();
    tmpCounter = 0;
    labelCounter = 0;
    terminated = false;
    currentBlock = "entry";
    std::string entryName = taskEntryName(func.name);
    line("define i8* @" + entryName + "(i8* %ctx.raw) {");
    line("entry:");
    for (const DynamicGlobalInitializer& d : dynamicGlobalInitializers) {
        if (d.threadLocal) {
            emit("  call void @__azora_init_threadlocals()");
            break;
        }
    }
    std::vector<std::pair<std::string, IrType>> argRegs;
    std::string ctxType = taskContextType(func.name);
    if (!func.params.empty()) {
        emit("  %ctx = bitcast i8* %ctx.raw to " + ctxType + "*");
        for (size_t i = 0; i < func.params.size(); i++) {
            const IrType& type = func.params[i].second;
            std::string llvmType = mapType(type);
            std::string ptr = "%argptr." + str((int)i);
            std::string value = "%argval." + str((int)i);
            emit("  " + ptr + " = getelementptr " + ctxType + ", " + ctxType + "* %ctx, i32 0, i32 " + str((int)i));
            emit("  " + value + " = load " + llvmType + ", " + llvmType + "* " + ptr + ", align 1");
            argRegs.emplace_back(value, type);
        }
        emit("  call void @__azora_free(i8* %ctx.raw)");
    }
    std::string args;
    for (size_t i = 0; i < argRegs.size(); i++) {
        if (i > 0) args += ", ";
        args += mapType(argRegs[i].second) + " " + argRegs[i].first;
    }
    if (irIs<IrTypeUnit>(func.returnType)) {
        emit("  call void @" + bodyName + "(" + args + ")");
        emitThreadEnd("null");
    } else if (irIs<IrTypeNothing>(func.returnType)) {
        emit("  call void @" + bodyName + "(" + args + ")");
        emitTerminator("  unreachable");
    } else {
        std::string retType = mapType(func.returnType);
        std::string result = "%task.result";
        emit("  " + result + " = call " + retType + " @" + bodyName + "(" + args + ")");
        emitThreadEnd(emitResultBox(result, func.returnType));
    }
    line("}");
}

void LlvmCodegen::emitTaskPublicSpawner(const IrFunction& func) {
    localVars.clear();
    loopStack.clear();
    taskScopeStack.clear();
    tmpCounter = 0;
    labelCounter = 0;
    terminated = false;
    currentBlock = "entry";
    std::string params;
    for (size_t i = 0; i < func.params.size(); i++) {
        if (i > 0) params += ", ";
        params += mapType(func.params[i].second) + " %arg." + func.params[i].first;
    }
    line("define %azora.task* @" + func.name + "(" + params + ") {");
    line("entry:");
    std::string ctxRaw;
    if (func.params.empty()) {
        ctxRaw = "null";
    } else {
        std::string ctxType = taskContextType(func.name);
        std::string fields;
        for (size_t i = 0; i < func.params.size(); i++) {
            if (i > 0) fields += ", ";
            fields += mapType(func.params[i].second);
        }
        lateTypeDefinitions.add(ctxType + " = type { " + fields + " }");
        std::string sizeGep = "%ctx.size.gep";
        std::string size = "%ctx.size";
        std::string raw = "%ctx.raw";
        std::string ctx = "%ctx";
        emit("  " + sizeGep + " = getelementptr " + ctxType + ", " + ctxType + "* null, i32 1");
        emit("  " + size + " = ptrtoint " + ctxType + "* " + sizeGep + " to i64");
        // The task entry releases its context explicitly.
        emit("  " + raw + " = call i8* @__azora_alloc_raw(i64 " + size + ")");
        emit("  " + ctx + " = bitcast i8* " + raw + " to " + ctxType + "*");
        for (size_t i = 0; i < func.params.size(); i++) {
            const auto& [name, type] = func.params[i];
            std::string llvmType = mapType(type);
            std::string ptr = "%ctx.arg." + str((int)i);
            emit("  " + ptr + " = getelementptr " + ctxType + ", " + ctxType + "* " + ctx + ", i32 0, i32 " + str((int)i));
            emit("  store " + llvmType + " %arg." + name + ", " + llvmType + "* " + ptr + ", align 1");
        }
        ctxRaw = raw;
    }
    std::string entry = taskEntryName(func.name);
    emit("  %task = call %azora.task* @__azora_task_spawn(i8* (i8*)* @" + entry + ", i8* " + ctxRaw + ")");
    emitTerminator("  ret %azora.task* %task");
    line("}");
}

std::string LlvmCodegen::taskBodyName(const std::string& name) { return "__azora_task_body_" + sanitizeName(name); }
std::string LlvmCodegen::taskEntryName(const std::string& name) { return "__azora_task_entry_" + sanitizeName(name); }
std::string LlvmCodegen::taskContextType(const std::string& name) { return "%azora.ctx." + sanitizeName(name); }

void LlvmCodegen::emitRootTaskScopeIfNeeded() {
    if (!usesTaskRuntime) return;
    std::string scope = nextTmp();
    emit("  " + scope + " = alloca %azora.scope");
    emit("  call void @__azora_scope_init(%azora.scope* " + scope + ")");
    taskScopeStack.push_back(scope);
}

/**
 * What every exit of the function runs before it returns: its `defer`s, then
 * its task scopes. [failing] is an exit by error.
 */
void LlvmCodegen::emitFunctionExitCleanup(bool failing /*= false*/) {
    if (terminated) return;
    emitAllTaskScopeCleanups();
    emitDeferred(failing);
    if (mainArguments.empty()) return;
    std::string args = nextTmp();
    emit("  " + args + " = load i8*, i8** " + mainArguments);
    emit("  call void @__azora_free(i8* " + args + ")");
}

/** Gives each `defer` in [body] a counter, zeroed on entry. */
void LlvmCodegen::prepareDefers(const std::vector<IrStmt>& body) {
    deferSlots.clear();
    emittingDefers = false;
    std::vector<const IrStmtDefer*> found;
    collectDefers(body, found);
    for (const IrStmtDefer* stmt : found) {
        std::string counter = "%defer." + str((int)deferSlots.size());
        emit("  " + counter + " = alloca i32");
        emit("  store i32 0, i32* " + counter);
        deferSlotStore.push_back(DeferSlot{stmt, counter, std::nullopt});
        deferSlots.push_back(&deferSlotStore.back());
    }
}

void LlvmCodegen::collectDefers(const std::vector<IrStmt>& stmts, std::vector<const IrStmtDefer*>& into) {
    for (const IrStmt& stmt : stmts) {
        switch (stmt.kind()) {
        case IrStmtKind::Defer: into.push_back(&cast<IrStmtDefer>(stmt)); break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            collectDefers(s.thenBranch, into);
            if (s.elseBranch) collectDefers(*s.elseBranch, into);
            break;
        }
        case IrStmtKind::Scope: collectDefers(cast<IrStmtScope>(stmt).body, into); break;
        case IrStmtKind::While: collectDefers(cast<IrStmtWhile>(stmt).body, into); break;
        case IrStmtKind::For: collectDefers(cast<IrStmtFor>(stmt).body, into); break;
        case IrStmtKind::ForEach: collectDefers(cast<IrStmtForEach>(stmt).body, into); break;
        case IrStmtKind::Loop: collectDefers(cast<IrStmtLoop>(stmt).body, into); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            for (const IrWhenBranch& branch : s.branches) collectDefers(branch.body, into);
            if (s.elseBranch) collectDefers(*s.elseBranch, into);
            break;
        }
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            collectDefers(s.body, into);
            if (s.catchBody) collectDefers(*s.catchBody, into);
            break;
        }
        default:
            break;
        }
    }
}

/** Reaching a `defer` registers it once more. */
void LlvmCodegen::emitDeferRegistration(const IrStmtDefer& stmt) {
    DeferSlot* slot = nullptr;
    for (DeferSlot* s : deferSlots) {
        if (s->stmt == &stmt) {
            slot = s;
            break;
        }
    }
    if (!slot) fail("LLVM cannot lower a 'defer' outside a function body yet");
    if (!slot->bindings) {
        OrderedMap<std::string, IrType> named;
        collectReferencedVars(slot->stmt->body, named);
        OrderedMap<std::string, LocalVar> bindings;
        for (const auto& [name, _] : named) {
            if (const LocalVar* local = localVar(name)) bindings.set(name, *local);
        }
        slot->bindings = std::move(bindings);
    }
    std::string count = nextTmp();
    emit("  " + count + " = load i32, i32* " + slot->counter);
    std::string raised = nextTmp();
    emit("  " + raised + " = add i32 " + count + ", 1");
    emit("  store i32 " + raised + ", i32* " + slot->counter);
}

void LlvmCodegen::emitDeferred(bool failing) {
    if (emittingDefers || deferSlots.empty()) return;
    std::unordered_map<std::string, LocalVar> exitLocals = localVars;
    // Every defer is emitted at every exit, including exits preceding its
    // registration; the body still needs valid addresses for locals declared later.
    for (const auto& [_, slot] : allocaSlots) {
        if (!localVars.count(slot.name)) localVars[slot.name] = LocalVar{slot.reg, slot.type};
    }
    emittingDefers = true;
    try {
        std::vector<DeferSlot*> slots = deferSlots;
        for (size_t k = slots.size(); k-- > 0;) {
            DeferSlot* slot = slots[k];
            if (slot->stmt->onFail && !failing) continue;
            std::string check = nextLabel("defer.check");
            std::string run = nextLabel("defer.run");
            std::string done = nextLabel("defer.done");
            emitTerminator("  br label %" + check);
            startBlock(check);
            std::string count = nextTmp();
            emit("  " + count + " = load i32, i32* " + slot->counter);
            std::string pending = nextTmp();
            emit("  " + pending + " = icmp sgt i32 " + count + ", 0");
            emitTerminator("  br i1 " + pending + ", label %" + run + ", label %" + done);
            startBlock(run);
            std::string drained = nextTmp();
            emit("  " + drained + " = sub i32 " + count + ", 1");
            emit("  store i32 " + drained + ", i32* " + slot->counter);
            std::vector<std::pair<std::string, std::optional<LocalVar>>> shadowed;
            if (slot->bindings) {
                for (const auto& [name, _] : *slot->bindings) {
                    const LocalVar* previous = localVar(name);
                    shadowed.emplace_back(name, previous ? std::optional<LocalVar>(*previous) : std::nullopt);
                }
                for (const auto& [name, binding] : *slot->bindings) localVars[name] = binding;
            }
            emitStmts(slot->stmt->body);
            for (const auto& [name, previous] : shadowed) {
                if (!previous) {
                    localVars.erase(name);
                } else {
                    localVars[name] = *previous;
                }
            }
            // `rescue`: the error it ran for is handled.
            if (failing && slot->stmt->suppress) {
                usesErrorSlot = true;
                emit("  store i8* null, i8** @__azora_err");
            }
            if (!terminated) emitTerminator("  br label %" + check);
            startBlock(done);
        }
    } catch (...) {
        emittingDefers = false;
        localVars = std::move(exitLocals);
        throw;
    }
    emittingDefers = false;
    localVars = std::move(exitLocals);
}

void LlvmCodegen::emitAllTaskScopeCleanups() {
    if (!usesTaskRuntime) return;
    for (size_t i = taskScopeStack.size(); i-- > 0;) {
        emit("  call void @__azora_scope_join_all(%azora.scope* " + taskScopeStack[i] + ")");
    }
}

}  // namespace azora
