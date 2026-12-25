// Functions beside the node classes: TypeRef's toString(),
// the encodings of type-function and named type-macro calls, and the small
// text helpers the frontend uses on names.
#pragma once

#include "frontend/ast.h"

#include <string>
#include <utility>
#include <vector>

namespace azora {

/** A type reference as source spells it. */
std::string toString(const TypeRef& type);

/** The line a statement or expression starts on (none: 0). */
int32_t lineOf(const Expr& expr);
int32_t lineOf(const Stmt& stmt);

/** The kind's name without its category (`Identifier`). */
std::string simpleKindName(const Expr& expr);

/** TypeRef.displayName(): the simple name for Named, toString() otherwise. */
std::string displayName(const TypeRef& type);

/** TypeAnnotation.Explicit.name. */
inline std::string annotationName(const TypeAnnotation& a) { return displayName(a.ref); }

/** Whether [bridge] is provided from outside - a C library, the host - and not by the compiler. */
bool isForeign(const TopLevelBridge& bridge);

/** The one variadic parameter of [decl], or none. */
std::optional<std::string> variadicParamOf(const TypeFunctionDecl& decl);

/**
 * Whether [method] is an `inline` member with type parameters of its own: `world.insert(entity, value)` is expanded where
 * it is written, for the types it is given there.
 */
inline bool expandsWithItsTypes(const FuncDecl& method) {
    return method.isInline && !method.typeParams.empty() && !method.variadicParam && method.memberCallStyle == MemberCallStyle::NORMAL;
}

/** TypeRef.Failable's constructor, with its `require` checks. */
TypeRefFailable* makeFailable(Arena& arena, const TypeRef& ok, const std::vector<std::string>& errSets);

/** TypeRef.HOLE and isHole: `_`, an argument left to inference. */
inline const char* const TYPE_HOLE = "_";
bool isHole(const TypeRef& type);

/** How the bindings start that hold what a `when` whose branches run statements gives (Parser::valueOfWhen). */
inline const char* const WHEN_VALUE = "__when_value_";
/** The one of them that [expr] reads whole, or empty. */
std::string whenValueRead(const Expr& expr);

/** What the values that [value] may be - an `if` has two - are: borrows of a place, `x.&` or `x.!`, or values of their own. */
struct ValueKinds {
    bool shared = false;
    bool exclusive = false;
    bool owned = false;
    bool lent() const { return shared || exclusive; }
};
ValueKinds valueKinds(const Expr& value);

/** A constant progression's first and last values, empty or not. */
struct LongProgression {
    int64_t first = 1;
    int64_t last = 0;
    int64_t step = 1;
    bool isEmpty() const { return step > 0 ? first > last : first < last; }
    std::vector<int64_t> values() const;
};

/** The progression a constant range `from..to` (or its variants) denotes. */
LongProgression progressionOf(const ExprRange& range, int64_t from, int64_t to);

/** The values of the progression a constant range denotes. */
std::vector<int64_t> constantProgression(const ExprRange& range, int64_t from, int64_t to);

/** A numeric literal's value as text. */
std::string numericValueText(const NumericLiteral& literal);

/** True when [name] starts with an upper-case unit. */
bool firstIsUpperCase(const std::string& name);
/** True when [name] starts with a lower-case unit. */
bool firstIsLowerCase(const std::string& name);

/** [name] with its first unit upper-cased. */
std::string capitalizeFirst(const std::string& name);

/** [name] with its first unit lower-cased. */
std::string decapitalizeFirst(const std::string& name);

/** `.(args) * count` - the construction and the count it is repeated by, or none. */
std::optional<std::pair<Expr, Expr>> asRepeatedConstruction(const ExprBinary& expr);

/** The name given to a contextual receiver that a lambda inherits rather than declares. */
std::string lambdaReceiverName(int32_t line, int32_t column, int32_t index);

/** Internal encoding for a deferred `Name<...>` type-property call inside a TypeRef. */
namespace TypeFunctionCall {
TypeRefNamed* create(Arena& arena, const std::string& name, const std::vector<TypeRef>& args,
                     const std::vector<Expr>& valueArgs = {});
bool isCall(const TypeRefNamed& ref);
std::string name(const TypeRefNamed& ref);
}  // namespace TypeFunctionCall

/** Internal encoding for a library-defined named type-macro invocation. */
namespace NamedTypeMacroCall {
enum class Form : uint8_t { Prefix, List, Infix };
const char* formName(Form form);
TypeRefNamed* create(Arena& arena, const std::string& name, const std::vector<TypeRef>& args,
                     const std::string& modifier, Form form);
bool isCall(const TypeRefNamed& ref);
std::string modifier(const TypeRefNamed& ref);
Form form(const TypeRefNamed& ref);
std::string name(const TypeRefNamed& ref);
}  // namespace NamedTypeMacroCall

/** Encodes a source path containing both an owning module and a scope-qualified symbol. */
namespace ModuleQualifiedSymbol {
std::string create(const std::string& module, const std::string& symbol);
bool isQualified(const std::string& name);
std::string module(const std::string& name);
std::string symbol(const std::string& name);
}  // namespace ModuleQualifiedSymbol

/** The range holding [number] alone: a loop over it binds its variable to that one constant. */
Expr onlyNumber(Arena& arena, int64_t number, int32_t line);
/** One [turn] of [loop] with the index it asks for: a loop over the one number binds it. */
std::vector<Stmt> withTurnIndex(Arena& arena, const StmtInlineFor& loop, size_t index, std::vector<Stmt> turn);
/** [argument], made by iteration [index] of [loop], with the index the loop binds (as it is where it binds none). */
Expr withArgumentIndex(Arena& arena, const ExprInlineForArgs& loop, size_t index, const Expr& argument);

/** The two literals the language writes numbers as. */
namespace Literals {
inline const char* const INT = "__int";
inline const char* const UINT = "__uint";
inline const char* const REAL = "__float";
inline bool isKind(const std::string& kind) { return kind == INT || kind == UINT || kind == REAL; }
inline const char* const DEFAULT_INT = "Int";
inline const char* const DEFAULT_FLOAT = "Float";
}  // namespace Literals

/** `Array<T>(a, b)` as the literal it stands for. */
ExprArrayLiteral* arrayCallLiteral(Arena& arena, const ExprCall& call);
/** `Tuple<A, B>(a, b)` as the tuple literal it stands for, or null for fewer than two elements. */
ExprTupleLit* tupleCallLiteral(Arena& arena, const ExprCall& call);

}  // namespace azora
