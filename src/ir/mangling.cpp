// Symbol mangling (see mangling.h).
#include "ir/mangling.h"

#include "base/chars.h"
#include "base/text.h"
#include "frontend/ast.h"
#include "ir/ir.h"
#include "semantic/symbol_table.h"

#include <algorithm>

namespace azora {

namespace {

std::string operatorToken(char16_t c) {
    switch (c) {
        case u'=': return "_eq";
        case u'!': return "_bang";
        case u'<': return "_lt";
        case u'>': return "_gt";
        case u'+': return "_plus";
        case u'-': return "_minus";
        case u'*': return "_star";
        case u'/': return "_slash";
        case u'%': return "_pct";
        case u'~': return "_tilde";
        case u'.': return "_dot";
        case u'#': return "_hash";
        case u'[': return "_lb";
        case u']': return "_rb";
        case u'^': return "_caret";
        case u'&': return "_amp";
        case u'|': return "_pipe";
        case u'?': return "_q";
        case u':': return "_colon";
        // `oper as?`, what a cast calls.
        case u' ': return "_";
        // The operand-type discriminator an overloaded operator carries in its member name.
        case u'@': return "_at";
        default: return "_u" + str((int)c);
    }
}

/** One leading `__` kept, every other run of underscores collapsed to one. */
std::string collapseSeparators(const std::string& symbol) {
    std::string leading = startsWith(symbol, "__") ? "__" : "";
    std::string out = leading;
    for (size_t i = leading.size(); i < symbol.size();) {
        if (symbol[i] != '_') {
            out += symbol[i++];
            continue;
        }
        size_t j = i;
        while (j < symbol.size() && symbol[j] == '_') j++;
        out += '_';
        i = j;
    }
    return out;
}

bool keeps(char16_t c) { return isLetterOrDigit(c) || c == u'_'; }

}  // namespace

std::string mangleMethodSymbol(const std::string& name) {
    std::u16string chars = units(name);
    // A name that needs no escaping is already what the rest of the compiler registered.
    if (std::all_of(chars.begin(), chars.end(), keeps)) return name;
    std::u16string out;
    for (char16_t c : chars) {
        if (keeps(c)) {
            out.push_back(c);
        } else {
            for (char ch : operatorToken(c)) out.push_back((char16_t)ch);
        }
    }
    return collapseSeparators(encodeUtf8(out));
}

std::string sourceSymbol(const std::string& symbol) {
    if (startsWith(symbol, "__") || !contains(symbol, "__")) return symbol;
    return join(split(symbol, "__"), "::");
}

std::string injectsItself(const std::string& type) {
    return "'" + sourceSymbol(type) + "' injects itself while it is being built";
}

std::string ctorSymbol(const std::string& typeName, int arity, bool repeated, bool overloaded) {
    if (!overloaded) return typeName + "_ctor";
    return typeName + "_ctor_" + str(arity) + (repeated ? "r" : "");
}

std::string ctorFactorySymbol(const std::string& typeName, int arity, bool repeated) {
    return "__ctor_" + typeName + "_" + str(arity) + (repeated ? "r" : "");
}

std::string ctorRunSymbol(const std::string& typeName) { return "__ctor_" + typeName + "_run"; }

std::string specDispatcherSymbol(const std::string& spec, const std::string& member) { return "__dyn_" + memberSymbol(spec, member); }

std::string lacksOperator(const std::string& type, const std::string& member) {
    return "'" + sourceSymbol(type) + "' has no '" + substringBefore(member, "@") + "'";
}

std::optional<std::string> binaryOperatorSymbol(IrBinaryOp op) {
    switch (op) {
        case IrBinaryOp::ADD: return std::string("oper+");
        case IrBinaryOp::SUB: return std::string("oper-");
        case IrBinaryOp::MUL: return std::string("oper*");
        case IrBinaryOp::DIV: return std::string("oper/");
        case IrBinaryOp::MOD: return std::string("oper%");
        case IrBinaryOp::BIT_AND: return std::string("oper&");
        case IrBinaryOp::BIT_OR: return std::string("oper|");
        case IrBinaryOp::BIT_XOR: return std::string("oper^");
        case IrBinaryOp::SHL: return std::string("oper<<");
        case IrBinaryOp::SHR: return std::string("oper>>");
        case IrBinaryOp::USHR: return std::string("oper>>>");
        default: return std::nullopt;
    }
}

std::string memberSymbol(const std::string& typeName, const FuncDecl& method, bool overloadedCtors) {
    if (method.name == "ctor") {
        return ctorSymbol(typeName, (int)method.params.size() - method.contextualParams, method.isRepeated, overloadedCtors);
    }
    return memberSymbol(typeName, method.name);
}

std::string memberSymbol(const std::string& typeName, const std::string& member) { return typeName + "_" + mangleMethodSymbol(member); }

int ctorCount(const std::vector<std::string>& names) { return (int)std::count(names.begin(), names.end(), "ctor"); }

bool symbolDenotes(const std::string& symbol, const std::string& local) {
    return symbol == local ||
           // Frontend spelling: namespace segments joined with `__`.
           endsWith(symbol, "__" + local) ||
           // IR spelling: one `__` prefix, then segments joined with `_`.
           (startsWith(symbol, "__") && endsWith(symbol, "_" + local));
}

std::string unscopedName(const std::string& symbol) {
    std::string last = substringAfterLast(symbol, "_");
    return symbolDenotes(symbol, last) ? last : symbol;
}

std::optional<std::string> receiverOnlyCtorSymbol(const std::string& typeName, const SymbolTable& table) {
    for (bool overloaded : {false, true}) {
        std::string symbol = ctorSymbol(typeName, 0, false, overloaded);
        const FunctionSymbol* function = table.lookupFunction(symbol);
        if (function && function->params.size() == 1 && !function->isInline) return symbol;
    }
    return std::nullopt;
}

}  // namespace azora
