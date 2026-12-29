// LlvmCodegen: member reads and writes, spec dispatch stubs,
// method calls, and the array, set, map and stdlib-collection lowering.
#include "backend/llvm_codegen.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"

namespace azora {

std::string LlvmCodegen::emitMemberValue(const IrExprMember& expr) {
    IrType targetType = typeOf(expr.target);
    // `Hash`'s member on a value that carries no user-written one.
    if (expr.name == "hash" && !irIs<IrTypeNamed>(targetType)) {
        // A string hashes its content, so equal strings built apart agree.
        if (irIs<IrTypeString>(targetType)) {
            usesStrHash = true;
            std::string text = emitExpr(expr.target);
            std::string h = nextTmp();
            emit("  " + h + " = call i64 @__azora_str_hash(i8* " + text + ")");
            return h;
        }
        std::string value = emitExpr(expr.target);
        return boxToI64(value, targetType);
    }
    bool collection = irIs<IrTypeArray>(targetType) || irIs<IrTypeMap>(targetType) || irIs<IrTypeSet>(targetType);
    // Array/string length.
    if ((expr.name == "length" || expr.name == "size") && collection) {
        std::string raw = emitExpr(expr.target);
        std::string len = emitArrayLengthI64(raw);
        std::string t = nextTmp();
        emit("  " + t + " = trunc i64 " + len + " to i32");
        return t;
    }
    if (expr.name == "data" && irIs<IrTypeArray>(targetType)) {
        if (inlineBytes(irCast<IrTypeArray>(targetType).element) > 0) {
            fail("LLVM has no pointer to the elements of " + shown(targetType) + ": they stand in the array, not in a slot each; read them by index");
        }
        std::string raw = emitExpr(expr.target);
        std::string data = nextTmp();
        emit("  " + data + " = getelementptr i8, i8* " + raw + ", i64 8");
        return data;
    }
    if ((expr.name == "isEmpty" || expr.name == "isNotEmpty") && collection) {
        return emitArrayEmptyCheck(expr.target, expr.name == "isNotEmpty");
    }
    if ((expr.name == "length" || expr.name == "size") && irIs<IrTypeString>(targetType)) {
        // Code points, not bytes.
        usesUtf8 = true;
        std::string s = emitExpr(expr.target);
        std::string t = nextTmp();
        emit("  " + t + " = call i32 @__azora_str_length(i8* " + s + ")");
        return t;
    }
    // Struct field read.
    if (std::optional<FieldPtr> fieldPtr = emitFieldPtr(expr.target, expr.name)) {
        if (fieldPtr->inPlace) return fieldPtr->address;
        std::string tmp = nextTmp();
        emit("  " + tmp + " = load " + fieldPtr->llvm + ", " + fieldPtr->llvm + "* " + fieldPtr->address + fieldPtr->tag);
        // A substituted generic field is stored erased; convert back.
        if (mapType(fieldPtr->type) != fieldPtr->llvm) return coerceNumeric(tmp, fieldPtr->slot, fieldPtr->type);
        // So is a `T?`, which only the expression says the type of.
        const IrTypeNullable* optional = irAs<IrTypeNullable>(fieldPtr->slot);
        if (optional && irIs<IrTypeAny>(optional->inner) && mapType(expr.type) != fieldPtr->llvm) return coerceNumeric(tmp, fieldPtr->slot, expr.type);
        return tmp;
    }
    // Spec-typed receiver -> the property's dynamic-dispatch stub.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(targetType); named && specDispatch.contains(named->name)) {
        const IrSpecTable& table = **specDispatch.get(named->name);
        const IrSpecMethod* property = nullptr;
        for (const IrSpecMethod& m : table.methods) {
            if (m.name == expr.name && m.paramTypes.empty()) {
                property = &m;
                break;
            }
        }
        if (property) {
            std::string box = emitExpr(expr.target);
            if (irIs<IrTypeUnit>(property->returnType) || irIs<IrTypeNothing>(property->returnType)) {
                emit("  call void @" + specDispatcherName(named->name, expr.name) + "(i8* " + box + ")");
                if (property->isFailable) emitErrorCheck();
                if (irIs<IrTypeNothing>(property->returnType)) emitTerminator("  unreachable");
                return "0";
            }
            std::string r = nextTmp();
            emit("  " + r + " = call " + mapType(property->returnType) + " @" + specDispatcherName(named->name, expr.name) + "(i8* " + box + ")");
            if (property->isFailable) emitErrorCheck();
            return coerceNumeric(r, property->returnType, expr.type);
        }
    }
    fail("LLVM cannot read member '." + expr.name + "' of " + shown(typeOf(expr.target)) + " yet");
}

void LlvmCodegen::emitMemberAssign(const IrStmtMemberAssign& stmt) {
    // What the value runs may move an array the field is in: its place is then looked up again.
    bool moves = throughElement(stmt.target) && runsCode(stmt.value);
    IrExpr target = moves ? steadyPlace(stmt.target) : stmt.target;
    if (std::optional<FieldPtr> fieldPtr = emitFieldPtr(target, stmt.name)) {
        if (fieldPtr->inPlace) {
            KeptElement kept = emitKept(stmt.value, fieldPtr->type);
            if (moves) fieldPtr = emitFieldPtr(target, stmt.name);
            emitFieldContents(*fieldPtr, kept);
            return;
        }
        std::string raw = emitExpr(stmt.value);
        if (moves) fieldPtr = emitFieldPtr(target, stmt.name);
        std::string value = coerceToField(raw, typeOf(stmt.value), fieldPtr->type, fieldPtr->slot);
        // The text there loses an owner, be it the same one: the new one came with its own. A field moved out holds none.
        std::string before;
        bool optional = fieldPtr->llvm == "{ i8*, i1 }";
        if (fieldPtr->owns && (fieldPtr->llvm == "i8*" || optional) && (fieldPtr->text || TextCleanup::holdsText(stmt.value))) {
            before = nextTmp();
            emit("  " + before + " = load " + fieldPtr->llvm + ", " + fieldPtr->llvm + "* " + fieldPtr->address + fieldPtr->tag);
            if (optional) {
                std::string held = nextTmp();
                emit("  " + held + " = extractvalue { i8*, i1 } " + before + ", 0");
                before = held;
            }
        }
        const IrExprCall* call = as<IrExprCall>(stmt.value);
        if (irIs<IrTypePointer>(fieldPtr->type) && call && (call->name == "__take" || call->name == "__alloc" || call->name == "__allocBuffer") &&
            fieldPtr->llvm == "i8*") {
            std::string previous = nextTmp();
            emit("  " + previous + " = load i8*, i8** " + fieldPtr->address);
            inheritPointerDrop(value, previous);
        }
        emit("  store " + fieldPtr->llvm + " " + value + ", " + fieldPtr->llvm + "* " + fieldPtr->address + fieldPtr->tag);
        freeBuilt(before);
        return;
    }
    fail("LLVM cannot assign member '." + stmt.name + "' of " + shown(typeOf(stmt.target)) + " yet");
}

/** The LLVM symbol name of a spec method's dynamic-dispatch stub. */
std::string LlvmCodegen::specDispatcherName(const std::string& spec, const std::string& method) {
    return sanitizeName(specDispatcherSymbol(spec, method));
}

/**
 * Emits a dynamic-dispatch stub for one spec method: it loads the fat
 * pointer's type id, switches to the matching implementer, unpacks the
 * concrete `self` and calls its `impl` body. Unknown ids return a zero value.
 */
std::string LlvmCodegen::renderSpecDispatcher(const IrSpecTable& t, const IrSpecMethod& m) {
    std::string ret = abiReturnType(m.returnType);
    std::string sigParams = "i8* %box";
    for (size_t i = 0; i < m.paramTypes.size(); i++) {
        sigParams += ", " + mapType(m.paramTypes[i]) + (m.placeParams.contains((int32_t)i) ? "*" : "") + " %a" + str((int)i);
    }
    struct Case {
        int32_t id;
        std::string typeName;
        std::string fn;
    };
    std::vector<Case> cases;
    for (const IrSpecImpl& impl : t.impls) {
        const int32_t* id = specTypeIds.get(impl.typeName);
        if (!id) continue;
        const std::string* fn = impl.methodFuncs.get(m.name);
        cases.push_back(Case{*id, impl.typeName, fn ? *fn : ""});
    }
    // The spec's operands are erased where the implementer's are concrete.
    auto converted = [&](const std::string& value, const IrType& from, const IrType& to) -> std::string {
        if (mapType(from) == mapType(to)) return value;
        if (mapType(from) == "i8*" && fitsErasedSlot(to)) return fromErasedBits(value, to);
        if (mapType(to) == "i8*" && fitsErasedSlot(from)) return erasedBits(value, from);
        if (irIs<IrTypeNullable>(from) || irIs<IrTypeNullable>(to)) {
            std::optional<std::string> c = coerceNullable(value, from, to);
            return c ? *c : value;
        }
        return coerceNumeric(value, from, to);
    };
    std::string sb;
    sb += "define " + ret + " @" + specDispatcherName(t.specName, m.name) + "(" + sigParams + ") {\n";
    sb += "entry:\n";
    sb += "  %tidp = bitcast i8* %box to i32*\n";
    sb += "  %tid = load atomic i32, i32* %tidp unordered, align 4\n";
    sb += "  %datap = getelementptr i8, i8* %box, i64 8\n";
    sb += "  %datapp = bitcast i8* %datap to i8**\n";
    sb += "  %data = load atomic i8*, i8** %datapp unordered, align 8\n";
    std::string switchCases;
    for (size_t i = 0; i < cases.size(); i++) {
        if (i > 0) switchCases += " ";
        switchCases += "i32 " + str(cases[i].id) + ", label %case_" + str(cases[i].id);
    }
    sb += "  switch i32 %tid, label %default [ " + switchCases + " ]\n";
    for (const Case& c : cases) {
        std::string id = str(c.id);
        std::string st = "%struct." + sanitizeName(c.typeName) + "*";
        sb += "case_" + id + ":\n";
        if (c.fn.empty()) {
            std::string saved = std::move(out);
            out = std::string();
            IrExpr message = make(arena, IrExprStringLiteral{lacksOperator(c.typeName, m.name)});
            emitExpr(make(arena, IrExprCall{"__panic", {message}, IrTypes::nothing()}));
            sb += out + "  unreachable\n";
            out = std::move(saved);
            continue;
        }
        sb += "  %self_" + id + " = bitcast i8* %data to " + st + "\n";
        auto targetIt = dispatchedSignatures.find(c.fn);
        const IrFunction* target = targetIt == dispatchedSignatures.end() ? nullptr : targetIt->second;
        // Conversions are written through the ordinary emitter, into this stub.
        std::string saved = std::move(out);
        out = std::string();
        std::string callArgs = st + " %self_" + id;
        OrderedSet<int32_t> ownSlots = target ? slotsOf(*target) : OrderedSet<int32_t>{};
        // What the implementer writes in storage of its own type goes back to the caller's as the spec's.
        std::vector<std::function<void()>> writeBacks;
        for (size_t i = 0; i < m.paramTypes.size(); i++) {
            const IrType& specType = m.paramTypes[i];
            IrType ownType = target && i + 1 < target->params.size() ? target->params[i + 1].second : specType;
            std::string mapped = mapType(ownType);
            std::string given = "%a" + str((int)i);
            bool lent = m.placeParams.contains((int32_t)i);
            bool taken = ownSlots.contains((int32_t)i + 1);
            if (lent && taken && mapped == mapType(specType)) {
                callArgs += ", " + mapped + "* " + given;
                continue;
            }
            std::string value = given;
            if (lent) {
                value = nextTmp();
                out += "  " + value + " = load " + mapType(specType) + ", " + mapType(specType) + "* " + given + "\n";
            }
            std::string argument = converted(value, specType, ownType);
            if (!taken) {
                callArgs += ", " + mapped + " " + argument;
                continue;
            }
            std::string slot = nextTmp();
            out += "  " + slot + " = alloca " + mapped + "\n";
            out += "  store " + mapped + " " + argument + ", " + mapped + "* " + slot + "\n";
            callArgs += ", " + mapped + "* " + slot;
            if (lent) {
                writeBacks.push_back([this, &converted, specType, ownType, mapped, slot, given] {
                    std::string written = nextTmp();
                    out += "  " + written + " = load " + mapped + ", " + mapped + "* " + slot + "\n";
                    std::string stored = converted(written, ownType, specType);
                    out += "  store " + mapType(specType) + " " + stored + ", " + mapType(specType) + "* " + given + "\n";
                });
            }
        }
        // A failure the spec does not speak of is one no caller looks for: it ends the program.
        auto endsWhenFailed = [&] {
            if (m.isFailable || !target || !target->isFailable) return;
            usesErrorSlot = usesAbort = true;
            out += "  %raised_" + id + " = load i8*, i8** @__azora_err\n";
            out += "  %failed_" + id + " = icmp ne i8* %raised_" + id + ", null\n";
            out += "  br i1 %failed_" + id + ", label %lost_" + id + ", label %held_" + id + "\n";
            out += "lost_" + id + ":\n  call void @__azora_abort()\n  unreachable\nheld_" + id + ":\n";
        };
        if (irIs<IrTypeUnit>(m.returnType) || irIs<IrTypeNothing>(m.returnType)) {
            out += "  call void @" + c.fn + "(" + callArgs + ")\n";
            endsWhenFailed();
            for (const auto& writeBack : writeBacks) writeBack();
            out += irIs<IrTypeNothing>(m.returnType) ? "  unreachable\n" : "  ret void\n";
        } else {
            IrType ownReturn = target ? target->returnType : m.returnType;
            std::string result = nextTmp();
            out += "  " + result + " = call " + abiReturnType(ownReturn) + " @" + c.fn + "(" + callArgs + ")\n";
            endsWhenFailed();
            for (const auto& writeBack : writeBacks) writeBack();
            std::string back = converted(result, ownReturn, m.returnType);
            out += "  ret " + ret + " " + back + "\n";
        }
        sb += out;
        out = std::move(saved);
    }
    sb += "default:\n";
    if (irIs<IrTypeUnit>(m.returnType)) {
        sb += "  ret void\n";
    } else if (irIs<IrTypeNothing>(m.returnType)) {
        sb += "  unreachable\n";
    } else {
        sb += "  ret " + ret + " " + defaultValue(m.returnType) + "\n";
    }
    sb += "}\n";
    return sb;
}

/** Lowers a method call, checking the error slot when the method can fail. */
std::string LlvmCodegen::emitMethodCall(const IrExprMethodCall& expr) {
    size_t mark = pendingTemporaries.size();
    std::string result = emitMethodCallValue(expr);
    releaseTemporaries(mark);
    IrType targetType = typeOf(expr.target);
    if (const IrTypeNamed* owner = irAs<IrTypeNamed>(targetType); owner && failableFunctions.count(owner->name + "_" + expr.name)) {
        emitErrorCheck();
    }
    if (irIs<IrTypeUnit>(expr.type)) return "0";
    if (irIs<IrTypeNothing>(expr.type)) {
        emitTerminator("  unreachable");
        return "0";
    }
    return result;
}

std::string LlvmCodegen::emitMethodCallValue(const IrExprMethodCall& expr) {
    // Spec-typed receiver -> dynamic dispatch through the fat pointer.
    IrType recvType = typeOf(expr.target);
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(recvType); named && specDispatch.contains(named->name)) {
        const IrSpecTable& table = **specDispatch.get(named->name);
        const IrSpecMethod* method = nullptr;
        for (const IrSpecMethod& m : table.methods) {
            if (m.name == expr.name) {
                method = &m;
                break;
            }
        }
        if (method) {
            std::string box = emitExpr(expr.target);
            std::string argList = "i8* " + box;
            std::vector<std::function<void()>> writeBacks;
            for (size_t i = 0; i < expr.args.size(); i++) {
                const IrExpr& a = expr.args[i];
                IrType pt = i < method->paramTypes.size() ? method->paramTypes[i] : typeOf(a);
                std::string mapped = mapType(pt);
                if (method->placeParams.contains((int32_t)i)) {
                    argList += ", " + mapped + "* " + emitArgumentSlot(a, pt, writeBacks);
                    continue;
                }
                std::string coerced = emitArgumentOf(a, pt, specViews.memberLooksOnly(named->name, expr.name, (int32_t)i));
                argList += ", " + mapped + " " + coerced;
            }
            std::string disp = specDispatcherName(named->name, expr.name);
            if (irIs<IrTypeUnit>(method->returnType) || irIs<IrTypeNothing>(method->returnType)) {
                emit("  call void @" + disp + "(" + argList + ")");
                for (size_t k = writeBacks.size(); k-- > 0;) writeBacks[k]();
                return "void";
            }
            std::string r = nextTmp();
            emit("  " + r + " = call " + mapType(method->returnType) + " @" + disp + "(" + argList + ")");
            for (size_t k = writeBacks.size(); k-- > 0;) writeBacks[k]();
            // The dispatcher returns the spec's erased slot; the call site may know the type argument.
            return coerceNumeric(r, method->returnType, expr.type);
        }
    }

    if (const IrTypeArray* arrayType = irAs<IrTypeArray>(recvType)) {
        const std::string& n = expr.name;
        if (n == "add") {
            if (expr.args.size() == 1) {
                emitArrayAdd(expr.target, expr.args[0], arrayType->element);
                return "void";
            }
        } else if (n == "isEmpty") {
            return emitArrayEmptyCheck(expr.target, false);
        } else if (n == "isNotEmpty") {
            return emitArrayEmptyCheck(expr.target, true);
        } else if (n == "contains") {
            if (expr.args.size() == 1) return emitArrayContains(expr.target, expr.args[0], arrayType->element);
        } else if (n == "indexOf") {
            if (expr.args.size() == 1) return emitArrayContains(expr.target, expr.args[0], arrayType->element, true);
        } else if (n == "remove") {
            if (expr.args.size() == 1) return emitArrayRemoveAt(expr.target, expr.args[0], arrayType->element, false);
        } else if (n == "insert") {
            if (expr.args.size() == 2) {
                emitArrayInsert(expr.target, expr.args[0], expr.args[1], arrayType->element);
                return "void";
            }
        } else if (n == "removeAt") {
            if (expr.args.size() == 1) return emitArrayRemoveAt(expr.target, expr.args[0], arrayType->element, true);
        } else if (n == "removeFirst") {
            return emitArrayRemoveAt(expr.target, IrExpr(make(arena, IrExprIntLiteral{0, IrTypes::intType(), std::nullopt})), arrayType->element, true);
        } else if (n == "removeLast" || n == "pop") {
            IrExpr size = make(arena, IrExprMember{expr.target, "size", IrTypes::intType()});
            IrExpr one = make(arena, IrExprIntLiteral{1, IrTypes::intType(), std::nullopt});
            IrExpr last = make(arena, IrExprBinary{size, IrBinaryOp::SUB, one, IrTypes::intType()});
            return emitArrayRemoveAt(expr.target, last, arrayType->element, true);
        } else if (n == "clear") {
            std::string raw = emitExpr(expr.target);
            emitArrayClear(raw);
            return "void";
        }
    }

    if (const IrTypeSet* setType = irAs<IrTypeSet>(recvType)) {
        const std::string& n = expr.name;
        if (n == "add") {
            if (expr.args.size() == 1) return emitSetAdd(expr.target, expr.args[0], setType->element);
        } else if (n == "contains") {
            if (expr.args.size() == 1) return emitArrayContains(expr.target, expr.args[0], setType->element);
        } else if (n == "remove") {
            if (expr.args.size() == 1) return emitSetRemove(expr.target, expr.args[0], setType->element);
        } else if (n == "clear") {
            std::string raw = emitExpr(expr.target);
            std::string lenPtr = nextTmp();
            emit("  " + lenPtr + " = bitcast i8* " + raw + " to i64*");
            emit("  store i64 0, i64* " + lenPtr);
            return "void";
        } else if (n == "isEmpty") {
            return emitArrayEmptyCheck(expr.target, false);
        } else if (n == "isNotEmpty") {
            return emitArrayEmptyCheck(expr.target, true);
        }
    }

    if (const IrTypeMap* map = irAs<IrTypeMap>(recvType)) {
        const std::string& n = expr.name;
        if (n == "get") {
            if (expr.args.size() == 1) {
                IrExprIndex* index = make(arena, IrExprIndex{expr.target, expr.args[0], map->value});
                return emitMapIndexRead(*index, *map);
            }
        } else if (n == "put") {
            if (expr.args.size() == 2) {
                IrStmtIndexAssign* assign = make(arena, IrStmtIndexAssign{expr.target, expr.args[0], expr.args[1]});
                emitMapIndexAssign(*assign, *map);
                return "void";
            }
        } else if (n == "containsKey") {
            if (expr.args.size() == 1) return emitArrayContains(expr.target, expr.args[0], map->key);
        } else if (n == "clear") {
            std::string raw = emitExpr(expr.target);
            std::string lenPtr = nextTmp();
            emit("  " + lenPtr + " = bitcast i8* " + raw + " to i64*");
            emit("  store i64 0, i64* " + lenPtr);
            return "void";
        } else if (n == "isEmpty") {
            return emitArrayEmptyCheck(expr.target, false);
        } else if (n == "isNotEmpty") {
            return emitArrayEmptyCheck(expr.target, true);
        }
    }

    fail("LLVM cannot call '." + expr.name + "' on " + shown(typeOf(expr.target)) + " yet");
}

/** `[a, b, c]` -> malloc(8 + n*elemSize), i64 length header, packed elements; [slots]: each in a slot, whatever it is. */
std::string LlvmCodegen::emitArrayLiteral(const IrExprArrayLiteral& expr, bool slots /*= false*/) {
    const IrTypeArray* arrayType = irAs<IrTypeArray>(expr.type);
    IrType elemType = arrayType ? arrayType->element : IrTypes::any();
    int32_t inPlace = slots ? 0 : inlineBytes(elemType);
    for (const IrExpr& e : expr.elements) {
        if (is<IrExprSpread>(e)) return inPlace > 0 ? emitPlainSpreadLiteral(expr, elemType) : emitSpreadArrayLiteral(expr);
    }
    if (inPlace > 0) {
        std::vector<KeptElement> values;
        for (const IrExpr& e : expr.elements) values.push_back(emitKept(e, elemType));
        std::string raw = emitHeapAlloc(str(8 + (int32_t)values.size() * inPlace));
        emitElementWidth(raw, str(inPlace));
        std::string lengthSlot = nextTmp();
        emit("  " + lengthSlot + " = bitcast i8* " + raw + " to i64*");
        emit("  store i64 " + str((int)values.size()) + ", i64* " + lengthSlot);
        for (size_t i = 0; i < values.size(); i++) emitContents(elementAddress(raw, str((int)i), str(inPlace)), elemType, str(inPlace), values[i]);
        return raw;
    }
    std::string et = mapType(elemType);
    int32_t elemSize = sizeOfScalar(elemType);
    int32_t total = 8 + (int32_t)expr.elements.size() * elemSize;

    std::vector<std::pair<std::string, IrType>> vals;
    for (const IrExpr& e : expr.elements) {
        std::string v = emitExpr(e);
        vals.emplace_back(v, typeOf(e));
    }

    std::string raw = emitHeapAlloc(str(total));
    if (!arrayType || !arrayType->lent) registerArrayDrop(raw, elemType);
    std::string lenPtr = nextTmp();
    emit("  " + lenPtr + " = bitcast i8* " + raw + " to i64*");
    emit("  store i64 " + str((int)expr.elements.size()) + ", i64* " + lenPtr);
    if (!vals.empty()) {
        std::string dataRaw = nextTmp();
        emit("  " + dataRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
        std::string data = nextTmp();
        emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");
        for (size_t i = 0; i < vals.size(); i++) {
            const auto& [rawVal, argType] = vals[i];
            std::string value = coerceNumeric(rawVal, argType, elemType);
            std::string ep = nextTmp();
            emit("  " + ep + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + str((int)i));
            emit("  store " + et + " " + value + ", " + et + "* " + ep + ", align 1");
        }
    }
    return raw;
}

/** Append each segment before evaluating the next, preserving spread snapshots. A text of a spread array gets an owner more. */
std::string LlvmCodegen::emitSpreadArrayLiteral(const IrExprArrayLiteral& expr) {
    IrType element = irCast<IrTypeArray>(expr.type).element;
    std::string et = mapType(element);
    int32_t stride = sizeOfScalar(element);
    std::string raw = emitHeapAlloc("8");
    std::string initialLength = nextTmp();
    emit("  " + initialLength + " = bitcast i8* " + raw + " to i64*");
    emit("  store i64 0, i64* " + initialLength);
    usesMemcpy = true;
    for (const IrExpr& part : expr.elements) {
        const IrExprSpread* spread = as<IrExprSpread>(part);
        IrType sourceType;
        if (spread) sourceType = irCast<IrTypeArray>(typeOf(spread->array)).element;
        bool text = spread && TextCleanup::isText(sourceType);
        std::string value = emitExpr(spread ? spread->array : part);
        std::string count = spread ? emitArrayLengthI64(value) : "1";
        std::string oldLength = emitArrayLengthI64(raw);
        std::string length = nextTmp();
        emit("  " + length + " = add i64 " + oldLength + ", " + count);
        std::string bytes = nextTmp();
        emit("  " + bytes + " = mul i64 " + length + ", " + str(stride));
        std::string size = nextTmp();
        emit("  " + size + " = add i64 " + bytes + ", 8");
        std::string grown = emitHeapAlloc(size);
        std::string lengthPtr = nextTmp();
        emit("  " + lengthPtr + " = bitcast i8* " + grown + " to i64*");
        emit("  store i64 " + length + ", i64* " + lengthPtr);
        std::string oldData = nextTmp();
        emit("  " + oldData + " = getelementptr i8, i8* " + raw + ", i64 8");
        std::string newData = nextTmp();
        emit("  " + newData + " = getelementptr i8, i8* " + grown + ", i64 8");
        std::string oldBytes = nextTmp();
        emit("  " + oldBytes + " = mul i64 " + oldLength + ", " + str(stride));
        std::string copied = nextTmp();
        emit("  " + copied + " = call i8* @memcpy(i8* " + newData + ", i8* " + oldData + ", i64 " + oldBytes + ")");
        std::string destination = nextTmp();
        emit("  " + destination + " = bitcast i8* " + newData + " to " + et + "*");
        if (!spread) {
            std::string converted = coerceNumeric(value, typeOf(part), element);
            std::string slot = nextTmp();
            emit("  " + slot + " = getelementptr " + et + ", " + et + "* " + destination + ", i64 " + oldLength);
            emit("  store " + et + " " + converted + ", " + et + "* " + slot + ", align 1");
        } else {
            std::string st = mapType(sourceType);
            std::string sourceData = nextTmp();
            emit("  " + sourceData + " = getelementptr i8, i8* " + value + ", i64 8");
            std::string source = nextTmp();
            emit("  " + source + " = bitcast i8* " + sourceData + " to " + st + "*");
            if (ElementLayout layout = elementLayout(value, sourceType); layout.asked()) {
                emitCountedLoop("spread", count, [&](const std::string& index) {
                    // A slot of the new array holds an address, and one inside the source would not outlive it.
                    std::string loaded = perLayout(layout, st, [&] { return emitBoxed(elementAddress(value, index, layout.bytes), layout.bytes, st); }, [&] {
                        std::string held = nextTmp();
                        emit("  " + held + " = load " + st + ", " + st + "* " + slotAddress(value, index, st) + ", align 1");
                        return held;
                    });
                    std::string converted = coerceNumeric(text ? keptText(loaded) : loaded, sourceType, element);
                    std::string offset = nextTmp();
                    emit("  " + offset + " = add i64 " + oldLength + ", " + index);
                    std::string slot = nextTmp();
                    emit("  " + slot + " = getelementptr " + et + ", " + et + "* " + destination + ", i64 " + offset);
                    emit("  store " + et + " " + converted + ", " + et + "* " + slot + ", align 1");
                });
                emit("  call void @__azora_free(i8* " + raw + ")");
                raw = grown;
                continue;
            }
            std::string condition = nextLabel("spread_cond");
            std::string body = nextLabel("spread_body");
            std::string end = nextLabel("spread_end");
            std::string before = currentBlock;
            std::string next = "%spread_next_" + str(labelCounter++);
            emitTerminator("  br label %" + condition);
            startBlock(condition);
            std::string index = nextTmp();
            emit("  " + index + " = phi i64 [ 0, %" + before + " ], [ " + next + ", %" + body + " ]");
            std::string done = nextTmp();
            emit("  " + done + " = icmp uge i64 " + index + ", " + count);
            emitTerminator("  br i1 " + done + ", label %" + end + ", label %" + body);
            startBlock(body);
            std::string sourceSlot = nextTmp();
            emit("  " + sourceSlot + " = getelementptr " + st + ", " + st + "* " + source + ", i64 " + index);
            std::string loaded = nextTmp();
            emit("  " + loaded + " = load " + st + ", " + st + "* " + sourceSlot + ", align 1");
            std::string converted = coerceNumeric(text ? keptText(loaded) : loaded, sourceType, element);
            std::string offset = nextTmp();
            emit("  " + offset + " = add i64 " + oldLength + ", " + index);
            std::string slot = nextTmp();
            emit("  " + slot + " = getelementptr " + et + ", " + et + "* " + destination + ", i64 " + offset);
            emit("  store " + et + " " + converted + ", " + et + "* " + slot + ", align 1");
            emit("  " + next + " = add i64 " + index + ", 1");
            emitTerminator("  br label %" + condition);
            startBlock(end);
        }
        // Only the builder's old buffer is freed; sources remain owned by callers.
        emit("  call void @__azora_free(i8* " + raw + ")");
        raw = grown;
    }
    if (TextCleanup::isText(element)) registerArrayDrop(raw, element);
    return raw;
}

std::string LlvmCodegen::emitSetLiteral(const IrExprSetLit& expr) {
    const IrTypeSet* setType = irAs<IrTypeSet>(expr.type);
    if (!setType) return "null";
    std::string raw = emitHeapAlloc("8");
    std::string lenPtr = nextTmp();
    emit("  " + lenPtr + " = bitcast i8* " + raw + " to i64*");
    emit("  store i64 0, i64* " + lenPtr);
    for (const IrExpr& element : expr.elements) {
        std::string valueRaw = emitExpr(element);
        std::string value = coerceNumeric(valueRaw, typeOf(element), setType->element);
        raw = emitSetInsertRaw(raw, value, setType->element).first;
    }
    return raw;
}

std::string LlvmCodegen::emitSetAdd(const IrExpr& target, const IrExpr& valueExpr, const IrType& elementType) {
    GrowingPlace place = growingPlace(target, "a set");
    std::string valueRaw = emitExpr(valueExpr);
    std::string value = coerceNumeric(valueRaw, typeOf(valueExpr), elementType);
    auto [updated, added] = emitSetInsertRaw(heldAt(place), value, elementType);
    emitHold(place, updated);
    return added;
}

std::pair<std::string, std::string> LlvmCodegen::emitSetInsertRaw(const std::string& raw, const std::string& value, const IrType& elementType) {
    usesArrayGrow = true;
    std::string et = mapType(elementType);
    std::string length = emitArrayLengthI64(raw);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");

    std::string condLabel = nextLabel("set_add_cond");
    std::string cmpLabel = nextLabel("set_add_cmp");
    std::string nextBlock = nextLabel("set_add_next");
    std::string foundLabel = nextLabel("set_add_found");
    std::string insertLabel = nextLabel("set_add_insert");
    std::string endLabel = nextLabel("set_add_end");
    std::string nextIndex = "%set_add_next_" + str(labelCounter++);
    std::string grownValue = "%set_add_grown_" + str(labelCounter++);
    std::string preheader = currentBlock;

    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string idx = nextTmp();
    emit("  " + idx + " = phi i64 [ 0, %" + preheader + " ], [ " + nextIndex + ", %" + nextBlock + " ]");
    std::string inRange = nextTmp();
    emit("  " + inRange + " = icmp ult i64 " + idx + ", " + length);
    emitTerminator("  br i1 " + inRange + ", label %" + cmpLabel + ", label %" + insertLabel);

    startBlock(cmpLabel);
    std::string ep = nextTmp();
    emit("  " + ep + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + idx);
    std::string candidate = nextTmp();
    emit("  " + candidate + " = load " + et + ", " + et + "* " + ep + ", align 1");
    std::string equal = emitArrayElementEq(elementType, et, candidate, value);
    emitTerminator("  br i1 " + equal + ", label %" + foundLabel + ", label %" + nextBlock);

    startBlock(nextBlock);
    emit("  " + nextIndex + " = add i64 " + idx + ", 1");
    emitTerminator("  br label %" + condLabel);

    startBlock(foundLabel);
    emitTerminator("  br label %" + endLabel);

    startBlock(insertLabel);
    emit("  " + grownValue + " = call i8* @__azora_array_grow(i8* " + raw + ", i64 " + str(sizeOfScalar(elementType)) + ")");
    std::string grownDataRaw = nextTmp();
    emit("  " + grownDataRaw + " = getelementptr i8, i8* " + grownValue + ", i64 8");
    std::string grownData = nextTmp();
    emit("  " + grownData + " = bitcast i8* " + grownDataRaw + " to " + et + "*");
    std::string addedPtr = nextTmp();
    emit("  " + addedPtr + " = getelementptr " + et + ", " + et + "* " + grownData + ", i64 " + length);
    emit("  store " + et + " " + value + ", " + et + "* " + addedPtr + ", align 1");
    emitTerminator("  br label %" + endLabel);

    startBlock(endLabel);
    std::string updated = nextTmp();
    emit("  " + updated + " = phi i8* [ " + raw + ", %" + foundLabel + " ], [ " + grownValue + ", %" + insertLabel + " ]");
    std::string added = nextTmp();
    emit("  " + added + " = phi i1 [ false, %" + foundLabel + " ], [ true, %" + insertLabel + " ]");
    return {updated, added};
}

/** `array.remove(index)` - drops the element at that position, shifting the rest down. */
std::string LlvmCodegen::emitArrayRemoveAt(const IrExpr& target, const IrExpr& indexExpr, const IrType& elementType, bool transfer) {
    std::string et = mapType(elementType);
    std::string raw = emitExpr(target);
    std::string length = emitArrayLengthI64(raw);
    std::string indexValue = emitExpr(indexExpr);
    std::string index = indexToI64(indexValue, typeOf(indexExpr));
    if (inlineBytes(elementType) > 0 || erasedElement(elementType)) return emitRemovedElement(raw, index, elementType, transfer);
    std::string lenPtr = nextTmp();
    emit("  " + lenPtr + " = bitcast i8* " + raw + " to i64*");
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");

    std::string shiftCondLabel = nextLabel("arr_remove_shift_cond");
    std::string validLabel = nextLabel("arr_remove_valid");
    std::string shiftBodyLabel = nextLabel("arr_remove_shift_body");
    std::string shrinkLabel = nextLabel("arr_remove_shrink");
    std::string skipLabel = nextLabel("arr_remove_skip");
    std::string endLabel = nextLabel("arr_remove_end");
    std::string shiftedIndex = "%arr_remove_shift_" + str(labelCounter++);

    std::string nonNegative = nextTmp();
    emit("  " + nonNegative + " = icmp sge i64 " + index + ", 0");
    std::string inRange = nextTmp();
    emit("  " + inRange + " = icmp slt i64 " + index + ", " + length);
    std::string valid = nextTmp();
    emit("  " + valid + " = and i1 " + nonNegative + ", " + inRange);
    emitTerminator("  br i1 " + valid + ", label %" + validLabel + ", label %" + skipLabel);

    startBlock(validLabel);
    std::string removedPtr = nextTmp();
    emit("  " + removedPtr + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + index);
    std::string removed = nextTmp();
    emit("  " + removed + " = load " + et + ", " + et + "* " + removedPtr + ", align 1");
    if (!transfer) emitArrayElementDrop(raw, removed, elementType);
    std::string preheader = currentBlock;
    emitTerminator("  br label %" + shiftCondLabel);

    startBlock(shiftCondLabel);
    std::string shiftIndex = nextTmp();
    emit("  " + shiftIndex + " = phi i64 [ " + index + ", %" + preheader + " ], [ " + shiftedIndex + ", %" + shiftBodyLabel + " ]");
    std::string lastIndex = nextTmp();
    emit("  " + lastIndex + " = sub i64 " + length + ", 1");
    std::string needsShift = nextTmp();
    emit("  " + needsShift + " = icmp ult i64 " + shiftIndex + ", " + lastIndex);
    emitTerminator("  br i1 " + needsShift + ", label %" + shiftBodyLabel + ", label %" + shrinkLabel);

    startBlock(shiftBodyLabel);
    std::string sourceIndex = nextTmp();
    emit("  " + sourceIndex + " = add i64 " + shiftIndex + ", 1");
    std::string sourcePtr = nextTmp();
    emit("  " + sourcePtr + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + sourceIndex);
    std::string shiftedValue = nextTmp();
    emit("  " + shiftedValue + " = load " + et + ", " + et + "* " + sourcePtr + ", align 1");
    std::string destinationPtr = nextTmp();
    emit("  " + destinationPtr + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + shiftIndex);
    emit("  store " + et + " " + shiftedValue + ", " + et + "* " + destinationPtr + ", align 1");
    emit("  " + shiftedIndex + " = add i64 " + shiftIndex + ", 1");
    emitTerminator("  br label %" + shiftCondLabel);

    startBlock(shrinkLabel);
    std::string newLength = nextTmp();
    emit("  " + newLength + " = sub i64 " + length + ", 1");
    emit("  store i64 " + newLength + ", i64* " + lenPtr);
    std::string tail = nextTmp();
    emit("  " + tail + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + newLength);
    emit("  store " + et + " " + defaultValue(elementType) + ", " + et + "* " + tail + ", align 1");
    std::string completedBlock = currentBlock;
    emitTerminator("  br label %" + endLabel);

    startBlock(skipLabel);
    emitTerminator("  br label %" + endLabel);

    startBlock(endLabel);
    if (!transfer) return "void";
    std::string result = nextTmp();
    emit("  " + result + " = phi " + et + " [ " + removed + ", %" + completedBlock + " ], [ " + defaultValue(elementType) + ", %" + skipLabel + " ]");
    return result;
}

void LlvmCodegen::emitArrayElementDrop(const std::string& array, const std::string& value, const IrType& type,
                                       const std::optional<std::string>& replacement /*= std::nullopt*/) {
    if (!endsWith(mapType(type), "*")) return;
    std::string header = nextTmp();
    std::string descriptor = nextTmp();
    std::string callback = nextTmp();
    std::string owned = nextTmp();
    emit("  " + header + " = getelementptr i8, i8* " + array + ", i64 -16");
    emit("  " + descriptor + " = bitcast i8* " + header + " to void (i8*, i64)**");
    emit("  " + callback + " = load void (i8*, i64)*, void (i8*, i64)** " + descriptor);
    // A text put in its own place came with an owner of its own, so the one there goes all the same.
    bool text = TextCleanup::isText(type);
    if (!replacement || text) {
        emit("  " + owned + " = icmp ne void (i8*, i64)* " + callback + ", null");
    } else if (erasedElement(type)) {
        emit("  " + owned + " = icmp ne void (i8*, i64)* " + callback + ", null");
        std::string replaced = nextLabel("array.owner.replace");
        std::string done = nextLabel("array.owner.replaced");
        emitTerminator("  br i1 " + owned + ", label %" + replaced + ", label %" + done);
        startBlock(replaced);
        usesTextReplace = true;
        emit("  call void @__azora_free_replaced(i8* " + value + ", i8* " + *replacement + ")");
        emitTerminator("  br label %" + done);
        startBlock(done);
        return;
    } else {
        std::string hasDrop = nextTmp();
        std::string changed = nextTmp();
        emit("  " + hasDrop + " = icmp ne void (i8*, i64)* " + callback + ", null");
        emit("  " + changed + " = icmp ne " + mapType(type) + " " + value + ", " + *replacement);
        emit("  " + owned + " = and i1 " + hasDrop + ", " + changed);
    }
    std::string drop = nextLabel("array.owner.drop");
    std::string done = nextLabel("array.owner.done");
    emitTerminator("  br i1 " + owned + ", label %" + drop + ", label %" + done);
    startBlock(drop);
    std::string raw = value;
    if (mapType(type) != "i8*") {
        raw = nextTmp();
        emit("  " + raw + " = bitcast " + mapType(type) + " " + value + " to i8*");
    }
    emit("  call void @__azora_free(i8* " + raw + ")");
    emitTerminator("  br label %" + done);
    startBlock(done);
}

void LlvmCodegen::emitArrayClear(const std::string& raw) {
    std::string header = nextTmp();
    std::string descriptor = nextTmp();
    std::string callback = nextTmp();
    std::string owned = nextTmp();
    emit("  " + header + " = getelementptr i8, i8* " + raw + ", i64 -16");
    emit("  " + descriptor + " = bitcast i8* " + header + " to void (i8*, i64)**");
    emit("  " + callback + " = load void (i8*, i64)*, void (i8*, i64)** " + descriptor);
    emit("  " + owned + " = icmp ne void (i8*, i64)* " + callback + ", null");
    std::string drop = nextLabel("array.clear.drop");
    std::string done = nextLabel("array.clear.done");
    emitTerminator("  br i1 " + owned + ", label %" + drop + ", label %" + done);
    startBlock(drop);
    emit("  call void " + callback + "(i8* " + raw + ", i64 1)");
    emitTerminator("  br label %" + done);
    startBlock(done);
    std::string length = nextTmp();
    emit("  " + length + " = bitcast i8* " + raw + " to i64*");
    emit("  store i64 0, i64* " + length);
}

std::string LlvmCodegen::emitSetRemove(const IrExpr& target, const IrExpr& valueExpr, const IrType& elementType) {
    std::string et = mapType(elementType);
    std::string raw = emitExpr(target);
    std::string valueRaw = emitExpr(valueExpr);
    std::string value = coerceNumeric(valueRaw, typeOf(valueExpr), elementType);
    std::string lenPtr = nextTmp();
    emit("  " + lenPtr + " = bitcast i8* " + raw + " to i64*");
    std::string length = nextTmp();
    emit("  " + length + " = load i64, i64* " + lenPtr);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");

    std::string condLabel = nextLabel("set_remove_cond");
    std::string cmpLabel = nextLabel("set_remove_cmp");
    std::string nextBlock = nextLabel("set_remove_next");
    std::string foundLabel = nextLabel("set_remove_found");
    std::string shiftCondLabel = nextLabel("set_remove_shift_cond");
    std::string shiftBodyLabel = nextLabel("set_remove_shift_body");
    std::string shrinkLabel = nextLabel("set_remove_shrink");
    std::string missLabel = nextLabel("set_remove_miss");
    std::string endLabel = nextLabel("set_remove_end");
    std::string nextIndex = "%set_remove_next_" + str(labelCounter++);
    std::string shiftedIndex = "%set_remove_shift_" + str(labelCounter++);
    std::string preheader = currentBlock;

    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string idx = nextTmp();
    emit("  " + idx + " = phi i64 [ 0, %" + preheader + " ], [ " + nextIndex + ", %" + nextBlock + " ]");
    std::string inRange = nextTmp();
    emit("  " + inRange + " = icmp ult i64 " + idx + ", " + length);
    emitTerminator("  br i1 " + inRange + ", label %" + cmpLabel + ", label %" + missLabel);

    startBlock(cmpLabel);
    std::string ep = nextTmp();
    emit("  " + ep + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + idx);
    std::string candidate = nextTmp();
    emit("  " + candidate + " = load " + et + ", " + et + "* " + ep + ", align 1");
    std::string equal = emitArrayElementEq(elementType, et, candidate, value);
    emitTerminator("  br i1 " + equal + ", label %" + foundLabel + ", label %" + nextBlock);

    startBlock(nextBlock);
    emit("  " + nextIndex + " = add i64 " + idx + ", 1");
    emitTerminator("  br label %" + condLabel);

    startBlock(foundLabel);
    emitTerminator("  br label %" + shiftCondLabel);

    startBlock(shiftCondLabel);
    std::string shiftIndex = nextTmp();
    emit("  " + shiftIndex + " = phi i64 [ " + idx + ", %" + foundLabel + " ], [ " + shiftedIndex + ", %" + shiftBodyLabel + " ]");
    std::string lastIndex = nextTmp();
    emit("  " + lastIndex + " = sub i64 " + length + ", 1");
    std::string needsShift = nextTmp();
    emit("  " + needsShift + " = icmp ult i64 " + shiftIndex + ", " + lastIndex);
    emitTerminator("  br i1 " + needsShift + ", label %" + shiftBodyLabel + ", label %" + shrinkLabel);

    startBlock(shiftBodyLabel);
    std::string sourceIndex = nextTmp();
    emit("  " + sourceIndex + " = add i64 " + shiftIndex + ", 1");
    std::string sourcePtr = nextTmp();
    emit("  " + sourcePtr + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + sourceIndex);
    std::string shiftedValue = nextTmp();
    emit("  " + shiftedValue + " = load " + et + ", " + et + "* " + sourcePtr + ", align 1");
    std::string destinationPtr = nextTmp();
    emit("  " + destinationPtr + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + shiftIndex);
    emit("  store " + et + " " + shiftedValue + ", " + et + "* " + destinationPtr + ", align 1");
    emit("  " + shiftedIndex + " = add i64 " + shiftIndex + ", 1");
    emitTerminator("  br label %" + shiftCondLabel);

    startBlock(shrinkLabel);
    std::string newLength = nextTmp();
    emit("  " + newLength + " = sub i64 " + length + ", 1");
    emit("  store i64 " + newLength + ", i64* " + lenPtr);
    emitTerminator("  br label %" + endLabel);

    startBlock(missLabel);
    emitTerminator("  br label %" + endLabel);

    startBlock(endLabel);
    std::string removed = nextTmp();
    emit("  " + removed + " = phi i1 [ true, %" + shrinkLabel + " ], [ false, %" + missLabel + " ]");
    return removed;
}

/** Map layout: `[i64 length | packed keys | packed values]`. */
std::string LlvmCodegen::emitMapLiteral(const IrExprMapLit& expr) {
    const IrTypeMap* mapTy = irAs<IrTypeMap>(expr.type);
    if (!mapTy) return "null";
    const IrType& keyType = mapTy->key;
    const IrType& valueType = mapTy->value;
    std::string kt = mapType(keyType);
    std::string vt = mapType(valueType);
    int32_t keySize = sizeOfScalar(keyType);
    int32_t valueSize = sizeOfScalar(valueType);
    int32_t count = (int32_t)expr.entries.size();
    int32_t total = 8 + count * keySize + count * valueSize;
    struct Entry {
        std::string key;
        IrType keyType;
        std::string value;
        IrType valueType;
    };
    std::vector<Entry> entries;
    for (const auto& [key, value] : expr.entries) {
        std::string k = emitExpr(key);
        std::string v = emitExpr(value);
        entries.push_back(Entry{k, typeOf(key), v, typeOf(value)});
    }

    std::string raw = emitHeapAlloc(str(total));
    std::string lenPtr = nextTmp();
    emit("  " + lenPtr + " = bitcast i8* " + raw + " to i64*");
    emit("  store i64 " + str(count) + ", i64* " + lenPtr);
    if (!entries.empty()) {
        std::string keysRaw = nextTmp();
        emit("  " + keysRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
        std::string keys = nextTmp();
        emit("  " + keys + " = bitcast i8* " + keysRaw + " to " + kt + "*");
        std::string valuesRaw = nextTmp();
        emit("  " + valuesRaw + " = getelementptr i8, i8* " + keysRaw + ", i64 " + str(count * keySize));
        std::string values = nextTmp();
        emit("  " + values + " = bitcast i8* " + valuesRaw + " to " + vt + "*");
        for (size_t i = 0; i < entries.size(); i++) {
            const Entry& e = entries[i];
            std::string key = coerceNumeric(e.key, e.keyType, keyType);
            std::string value = coerceNumeric(e.value, e.valueType, valueType);
            std::string kp = nextTmp();
            emit("  " + kp + " = getelementptr " + kt + ", " + kt + "* " + keys + ", i64 " + str((int)i));
            emit("  store " + kt + " " + key + ", " + kt + "* " + kp + ", align 1");
            std::string vp = nextTmp();
            emit("  " + vp + " = getelementptr " + vt + ", " + vt + "* " + values + ", i64 " + str((int)i));
            emit("  store " + vt + " " + value + ", " + vt + "* " + vp + ", align 1");
        }
    }
    return raw;
}

std::pair<std::string, std::string> LlvmCodegen::emitMapPointers(const std::string& raw, const std::string& length, const IrType& keyType,
                                                                 const IrType& valueType) {
    std::string kt = mapType(keyType);
    std::string vt = mapType(valueType);
    std::string keysRaw = nextTmp();
    emit("  " + keysRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
    std::string keys = nextTmp();
    emit("  " + keys + " = bitcast i8* " + keysRaw + " to " + kt + "*");
    std::string keyBytes = nextTmp();
    emit("  " + keyBytes + " = mul i64 " + length + ", " + str(sizeOfScalar(keyType)));
    std::string valuesRaw = nextTmp();
    emit("  " + valuesRaw + " = getelementptr i8, i8* " + keysRaw + ", i64 " + keyBytes);
    std::string values = nextTmp();
    emit("  " + values + " = bitcast i8* " + valuesRaw + " to " + vt + "*");
    return {keys, values};
}

std::string LlvmCodegen::emitMapIndexRead(const IrExprIndex& expr, const IrTypeMap& map) {
    std::string kt = mapType(map.key);
    std::string vt = mapType(map.value);
    std::string raw = emitExpr(expr.target);
    std::string length = emitArrayLengthI64(raw);
    std::string keyRaw = emitExpr(expr.index);
    std::string key = coerceNumeric(keyRaw, typeOf(expr.index), map.key);
    auto [keys, values] = emitMapPointers(raw, length, map.key, map.value);

    std::string condLabel = nextLabel("map_get_cond");
    std::string cmpLabel = nextLabel("map_get_cmp");
    std::string nextBlock = nextLabel("map_get_next");
    std::string foundLabel = nextLabel("map_get_found");
    std::string missLabel = nextLabel("map_get_miss");
    std::string endLabel = nextLabel("map_get_end");
    std::string nextIndex = "%map_get_next_" + str(labelCounter++);
    std::string foundValue = "%map_get_value_" + str(labelCounter++);
    std::string preheader = currentBlock;

    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string idx = nextTmp();
    emit("  " + idx + " = phi i64 [ 0, %" + preheader + " ], [ " + nextIndex + ", %" + nextBlock + " ]");
    std::string inRange = nextTmp();
    emit("  " + inRange + " = icmp ult i64 " + idx + ", " + length);
    emitTerminator("  br i1 " + inRange + ", label %" + cmpLabel + ", label %" + missLabel);

    startBlock(cmpLabel);
    std::string kp = nextTmp();
    emit("  " + kp + " = getelementptr " + kt + ", " + kt + "* " + keys + ", i64 " + idx);
    std::string candidate = nextTmp();
    emit("  " + candidate + " = load " + kt + ", " + kt + "* " + kp + ", align 1");
    std::string equal = emitArrayElementEq(map.key, kt, candidate, key);
    emitTerminator("  br i1 " + equal + ", label %" + foundLabel + ", label %" + nextBlock);

    startBlock(nextBlock);
    emit("  " + nextIndex + " = add i64 " + idx + ", 1");
    emitTerminator("  br label %" + condLabel);

    startBlock(foundLabel);
    std::string vp = nextTmp();
    emit("  " + vp + " = getelementptr " + vt + ", " + vt + "* " + values + ", i64 " + idx);
    emit("  " + foundValue + " = load " + vt + ", " + vt + "* " + vp + ", align 1");
    emitTerminator("  br label %" + endLabel);

    startBlock(missLabel);
    emitTerminator("  br label %" + endLabel);

    startBlock(endLabel);
    std::string result = nextTmp();
    emit("  " + result + " = phi " + vt + " [ " + foundValue + ", %" + foundLabel + " ], [ " + defaultValue(map.value) + ", %" + missLabel + " ]");
    return result;
}

void LlvmCodegen::emitMapIndexAssign(const IrStmtIndexAssign& stmt, const IrTypeMap& map) {
    usesMapGrow = true;
    std::string kt = mapType(map.key);
    std::string vt = mapType(map.value);
    GrowingPlace place = growingPlace(stmt.target, "a map");
    std::string keyRaw = emitExpr(stmt.index);
    std::string key = coerceNumeric(keyRaw, typeOf(stmt.index), map.key);
    std::string valueRaw = emitExpr(stmt.value);
    std::string value = coerceNumeric(valueRaw, typeOf(stmt.value), map.value);
    std::string raw = heldAt(place);
    std::string length = emitArrayLengthI64(raw);
    auto [keys, values] = emitMapPointers(raw, length, map.key, map.value);

    std::string condLabel = nextLabel("map_set_cond");
    std::string cmpLabel = nextLabel("map_set_cmp");
    std::string nextBlock = nextLabel("map_set_next");
    std::string foundLabel = nextLabel("map_set_found");
    std::string insertLabel = nextLabel("map_set_insert");
    std::string endLabel = nextLabel("map_set_end");
    std::string nextIndex = "%map_set_next_" + str(labelCounter++);
    std::string preheader = currentBlock;

    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string idx = nextTmp();
    emit("  " + idx + " = phi i64 [ 0, %" + preheader + " ], [ " + nextIndex + ", %" + nextBlock + " ]");
    std::string inRange = nextTmp();
    emit("  " + inRange + " = icmp ult i64 " + idx + ", " + length);
    emitTerminator("  br i1 " + inRange + ", label %" + cmpLabel + ", label %" + insertLabel);

    startBlock(cmpLabel);
    std::string kp = nextTmp();
    emit("  " + kp + " = getelementptr " + kt + ", " + kt + "* " + keys + ", i64 " + idx);
    std::string candidate = nextTmp();
    emit("  " + candidate + " = load " + kt + ", " + kt + "* " + kp + ", align 1");
    std::string equal = emitArrayElementEq(map.key, kt, candidate, key);
    emitTerminator("  br i1 " + equal + ", label %" + foundLabel + ", label %" + nextBlock);

    startBlock(nextBlock);
    emit("  " + nextIndex + " = add i64 " + idx + ", 1");
    emitTerminator("  br label %" + condLabel);

    startBlock(foundLabel);
    std::string existingValue = nextTmp();
    emit("  " + existingValue + " = getelementptr " + vt + ", " + vt + "* " + values + ", i64 " + idx);
    emit("  store " + vt + " " + value + ", " + vt + "* " + existingValue + ", align 1");
    emitTerminator("  br label %" + endLabel);

    startBlock(insertLabel);
    std::string grown = nextTmp();
    emit("  " + grown + " = call i8* @__azora_map_grow(i8* " + raw + ", i64 " + str(sizeOfScalar(map.key)) + ", i64 " + str(sizeOfScalar(map.value)) + ")");
    std::string newLength = nextTmp();
    emit("  " + newLength + " = add i64 " + length + ", 1");
    auto [newKeys, newValues] = emitMapPointers(grown, newLength, map.key, map.value);
    std::string newKey = nextTmp();
    emit("  " + newKey + " = getelementptr " + kt + ", " + kt + "* " + newKeys + ", i64 " + length);
    emit("  store " + kt + " " + key + ", " + kt + "* " + newKey + ", align 1");
    std::string newValue = nextTmp();
    emit("  " + newValue + " = getelementptr " + vt + ", " + vt + "* " + newValues + ", i64 " + length);
    emit("  store " + vt + " " + value + ", " + vt + "* " + newValue + ", align 1");
    emitHold(place, grown);
    emitTerminator("  br label %" + endLabel);

    startBlock(endLabel);
}

std::string LlvmCodegen::emitStdlibSequenceFromPacked(const std::string& name, const std::string& packed, const IrType& elementType) {
    std::string length = emitArrayLengthI64(packed);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + packed + ", i64 8");
    auto [count32, capacity64, capacity32] = emitStdlibBufferSizing(length);
    std::string data = emitCopiedBufferFromPacked(dataRaw, length, elementType, capacity64);
    std::optional<std::string> ptr = emitStructObject(name);
    if (!ptr) return defaultValue(make(arena, IrTypeNamed{name, {}, {}}));
    emitStoreStructField(name, *ptr, "data", data, make(arena, IrTypePointer{elementType, false}));
    emitStoreStructField(name, *ptr, "size", count32, IrTypes::intType());
    emitStoreStructField(name, *ptr, "capacity", capacity32, IrTypes::intType());
    return *ptr;
}

std::string LlvmCodegen::emitStdlibMapFromPacked(const std::string& name, const std::string& packed, const IrTypeMap& map) {
    std::string length = emitArrayLengthI64(packed);
    std::string keysRaw = nextTmp();
    emit("  " + keysRaw + " = getelementptr i8, i8* " + packed + ", i64 8");
    std::string keyBytes = nextTmp();
    emit("  " + keyBytes + " = mul i64 " + length + ", " + str(sizeOfScalar(map.key)));
    std::string valuesRaw = nextTmp();
    emit("  " + valuesRaw + " = getelementptr i8, i8* " + keysRaw + ", i64 " + keyBytes);
    auto [count32, capacity64, capacity32] = emitStdlibBufferSizing(length);
    std::string keys = emitCopiedBufferFromPacked(keysRaw, length, map.key, capacity64);
    std::string values = emitCopiedBufferFromPacked(valuesRaw, length, map.value, capacity64);
    std::optional<std::string> ptr = emitStructObject(name);
    if (!ptr) return defaultValue(make(arena, IrTypeNamed{name, {}, {}}));
    emitStoreStructField(name, *ptr, "keys", keys, make(arena, IrTypePointer{map.key, false}));
    emitStoreStructField(name, *ptr, "values", values, make(arena, IrTypePointer{map.value, false}));
    emitStoreStructField(name, *ptr, "size", count32, IrTypes::intType());
    emitStoreStructField(name, *ptr, "capacity", capacity32, IrTypes::intType());
    return *ptr;
}

std::tuple<std::string, std::string, std::string> LlvmCodegen::emitStdlibBufferSizing(const std::string& length) {
    std::string count32 = nextTmp();
    emit("  " + count32 + " = trunc i64 " + length + " to i32");
    std::string needsMin = nextTmp();
    emit("  " + needsMin + " = icmp ult i64 " + length + ", 8");
    std::string capacity64 = nextTmp();
    emit("  " + capacity64 + " = select i1 " + needsMin + ", i64 8, i64 " + length);
    std::string capacity32 = nextTmp();
    emit("  " + capacity32 + " = trunc i64 " + capacity64 + " to i32");
    return {count32, capacity64, capacity32};
}

std::string LlvmCodegen::emitCopiedBufferFromPacked(const std::string& sourceRaw, const std::string& length, const IrType& elementType,
                                                    const std::string& capacity64) {
    int32_t elemSize = sizeOfScalar(elementType);
    std::string bytes = nextTmp();
    emit("  " + bytes + " = mul i64 " + capacity64 + ", " + str(elemSize));
    std::string destinationRaw = emitHeapAlloc(bytes);
    emitCopyPackedBuffer(sourceRaw, destinationRaw, length, elementType);
    return destinationRaw;
}

void LlvmCodegen::emitCopyPackedBuffer(const std::string& sourceRaw, const std::string& destinationRaw, const std::string& length,
                                       const IrType& elementType) {
    std::string et = mapType(elementType);
    std::string source = nextTmp();
    emit("  " + source + " = bitcast i8* " + sourceRaw + " to " + et + "*");
    std::string destination = nextTmp();
    emit("  " + destination + " = bitcast i8* " + destinationRaw + " to " + et + "*");

    std::string condLabel = nextLabel("stdlib_copy_cond");
    std::string bodyLabel = nextLabel("stdlib_copy_body");
    std::string endLabel = nextLabel("stdlib_copy_end");
    std::string nextIndex = "%stdlib_copy_next_" + str(labelCounter++);
    std::string preheader = currentBlock;

    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string index = nextTmp();
    emit("  " + index + " = phi i64 [ 0, %" + preheader + " ], [ " + nextIndex + ", %" + bodyLabel + " ]");
    std::string inRange = nextTmp();
    emit("  " + inRange + " = icmp ult i64 " + index + ", " + length);
    emitTerminator("  br i1 " + inRange + ", label %" + bodyLabel + ", label %" + endLabel);

    startBlock(bodyLabel);
    std::string sourcePtr = nextTmp();
    emit("  " + sourcePtr + " = getelementptr " + et + ", " + et + "* " + source + ", i64 " + index);
    std::string value = nextTmp();
    emit("  " + value + " = load " + et + ", " + et + "* " + sourcePtr + ", align 1");
    std::string destinationPtr = nextTmp();
    emit("  " + destinationPtr + " = getelementptr " + et + ", " + et + "* " + destination + ", i64 " + index);
    emit("  store " + et + " " + value + ", " + et + "* " + destinationPtr + ", align 1");
    emit("  " + nextIndex + " = add i64 " + index + ", 1");
    emitTerminator("  br label %" + condLabel);

    startBlock(endLabel);
}

std::optional<std::string> LlvmCodegen::emitStructObject(const std::string& name) {
    if (!structDefs.contains(name)) return std::nullopt;
    std::string st = "%struct." + sanitizeName(name);
    std::string sizeGep = nextTmp();
    emit("  " + sizeGep + " = getelementptr " + st + ", " + st + "* null, i32 1");
    std::string size = nextTmp();
    emit("  " + size + " = ptrtoint " + st + "* " + sizeGep + " to i64");
    std::string raw = emitHeapAlloc(size);
    std::string ptr = nextTmp();
    emit("  " + ptr + " = bitcast i8* " + raw + " to " + st + "*");
    return ptr;
}

void LlvmCodegen::emitStoreStructField(const std::string& structName, const std::string& ptr, const std::string& fieldName, const std::string& value,
                                       const IrType& sourceType) {
    const IrTopLevelStruct* const* found = structDefs.get(structName);
    if (!found) return;
    const IrTopLevelStruct& def = **found;
    int32_t fieldIndex = -1;
    for (size_t i = 0; i < def.fields.size(); i++) {
        if (def.fields[i].name == fieldName) {
            fieldIndex = (int32_t)i;
            break;
        }
    }
    if (fieldIndex < 0) return;
    const IrField& field = def.fields[(size_t)fieldIndex];
    std::string st = "%struct." + sanitizeName(structName);
    std::string fp = nextTmp();
    emit("  " + fp + " = getelementptr " + st + ", " + st + "* " + ptr + ", i32 0, i32 " + str(fieldIndex));
    std::string stored = coerceNumeric(value, sourceType, field.type);
    std::string ft = mapType(field.type);
    emit("  store " + ft + " " + stored + ", " + ft + "* " + fp);
}

/** Stops the program unless [index] names an element of the array [raw]. */
void LlvmCodegen::emitBoundsCheck(const std::string& raw, const std::string& index) {
    std::string size = emitArrayLengthI64(raw);
    std::string valid = nextTmp();
    emit("  " + valid + " = icmp ult i64 " + index + ", " + size);
    std::string ok = nextLabel("index_ok");
    std::string bad = nextLabel("index_fail");
    emitTerminator("  br i1 " + valid + ", label %" + ok + ", label %" + bad);
    startBlock(bad);
    usesIndexFail = true;
    emit("  call void @__azora_index_fail(i64 " + index + ", i64 " + size + ")");
    emitTerminator("  unreachable");
    startBlock(ok);
}

std::string LlvmCodegen::emitArrayLengthI64(const std::string& raw) {
    std::string lenPtr = nextTmp();
    emit("  " + lenPtr + " = bitcast i8* " + raw + " to i64*");
    std::string len = nextTmp();
    // `size` is an `Int`, and a bounds check made of it is dropped where LLVM knows so.
    emit("  " + len + " = load i64, i64* " + lenPtr + shapeTag() + ", !range !11");
    return len;
}

std::string LlvmCodegen::emitArrayEmptyCheck(const IrExpr& target, bool notEmpty) {
    std::string raw = emitExpr(target);
    std::string len = emitArrayLengthI64(raw);
    std::string tmp = nextTmp();
    std::string pred = notEmpty ? "ne" : "eq";
    emit("  " + tmp + " = icmp " + pred + " i64 " + len + ", 0");
    return tmp;
}

std::optional<std::pair<std::string, std::string>> LlvmCodegen::variableStorage(const IrExpr& target) {
    if (const IrExprVar* v = as<IrExprVar>(target)) {
        if (const LocalVar* local = localVar(v->name)) return std::make_pair(local->address, local->type);
        return std::make_pair("@" + v->name, mapType(v->type));
    }
    if (const IrExprMember* m = as<IrExprMember>(target)) {
        if (std::optional<FieldPtr> field = emitFieldPtr(m->target, m->name); field && !field->inPlace) return std::make_pair(field->address, field->llvm);
        return std::nullopt;
    }
    return std::nullopt;
}

/**
 * Where [target], a collection about to grow, is held. The place is worked out once, before the new value is, and read
 * by [heldAt] after: a call in the place runs once, and one in the value that grows the same collection is seen.
 */
LlvmCodegen::GrowingPlace LlvmCodegen::growingPlace(const IrExpr& target, const std::string& what) {
    if (std::optional<std::pair<std::string, std::string>> storage = variableStorage(target)) {
        return GrowingPlace{storage->first, storage->second, "", nullptr, ""};
    }
    const IrExprIndex* element = as<IrExprIndex>(target);
    // Growing reallocates: storing the new buffer nowhere would leave a dangling holder.
    if (!element || !irIs<IrTypeArray>(typeOf(element->target))) fail("LLVM cannot grow " + what + " that is not held in a variable, a field or an array yet");
    GrowingPlace place;
    place.type = mapType(element->type);
    bool held = variableStorage(element->target).has_value() || is<IrExprIndex>(element->target);
    if (held) place.around = std::make_shared<GrowingPlace>(growingPlace(element->target, what));
    else place.array = emitExpr(element->target);
    std::string index = emitExpr(element->index);
    place.index = indexToI64(index, typeOf(element->index));
    return place;
}

/** What [place] holds now. An element is looked for again: what ran since may have moved the array it is in. */
std::string LlvmCodegen::heldAt(GrowingPlace& place) {
    if (!place.index.empty()) {
        std::string array = place.around ? heldAt(*place.around) : place.array;
        emitBoundsCheck(array, place.index);
        std::string dataRaw = nextTmp();
        emit("  " + dataRaw + " = getelementptr i8, i8* " + array + ", i64 8");
        std::string data = nextTmp();
        emit("  " + data + " = bitcast i8* " + dataRaw + " to " + place.type + "*");
        place.address = nextTmp();
        emit("  " + place.address + " = getelementptr " + place.type + ", " + place.type + "* " + data + ", i64 " + place.index);
    }
    std::string held = nextTmp();
    emit("  " + held + " = load " + place.type + ", " + place.type + "* " + place.address + (place.index.empty() ? "" : ", align 1"));
    return held;
}

/** Has [place], as [heldAt] last found it, hold [grown]. */
void LlvmCodegen::emitHold(const GrowingPlace& place, const std::string& grown) {
    emit("  store " + place.type + " " + grown + ", " + place.type + "* " + place.address + (place.index.empty() ? "" : ", align 1"));
}

void LlvmCodegen::emitArrayAdd(const IrExpr& target, const IrExpr& valueExpr, const IrType& elemType) {
    usesArrayGrow = true;
    std::string et = mapType(elemType);
    GrowingPlace place = growingPlace(target, "an array");
    KeptElement kept = emitKept(valueExpr, elemType);
    const std::string& value = kept.value;
    std::string raw = heldAt(place);
    std::string oldLen = emitArrayLengthI64(raw);
    if (ElementLayout layout = elementLayout(raw, elemType); layout.asked()) {
        std::string longer = emitGrownArray(raw, elemType, layout);
        emitStoreElement(longer, oldLen, elemType, layout, kept, false);
        emitHold(place, longer);
        return;
    }
    std::string grown = nextTmp();
    emit("  " + grown + " = call i8* @__azora_array_grow(i8* " + raw + ", i64 " + str(sizeOfScalar(elemType)) + ")");
    if (!irCast<IrTypeArray>(typeOf(target)).lent) registerArrayDrop(grown, elemType);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + grown + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");
    std::string ep = nextTmp();
    emit("  " + ep + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + oldLen);
    emit("  store " + et + " " + value + ", " + et + "* " + ep + ", align 1");
    emitHold(place, grown);
}

/** `array.insert(index, value)`: grows by one, moves the tail along, and stores the value in the gap. */
void LlvmCodegen::emitArrayInsert(const IrExpr& target, const IrExpr& indexExpr, const IrExpr& valueExpr, const IrType& elemType) {
    usesArrayGrow = true;
    std::string et = mapType(elemType);
    GrowingPlace place = growingPlace(target, "an array");
    std::string indexValue = emitExpr(indexExpr);
    std::string index = indexToI64(indexValue, typeOf(indexExpr));
    std::string raw = heldAt(place);
    std::string oldLen = emitArrayLengthI64(raw);
    std::string nonNegative = nextTmp();
    emit("  " + nonNegative + " = icmp sge i64 " + index + ", 0");
    std::string notPast = nextTmp();
    emit("  " + notPast + " = icmp sle i64 " + index + ", " + oldLen);
    std::string valid = nextTmp();
    emit("  " + valid + " = and i1 " + nonNegative + ", " + notPast);
    std::string failLabel = nextLabel("arr_insert_fail");
    std::string okLabel = nextLabel("arr_insert_ok");
    emitTerminator("  br i1 " + valid + ", label %" + okLabel + ", label %" + failLabel);
    startBlock(failLabel);
    usesIndexFail = true;
    emit("  call void @__azora_index_fail(i64 " + index + ", i64 " + oldLen + ")");
    emitTerminator("  unreachable");
    startBlock(okLabel);
    KeptElement kept = emitKept(valueExpr, elemType);
    const std::string& value = kept.value;
    raw = heldAt(place);
    oldLen = emitArrayLengthI64(raw);
    if (ElementLayout layout = elementLayout(raw, elemType); layout.asked()) {
        std::string longer = emitGrownArray(raw, elemType, layout);
        std::string stride = nextTmp();
        emit("  " + stride + " = select i1 " + layout.inPlace + ", i64 " + layout.bytes + ", i64 8");
        usesElements = true;
        emit("  call void @__azora_elements_open(i8* " + longer + ", i64 " + index + ", i64 " + oldLen + ", i64 " + stride + ")");
        emitStoreElement(longer, index, elemType, layout, kept, false);
        emitHold(place, longer);
        return;
    }
    std::string grown = nextTmp();
    emit("  " + grown + " = call i8* @__azora_array_grow(i8* " + raw + ", i64 " + str(sizeOfScalar(elemType)) + ")");
    if (!irCast<IrTypeArray>(typeOf(target)).lent) registerArrayDrop(grown, elemType);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + grown + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");

    // Walk down from the new last slot, copying each element up by one.
    std::string condLabel = nextLabel("arr_insert_shift_cond");
    std::string bodyLabel = nextLabel("arr_insert_shift_body");
    std::string doneLabel = nextLabel("arr_insert_shift_done");
    std::string nextSlot = "%arr_insert_next_" + str(labelCounter++);
    std::string preheader = currentBlock;
    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string slot = nextTmp();
    emit("  " + slot + " = phi i64 [ " + oldLen + ", %" + preheader + " ], [ " + nextSlot + ", %" + bodyLabel + " ]");
    std::string more = nextTmp();
    emit("  " + more + " = icmp sgt i64 " + slot + ", " + index);
    emitTerminator("  br i1 " + more + ", label %" + bodyLabel + ", label %" + doneLabel);
    startBlock(bodyLabel);
    emit("  " + nextSlot + " = sub i64 " + slot + ", 1");
    std::string sourcePtr = nextTmp();
    emit("  " + sourcePtr + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + nextSlot);
    std::string moved = nextTmp();
    emit("  " + moved + " = load " + et + ", " + et + "* " + sourcePtr + ", align 1");
    std::string destinationPtr = nextTmp();
    emit("  " + destinationPtr + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + slot);
    emit("  store " + et + " " + moved + ", " + et + "* " + destinationPtr + ", align 1");
    emitTerminator("  br label %" + condLabel);
    startBlock(doneLabel);
    std::string gap = nextTmp();
    emit("  " + gap + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + index);
    emit("  store " + et + " " + value + ", " + et + "* " + gap + ", align 1");

    emitHold(place, grown);
}

/** Whether an element equals [needleExpr], or its [position]: the first one's index, -1 where there is none. */
std::string LlvmCodegen::emitArrayContains(const IrExpr& target, const IrExpr& needleExpr, const IrType& elemType, bool position) {
    std::string et = mapType(elemType);
    std::string raw = emitExpr(target);
    std::string len = emitArrayLengthI64(raw);
    std::string needleRaw = emitExpr(needleExpr);
    std::string needle = coerceNumeric(needleRaw, typeOf(needleExpr), elemType);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");

    ElementLayout layout = elementLayout(raw, elemType);

    std::string condLabel = nextLabel("contains_cond");
    std::string cmpLabel = nextLabel("contains_cmp");
    std::string nextBlock = nextLabel("contains_next");
    std::string foundLabel = nextLabel("contains_found");
    std::string missLabel = nextLabel("contains_miss");
    std::string endLabel = nextLabel("contains_end");
    std::string nextIndex = "%contains_next_" + str(labelCounter++);
    std::string preheader = currentBlock;

    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string idx = nextTmp();
    emit("  " + idx + " = phi i64 [ 0, %" + preheader + " ], [ " + nextIndex + ", %" + nextBlock + " ]");
    std::string inRange = nextTmp();
    emit("  " + inRange + " = icmp ult i64 " + idx + ", " + len);
    emitTerminator("  br i1 " + inRange + ", label %" + cmpLabel + ", label %" + missLabel);

    startBlock(cmpLabel);
    std::string item;
    if (layout.asked()) {
        item = emitElement(raw, idx, elemType, layout);
    } else {
        std::string ep = nextTmp();
        emit("  " + ep + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + idx);
        item = nextTmp();
        emit("  " + item + " = load " + et + ", " + et + "* " + ep + ", align 1");
    }
    std::string eq = emitArrayElementEq(elemType, et, item, needle);
    emitTerminator("  br i1 " + eq + ", label %" + foundLabel + ", label %" + nextBlock);

    startBlock(nextBlock);
    emit("  " + nextIndex + " = add i64 " + idx + ", 1");
    emitTerminator("  br label %" + condLabel);

    startBlock(foundLabel);
    std::string found = "true";
    if (position) {
        found = nextTmp();
        emit("  " + found + " = trunc i64 " + idx + " to i32");
    }
    emitTerminator("  br label %" + endLabel);

    startBlock(missLabel);
    emitTerminator("  br label %" + endLabel);

    startBlock(endLabel);
    std::string result = nextTmp();
    emit("  " + result + " = phi " + (position ? "i32" : "i1") + " [ " + found + ", %" + foundLabel + " ], [ " + (position ? "-1" : "false") + ", %" +
         missLabel + " ]");
    return result;
}

std::string LlvmCodegen::emitArrayElementEq(const IrType& type, const std::string& llvmType, const std::string& left, const std::string& right) {
    if (irIs<IrTypeString>(type)) {
        usesStrcmp = true;
        std::string cmp = nextTmp();
        emit("  " + cmp + " = call i32 @strcmp(i8* " + left + ", i8* " + right + ")");
        std::string eq = nextTmp();
        emit("  " + eq + " = icmp eq i32 " + cmp + ", 0");
        return eq;
    }
    if (IrTypes::isFloat(type)) return emitRealComparison(IrBinaryOp::EQ, type, left, right);
    std::string eq = nextTmp();
    emit("  " + eq + " = icmp eq " + llvmType + " " + left + ", " + right);
    return eq;
}

/** Emits a pointer to element [index] of array value [target]. */
std::string LlvmCodegen::emitArrayElemPtr(const IrExpr& target, const IrExpr& index, const IrType& elemType) {
    std::string et = mapType(elemType);
    std::string raw = emitExpr(target);
    std::string idxRaw = emitExpr(index);
    std::string idx = indexToI64(idxRaw, typeOf(index));
    emitBoundsCheck(raw, idx);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");
    std::string ep = nextTmp();
    emit("  " + ep + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + idx);
    return ep;
}

std::string LlvmCodegen::emitIndexRead(const IrExprIndex& expr) {
    IrType tt = typeOf(expr.target);
    if (const IrTypeArray* array = irAs<IrTypeArray>(tt)) {
        std::string et = mapType(array->element);
        if (inlineBytes(array->element) > 0 || erasedElement(array->element)) {
            std::string raw = emitExpr(expr.target);
            std::string indexValue = emitExpr(expr.index);
            std::string index = indexToI64(indexValue, typeOf(expr.index));
            emitBoundsCheck(raw, index);
            return emitElement(raw, index, array->element, elementLayout(raw, array->element));
        }
        std::string ep = emitArrayElemPtr(expr.target, expr.index, array->element);
        std::string tmp = nextTmp();
        emit("  " + tmp + " = load " + et + ", " + et + "* " + ep + ", align 1" + dataTag(array->element));
        return tmp;
    }
    if (const IrTypePointer* pointer = irAs<IrTypePointer>(tt)) {
        std::string et = mapType(pointer->slot());
        std::string raw = emitExpr(expr.target);
        std::string data = nextTmp();
        emit("  " + data + " = bitcast i8* " + raw + " to " + et + "*");
        std::string idxRaw = emitExpr(expr.index);
        std::string idx = indexToI64(idxRaw, typeOf(expr.index));
        std::string ep = nextTmp();
        emit("  " + ep + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + idx);
        std::string tmp = nextTmp();
        emit("  " + tmp + " = load " + et + ", " + et + "* " + ep + ", align 1");
        return pointer->stored ? coerceNumeric(tmp, pointer->stored, expr.type) : tmp;
    }
    if (const IrTypeMap* map = irAs<IrTypeMap>(tt)) return emitMapIndexRead(expr, *map);
    if (irIs<IrTypeString>(tt)) {
        // Code point `i`, as `charAt` reads it.
        usesUtf8 = true;
        std::string s = emitExpr(expr.target);
        std::string indexValue = emitExpr(expr.index);
        std::string index = coerceNumeric(indexValue, typeOf(expr.index), IrTypes::intType());
        std::string tmp = nextTmp();
        emit("  " + tmp + " = call i32 @__azora_char_at(i8* " + s + ", i32 " + index + ")");
        return tmp;
    }
    fail("LLVM cannot index " + shown(typeOf(expr.target)) + " yet");
}

void LlvmCodegen::emitExchange(const IrStmtExchange& stmt) {
    // Where an element may stand in its array, the two values trade contents rather than blocks.
    struct Side {
        std::string layout;
        std::string bytes;
        std::string value;
    };
    std::vector<Side> inArrays;
    auto location = [&](const IrExpr& place) -> std::pair<std::string, std::string> {
        switch (place.kind()) {
        case IrExprKind::Var: {
            const IrExprVar& v = cast<IrExprVar>(place);
            if (lazyLocals.contains(v.name) || reactiveStorage.contains(slotKey(currentFunctionName, v.name))) {
                fail("exchange of reactive/lazy storage is not supported");
            }
            if (const LocalVar* local = localVar(v.name)) return {local->address, local->type};
            return {"@" + v.name, mapType(v.type)};
        }
        case IrExprKind::Member: {
            const IrExprMember& m = cast<IrExprMember>(place);
            std::optional<FieldPtr> field = emitFieldPtr(m.target, m.name);
            if (!field) fail("exchange requires a stored pack field");
            if (field->llvm != mapType(m.type)) fail("exchange of erased generic fields requires typed storage lowering");
            if (field->inPlace) {
                inArrays.push_back(Side{"true", str(inlineBytes(field->type)), field->address});
                return {"null", field->llvm};
            }
            return {field->address, field->llvm};
        }
        case IrExprKind::Index: {
            const IrExprIndex& ix = cast<IrExprIndex>(place);
            if (!irIs<IrTypeArray>(typeOf(ix.target))) fail("exchange requires built-in array storage");
            std::string raw = emitExpr(ix.target);
            std::string indexValue = emitExpr(ix.index);
            std::string index = indexToI64(indexValue, typeOf(ix.index));
            emitBoundsCheck(raw, index);
            std::string type = mapType(ix.type);
            const IrType& held = irCast<IrTypeArray>(typeOf(ix.target)).element;
            if (ElementLayout layout = elementLayout(raw, held); layout.asked()) {
                inArrays.push_back(Side{layout.inPlace, layout.bytes, emitElement(raw, index, held, layout)});
                return {slotAddress(raw, index, type), type};
            }
            std::string data = nextTmp();
            emit("  " + data + " = getelementptr i8, i8* " + raw + ", i64 8");
            std::string typed = nextTmp();
            emit("  " + typed + " = bitcast i8* " + data + " to " + type + "*");
            std::string element = nextTmp();
            emit("  " + element + " = getelementptr " + type + ", " + type + "* " + typed + ", i64 " + index);
            return {element, type};
        }
        default:
            fail("unsupported exchange location");
        }
    };
    auto [left, type] = location(stmt.left);
    size_t before = inArrays.size();
    auto [right, rightType] = location(stmt.right);
    if (type != rightType) fail("exchange storage types differ");
    std::string traded;
    if (!inArrays.empty()) {
        std::string inPlace = inArrays[0].layout;
        std::string bytes = inArrays[0].bytes;
        if (inArrays.size() == 2) {
            inPlace = nextTmp();
            emit("  " + inPlace + " = or i1 " + inArrays[0].layout + ", " + inArrays[1].layout);
            if (inArrays[1].bytes != bytes) {
                bytes = nextTmp();
                emit("  " + bytes + " = select i1 " + inArrays[0].layout + ", i64 " + inArrays[0].bytes + ", i64 " + inArrays[1].bytes);
            }
        }
        std::string contents = nextLabel("exchange_contents");
        std::string blocks = nextLabel("exchange_blocks");
        traded = nextLabel("exchange_done");
        emitTerminator("  br i1 " + inPlace + ", label %" + contents + ", label %" + blocks);
        startBlock(contents);
        auto address = [&](bool first, const std::string& place) {
            bool element = first ? before == 1 : inArrays.size() > before;
            std::string value = element ? inArrays[first ? 0 : before].value : nextTmp();
            if (!element) emit("  " + value + " = load " + type + ", " + type + "* " + place + ", align 1");
            if (type == "i8*") return value;
            std::string raw = nextTmp();
            emit("  " + raw + " = bitcast " + type + " " + value + " to i8*");
            return raw;
        };
        std::string first = address(true, left);
        std::string second = address(false, right);
        usesElements = true;
        emit("  call void @__azora_elements_exchange(i8* " + first + ", i8* " + second + ", i64 " + bytes + ")");
        emitTerminator("  br label %" + traded);
        startBlock(blocks);
    }
    std::string a = nextTmp();
    std::string b = nextTmp();
    emit("  " + a + " = load " + type + ", " + type + "* " + left + ", align 1");
    emit("  " + b + " = load " + type + ", " + type + "* " + right + ", align 1");
    emit("  store " + type + " " + b + ", " + type + "* " + left + ", align 1");
    emit("  store " + type + " " + a + ", " + type + "* " + right + ", align 1");
    if (traded.empty()) return;
    emitTerminator("  br label %" + traded);
    startBlock(traded);
}

void LlvmCodegen::emitIndexAssign(const IrStmtIndexAssign& stmt) {
    IrType tt = typeOf(stmt.target);
    if (const IrTypeArray* array = irAs<IrTypeArray>(tt)) {
        // What the value runs may move the array, or make it shorter: its place is then looked up again.
        bool moves = runsCode(stmt.value);
        IrExpr target = moves ? steadyPlace(stmt.target) : stmt.target;
        std::string held = emitExpr(target);
        std::string indexValue = emitExpr(stmt.index);
        std::string index = indexToI64(indexValue, typeOf(stmt.index));
        emitBoundsCheck(held, index);
        KeptElement kept = emitKept(stmt.value, array->element);
        if (moves) {
            held = emitExpr(target);
            emitBoundsCheck(held, index);
        }
        emitStoreElement(held, index, array->element, elementLayout(held, array->element), kept, true);
        return;
    }
    if (const IrTypePointer* pointer = irAs<IrTypePointer>(tt)) {
        const IrType& slot = pointer->slot();
        std::string et = mapType(slot);
        std::string raw = emitExpr(stmt.target);
        std::string data = nextTmp();
        emit("  " + data + " = bitcast i8* " + raw + " to " + et + "*");
        std::string idxRaw = emitExpr(stmt.index);
        std::string idx = indexToI64(idxRaw, typeOf(stmt.index));
        std::string ep = nextTmp();
        emit("  " + ep + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + idx);
        std::string rawValue = emitExpr(stmt.value);
        std::string value = coerceNumeric(rawValue, typeOf(stmt.value), pointer->inner);
        if (pointer->stored) value = coerceNumeric(value, pointer->inner, slot);
        std::string old = nextTmp();
        emit("  " + old + " = load " + et + ", " + et + "* " + ep + ", align 1");
        emitArrayElementDrop(raw, old, slot, value);
        emit("  store " + et + " " + value + ", " + et + "* " + ep + ", align 1");
        return;
    }
    if (const IrTypeMap* map = irAs<IrTypeMap>(tt)) {
        emitMapIndexAssign(stmt, *map);
        return;
    }
    fail("LLVM cannot assign through an index of " + shown(typeOf(stmt.target)) + " yet");
}

}  // namespace azora
