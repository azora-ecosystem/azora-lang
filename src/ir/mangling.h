// The Intrinsics names, the member and constructor
// symbols, and the backend-legal spelling of operator members.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace azora {

struct SymbolTable;
struct FuncDecl;
enum class IrBinaryOp : uint8_t;

/** The language's names for what the library declares. */
namespace Intrinsics {
inline const char* const PRINT = "print";
inline const char* const PRINTLN = "println";
inline const char* const TO_STRING = "toString";
inline const char* const ARRAY_FILL = "Array_fill";
inline const char* const ARRAY = "Array";
inline const char* const TUPLE = "Tuple";
inline const char* const NULL_COALESCE = "__nullCoalesce";
inline const char* const INDEXED = "Indexed";
inline const char* const RANGE = "Range";
inline const char* const STEP = "Step";
inline const char* const CANCEL = "concurrency_cancel";
/** The core library functions the compiled targets write a Double and a Float with (std/core.az). */
inline const char* const DOUBLE_TEXT = "_doubleText";
inline const char* const FLOAT_TEXT = "_floatText";
/** What IrOptimizer::reach sees in code that writes a real number as text: the two above stay with it. */
inline const char* const REALS = "__reals";
/** `value as* T` between numbers or vectors of one size: the same bits read as a `T`. */
inline const char* const BIT_CAST = "__bitcast";
/** The SIMD vector operations every backend supplies (see ir_generator/vectors.cpp). */
inline const char* const SIMD_SPLAT = "__simd_splat";
inline const char* const SIMD_MAKE = "__simd_make";
inline const char* const SIMD_LOAD = "__simd_load";
inline const char* const SIMD_STORE = "__simd_store";
inline const char* const SIMD_LANE = "__simd_lane";
inline const char* const SIMD_WITH = "__simd_with";
inline const char* const SIMD_SUM = "__simd_sum";
inline const char* const SIMD_MIN = "__simd_min";
inline const char* const SIMD_MAX = "__simd_max";
inline const char* const SIMD_ABS = "__simd_abs";
inline const char* const SIMD_SQRT = "__simd_sqrt";
inline const char* const SIMD_FLOOR = "__simd_floor";
inline const char* const SIMD_CEIL = "__simd_ceil";
inline const char* const SIMD_TRUNC = "__simd_trunc";
inline const char* const SIMD_EQ = "__simd_eq";
inline const char* const SIMD_NE = "__simd_ne";
inline const char* const SIMD_LT = "__simd_lt";
inline const char* const SIMD_LE = "__simd_le";
inline const char* const SIMD_GT = "__simd_gt";
inline const char* const SIMD_GE = "__simd_ge";
inline const char* const SIMD_SELECT = "__simd_select";
inline const char* const SIMD_ANY = "__simd_any";
inline const char* const SIMD_ALL = "__simd_all";
inline const char* const SIMD_TEXT = "__simd_text";
/** Whether [name] is one of the SIMD vector operations. */
inline bool isSimd(const std::string& name) { return name.rfind("__simd_", 0) == 0; }
/** Runtime functions whose behaviour the backends supply despite ordinary library bodies. */
inline bool isRuntime(const std::string& name) { return name == TO_STRING || name == CANCEL; }
}  // namespace Intrinsics

/** [symbol] written the way the source writes it (`std__println` -> `std::println`); a leading `__` is left alone. */
std::string sourceSymbol(const std::string& symbol);

/** What a program panics with when building its one [type] asks for that one. */
std::string injectsItself(const std::string& type);

/** A member's function name with every operator character spelled as a word (`oper+` -> `oper_plus`). */
std::string mangleMethodSymbol(const std::string& name);

/** The symbol a `ctor` is emitted under: plain when it is the type's only one, by arity otherwise. */
std::string ctorSymbol(const std::string& typeName, int arity, bool repeated, bool overloaded);

/** The factory a construction call resolves to. */
std::string ctorFactorySymbol(const std::string& typeName, int arity, bool repeated = false);

/** The function that runs a receiver-only `ctor .()` on a value just built and hands it back. */
std::string ctorRunSymbol(const std::string& typeName);

/** The function that calls [member] of [spec] on whichever type a boxed value has. */
std::string specDispatcherSymbol(const std::string& spec, const std::string& member);

/** What a program panics with when a value given as a spec has no [member], an operator its type leaves out. */
std::string lacksOperator(const std::string& type, const std::string& member);

/** The member name a binary operator is declared under (`oper+` for `+`), or none. */
std::optional<std::string> binaryOperatorSymbol(IrBinaryOp op);

/** The function an `impl` (or `solo`) member [method] of [typeName] is lowered to. */
std::string memberSymbol(const std::string& typeName, const FuncDecl& method, bool overloadedCtors);

/** The same for any [member] but a constructor. */
std::string memberSymbol(const std::string& typeName, const std::string& member);

/** How many of [names] are `ctor`. */
int ctorCount(const std::vector<std::string>& names);

/**
 * Whether [symbol] names [local]: itself, or a scoped spelling of it (`std__x`,
 * or the IR's `__std_x`). Lets a backend intercept a builtin without naming the
 * scope the standard library declares it in.
 */
bool symbolDenotes(const std::string& symbol, const std::string& local);

/**
 * [symbol] without its scope: `sin` for `__std_math_sin`. A name with
 * underscores of its own has none to drop: a library's `wave_sin` is not `sin`.
 */
std::string unscopedName(const std::string& symbol);

/** The symbol of [typeName]'s `ctor .()` (the ctor taking only its receiver), or none. */
std::optional<std::string> receiverOnlyCtorSymbol(const std::string& typeName, const SymbolTable& table);

}  // namespace azora
