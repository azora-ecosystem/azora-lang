// LlvmCodegen: the expression dispatcher, closures, `await`,
// isolated copies, ownership drops, spawned lambdas, deferred rendering and
// the capture walks.
#include "backend/llvm_codegen.h"

#include <algorithm>

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/ownership_cleanup.h"

namespace azora {

namespace {

/** The closure representation: a function pointer plus its captured environment. */
const char* const CLOSURE_TYPE_DEFINITION = "%azora.closure = type { i8*, i8* }";

bool isNamedIn(const IrType& type, const OrderedMap<std::string, const IrTopLevelStruct*>& structDefs) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    return named && structDefs.contains(named->name);
}

}  // namespace

// -----------------------------------------------------------------------
// Expressions
// -----------------------------------------------------------------------

/** Emits LLVM IR for an expression and returns the register/value. */
std::string LlvmCodegen::emitExpr(const IrExpr& expr) {
    bool keeps = std::exchange(keepRead, false);
    switch (expr.kind()) {
    case IrExprKind::UnitLiteral: return "0";
    case IrExprKind::IntLiteral: {
        const IrExprIntLiteral& e = cast<IrExprIntLiteral>(expr);
        return e.text ? *e.text : str((long long)e.value);
    }
    case IrExprKind::CharLiteral: return str(cast<IrExprCharLiteral>(expr).value);
    case IrExprKind::DoubleLiteral: {
        const IrExprDoubleLiteral& e = cast<IrExprDoubleLiteral>(expr);
        return floatConst(e.value, e.type, e.text);
    }
    case IrExprKind::BoolLiteral: return cast<IrExprBoolLiteral>(expr).value ? "1" : "0";
    case IrExprKind::StringLiteral: return addTextConstant(cast<IrExprStringLiteral>(expr).value);
    case IrExprKind::EnumLiteral: return addVariantName(cast<IrExprEnumLiteral>(expr).variant);
    case IrExprKind::EnumToString: {
        const IrExpr& value = cast<IrExprEnumToString>(expr).value;
        std::string raw = emitExpr(value);
        if (irIs<IrTypeAny>(typeOf(value))) return emitCaughtErrorName(raw);
        const auto* named = irAs<IrTypeNamed>(typeOf(value));
        return named && variantShapes.contains(named->name) ? emitSlotTag(raw) : raw;
    }
    case IrExprKind::Var: {
        const IrExprVar& e = cast<IrExprVar>(expr);
        // The null literal is lowered to `Var("__null", Any)`; emit LLVM's null pointer.
        if (e.name == "__null") return "null";
        ensureLazyInitialized(e.name);
        const LocalVar* local = localVar(e.name);
        std::string tmp = nextTmp();
        if (local) {
            emit("  " + tmp + " = load " + local->type + ", " + local->type + "* " + local->address);
        } else {
            std::string type = mapType(e.type);
            emit("  " + tmp + " = load " + type + ", " + type + "* @" + e.name);
        }
        return tmp;
    }
    case IrExprKind::Unary: return emitUnary(cast<IrExprUnary>(expr));
    case IrExprKind::IncDec: return emitIncDec(cast<IrExprIncDec>(expr));
    case IrExprKind::Binary: return emitBinary(cast<IrExprBinary>(expr));
    case IrExprKind::Call: return emitCall(cast<IrExprCall>(expr));
    case IrExprKind::StringTemplate: return emitStringTemplate(cast<IrExprStringTemplate>(expr));
    case IrExprKind::ArrayLiteral: return emitArrayLiteral(cast<IrExprArrayLiteral>(expr));
    case IrExprKind::SetLit: return emitSetLiteral(cast<IrExprSetLit>(expr));
    case IrExprKind::MapLit: return emitMapLiteral(cast<IrExprMapLit>(expr));
    case IrExprKind::Index: {
        size_t mark = pendingTemporaries.size();
        std::string element = emitIndexRead(cast<IrExprIndex>(expr));
        if (keeps) element = keptText(element);
        releaseTemporaries(mark);
        return element;
    }
    case IrExprKind::Member: {
        size_t mark = pendingTemporaries.size();
        std::string value = emitMemberValue(cast<IrExprMember>(expr));
        if (keeps) value = keptText(value);
        releaseTemporaries(mark);
        return value;
    }
    case IrExprKind::MethodCall: return emitMethodCall(cast<IrExprMethodCall>(expr));
    case IrExprKind::StructCtor: return emitStructCtor(cast<IrExprStructCtor>(expr));
    case IrExprKind::TupleLit: return emitTupleLit(cast<IrExprTupleLit>(expr));
    case IrExprKind::VariantLit: fail("LLVM cannot lower an anonymous variant value yet");
    case IrExprKind::TupleAccess: {
        size_t mark = pendingTemporaries.size();
        std::string element = emitTupleAccess(cast<IrExprTupleAccess>(expr));
        if (keeps) element = keptText(element);
        releaseTemporaries(mark);
        return element;
    }
    case IrExprKind::CatchExpr: return emitCatchExpr(cast<IrExprCatchExpr>(expr));
    case IrExprKind::NumCast: {
        const IrExprNumCast& e = cast<IrExprNumCast>(expr);
        std::string value = emitExpr(e.value);
        return coerceNumeric(value, typeOf(e.value), e.type);
    }
    case IrExprKind::IfExpr: return emitIfExpr(cast<IrExprIfExpr>(expr));
    case IrExprKind::SlotPattern: return "0";
    case IrExprKind::Await: return emitAwait(cast<IrExprAwait>(expr));
    case IrExprKind::Spread: fail("LLVM cannot expand a spread into fixed call parameters yet");
    case IrExprKind::Lambda: return emitClosure(cast<IrExprLambda>(expr));
    case IrExprKind::None: break;
    }
    AZORA_UNREACHABLE();
}

std::string LlvmCodegen::emitClosure(const IrExprLambda& lambda) {
    const IrTypeFunction& callableType = irCast<IrTypeFunction>(lambda.type);
    usesAllocatorRuntime = true;
    lateTypeDefinitions.add(CLOSURE_TYPE_DEFINITION);
    int32_t id = taskContextCounter++;
    std::string bodyName = "__azora_lambda_body_" + str(id);
    std::string ctxType = "%azora.lambda.ctx." + str(id);
    std::vector<Capture> captures = collectCaptures(lambda);
    if (!captures.empty()) {
        std::string fields;
        for (size_t i = 0; i < captures.size(); i++) {
            if (i > 0) fields += ", ";
            fields += captures[i].fieldType();
        }
        lateTypeDefinitions.add(ctxType + " = type { " + fields + " }");
    }

    std::string environment;
    if (captures.empty()) {
        environment = "null";
    } else {
        std::string sizePtr = nextTmp();
        std::string size = nextTmp();
        emit("  " + sizePtr + " = getelementptr " + ctxType + ", " + ctxType + "* null, i32 1");
        emit("  " + size + " = ptrtoint " + ctxType + "* " + sizePtr + " to i64");
        std::string raw = emitHeapAlloc(size);
        std::string context = nextTmp();
        emit("  " + context + " = bitcast i8* " + raw + " to " + ctxType + "*");
        for (size_t index = 0; index < captures.size(); index++) {
            const Capture& capture = captures[index];
            std::string field = nextTmp();
            emit("  " + field + " = getelementptr " + ctxType + ", " + ctxType + "* " + context + ", i32 0, i32 " + str((int)index));
            if (capture.byRef) {
                // The address of the original binding: both sides see one value.
                emit("  store " + capture.fieldType() + " " + capture.address + ", " + capture.fieldType() + "* " + field + ", align 1");
            } else {
                std::string value;
                if (const IrExpr* init = lambda.captureInitializers.get(capture.name)) {
                    value = emitExpr(*init);
                } else {
                    // A copy of a lazy value is of the value, not of the promise of one.
                    ensureLazyInitialized(capture.name);
                    std::string loaded = nextTmp();
                    emit("  " + loaded + " = load " + capture.llvmType + ", " + capture.llvmType + "* " + capture.address);
                    // A copied capture is the environment's own: the context's drop releases it.
                    value = copiedCapture(loaded, capture);
                }
                emit("  store " + capture.llvmType + " " + value + ", " + capture.llvmType + "* " + field + ", align 1");
            }
        }
        registerClosureContextDrop(raw, ctxType, captures, lambda);
        environment = raw;
    }

    std::string rendered = renderDeferredFunction([&] { emitClosureBody(bodyName, ctxType, captures, lambda); });
    deferredFunctions.push_back(rendered);

    std::string closureSizePtr = nextTmp();
    std::string closureSize = nextTmp();
    emit("  " + closureSizePtr + " = getelementptr %azora.closure, %azora.closure* null, i32 1");
    emit("  " + closureSize + " = ptrtoint %azora.closure* " + closureSizePtr + " to i64");
    std::string rawClosure = emitHeapAlloc(closureSize);
    registerClosureDrop(rawClosure);
    std::string closure = nextTmp();
    emit("  " + closure + " = bitcast i8* " + rawClosure + " to %azora.closure*");
    std::string fnField = nextTmp();
    std::string signature = closureFunctionType(callableType);
    std::string erasedFn = nextTmp();
    emit("  " + fnField + " = getelementptr %azora.closure, %azora.closure* " + closure + ", i32 0, i32 0");
    emit("  " + erasedFn + " = bitcast " + signature + "* @" + bodyName + " to i8*");
    emit("  store i8* " + erasedFn + ", i8** " + fnField);
    std::string envField = nextTmp();
    emit("  " + envField + " = getelementptr %azora.closure, %azora.closure* " + closure + ", i32 0, i32 1");
    emit("  store i8* " + environment + ", i8** " + envField);
    return closure;
}

void LlvmCodegen::closureLifetimeHelpers() {
    if (ownershipDrops.contains("closure-lifetime")) return;
    deferredFunctions.push_back(trimIndent(R"LL(
define void @__azora_closure_env_retain(i8* %env) {
entry:
  %null = icmp eq i8* %env, null
  br i1 %null, label %end, label %retain
retain:
  %slot.raw = getelementptr i8, i8* %env, i64 -8
  %slot = bitcast i8* %slot.raw to i64*
  %count = atomicrmw add i64* %slot, i64 1 seq_cst
  br label %end
end:
  ret void
}
define void @__azora_closure_env_release(i8* %env) {
entry:
  %null = icmp eq i8* %env, null
  br i1 %null, label %end, label %release
release:
  %slot.raw = getelementptr i8, i8* %env, i64 -8
  %slot = bitcast i8* %slot.raw to i64*
  %count = atomicrmw sub i64* %slot, i64 1 seq_cst
  %owners = and i64 %count, 1099511627775
  %last = icmp eq i64 %owners, 1
  br i1 %last, label %destroy, label %end
destroy:
  call void @__azora_free(i8* %env)
  br label %end
end:
  ret void
}
)LL"));
    ownershipDrops.set("closure-lifetime", "__azora_closure_env_release");
}

/** [value], loaded from a binding, as a copy the closure environment can own. */
std::string LlvmCodegen::copiedCapture(const std::string& value, const Capture& capture) {
    const IrType& type = capture.type;
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    bool copies = isClosure(optional ? optional->inner : type) || irIs<IrTypeArray>(type) || isNamedIn(type, structDefs);
    if (!copies || !endsWith(capture.llvmType, "*")) return value;
    std::string raw = value;
    if (capture.llvmType != mapType(type)) {
        raw = nextTmp();
        emit("  " + raw + " = bitcast " + capture.llvmType + " " + value + " to " + mapType(type));
    }
    std::string copy = isolatedCopy(raw, type);
    if (capture.llvmType == mapType(type)) return copy;
    std::string cast = nextTmp();
    emit("  " + cast + " = bitcast " + mapType(type) + " " + copy + " to " + capture.llvmType);
    return cast;
}

void LlvmCodegen::registerClosureContextDrop(const std::string& raw, const std::string& contextType, const std::vector<Capture>& captures,
                                             const IrExprLambda& lambda) {
    (void)lambda;
    closureLifetimeHelpers();
    std::string key = "closure-context:" + contextType;
    std::string name;
    if (const std::string* existing = ownershipDrops.get(key)) {
        name = *existing;
    } else {
        std::string symbol = "__azora_drop_context_" + str((int)ownershipDrops.size());
        std::string body = "define void @" + symbol + "(i8* %raw, i64 %count) {\nentry:\n";
        body += "  %context = bitcast i8* %raw to " + contextType + "*\n";
        for (size_t i = captures.size(); i-- > 0;) {
            const Capture& capture = captures[i];
            if (capture.byRef) continue;
            const IrTypeNullable* nullable = irAs<IrTypeNullable>(capture.type);
            IrType inner = nullable ? nullable->inner : capture.type;
            bool owned = isOwnedBlock(inner) || irIs<IrTypePointer>(inner);
            if (!owned || !endsWith(capture.llvmType, "*")) continue;
            std::string n = str((int)i);
            body += "  %field." + n + " = getelementptr " + contextType + ", " + contextType + "* %context, i32 0, i32 " + n + "\n";
            body += "  %value." + n + " = load " + capture.llvmType + ", " + capture.llvmType + "* %field." + n + "\n";
            body += "  store " + capture.llvmType + " null, " + capture.llvmType + "* %field." + n + "\n";
            body += "  %raw." + n + " = bitcast " + capture.llvmType + " %value." + n + " to i8*\n";
            body += "  call void @__azora_free(i8* %raw." + n + ")\n";
        }
        body += "  ret void\n}\n";
        deferredFunctions.push_back(body);
        ownershipDrops.set(key, symbol);
        name = symbol;
    }
    emit("  call void @__azora_set_drop(i8* " + raw + ", void (i8*, i64)* @" + name + ", i64 1)");
}

void LlvmCodegen::registerClosureDrop(const std::string& raw) {
    closureLifetimeHelpers();
    std::string name;
    if (const std::string* existing = ownershipDrops.get("closure-wrapper")) {
        name = *existing;
    } else {
        std::string symbol = "__azora_drop_closure_" + str((int)ownershipDrops.size());
        deferredFunctions.push_back(trimIndent(R"LL(
define void @)LL" + symbol + R"LL((i8* %raw, i64 %count) {
entry:
  %closure = bitcast i8* %raw to %azora.closure*
  %slot = getelementptr %azora.closure, %azora.closure* %closure, i32 0, i32 1
  %env = load i8*, i8** %slot
  store i8* null, i8** %slot
  call void @__azora_closure_env_release(i8* %env)
  ret void
}
)LL"));
        ownershipDrops.set("closure-wrapper", symbol);
        name = symbol;
    }
    emit("  call void @__azora_set_drop(i8* " + raw + ", void (i8*, i64)* @" + name + ", i64 1)");
}

std::string LlvmCodegen::isolatedClosureCopy(const std::string& value) {
    usesAllocatorRuntime = true;
    lateTypeDefinitions.add(CLOSURE_TYPE_DEFINITION);
    closureLifetimeHelpers();
    std::string raw = emitHeapAlloc("16");
    registerClosureDrop(raw);
    std::string closure = nextTmp();
    emit("  " + closure + " = bitcast i8* " + raw + " to %azora.closure*");
    for (int i = 0; i <= 1; i++) {
        std::string source = nextTmp();
        std::string field = nextTmp();
        std::string item = nextTmp();
        emit("  " + source + " = getelementptr %azora.closure, %azora.closure* " + value + ", i32 0, i32 " + str(i));
        emit("  " + item + " = load i8*, i8** " + source);
        emit("  " + field + " = getelementptr %azora.closure, %azora.closure* " + closure + ", i32 0, i32 " + str(i));
        emit("  store i8* " + item + ", i8** " + field);
        if (i == 1) emit("  call void @__azora_closure_env_retain(i8* " + item + ")");
    }
    return closure;
}

std::string LlvmCodegen::closureFunctionType(const IrTypeFunction& type) {
    std::string params = "i8*";
    for (size_t i = 0; i < type.params.size() + type.receivers.size(); i++) {
        params += ", " + mapType(parameterOf(type, (int32_t)i)) + (lendsPlace(type, (int32_t)i) ? "*" : "");
    }
    return abiReturnType(type.ret) + " (" + params + ")";
}

void LlvmCodegen::emitClosureBody(const std::string& name, const std::string& contextType, const std::vector<Capture>& captures,
                                  const IrExprLambda& lambda) {
    const IrTypeFunction& callableType = irCast<IrTypeFunction>(lambda.type);
    localVars.clear();
    allocaSlots.clear();
    loopStack.clear();
    taskScopeStack.clear();
    tmpCounter = 0;
    labelCounter = 0;
    allocaCounter = 0;
    terminated = false;
    currentBlock = "entry";
    currentReturnType = callableType.ret;
    currentIsMain = false;

    std::string parameters;
    for (size_t i = 0; i < lambda.params.size(); i++) {
        if (i > 0) parameters += ", ";
        parameters += mapType(lambda.params[i].second) + (lendsPlace(callableType, (int32_t)i) ? "* %arg." : " %arg.") + lambda.params[i].first;
    }
    std::string suffix = parameters.empty() ? "" : ", " + parameters;
    line("define " + abiReturnType(callableType.ret) + " @" + name + "(i8* %env.raw" + suffix + ") {");
    line("entry:");

    if (!captures.empty()) {
        emit("  %env = bitcast i8* %env.raw to " + contextType + "*");
        for (size_t index = 0; index < captures.size(); index++) {
            const Capture& capture = captures[index];
            std::string field = nextTmp();
            emit("  " + field + " = getelementptr " + contextType + ", " + contextType + "* %env, i32 0, i32 " + str((int)index));
            if (capture.byRef) {
                // The environment holds the original binding's address.
                std::string pointer = nextTmp();
                emit("  " + pointer + " = load " + capture.fieldType() + ", " + capture.fieldType() + "* " + field + ", align 1");
                localVars[capture.name] = LocalVar{pointer, capture.llvmType, capture.declared};
            } else {
                // Owned captures reside in the environment.
                localVars[capture.name] = LocalVar{field, capture.llvmType, capture.declared};
            }
        }
        bindCapturedLazies(captures);
    }
    for (size_t i = 0; i < lambda.params.size(); i++) {
        const auto& [paramName, type] = lambda.params[i];
        std::string llvmType = mapType(type);
        // A `T!` parameter is the caller's own place.
        if (lendsPlace(callableType, (int32_t)i)) {
            localVars[paramName] = LocalVar{"%arg." + paramName, llvmType, type};
            continue;
        }
        std::string slot = nextTmp();
        emit("  " + slot + " = alloca " + llvmType);
        emit("  store " + llvmType + " %arg." + paramName + ", " + llvmType + "* " + slot);
        localVars[paramName] = LocalVar{slot, llvmType, type};
    }
    emitEntryAllocas(lambda.body);
    prepareDefers(lambda.body);
    emitStmts(lambda.body);
    emitFunctionExitCleanup();
    if (irIs<IrTypeUnit>(callableType.ret)) {
        emitTerminator("  ret void");
    } else if (irIs<IrTypeNothing>(callableType.ret)) {
        emitTerminator("  unreachable");
    } else {
        emitTerminator("  ret " + mapType(callableType.ret) + " " + defaultValue(callableType.ret));
    }
    line("}");
}

std::string LlvmCodegen::emitAwait(const IrExprAwait& expr) {
    usesTaskRuntime = true;
    std::string handle;
    if (const IrExprLambda* lambda = as<IrExprLambda>(expr.value)) {
        handle = emitLambdaTaskSpawn(*lambda, expr.type, "legacy_task");
    } else {
        handle = emitExpr(expr.value);
    }
    return emitTaskJoin(handle, expr.type);
}

std::string LlvmCodegen::emitTaskJoin(const std::string& handle, const IrType& resultType) {
    usesTaskRuntime = true;
    if (irIs<IrTypeUnit>(resultType)) {
        std::string ignored = nextTmp();
        emit("  " + ignored + " = call i8* @__azora_task_join(%azora.task* " + handle + ")");
        return "void";
    }
    std::string raw = nextTmp();
    emit("  " + raw + " = call i8* @__azora_task_join(%azora.task* " + handle + ")");
    std::string ptrType = mapType(resultType) + "*";
    std::string typed = nextTmp();
    emit("  " + typed + " = bitcast i8* " + raw + " to " + ptrType);
    std::string value = nextTmp();
    emit("  " + value + " = load " + mapType(resultType) + ", " + ptrType + " " + typed + ", align 1");
    return value;
}

std::string LlvmCodegen::emitResultBox(const std::string& value, const IrType& type) {
    usesAllocatorRuntime = true;
    std::string raw = nextTmp();
    // Joined task results are owned and released by the task runtime.
    emit("  " + raw + " = call i8* @__azora_alloc_raw(i64 " + str(sizeOfScalar(type)) + ")");
    std::string ptrType = mapType(type) + "*";
    std::string typed = nextTmp();
    emit("  " + typed + " = bitcast i8* " + raw + " to " + ptrType);
    emit("  store " + mapType(type) + " " + value + ", " + ptrType + " " + typed + ", align 1");
    // Every `await` shows the same text: it goes with the box.
    if (TextCleanup::isText(type)) registerPointerDrop(raw, type, "1");
    return raw;
}

void LlvmCodegen::emitTaskScopeAttach(const std::string& handle) {
    if (taskScopeStack.empty()) return;
    std::string scope = taskScopeStack.back();
    usesTaskRuntime = true;
    emit("  call void @__azora_scope_attach(%azora.scope* " + scope + ", %azora.task* " + handle + ")");
}

/** `__isolated(v)` - the copy a `Copy` value gets when it is used by value. */
std::string LlvmCodegen::emitIsolatedCopy(const IrExpr& arg) {
    std::string value = emitExpr(arg);
    return isolatedCopy(value, typeOf(arg));
}

/** [value], of [type], duplicated as `__isolated` promises (one level of owned allocations at a time). */
std::string LlvmCodegen::isolatedCopy(const std::string& value, const IrType& type) {
    if (TextCleanup::isText(type)) return keptText(value);
    if (isClosure(type)) return isolatedClosureCopy(value);
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type); optional && isClosure(optional->inner)) {
        std::string missing = nextTmp();
        std::string present = nextLabel("present");
        std::string copied = nextLabel("copied");
        emit("  " + missing + " = icmp eq %azora.closure* " + value + ", null");
        std::string asked = currentBlock;
        emitTerminator("  br i1 " + missing + ", label %" + copied + ", label %" + present);
        startBlock(present);
        std::string copy = isolatedClosureCopy(value);
        emitTerminator("  br label %" + copied);
        startBlock(copied);
        std::string result = nextTmp();
        emit("  " + result + " = phi %azora.closure* [ null, %" + asked + " ], [ " + copy + ", %" + present + " ]");
        return result;
    }
    if (const IrTypeArray* array = irAs<IrTypeArray>(type)) return isolatedArrayCopy(value, array->element);
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (!named) return value;
    if (!structDefs.contains(named->name)) return value;
    std::string st = "%struct." + sanitizeName(named->name);
    // sizeof via the getelementptr-on-null idiom, as struct construction does.
    std::string sizeGep = nextTmp();
    emit("  " + sizeGep + " = getelementptr " + st + ", " + st + "* null, i32 1");
    std::string size = nextTmp();
    emit("  " + size + " = ptrtoint " + st + "* " + sizeGep + " to i64");
    std::string raw = emitHeapAlloc(size);
    std::string src = nextTmp();
    emit("  " + src + " = bitcast " + st + "* " + value + " to i8*");
    usesMemcpy = true;
    std::string copied = nextTmp();
    emit("  " + copied + " = call i8* @memcpy(i8* " + raw + ", i8* " + src + ", i64 " + size + ")");
    std::string ptr = nextTmp();
    emit("  " + ptr + " = bitcast i8* " + raw + " to " + st + "*");
    registerNamedDrop(raw, *named);
    const IrTopLevelStruct& def = **structDefs.get(named->name);
    for (size_t i = 0; i < def.fields.size(); i++) {
        const IrField& field = def.fields[i];
        if (standsInPack(def, field)) continue;
        IrType concrete = concreteFieldType(def, (int32_t)i, *named);
        if (field.ownsValue && optionalOfCell(ownershipFieldType(def, (int32_t)i, *named), field.type)) {
            // Read as what it is and stored again, the copy's value is in a cell of its own.
            IrType optional = ownershipFieldType(def, (int32_t)i, *named);
            std::string ft = mapType(field.type);
            std::string address = nextTmp();
            std::string old = nextTmp();
            emit("  " + address + " = getelementptr " + st + ", " + st + "* " + ptr + ", i32 0, i32 " + str((int)i));
            emit("  " + old + " = load " + ft + ", " + ft + "* " + address);
            std::string copy = coerceNumeric(coerceNumeric(old, field.type, optional), optional, field.type);
            emit("  store " + ft + " " + copy + ", " + ft + "* " + address);
            continue;
        }
        if (field.ownsValue && heldInCell(concrete, field.type)) {
            // The copy gets a cell of its own: each frees the one it holds.
            std::string address = nextTmp();
            std::string old = nextTmp();
            emit("  " + address + " = getelementptr " + st + ", " + st + "* " + ptr + ", i32 0, i32 " + str((int)i));
            emit("  " + old + " = load i8*, i8** " + address);
            if (const IrTypeNullable* optional = irAs<IrTypeNullable>(concrete)) {
                std::string cell = makeOptionalCell(readOptionalCell(old, *optional), *optional);
                emit("  store i8* " + cell + ", i8** " + address);
                continue;
            }
            std::string present = nextTmp();
            emit("  " + present + " = icmp ne i8* " + old + ", null");
            std::string copyCell = nextLabel("isolate.cell");
            std::string cellDone = nextLabel("isolate.cell.done");
            emitTerminator("  br i1 " + present + ", label %" + copyCell + ", label %" + cellDone);
            startBlock(copyCell);
            std::string wide = mapType(concrete);
            std::string from = nextTmp();
            std::string bits = nextTmp();
            emit("  " + from + " = bitcast i8* " + old + " to " + wide + "*");
            emit("  " + bits + " = load " + wide + ", " + wide + "* " + from + ", align 1");
            std::string cell = emitHeapAlloc("16");
            std::string to = nextTmp();
            emit("  " + to + " = bitcast i8* " + cell + " to " + wide + "*");
            emit("  store " + wide + " " + bits + ", " + wide + "* " + to + ", align 1");
            emit("  store i8* " + cell + ", i8** " + address);
            emitTerminator("  br label %" + cellDone);
            startBlock(cellDone);
            continue;
        }
        bool duplicated = copiesOnIsolation(concrete) && !(def.isUnion && TextCleanup::isText(concrete));
        if (field.ownsValue && duplicated && endsWith(mapType(field.type), "*")) {
            std::string address = nextTmp();
            std::string old = nextTmp();
            std::string ft = mapType(field.type);
            emit("  " + address + " = getelementptr " + st + ", " + st + "* " + ptr + ", i32 0, i32 " + str((int)i));
            emit("  " + old + " = load " + ft + ", " + ft + "* " + address);
            // A field moved out (`take self.items`) is null: the copy keeps it so.
            std::string present = nextTmp();
            emit("  " + present + " = icmp ne " + ft + " " + old + ", null");
            std::string copyField = nextLabel("isolate.field");
            std::string fieldDone = nextLabel("isolate.field.done");
            emitTerminator("  br i1 " + present + ", label %" + copyField + ", label %" + fieldDone);
            startBlock(copyField);
            std::string typed = coerceNumeric(old, field.type, concrete);
            std::string duplicate = isolatedCopy(typed, concrete);
            std::string stored = coerceNumeric(duplicate, concrete, field.type);
            emit("  store " + mapType(field.type) + " " + stored + ", " + mapType(field.type) + "* " + address);
            emitTerminator("  br label %" + fieldDone);
            startBlock(fieldDone);
        }
    }
    return ptr;
}

bool LlvmCodegen::copiesOnIsolation(const IrType& type) {
    return irIs<IrTypeArray>(type) || isClosure(type) || isNamedIn(type, structDefs) || TextCleanup::isText(type);
}

/** A copy of the array at [raw]: its length, its slots, and copies of what they own; without [elements], the slots as they are. */
std::string LlvmCodegen::isolatedArrayCopy(const std::string& raw, const IrType& element, bool elements /*= true*/) {
    ElementLayout layout = elementLayout(raw, element);
    if (!layout.asked()) return isolatedSlotsCopy(raw, element, elements);
    return perLayout(layout, "i8*", [&] {
        usesElements = true;
        std::string copy = nextTmp();
        emit("  " + copy + " = call i8* @__azora_elements_copy(i8* " + raw + ", i64 " + layout.bytes + ")");
        return copy;
    }, [&] { return isolatedSlotsCopy(raw, element, elements); });
}

/** The same for an array of slots. */
std::string LlvmCodegen::isolatedSlotsCopy(const std::string& raw, const IrType& element, bool elements) {
    std::string len = emitArrayLengthI64(raw);
    std::string bytes = nextTmp();
    emit("  " + bytes + " = mul i64 " + len + ", " + str(sizeOfScalar(element)));
    std::string size = nextTmp();
    emit("  " + size + " = add i64 " + bytes + ", 8");
    std::string copy = emitHeapAlloc(size);
    registerArrayDrop(copy, element);
    usesMemcpy = true;
    std::string copied = nextTmp();
    emit("  " + copied + " = call i8* @memcpy(i8* " + copy + ", i8* " + raw + ", i64 " + size + ")");
    if (!elements || !copiesOnIsolation(element)) return copy;

    std::string et = mapType(element);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + copy + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");
    std::string condLabel = nextLabel("isolate_cond");
    std::string bodyLabel = nextLabel("isolate_body");
    std::string doneLabel = nextLabel("isolate_done");
    std::string nextIndex = "%isolate_next_" + str(labelCounter++);
    // The back edge comes from whichever block the body ends in; it is written
    // into the phi once that is known.
    std::string backEdge = "__isolate_back_edge_" + str(labelCounter++) + "__";
    std::string preheader = currentBlock;
    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string idx = nextTmp();
    emit("  " + idx + " = phi i64 [ 0, %" + preheader + " ], [ " + nextIndex + ", %" + backEdge + " ]");
    std::string inRange = nextTmp();
    emit("  " + inRange + " = icmp ult i64 " + idx + ", " + len);
    emitTerminator("  br i1 " + inRange + ", label %" + bodyLabel + ", label %" + doneLabel);
    startBlock(bodyLabel);
    std::string slot = nextTmp();
    emit("  " + slot + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + idx);
    std::string item = nextTmp();
    emit("  " + item + " = load " + et + ", " + et + "* " + slot + ", align 1");
    std::string itemCopy = isolatedCopy(item, element);
    emit("  store " + et + " " + itemCopy + ", " + et + "* " + slot + ", align 1");
    emit("  " + nextIndex + " = add i64 " + idx + ", 1");
    size_t at = out.find(backEdge);
    if (at == std::string::npos) failWith(FailureKind::IndexOutOfBounds, "start -1, end " + str(u16len(backEdge) - 1) + ", length " + str(u16len(out)));
    out.replace(at, backEdge.size(), currentBlock);
    emitTerminator("  br label %" + condLabel);
    startBlock(doneLabel);
    return copy;
}

/** Loads and empties an owned place exactly once. */
std::string LlvmCodegen::emitOwnershipTake(const IrExpr& place) {
    std::optional<std::pair<std::string, std::string>> location;
    IrType placeType = typeOf(place);
    switch (place.kind()) {
    case IrExprKind::Var: {
        const IrExprVar& v = cast<IrExprVar>(place);
        if (const LocalVar* local = localVar(v.name)) {
            location = std::make_pair(local->address, local->type);
        } else if (const std::string* slot = allocaSlot(v.name, mapType(v.type))) {
            location = std::make_pair(*slot, mapType(v.type));
        } else if (globalVars.count(v.name)) {
            location = std::make_pair("@" + v.name, mapType(v.type));
        }
        break;
    }
    case IrExprKind::Member: {
        const IrExprMember& m = cast<IrExprMember>(place);
        const IrTypeNamed* choice = irAs<IrTypeNamed>(typeOf(m.target));
        if (choice && ownedSlots.contains(choice->name)) return emitPayloadTake(emitExpr(m.target), m.name, m.type);
        std::optional<FieldPtr> field = emitFieldPtr(m.target, m.name);
        if (field && field->inPlace) {
            std::string raw = nextTmp();
            emit("  " + raw + " = bitcast " + field->llvm + " " + field->address + " to i8*");
            return emitBoxed(raw, str(inlineBytes(field->type)), field->llvm);
        }
        if (field) location = std::make_pair(field->address, field->llvm);
        break;
    }
    case IrExprKind::Index: {
        const IrExprIndex& ix = cast<IrExprIndex>(place);
        std::string raw = emitExpr(ix.target);
        std::string indexValue = emitExpr(ix.index);
        std::string index = indexToI64(indexValue, typeOf(ix.index));
        bool array = irIs<IrTypeArray>(typeOf(ix.target));
        if (array) emitBoundsCheck(raw, index);
        if (array) {
            const IrType& held = irCast<IrTypeArray>(typeOf(ix.target)).element;
            if (ElementLayout layout = elementLayout(raw, held); layout.asked()) {
                return coerceNumeric(emitTakenElement(raw, index, held, layout), held, placeType);
            }
        }
        std::string data = raw;
        if (array) {
            data = nextTmp();
            emit("  " + data + " = getelementptr i8, i8* " + raw + ", i64 8");
        }
        const IrTypePointer* buffer = irAs<IrTypePointer>(typeOf(ix.target));
        std::string type = mapType(buffer ? buffer->slot() : placeType);
        std::string typed = nextTmp();
        std::string address = nextTmp();
        emit("  " + typed + " = bitcast i8* " + data + " to " + type + "*");
        emit("  " + address + " = getelementptr " + type + ", " + type + "* " + typed + ", i64 " + index);
        location = std::make_pair(address, type);
        break;
    }
    case IrExprKind::TupleAccess:
        if (std::optional<std::string> slot = tupleSlot(cast<IrExprTupleAccess>(place))) location = std::make_pair(*slot, std::string("i8*"));
        break;
    default:
        break;
    }
    if (!location) return emitExpr(place);
    auto [address, storedType] = *location;
    // A type parameter's optional: what it holds, beside whether there is one.
    if (storedType == "{ i8*, i1 }") {
        std::string optional = nextTmp();
        emit("  " + optional + " = load " + storedType + ", " + storedType + "* " + address + ", align 1");
        emit("  store " + storedType + " zeroinitializer, " + storedType + "* " + address + ", align 1");
        return mapType(placeType) == storedType ? optional : coerceNumeric(optional, make(arena, IrTypeNullable{IrTypes::any()}), placeType);
    }
    if (!endsWith(storedType, "*")) fail("cannot empty owned storage of " + storedType);
    std::string loaded = nextTmp();
    emit("  " + loaded + " = load " + storedType + ", " + storedType + "* " + address + ", align 1");
    emit("  store " + storedType + " null, " + storedType + "* " + address + ", align 1");
    std::string type = mapType(placeType);
    if (type == storedType) return loaded;
    if (!endsWith(type, "*")) return coerceNumeric(loaded, IrTypes::any(), placeType);
    std::string cast = nextTmp();
    emit("  " + cast + " = bitcast " + storedType + " " + loaded + " to " + type);
    return cast;
}

/** Whether a value of [type], not an optional, is a block of its own, which its owner frees. */
bool LlvmCodegen::isOwnedBlock(const IrType& type) {
    if (irIs<IrTypeArray>(type) || isClosure(type) || irIs<IrTypeString>(type)) return true;
    if (irIs<IrTypeTuple>(type)) return ownsTuples;
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    return named && (structDefs.contains(named->name) || specDispatch.contains(named->name) || ownedSlots.contains(named->name));
}

/** Which fields of [type], defined by [def], its drop frees. [hasDtor]: the type has a destructor of its own. */
std::vector<size_t> LlvmCodegen::ownedFields(const IrTopLevelStruct& def, const IrTypeNamed& type, bool hasDtor) {
    std::vector<size_t> fields;
    for (size_t i = 0; i < def.fields.size(); i++) {
        if (!def.fields[i].ownsValue || standsInPack(def, def.fields[i])) continue;
        IrType field = ownershipFieldType(def, (int32_t)i, type);
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(field);
        IrType inner = nullable ? nullable->inner : field;
        // A union does not know whether a text is what it holds: that one stays its maker's.
        if (def.isUnion && TextCleanup::isText(inner)) continue;
        // Pointer fields managed by a custom dtor are not per-pack owners.
        bool cell = heldInCell(field, def.fields[i].type) || optionalOfCell(field, def.fields[i].type);
        if (cell || isOwnedBlock(inner) || (irIs<IrTypePointer>(inner) && !hasDtor && !contains(type.name, "Weak"))) fields.push_back(i);
    }
    return fields;
}

/** Whether nothing goes with a value of [type] but its own block: a pack of numbers, say. */
bool LlvmCodegen::ownsNothing(const IrType& type) {
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
        return std::all_of(tuple->elements.begin(), tuple->elements.end(), [this](const IrType& part) {
            const IrTypeNullable* optional = irAs<IrTypeNullable>(part);
            const IrType& held = optional ? optional->inner : part;
            return !irIs<IrTypeAny>(held) && !irIs<IrTypePointer>(held) && !isOwnedBlock(held) && !heldInCell(part, IrTypes::any());
        });
    }
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    const IrTopLevelStruct* const* found = named && named->args.empty() ? structDefs.get(named->name) : nullptr;
    if (!found || !(*found)->typeParams.empty() || specDispatch.contains(named->name) || ownedSlots.contains(named->name)) return false;
    return funcParamTypes.count(named->name + "_dtor") == 0 && ownedFields(**found, *named, false).empty();
}

void LlvmCodegen::registerNamedDrop(const std::string& raw, const IrTypeNamed& type) {
    IrType asType(const_cast<IrTypeNamed*>(&type));
    // A block starts out with nothing to destroy.
    if (ownsNothing(asType)) return;
    std::string key = "pack:" + shown(asType);
    std::string name;
    if (const std::string* existing = ownershipDrops.get(key)) {
        name = *existing;
    } else {
        std::string symbol = "__azora_drop_pack_" + str((int)ownershipDrops.size());
        const IrTopLevelStruct* const* found = structDefs.get(type.name);
        if (!found) failWith(FailureKind::NoSuchElement, "Key " + type.name + " is missing in the map.");
        const IrTopLevelStruct& def = **found;
        std::string st = "%struct." + sanitizeName(type.name);
        std::string dtor = type.name + "_dtor";
        bool hasDtor = funcParamTypes.count(dtor) != 0;
        std::vector<size_t> fields = ownedFields(def, type, hasDtor);
        // A `T` field this type leaves erased - the pack was built by generic
        // code - is owned when the pack's drop descriptor for `T` says so: a
        // positive one, for a negative one describes a type that owns nothing.
        std::unordered_map<size_t, size_t> described;
        for (size_t i = 0; i < def.fields.size(); i++) {
            // A `T`, or a `T?`.
            const IrTypeNullable* optional = irAs<IrTypeNullable>(def.fields[i].type);
            if (!irIs<IrTypeAny>(optional ? optional->inner : def.fields[i].type) || !def.fields[i].ownsValue) continue;
            if (std::find(fields.begin(), fields.end(), i) != fields.end()) continue;
            std::optional<size_t> param = OwnershipCleanup::storedParameter(def.fields[i].ownershipType, def.typeParams);
            if (!param) continue;
            IrType concrete = ownershipFieldType(def, (int32_t)i, type);
            const IrTypeNullable* there = irAs<IrTypeNullable>(concrete);
            if (!irIs<IrTypeAny>(there ? there->inner : concrete) && !irIs<IrTypeNamed>(there ? there->inner : concrete)) continue;
            std::string drop = OwnershipCleanup::dropField(def.typeParams[*param]);
            for (size_t d = 0; d < def.fields.size(); d++) {
                if (def.fields[d].name == drop) {
                    described[i] = d;
                    fields.push_back(i);
                }
            }
        }
        // A `T^` buffer generic code allocated (a list's `grow`) registered no
        // element drop; its slots are owned when the pack's drop descriptor
        // for `T` says so. Each slot holds a pointer, its storage being erased.
        std::unordered_map<size_t, size_t> slotted;
        for (size_t i : fields) {
            const IrTypePointer* storage = irAs<IrTypePointer>(def.fields[i].type);
            if (!storage || !irIs<IrTypeAny>(storage->inner) || described.count(i)) continue;
            std::optional<size_t> param = OwnershipCleanup::storedParameter(def.fields[i].ownershipType, def.typeParams);
            if (!param) continue;
            std::string drop = OwnershipCleanup::dropField(def.typeParams[*param]);
            for (size_t d = 0; d < def.fields.size(); d++) {
                if (def.fields[d].name == drop) slotted[i] = d;
            }
        }
        std::sort(fields.begin(), fields.end());
        std::string body;
        body += "define void @" + symbol + "(i8* %raw, i64 %count) {\n";
        body += "entry:\n";
        body += "  %self = bitcast i8* %raw to " + st + "*\n";
        if (hasDtor) body += "  call void @" + dtor + "(" + st + "* %self)\n";
        for (size_t k = fields.size(); k-- > 0;) {
            size_t i = fields[k];
            std::string n = str((int)i);
            std::string stored = mapType(def.fields[i].type);
            if (auto d = described.find(i); d != described.end()) {
                std::string dn = str((int)d->second);
                std::string dt = mapType(def.fields[d->second].type);
                body += "  %described." + n + " = getelementptr " + st + ", " + st + "* %self, i32 0, i32 " + dn + "\n";
                body += "  %descriptor." + n + " = load " + dt + ", " + dt + "* %described." + n + "\n";
                body += "  %known." + n + " = icmp sgt " + dt + " %descriptor." + n + ", 0\n";
                body += "  br i1 %known." + n + ", label %free." + n + ", label %kept." + n + "\n";
                body += "free." + n + ":\n";
                body += "  %field." + n + " = getelementptr " + st + ", " + st + "* %self, i32 0, i32 " + n + "\n";
                if (stored == "i8*") {
                    body += "  %value." + n + " = load i8*, i8** %field." + n + "\n";
                    body += "  store i8* null, i8** %field." + n + "\n";
                } else {
                    body += "  %optional." + n + " = load " + stored + ", " + stored + "* %field." + n + "\n";
                    body += "  store " + stored + " zeroinitializer, " + stored + "* %field." + n + "\n";
                    body += "  %value." + n + " = extractvalue " + stored + " %optional." + n + ", 0\n";
                }
                body += "  call void @__azora_free(i8* %value." + n + ")\n";
                body += "  br label %kept." + n + "\n";
                body += "kept." + n + ":\n";
                continue;
            }
            body += "  %field." + n + " = getelementptr " + st + ", " + st + "* %self, i32 0, i32 " + n + "\n";
            if (auto d = slotted.find(i); d != slotted.end()) {
                std::string dn = str((int)d->second);
                std::string dt = mapType(def.fields[d->second].type);
                body += "  %described." + n + " = getelementptr " + st + ", " + st + "* %self, i32 0, i32 " + dn + "\n";
                body += "  %descriptor." + n + " = load " + dt + ", " + dt + "* %described." + n + "\n";
                body += "  %known." + n + " = icmp sgt " + dt + " %descriptor." + n + ", 0\n";
                body += "  br i1 %known." + n + ", label %slots." + n + ", label %kept." + n + "\n";
                body += "slots." + n + ":\n";
                body += "  %buffer." + n + " = load " + stored + ", " + stored + "* %field." + n + "\n";
                body += "  %buffer.raw." + n + " = bitcast " + stored + " %buffer." + n + " to i8*\n";
                body += "  call void @" + erasedSlotsDrop() + "(i8* %buffer.raw." + n + ")\n";
                body += "  br label %kept." + n + "\n";
                body += "kept." + n + ":\n";
            }
            if (!endsWith(stored, "*")) {
                // A `T?`: what it holds, beside whether there is one.
                body += "  %optional." + n + " = load " + stored + ", " + stored + "* %field." + n + "\n";
                body += "  store " + stored + " zeroinitializer, " + stored + "* %field." + n + "\n";
                body += "  %value." + n + " = extractvalue " + stored + " %optional." + n + ", 0\n";
                body += "  call void @__azora_free(i8* %value." + n + ")\n";
                continue;
            }
            body += "  %value." + n + " = load " + stored + ", " + stored + "* %field." + n + "\n";
            body += "  store " + stored + " null, " + stored + "* %field." + n + "\n";
            if (stored == "i8*") {
                body += "  call void @__azora_free(i8* %value." + n + ")\n";
            } else {
                body += "  %raw." + n + " = bitcast " + stored + " %value." + n + " to i8*\n";
                body += "  call void @__azora_free(i8* %raw." + n + ")\n";
            }
        }
        body += "  ret void\n";
        body += "}\n";
        deferredFunctions.push_back(body);
        ownershipDrops.set(key, symbol);
        name = symbol;
    }
    emit("  call void @__azora_set_drop(i8* " + raw + ", void (i8*, i64)* @" + name + ", i64 1)");
}

/**
 * The function that destroys what each slot of an erased buffer holds - every
 * slot a pointer to its own allocation, or null - leaving the buffer itself:
 * the slot count is the one its header was registered with.
 */
std::string LlvmCodegen::erasedSlotsDrop() {
    if (const std::string* existing = ownershipDrops.get("erased-slots")) return *existing;
    std::string symbol = "__azora_drop_slots_" + str((int)ownershipDrops.size());
    deferredFunctions.push_back(trimIndent(R"LL(
define void @)LL" + symbol + R"LL((i8* %raw) {
entry:
  %isnull = icmp eq i8* %raw, null
  br i1 %isnull, label %end, label %start
start:
  %count.raw = getelementptr i8, i8* %raw, i64 -8
  %count.slot = bitcast i8* %count.raw to i64*
  %word = load i64, i64* %count.slot
  %count = and i64 %word, 1099511627775
  %data = bitcast i8* %raw to i8**
  br label %test
test:
  %i = phi i64 [ 0, %start ], [ %next, %body ]
  %more = icmp ult i64 %i, %count
  br i1 %more, label %body, label %end
body:
  %slot = getelementptr i8*, i8** %data, i64 %i
  %value = load i8*, i8** %slot, align 1
  store i8* null, i8** %slot, align 1
  call void @__azora_free(i8* %value)
  %next = add i64 %i, 1
  br label %test
end:
  ret void
}
)LL"));
    ownershipDrops.set("erased-slots", symbol);
    return symbol;
}

/**
 * Destroys what is left in the buffer [raw], read from the `T^` field [field]
 * of a generic pack: its elements are erased, so the pack's descriptor for `T`
 * says whether they are owned.
 */
void LlvmCodegen::dropSlots(const IrExprMember& field, const std::string& raw) {
    const IrTypeNamed* owner = irAs<IrTypeNamed>(typeOf(field.target));
    const IrTopLevelStruct* const* found = owner ? structDefs.get(owner->name) : nullptr;
    if (!found) return;
    const IrTopLevelStruct& def = **found;
    auto declared = std::find_if(def.fields.begin(), def.fields.end(), [&](const IrField& f) { return f.name == field.name; });
    const IrTypePointer* storage = declared == def.fields.end() ? nullptr : irAs<IrTypePointer>(declared->type);
    if (!storage || !irIs<IrTypeAny>(storage->inner)) return;
    std::optional<size_t> param = OwnershipCleanup::storedParameter(declared->ownershipType, def.typeParams);
    std::string drop = param ? OwnershipCleanup::dropField(def.typeParams[*param]) : "";
    auto described = std::find_if(def.fields.begin(), def.fields.end(), [&](const IrField& f) { return f.name == drop; });
    if (described == def.fields.end()) return;
    std::string descriptor = emitExpr(make(arena, IrExprMember{field.target, drop, described->type}));
    std::string known = nextTmp();
    std::string slots = nextLabel("slots");
    std::string kept = nextLabel("kept");
    emit("  " + known + " = icmp sgt " + mapType(described->type) + " " + descriptor + ", 0");
    emitTerminator("  br i1 " + known + ", label %" + slots + ", label %" + kept);
    startBlock(slots);
    emit("  call void @" + erasedSlotsDrop() + "(i8* " + raw + ")");
    emitTerminator("  br label %" + kept);
    startBlock(kept);
}

/** [cells]: the buffer's slots are erased, so a 16-byte [element] is a cell each slot owns. */
void LlvmCodegen::registerPointerDrop(const std::string& raw, const IrType& element, const std::string& count, bool cells /*= false*/) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(element);
    IrType inner = nullable ? nullable->inner : element;
    cells = cells && heldInCell(element, IrTypes::any());
    if (!cells && !isOwnedBlock(inner)) {
        emit("  call void @__azora_set_drop(i8* " + raw + ", void (i8*, i64)* null, i64 " + count + ")");
        return;
    }
    std::string key = cells ? "buffer-of-cells" : "buffer:" + shown(element);
    std::string name;
    if (const std::string* existing = ownershipDrops.get(key)) {
        name = *existing;
    } else {
        std::string symbol = "__azora_drop_buffer_" + str((int)ownershipDrops.size());
        std::string type = cells ? "i8*" : mapType(element);
        deferredFunctions.push_back(trimIndent(R"LL(
define void @)LL" + symbol + R"LL((i8* %raw, i64 %count) {
entry:
  %data = bitcast i8* %raw to )LL" + type + R"LL(*
  br label %test
test:
  %i = phi i64 [ 0, %entry ], [ %next, %body ]
  %more = icmp ult i64 %i, %count
  br i1 %more, label %body, label %end
body:
  %slot = getelementptr )LL" + type + ", " + type + R"LL(* %data, i64 %i
  %value = load )LL" + type + ", " + type + R"LL(* %slot, align 1
  store )LL" + type + " null, " + type + R"LL(* %slot, align 1
  %value.raw = bitcast )LL" + type + R"LL( %value to i8*
  call void @__azora_free(i8* %value.raw)
  %next = add i64 %i, 1
  br label %test
end:
  ret void
}
)LL"));
        ownershipDrops.set(key, symbol);
        name = symbol;
    }
    emit("  call void @__azora_set_drop(i8* " + raw + ", void (i8*, i64)* @" + name + ", i64 " + count + ")");
}

/** Arrays retain their active length; removed tail slots must never drop twice. */
void LlvmCodegen::registerArrayDrop(const std::string& raw, const IrType& element, bool cells /*= false*/) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(element);
    IrType inner = nullable ? nullable->inner : element;
    // An erased array's slots hold a 16-byte element in a cell each: the same drop frees them.
    if (!(cells && heldInCell(element, IrTypes::any())) && !isOwnedBlock(inner)) return;
    if (inlineBytes(element) > 0) {
        // Only an array of slots has anything to destroy but its block.
        usesElements = true;
        emit("  call void @__azora_set_slots_drop(i8* " + raw + ", void (i8*, i64)* @" + ownedArrayDrop() + ")");
        return;
    }
    emit("  call void @__azora_set_array_drop(i8* " + raw + ", void (i8*, i64)* @" + ownedArrayDrop() + ")");
}

/** The function that destroys what an array's slots hold, each a pointer to an allocation of the array's own, or null. */
std::string LlvmCodegen::ownedArrayDrop() {
    if (const std::string* existing = ownershipDrops.get("owned-array")) return *existing;
    std::string symbol = "__azora_drop_array_" + str((int)ownershipDrops.size());
    deferredFunctions.push_back(trimIndent(R"LL(
define void @)LL" + symbol + R"LL((i8* %raw, i64 %unused) {
entry:
  %len.ptr = bitcast i8* %raw to i64*
  %len = load i64, i64* %len.ptr
  store i64 0, i64* %len.ptr
  %data.raw = getelementptr i8, i8* %raw, i64 8
  %data = bitcast i8* %data.raw to i8**
  br label %test
test:
  %i = phi i64 [ %len, %entry ], [ %next, %body ]
  %more = icmp ne i64 %i, 0
  br i1 %more, label %body, label %end
body:
  %next = sub i64 %i, 1
  %slot = getelementptr i8*, i8** %data, i64 %next
  %value = load i8*, i8** %slot, align 1
  store i8* null, i8** %slot, align 1
  call void @__azora_free(i8* %value)
  br label %test
end:
  ret void
}
)LL"));
    ownershipDrops.set("owned-array", symbol);
    return symbol;
}

IrType LlvmCodegen::ownershipFieldType(const IrTopLevelStruct& def, int32_t index, const IrTypeNamed& referring) {
    std::function<IrType(const IrType&)> substitute = [&](const IrType& type) -> IrType {
        switch (type.kind()) {
        case IrTypeKind::Named: {
            const IrTypeNamed& named = irCast<IrTypeNamed>(type);
            for (size_t i = 0; i < def.typeParams.size(); i++) {
                if (def.typeParams[i] == named.name) {
                    if (i < referring.args.size()) return referring.args[i];
                    break;
                }
            }
            std::vector<IrType> args;
            for (const IrType& a : named.args) args.push_back(substitute(a));
            return make(arena, IrTypeNamed{named.name, std::move(args), named.constArgs});
        }
        case IrTypeKind::Array: {
            const IrTypeArray& a = irCast<IrTypeArray>(type);
            return make(arena, IrTypeArray{substitute(a.element), a.size, a.lent});
        }
        case IrTypeKind::Nullable: return make(arena, IrTypeNullable{substitute(irCast<IrTypeNullable>(type).inner)});
        case IrTypeKind::Tuple: {
            const IrTypeTuple& declared = irCast<IrTypeTuple>(type);
            IrTypeTuple tuple{{}, declared.lent};
            for (const IrType& part : declared.elements) tuple.elements.push_back(substitute(part));
            return make(arena, std::move(tuple));
        }
        case IrTypeKind::Pointer: {
            const IrTypePointer& p = irCast<IrTypePointer>(type);
            return make(arena, IrTypePointer{substitute(p.inner), p.mutable_, p.stored});
        }
        default:
            return type;
        }
    };
    const IrField& field = def.fields.at((size_t)index);
    return substitute(field.ownershipType ? field.ownershipType : concreteFieldType(def, index, referring));
}

void LlvmCodegen::qualifyConcreteOwnership(const std::string& value, const IrType& type, int32_t depth /*= 0*/) {
    if (depth > 8) return;
    if (const IrTypeArray* array = irAs<IrTypeArray>(type)) {
        if (!array->lent) registerArrayDrop(value, array->element);
        return;
    }
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (!named) return;
    const IrTopLevelStruct* const* found = structDefs.get(named->name);
    if (!found) return;
    const IrTopLevelStruct& def = **found;
    if (named->args.empty()) return;
    for (const IrType& arg : named->args) {
        if (irIs<IrTypeAny>(arg)) return;
        if (const IrTypeNamed* n = irAs<IrTypeNamed>(arg)) {
            if (!structDefs.contains(n->name) && !ownedSlots.contains(n->name) && !specDispatch.contains(n->name)) return;
        }
    }
    IrType namedType(const_cast<IrTypeNamed*>(named));
    std::string nonnull = nextTmp();
    emit("  " + nonnull + " = icmp ne " + mapType(namedType) + " " + value + ", null");
    std::string qualify = nextLabel("owner.qualify");
    std::string done = nextLabel("owner.qualified");
    emitTerminator("  br i1 " + nonnull + ", label %" + qualify + ", label %" + done);
    startBlock(qualify);
    std::string raw = nextTmp();
    emit("  " + raw + " = bitcast " + mapType(namedType) + " " + value + " to i8*");
    registerNamedDrop(raw, *named);
    for (size_t i = 0; i < def.fields.size(); i++) {
        const IrField& field = def.fields[i];
        if (!field.ownsValue || standsInPack(def, field)) continue;
        IrType concrete = ownershipFieldType(def, (int32_t)i, *named);
        if (!irIs<IrTypeArray>(concrete) && !irIs<IrTypePointer>(concrete) && !irIs<IrTypeNamed>(concrete)) continue;
        std::string stored = mapType(field.type);
        if (!endsWith(stored, "*")) continue;
        std::string address = nextTmp();
        std::string child = nextTmp();
        emit("  " + address + " = getelementptr " + removeSuffix(mapType(namedType), "*") + ", " + mapType(namedType) + " " + value + ", i32 0, i32 " +
             str((int)i));
        emit("  " + child + " = load " + stored + ", " + stored + "* " + address);
        std::string live = nextTmp();
        emit("  " + live + " = icmp ne " + stored + " " + child + ", null");
        std::string visit = nextLabel("owner.field");
        std::string visited = nextLabel("owner.field.done");
        if (auto param = OwnershipCleanup::storedParameter(field.ownershipType, def.typeParams)) {
            std::string drop = OwnershipCleanup::dropField(def.typeParams[*param]);
            for (size_t d = 0; d < def.fields.size(); ++d) {
                if (def.fields[d].name != drop) continue;
                std::string at = nextTmp(), descriptor = nextTmp(), owns = nextTmp(), visitOwned = nextTmp();
                emit("  " + at + " = getelementptr " + removeSuffix(mapType(namedType), "*") + ", " + mapType(namedType) +
                     " " + value + ", i32 0, i32 " + str((int)d));
                emit("  " + descriptor + " = load i32, i32* " + at);
                emit("  " + owns + " = icmp ne i32 " + descriptor + ", " + str(OwnershipCleanup::BORROWED_SLOT));
                emit("  " + visitOwned + " = and i1 " + live + ", " + owns);
                live = visitOwned;
            }
        }
        emitTerminator("  br i1 " + live + ", label %" + visit + ", label %" + visited);
        startBlock(visit);
        std::string childRaw = child;
        if (stored != "i8*") {
            childRaw = nextTmp();
            emit("  " + childRaw + " = bitcast " + stored + " " + child + " to i8*");
        }
        if (const IrTypeArray* a = irAs<IrTypeArray>(concrete)) {
            if (!a->lent) registerArrayDrop(childRaw, a->element, cellSlots(a->element, field.type));
        } else if (const IrTypePointer* p = irAs<IrTypePointer>(concrete)) {
            if (contains(named->name, "Weak")) {
                emitTerminator("  br label %" + visited);
                startBlock(visited);
                continue;
            }
            std::string countRaw = nextTmp();
            std::string countSlot = nextTmp();
            std::string word = nextTmp();
            std::string count = nextTmp();
            emit("  " + countRaw + " = getelementptr i8, i8* " + childRaw + ", i64 -8");
            emit("  " + countSlot + " = bitcast i8* " + countRaw + " to i64*");
            emit("  " + word + " = load i64, i64* " + countSlot);
            emit("  " + count + " = and i64 " + word + ", 1099511627775");
            registerPointerDrop(childRaw, p->inner, count, cellSlots(p->inner, field.type));
        } else if (irIs<IrTypeNamed>(concrete)) {
            std::string typed = child;
            if (mapType(concrete) != stored) {
                typed = nextTmp();
                emit("  " + typed + " = bitcast " + stored + " " + child + " to " + mapType(concrete));
            }
            qualifyConcreteOwnership(typed, concrete, depth + 1);
        }
        emitTerminator("  br label %" + visited);
        startBlock(visited);
    }
    emitTerminator("  br label %" + done);
    startBlock(done);
}

void LlvmCodegen::inheritPointerDrop(const std::string& value, const std::string& previous) {
    std::string live = nextTmp();
    emit("  " + live + " = icmp ne i8* " + previous + ", null");
    std::string inherit = nextLabel("buffer.inherit");
    std::string done = nextLabel("buffer.inherited");
    emitTerminator("  br i1 " + live + ", label %" + inherit + ", label %" + done);
    startBlock(inherit);
    std::string header = nextTmp();
    std::string slot = nextTmp();
    std::string callback = nextTmp();
    emit("  " + header + " = getelementptr i8, i8* " + previous + ", i64 -16");
    emit("  " + slot + " = bitcast i8* " + header + " to void (i8*, i64)**");
    emit("  " + callback + " = load void (i8*, i64)*, void (i8*, i64)** " + slot);
    std::string newHeader = nextTmp();
    std::string newSlot = nextTmp();
    emit("  " + newHeader + " = getelementptr i8, i8* " + value + ", i64 -16");
    emit("  " + newSlot + " = bitcast i8* " + newHeader + " to void (i8*, i64)**");
    emit("  store void (i8*, i64)* " + callback + ", void (i8*, i64)** " + newSlot);
    emitTerminator("  br label %" + done);
    startBlock(done);
}

/** How many slots the block behind [pointer], which is there, was made with: its header says. */
std::string LlvmCodegen::emitBlockSlots(const std::string& pointer) {
    std::string raw = nextTmp();
    std::string slot = nextTmp();
    std::string word = nextTmp();
    std::string count = nextTmp();
    emit("  " + raw + " = getelementptr i8, i8* " + pointer + ", i64 -8");
    emit("  " + slot + " = bitcast i8* " + raw + " to i64*");
    emit("  " + word + " = load i64, i64* " + slot);
    emit("  " + count + " = and i64 " + word + ", 1099511627775");
    return count;
}

/** Another block like the one behind [pointer], which is there: as many slots of type [slot], freed alike; [filled] with the same, else empty. */
std::string LlvmCodegen::emitBlockLike(const std::string& pointer, const IrType& slot, bool filled) {
    std::string count = emitBlockSlots(pointer);
    std::string width = str(sizeOfScalar(slot));
    std::string block;
    if (filled) {
        std::string bytes = nextTmp();
        emit("  " + bytes + " = mul i64 " + count + ", " + width);
        block = emitHeapAlloc(bytes);
        usesMemcpy = true;
        emit("  " + nextTmp() + " = call i8* @memcpy(i8* " + block + ", i8* " + pointer + ", i64 " + bytes + ")");
    } else {
        usesAllocatorRuntime = true;
        usesZeroedAlloc = true;
        block = nextTmp();
        emit("  " + block + " = call i8* @__azora_alloc_zeroed(i64 " + count + ", i64 " + width + ")");
    }
    emit("  call void @__azora_set_drop(i8* " + block + ", void (i8*, i64)* null, i64 " + count + ")");
    inheritPointerDrop(block, pointer);
    return block;
}

void LlvmCodegen::emitConstructionCleanup() {
    std::vector<std::pair<std::string, IrType>> owners = constructionOwners;
    // Emit only on the failed edge. The successful edge still needs its
    // pending arguments, including ones the callee could have returned.
    owners.insert(owners.end(), pendingTemporaries.begin(), pendingTemporaries.end());
    for (size_t i = owners.size(); i-- > 0;) {
        const auto& [value, type] = owners[i];
        std::string raw = value;
        if (isFlagged(type)) {
            raw = resultCell(value, type);
            if (raw.empty()) raw = heldValue(value, irCast<IrTypeNullable>(type));
        } else if (mapType(type) != "i8*") {
            raw = nextTmp();
            emit("  " + raw + " = bitcast " + mapType(type) + " " + value + " to i8*");
        }
        usesAllocatorRuntime = true;
        emit("  call void @__azora_free(i8* " + raw + ")");
    }
}

std::string LlvmCodegen::emitHeapAlloc(const std::string& size) {
    usesAllocatorRuntime = true;
    std::string raw = nextTmp();
    emit("  " + raw + " = call i8* @__azora_alloc(i64 " + size + ")");
    return raw;
}

std::string LlvmCodegen::emitLambdaTaskSpawn(const IrExprLambda& lambda, const IrType& resultType, const std::string& prefix) {
    usesTaskRuntime = true;
    usesAllocatorRuntime = true;
    int32_t id = taskContextCounter++;
    std::string safePrefix = sanitizeName(prefix);
    std::string bodyName = "__azora_" + safePrefix + "_body_" + str(id);
    std::string entryName = "__azora_" + safePrefix + "_entry_" + str(id);
    std::string ctxType = "%azora.ctx." + safePrefix + "." + str(id);
    std::vector<Capture> captures = collectCaptures(lambda);
    if (!captures.empty()) {
        std::string fields;
        for (size_t i = 0; i < captures.size(); i++) {
            if (i > 0) fields += ", ";
            fields += captures[i].fieldType();
        }
        lateTypeDefinitions.add(ctxType + " = type { " + fields + " }");
    }

    std::string ctxRaw;
    if (captures.empty()) {
        ctxRaw = "null";
    } else {
        std::string sizeGep = nextTmp();
        std::string size = nextTmp();
        emit("  " + sizeGep + " = getelementptr " + ctxType + ", " + ctxType + "* null, i32 1");
        emit("  " + size + " = ptrtoint " + ctxType + "* " + sizeGep + " to i64");
        std::string raw = nextTmp();
        // The task entry releases its capture context explicitly.
        emit("  " + raw + " = call i8* @__azora_alloc_raw(i64 " + size + ")");
        std::string ctx = nextTmp();
        emit("  " + ctx + " = bitcast i8* " + raw + " to " + ctxType + "*");
        for (size_t i = 0; i < captures.size(); i++) {
            const Capture& capture = captures[i];
            std::string field = nextTmp();
            emit("  " + field + " = getelementptr " + ctxType + ", " + ctxType + "* " + ctx + ", i32 0, i32 " + str((int)i));
            if (capture.byRef) {
                emit("  store " + capture.fieldType() + " " + capture.address + ", " + capture.fieldType() + "* " + field + ", align 1");
            } else {
                std::string value;
                if (const IrExpr* init = lambda.captureInitializers.get(capture.name)) {
                    value = emitExpr(*init);
                } else {
                    ensureLazyInitialized(capture.name);
                    std::string loaded = nextTmp();
                    emit("  " + loaded + " = load " + capture.llvmType + ", " + capture.llvmType + "* " + capture.address);
                    value = loaded;
                }
                emit("  store " + capture.fieldType() + " " + value + ", " + capture.fieldType() + "* " + field + ", align 1");
            }
        }
        ctxRaw = raw;
    }

    std::string renderedBody = renderDeferredFunction([&] { emitLambdaTaskBody(bodyName, captures, resultType, lambda.body); });
    deferredFunctions.push_back(renderedBody);
    std::string renderedEntry = renderDeferredFunction([&] { emitLambdaTaskEntry(entryName, bodyName, ctxType, captures, resultType); });
    deferredFunctions.push_back(renderedEntry);

    std::string handle = nextTmp();
    emit("  " + handle + " = call %azora.task* @__azora_task_spawn(i8* (i8*)* @" + entryName + ", i8* " + ctxRaw + ")");
    emitTaskScopeAttach(handle);
    return handle;
}

void LlvmCodegen::emitLambdaTaskEntry(const std::string& entryName, const std::string& bodyName, const std::string& ctxType,
                                      const std::vector<Capture>& captures, const IrType& resultType) {
    localVars.clear();
    loopStack.clear();
    taskScopeStack.clear();
    tmpCounter = 0;
    labelCounter = 0;
    terminated = false;
    currentBlock = "entry";
    line("define i8* @" + entryName + "(i8* %ctx.raw) {");
    line("entry:");
    for (const DynamicGlobalInitializer& d : dynamicGlobalInitializers) {
        if (d.threadLocal) {
            emit("  call void @__azora_init_threadlocals()");
            break;
        }
    }
    std::vector<std::pair<std::string, const Capture*>> captureValues;
    if (!captures.empty()) {
        emit("  %ctx = bitcast i8* %ctx.raw to " + ctxType + "*");
        for (size_t i = 0; i < captures.size(); i++) {
            const Capture& capture = captures[i];
            std::string ptr = "%capture.ptr." + str((int)i);
            std::string value = "%capture.val." + str((int)i);
            emit("  " + ptr + " = getelementptr " + ctxType + ", " + ctxType + "* %ctx, i32 0, i32 " + str((int)i));
            emit("  " + value + " = load " + capture.fieldType() + ", " + capture.fieldType() + "* " + ptr + ", align 1");
            captureValues.emplace_back(value, &capture);
        }
        emit("  call void @__azora_free(i8* %ctx.raw)");
    }
    std::string args;
    for (size_t i = 0; i < captureValues.size(); i++) {
        if (i > 0) args += ", ";
        args += captureValues[i].second->fieldType() + " " + captureValues[i].first;
    }
    if (irIs<IrTypeUnit>(resultType)) {
        emit("  call void @" + bodyName + "(" + args + ")");
        emitThreadEnd("null");
    } else if (irIs<IrTypeNothing>(resultType)) {
        emit("  call void @" + bodyName + "(" + args + ")");
        emitTerminator("  unreachable");
    } else {
        std::string result = "%task.result";
        emit("  " + result + " = call " + mapType(resultType) + " @" + bodyName + "(" + args + ")");
        std::string boxed = emitResultBox(result, resultType);
        emitThreadEnd(boxed);
    }
    line("}");
}

/** Emits a spawned lambda body while preserving borrowed captures as pointers. */
void LlvmCodegen::emitLambdaTaskBody(const std::string& name, const std::vector<Capture>& captures, const IrType& resultType,
                                     const std::vector<IrStmt>& body) {
    localVars.clear();
    loopStack.clear();
    taskScopeStack.clear();
    tmpCounter = 0;
    labelCounter = 0;
    terminated = false;
    currentBlock = "entry";
    currentReturnType = resultType;
    currentIsMain = false;
    currentIsFailable = false;

    std::string params;
    for (size_t i = 0; i < captures.size(); i++) {
        if (i > 0) params += ", ";
        params += captures[i].fieldType() + " %arg." + captures[i].name;
    }
    line("define " + abiReturnType(resultType) + " @" + name + "(" + params + ") {");
    line("entry:");
    for (const Capture& capture : captures) {
        if (capture.byRef) {
            localVars[capture.name] = LocalVar{"%arg." + capture.name, capture.llvmType, capture.declared};
        } else {
            std::string slot = nextTmp();
            emit("  " + slot + " = alloca " + capture.llvmType);
            emit("  store " + capture.llvmType + " %arg." + capture.name + ", " + capture.llvmType + "* " + slot);
            localVars[capture.name] = LocalVar{slot, capture.llvmType, capture.declared};
        }
    }
    bindCapturedLazies(captures);
    emitEntryAllocas(body);
    prepareDefers(body);
    emitStmts(body);
    emitFunctionExitCleanup();
    if (irIs<IrTypeUnit>(resultType)) {
        emitTerminator("  ret void");
    } else if (irIs<IrTypeNothing>(resultType)) {
        emitTerminator("  unreachable");
    } else {
        emitTerminator("  ret " + mapType(resultType) + " " + defaultValue(resultType));
    }
    line("}");
}

std::string LlvmCodegen::renderDeferredFunction(const std::function<void()>& block) {
    std::string savedOut = std::move(out);
    out = std::string();
    std::unordered_map<std::string, LocalVar> savedLocalVars = localVars;
    OrderedMap<std::string, AllocaSlot> savedAllocaSlots = allocaSlots;
    std::vector<LoopTarget> savedLoopStack = loopStack;
    std::vector<std::string> savedTaskScopes = taskScopeStack;
    int32_t savedTmp = tmpCounter;
    int32_t savedLabel = labelCounter;
    int32_t savedAlloca = allocaCounter;
    size_t savedEntrySlots = entrySlotsEnd;
    int32_t savedView = viewCounter;
    bool savedTerminated = terminated;
    std::string savedBlock = currentBlock;
    IrType savedReturnType = currentReturnType;
    bool savedIsMain = currentIsMain;
    bool savedIsFailable = currentIsFailable;
    Defers savedDefers = defers;
    std::vector<std::pair<std::string, IrType>> savedConstructionOwners = constructionOwners;
    constructionOwners.clear();
    auto savedPending = std::exchange(pendingTemporaries, {});
    auto savedLent = std::exchange(lentTexts, {});
    auto savedReturnable = std::exchange(unlessReturned, {});
    // What encloses the place a closure is written in does not enclose its body.
    std::vector<std::string> savedErrorHandlers = std::move(errorHandlers);
    errorHandlers.clear();
    OrderedMap<std::string, LazyLocal> savedLazyLocals = std::move(lazyLocals);
    lazyLocals = {};
    std::string savedMainArguments = std::move(mainArguments);
    mainArguments.clear();

    auto restore = [&] {
        mainArguments = std::move(savedMainArguments);
        out = std::move(savedOut);
        localVars = std::move(savedLocalVars);
        allocaSlots = std::move(savedAllocaSlots);
        loopStack = std::move(savedLoopStack);
        taskScopeStack = std::move(savedTaskScopes);
        tmpCounter = savedTmp;
        labelCounter = savedLabel;
        allocaCounter = savedAlloca;
        entrySlotsEnd = savedEntrySlots;
        viewCounter = savedView;
        terminated = savedTerminated;
        currentBlock = savedBlock;
        currentReturnType = savedReturnType;
        currentIsMain = savedIsMain;
        currentIsFailable = savedIsFailable;
        defers = std::move(savedDefers);
        constructionOwners = std::move(savedConstructionOwners);
        pendingTemporaries = std::move(savedPending);
        lentTexts = std::move(savedLent);
        unlessReturned = std::move(savedReturnable);
        errorHandlers = std::move(savedErrorHandlers);
        lazyLocals = std::move(savedLazyLocals);
    };
    std::string result;
    try {
        block();
        result = std::move(out);
    } catch (...) {
        restore();
        throw;
    }
    restore();
    return result;
}

std::vector<LlvmCodegen::Capture> LlvmCodegen::collectCaptures(const IrExprLambda& lambda) {
    OrderedSet<std::string> declared;
    OrderedMap<std::string, IrType> refs;
    for (const IrParam& p : lambda.params) declared.add(p.first);
    collectDeclaredNames(lambda.body, declared);
    collectReferencedVars(lambda.body, refs);
    std::vector<Capture> captures;
    for (const auto& [name, type] : refs) {
        const LocalVar* local = localVar(name);
        if (!local || declared.contains(name)) continue;
        bool byRef = lambda.allCapturesByRef || lambda.byRefCaptures.contains(name);
        captures.push_back(Capture{name, type ? type : local->declared, local->type, byRef, local->declared, local->address});
        const LazyLocal* lazy = byRef ? lazyLocals.get(name) : nullptr;
        if (!lazy) continue;
        captures.back().lazy = std::make_shared<const LazyLocal>(*lazy);
        captureLazy(name, *lazy, captures);
    }
    return captures;
}

void LlvmCodegen::collectDeclaredNames(const std::vector<IrStmt>& stmts, OrderedSet<std::string>& names) {
    for (const IrStmt& stmt : stmts) {
        switch (stmt.kind()) {
        case IrStmtKind::VarDecl: names.add(cast<IrStmtVarDecl>(stmt).name); break;
        case IrStmtKind::FinDecl: names.add(cast<IrStmtFinDecl>(stmt).name); break;
        case IrStmtKind::LetDecl: names.add(cast<IrStmtLetDecl>(stmt).name); break;
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            names.add(s.counter);
            collectDeclaredNames(s.body, names);
            break;
        }
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
            names.add(s.elem);
            collectDeclaredNames(s.body, names);
            break;
        }
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            collectDeclaredNames(s.thenBranch, names);
            if (s.elseBranch) collectDeclaredNames(*s.elseBranch, names);
            break;
        }
        case IrStmtKind::Scope: collectDeclaredNames(cast<IrStmtScope>(stmt).body, names); break;
        case IrStmtKind::While: collectDeclaredNames(cast<IrStmtWhile>(stmt).body, names); break;
        case IrStmtKind::Loop: collectDeclaredNames(cast<IrStmtLoop>(stmt).body, names); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            for (const IrWhenBranch& branch : s.branches) collectDeclaredNames(branch.body, names);
            if (s.elseBranch) collectDeclaredNames(*s.elseBranch, names);
            break;
        }
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            collectDeclaredNames(s.body, names);
            if (s.catchName) names.add(*s.catchName);
            if (s.catchBody) collectDeclaredNames(*s.catchBody, names);
            break;
        }
        case IrStmtKind::Defer: collectDeclaredNames(cast<IrStmtDefer>(stmt).body, names); break;
        case IrStmtKind::Effect: collectDeclaredNames(cast<IrStmtEffect>(stmt).body, names); break;
        default:
            break;
        }
    }
}

void LlvmCodegen::collectReferencedVars(const std::vector<IrStmt>& stmts, OrderedMap<std::string, IrType>& refs) {
    for (const IrStmt& stmt : stmts) {
        switch (stmt.kind()) {
        case IrStmtKind::VarDecl: collectReferencedVars(cast<IrStmtVarDecl>(stmt).initializer, refs); break;
        case IrStmtKind::FinDecl: collectReferencedVars(cast<IrStmtFinDecl>(stmt).initializer, refs); break;
        case IrStmtKind::LetDecl: collectReferencedVars(cast<IrStmtLetDecl>(stmt).initializer, refs); break;
        case IrStmtKind::Assignment: {
            // Its type is the local's: a value assigned to a `T?` may be a `T`.
            const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
            if (!refs.contains(s.name)) refs.set(s.name, IrType{});
            collectReferencedVars(s.value, refs);
            break;
        }
        case IrStmtKind::Exchange: {
            const IrStmtExchange& s = cast<IrStmtExchange>(stmt);
            collectReferencedVars(s.left, refs);
            collectReferencedVars(s.right, refs);
            break;
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
            collectReferencedVars(s.target, refs);
            collectReferencedVars(s.index, refs);
            collectReferencedVars(s.value, refs);
            break;
        }
        case IrStmtKind::MemberAssign: {
            const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
            collectReferencedVars(s.target, refs);
            collectReferencedVars(s.value, refs);
            break;
        }
        case IrStmtKind::Return: {
            const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
            if (s.value) collectReferencedVars(s.value, refs);
            break;
        }
        case IrStmtKind::ExprStmt: collectReferencedVars(cast<IrStmtExprStmt>(stmt).expr, refs); break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            collectReferencedVars(s.condition, refs);
            collectReferencedVars(s.thenBranch, refs);
            if (s.elseBranch) collectReferencedVars(*s.elseBranch, refs);
            break;
        }
        case IrStmtKind::Scope: collectReferencedVars(cast<IrStmtScope>(stmt).body, refs); break;
        case IrStmtKind::Assert: {
            const IrStmtAssert& s = cast<IrStmtAssert>(stmt);
            collectReferencedVars(s.condition, refs);
            collectReferencedVars(s.message, refs);
            break;
        }
        case IrStmtKind::Trace: {
            const IrStmtTrace& s = cast<IrStmtTrace>(stmt);
            collectReferencedVars(s.level, refs);
            collectReferencedVars(s.message, refs);
            break;
        }
        case IrStmtKind::While: {
            const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
            collectReferencedVars(s.condition, refs);
            collectReferencedVars(s.body, refs);
            break;
        }
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            collectReferencedVars(s.start, refs);
            collectReferencedVars(s.end, refs);
            if (s.step) collectReferencedVars(s.step, refs);
            collectReferencedVars(s.body, refs);
            break;
        }
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
            collectReferencedVars(s.iterable, refs);
            collectReferencedVars(s.body, refs);
            break;
        }
        case IrStmtKind::Loop: collectReferencedVars(cast<IrStmtLoop>(stmt).body, refs); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            collectReferencedVars(s.scrutinee, refs);
            for (const IrWhenBranch& branch : s.branches) {
                for (const IrExpr& p : branch.patterns) collectReferencedVars(p, refs);
                collectReferencedVars(branch.body, refs);
            }
            if (s.elseBranch) collectReferencedVars(*s.elseBranch, refs);
            break;
        }
        case IrStmtKind::Throw: collectReferencedVars(cast<IrStmtThrow>(stmt).value, refs); break;
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            collectReferencedVars(s.body, refs);
            if (s.catchBody) collectReferencedVars(*s.catchBody, refs);
            break;
        }
        case IrStmtKind::Defer: collectReferencedVars(cast<IrStmtDefer>(stmt).body, refs); break;
        case IrStmtKind::Effect: collectReferencedVars(cast<IrStmtEffect>(stmt).body, refs); break;
        case IrStmtKind::Yield: collectReferencedVars(cast<IrStmtYield>(stmt).value, refs); break;
        case IrStmtKind::Break:
        case IrStmtKind::Continue:
        case IrStmtKind::None: break;
        }
    }
}

void LlvmCodegen::collectReferencedVars(const IrExpr& expr, OrderedMap<std::string, IrType>& refs) {
    switch (expr.kind()) {
    case IrExprKind::Var: {
        const IrExprVar& e = cast<IrExprVar>(expr);
        if (const IrType* known = refs.get(e.name); !known || !*known) refs.set(e.name, e.type);
        break;
    }
    case IrExprKind::Unary: collectReferencedVars(cast<IrExprUnary>(expr).operand, refs); break;
    case IrExprKind::IncDec: collectReferencedVars(IrExpr(cast<IrExprIncDec>(expr).target), refs); break;
    case IrExprKind::Binary: {
        const IrExprBinary& e = cast<IrExprBinary>(expr);
        collectReferencedVars(e.left, refs);
        collectReferencedVars(e.right, refs);
        break;
    }
    // An indirect call reads its callee.
    case IrExprKind::Call: {
        const IrExprCall& e = cast<IrExprCall>(expr);
        if (e.receiver) collectReferencedVars(e.receiver, refs);
        for (const IrExpr& a : e.args) collectReferencedVars(a, refs);
        break;
    }
    case IrExprKind::ArrayLiteral:
        for (const IrExpr& e : cast<IrExprArrayLiteral>(expr).elements) collectReferencedVars(e, refs);
        break;
    case IrExprKind::MapLit:
        for (const auto& [k, v] : cast<IrExprMapLit>(expr).entries) {
            collectReferencedVars(k, refs);
            collectReferencedVars(v, refs);
        }
        break;
    case IrExprKind::SetLit:
        for (const IrExpr& e : cast<IrExprSetLit>(expr).elements) collectReferencedVars(e, refs);
        break;
    case IrExprKind::Index: {
        const IrExprIndex& e = cast<IrExprIndex>(expr);
        collectReferencedVars(e.target, refs);
        collectReferencedVars(e.index, refs);
        break;
    }
    case IrExprKind::Member: collectReferencedVars(cast<IrExprMember>(expr).target, refs); break;
    case IrExprKind::MethodCall: {
        const IrExprMethodCall& e = cast<IrExprMethodCall>(expr);
        collectReferencedVars(e.target, refs);
        for (const IrExpr& a : e.args) collectReferencedVars(a, refs);
        break;
    }
    case IrExprKind::StructCtor:
        for (const IrExpr& a : cast<IrExprStructCtor>(expr).args) collectReferencedVars(a, refs);
        break;
    case IrExprKind::StringTemplate:
        for (const IrTemplatePart& part : cast<IrExprStringTemplate>(expr).parts) {
            if (!part.isLiteral) collectReferencedVars(part.expr, refs);
        }
        break;
    case IrExprKind::TupleLit:
        for (const IrExpr& e : cast<IrExprTupleLit>(expr).elements) collectReferencedVars(e, refs);
        break;
    case IrExprKind::VariantLit:
        for (const IrExpr& e : cast<IrExprVariantLit>(expr).elements) collectReferencedVars(e, refs);
        break;
    case IrExprKind::TupleAccess: collectReferencedVars(cast<IrExprTupleAccess>(expr).target, refs); break;
    case IrExprKind::CatchExpr: {
        const IrExprCatchExpr& e = cast<IrExprCatchExpr>(expr);
        collectReferencedVars(e.expr, refs);
        collectReferencedVars(e.fallback, refs);
        break;
    }
    case IrExprKind::IfExpr: {
        const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
        collectReferencedVars(e.condition, refs);
        collectReferencedVars(e.thenExpr, refs);
        collectReferencedVars(e.elseExpr, refs);
        break;
    }
    case IrExprKind::NumCast: collectReferencedVars(cast<IrExprNumCast>(expr).value, refs); break;
    case IrExprKind::EnumToString: collectReferencedVars(cast<IrExprEnumToString>(expr).value, refs); break;
    case IrExprKind::Lambda: {
        // A nested closure's free variables are free in this one too; what the
        // inner lambda binds itself is subtracted first.
        const IrExprLambda& e = cast<IrExprLambda>(expr);
        OrderedSet<std::string> bound;
        for (const IrParam& p : e.params) bound.add(p.first);
        collectDeclaredNames(e.body, bound);
        OrderedMap<std::string, IrType> inner;
        collectReferencedVars(e.body, inner);
        for (const auto& [name, type] : inner) {
            const IrType* known = refs.get(name);
            if (!bound.contains(name) && (!known || !*known)) refs.set(name, type);
        }
        break;
    }
    case IrExprKind::Await: collectReferencedVars(cast<IrExprAwait>(expr).value, refs); break;
    case IrExprKind::Spread: collectReferencedVars(cast<IrExprSpread>(expr).array, refs); break;
    case IrExprKind::IntLiteral:
    case IrExprKind::DoubleLiteral:
    case IrExprKind::StringLiteral:
    case IrExprKind::EnumLiteral:
    case IrExprKind::BoolLiteral:
    case IrExprKind::CharLiteral:
    case IrExprKind::UnitLiteral:
    case IrExprKind::SlotPattern:
    case IrExprKind::None: break;
    }
}

}  // namespace azora
