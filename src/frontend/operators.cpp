#include "frontend/operators.h"

#include "base/chars.h"
#include "base/text.h"

namespace azora {

namespace Operators {

namespace {

struct Home {
    const char* member;
    const char* spec;
    const char* receiver;
};

const Home HOMES[] = {
    {"oper+", "Arithmetic<…>", "&.(…)"},
    {"oper-", "Arithmetic<…>", "&.(…)"},
    {"oper*", "Arithmetic<…>", "&.(…)"},
    {"oper/", "Arithmetic<…>", "&.(…)"},
    {"oper%", "Arithmetic<…>", "&.(…)"},
    {"oper+=", "Arithmetic<…>", "!.(…)"},
    {"oper-=", "Arithmetic<…>", "!.(…)"},
    {"oper*=", "Arithmetic<…>", "!.(…)"},
    {"oper/=", "Arithmetic<…>", "!.(…)"},
    {"oper%=", "Arithmetic<…>", "!.(…)"},
    {"oper&", "Bitwise<…>", "&.(…)"},
    {"oper|", "Bitwise<…>", "&.(…)"},
    {"oper^", "Bitwise<…>", "&.(…)"},
    {"oper<<", "Bitwise<…>", "&.(…)"},
    {"oper>>", "Bitwise<…>", "&.(…)"},
    {"oper>>>", "Bitwise<…>", "&.(…)"},
    {"oper&=", "Bitwise<…>", "!.(…)"},
    {"oper|=", "Bitwise<…>", "!.(…)"},
    {"oper^=", "Bitwise<…>", "!.(…)"},
    {"oper<<=", "Bitwise<…>", "!.(…)"},
    {"oper>>=", "Bitwise<…>", "!.(…)"},
    {"oper>>>=", "Bitwise<…>", "!.(…)"},
    {"oper~", "Bitwise<…>", "&.()"},
    {"oper!", "LogicNeg", "&.()"},
    {"oper==", "PartialEqual", "&.(…)"},
    {"oper!=", "PartialEqual", "&.(…)"},
    {"oper<=>", "PartialOrder", "&.(…)"},
    {"oper<", "PartialOrder", "&.(…)"},
    {"oper<=", "PartialOrder", "&.(…)"},
    {"oper>", "PartialOrder", "&.(…)"},
    {"oper>=", "PartialOrder", "&.(…)"},
    {"oper[]", "Index<…>", "&.(…)"},
    {"oper[]=", "Index<…>", "!.(…)"},
    {"oper[:]", "Index<…>", "&.(…)"},
    {"oper.*", "Deref<…>", "&.()"},
    {"oper.^", "DerefMut<…>", "!.()"},
};

const Home UNARY[] = {
    {"oper+", "UnaryPlus", "&.()"},
    {"oper-", "UnaryNeg", "&.()"},
};

const Home* homeOf(const std::string& member) {
    std::string name = written(member);
    if (member.find('@') == std::string::npos) {
        for (const Home& home : UNARY) {
            if (name == home.member) return &home;
        }
    }
    for (const Home& home : HOMES) {
        if (name == home.member) return &home;
    }
    return nullptr;
}

/** The operator a derived one is read from: `==` for `!=`, `<=>` for the relational four. */
std::optional<std::string> derivedFrom(const std::string& member) {
    std::string name = written(member);
    if (name == "oper!=") return "oper==";
    if (name == "oper<" || name == "oper<=" || name == "oper>" || name == "oper>=") return "oper<=>";
    return std::nullopt;
}

}  // namespace

bool isMember(const std::string& name) {
    if (!startsWith(name, "oper") || name.size() < 5) return false;
    char16_t symbol = (char16_t)(unsigned char)name[4];
    return !isLetterOrDigit(symbol) && symbol != u'_' && symbol < 0x80;
}

std::string written(const std::string& member) {
    std::string name = member.substr(0, member.find('@'));
    // `oper+!` borrows its receiver exclusively; `oper!` is the negation.
    if (name.size() > 5 && name.back() == '!') name.pop_back();
    return name;
}

std::string misplaced(const std::string& member, const std::string& type, bool isBridge) {
    const Home* home = homeOf(member);
    std::optional<std::string> source = derivedFrom(member);
    std::string shown = written(member);
    std::string implementation = (isBridge ? "bridge impl " : "impl ") + std::string(home ? home->spec : "…") + " for " + type;
    if (source) return "operator '" + shown + "' comes from '" + *source + "': write '" + implementation + " { " + *source + " &.(…) … }'";
    return "operator '" + shown + "' belongs in the implementation of its spec: write '" + implementation + " { " + shown + " " +
           (home ? home->receiver : "&.(…)") + " … }'";
}

std::string foreign(const std::string& member, const std::string& contract, const std::string& type) {
    const Home* home = homeOf(member);
    std::optional<std::string> source = derivedFrom(member);
    std::string implementation = std::string("'impl ") + (home ? home->spec : "…") + " for " + type + "'";
    return "'" + contract + "' has no '" + written(member) + "': it " +
           (source ? "comes from '" + *source + "', in " : std::string("belongs in ")) + implementation;
}

}  // namespace Operators

}  // namespace azora
