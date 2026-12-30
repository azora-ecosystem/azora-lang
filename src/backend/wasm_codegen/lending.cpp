// WasmCodegen: what a call writes through an `x: T!` parameter.
//
// A pack's parameter is its address, so its writes are the caller's own. Any
// other value arrives as a copy: the function leaves what it made of it in a
// global on every way out, and the caller puts that in the place it lent, right
// after the call - before the failure check, and before anything else runs that
// could use the same global.

#include "backend/wasm_codegen.h"

#include "base/failure.h"
#include "base/text.h"

namespace azora {

/** The global the parameter at [index], of [type], is handed back in. */
std::string WasmCodegen::lentGlobal(size_t index, const IrType& type) {
    std::string name = cat({"__lent_", wasmType(type), "_", str((long long)index)});
    lentGlobals.set(name, type);
    return name;
}

/** Whether a closure of [type] hands its parameter [index] back: the caller's place, unless its address already stands for it. */
bool WasmCodegen::handsBack(const IrTypeFunction& type, int32_t index) {
    if (!lendsPlace(type, index)) return false;
    IrType parameter = parameterOf(type, index);
    const IrTypeNamed* named = irAs<IrTypeNamed>(parameter);
    return !(named && structs.contains(named->name)) && !isSpecValue(parameter);
}

/** What runs on a way out of the function: its deferred bodies, then the handing back of what it was lent. */
std::string WasmCodegen::exitCode(bool failing) {
    std::string code = deferredCode(failing);
    for (const auto& [index, parameter] : lentParameters) {
        if (!code.empty()) code += " ";
        code += cat({"(global.set $", lentGlobal(index, parameter.second), " ", copyWide(emitExpr(make(arena, IrExprVar{parameter.first, parameter.second})), parameter.second), ")"});
    }
    return code;
}

/**
 * [arg]'s value, lent to the `x!` parameter at [index]. A field or an element
 * is read through its address, worked out once, where the call's answer goes.
 */
std::string WasmCodegen::emitLent(const IrExpr& arg, size_t index, const IrType& param, std::vector<LentPlace>& places) {
    LentPlace place{lentGlobal(index, param), param, typeOf(arg), "", ""};
    std::string value = readPlace(arg, place);
    if (!place.variable.empty() || !place.address.empty()) places.push_back(std::move(place));
    return value;
}

std::string WasmCodegen::readPlace(const IrExpr& arg, LentPlace& place) {
    std::string address;
    if (const IrExprVar* variable = as<IrExprVar>(arg)) {
        place.variable = variable->name;
        return emitExpr(arg);
    }
    if (const IrExprCall* kept = as<IrExprCall>(arg); kept && kept->name == "__held") {
        place.variable = cast<IrExprVar>(kept->args[0]).name;
        place.stored = typeOf(kept->args[0]);
        return emitExpr(arg);
    }
    if (const IrExprMember* member = as<IrExprMember>(arg)) {
        place.stored = fieldSlot(member->target, member->name).type;
        address = fieldAddr(member->target, member->name);
    } else if (const IrExprIndex* element = as<IrExprIndex>(arg); element && (irIs<IrTypeArray>(typeOf(element->target)) || irIs<IrTypePointer>(typeOf(element->target)))) {
        place.stored = elementType(element->target);
        address = elemAddr(element->target, element->index);
    } else if (const IrExprCall* call = as<IrExprCall>(arg); call && call->name == "__deref") {
        const IrExpr& pointer = call->args.front();
        place.stored = elementType(pointer);
        address = emitExpr(pointer);
    } else {
        return emitExpr(arg);
    }
    place.address = newTemp("i32");
    std::string read = cat({"(", wasmLoad(place.stored), " (local.tee ", place.address, " ", address, "))"});
    std::string value = coerceWasm(read, place.stored, typeOf(arg));
    return value;
}

std::string WasmCodegen::writePlace(const LentPlace& place, const std::string& value) {
    if (!place.address.empty()) {
        if (wideOptional(place.stored)) return storeWide("(local.get " + place.address + ")", coerceWasm(value, place.param, place.stored));
        return cat({"(", wasmStore(place.stored), " (local.get ", place.address, ") ", coerceWasm(value, place.param, place.stored), ")"});
    }
    if (place.variable.empty()) fail("WebAssembly cannot write a resized array through a temporary");
    IrType declared = variableType(place.variable).value_or(place.stored);
    return storeVariable(place.variable, declared, coerceWasm(value, place.param, declared));
}

/** [call], whose function answers a [physical], followed by the storing of what it left for [places]. */
std::string WasmCodegen::takeBack(const std::string& call, const IrType& physical, const std::vector<LentPlace>& places) {
    if (places.empty()) return call;
    std::string stores;
    for (const LentPlace& place : places) {
        stores += " " + writePlace(place, keepWide("(global.get $" + place.global + ")", place.param));
    }
    if (!hasFunctionResult(physical)) return call + stores;
    std::string result = newTemp(wasmType(physical));
    return cat({"(block (result ", wasmType(physical), ") (local.set ", result, " ", call, ")", stores, " (local.get ", result, "))"});
}

/**
 * Hands on what an implementer - [function], whose parameters are [own] - left
 * for a spec's [method], whose caller reads it as the spec declares it.
 */
std::string WasmCodegen::passOnLent(const IrSpecMethod& method, const std::string& function, const std::vector<IrType>& own) {
    std::string code;
    auto written = placeParams.find(function);
    for (int32_t index : method.placeParams) {
        size_t at = (size_t)index;
        const IrType& declared = method.paramTypes[at];
        std::string to = lentGlobal(at + 1, declared);
        std::string left = "(local.get $a" + str((long long)at) + ")";
        if (written != placeParams.end() && written->second.contains(index + 1)) {
            const IrType& type = own[at + 1];
            left = coerceWasm("(global.get $" + lentGlobal(at + 1, type) + ")", type, declared);
            if (left == "(global.get $" + to + ")") continue;
        }
        code += " (global.set $" + to + " " + left + ")";
    }
    return code;
}

/** `__replace(place, value)`: the pack at [place] becomes [value]; what it was leaves in the new one's block. */
std::string WasmCodegen::emitReplace(const IrExprCall& expr) {
    const IrTypeNamed& type = irCast<IrTypeNamed>(typeOf(expr.args[0]));
    usesAlloc = true;
    std::string size = " (i32.const " + str((long long)layoutOf(type.name).size) + ")";
    std::string value = newTemp("i32");
    std::string held = newTemp("i32");
    std::string between = newTemp("i32");
    auto get = [](const std::string& local) { return "(local.get " + local + ")"; };
    auto move = [&](const std::string& to, const std::string& from) { return cat({" (memory.copy ", get(to), " ", get(from), size, ")"}); };
    std::string drop = ownershipDropName(typeOf(expr.args[0]));
    return cat({"(local.set ", value, " ", knowingElements(emitExpr(expr.args[1]), typeOf(expr.args[0])), ") (local.set ", held, " ", emitExpr(expr.args[0]), ") (local.set ", between,
                " (call $__alloc", size, "))", move(between, value), move(value, held), move(held, between), " (call $__free ", get(between),
                ") (call $", drop, " ", get(value), ")"});
}

}  // namespace azora
