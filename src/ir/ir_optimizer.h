// Constant folding,
// constant propagation, dead-code and unused-symbol elimination on the typed
// IR, and the library shaking every build runs.
#pragma once

#include "base/arena.h"
#include "base/ordered.h"
#include "ir/ir.h"

#include <functional>
#include <string>
#include <vector>

namespace azora {

/** Fixed-width integer arithmetic: [value] wrapped modulo 2^width of [type]. */
int64_t wrapInteger(const IrType& type, int64_t value);

struct IrOptimizer {
    /**
     * What some code needs of the program around it: the functions and
     * variables it names, and the members it asks for by name.
     */
    struct Demand {
        OrderedSet<std::string> names;
        OrderedSet<std::string> members;
        OrderedSet<std::string> operators;
        OrderedSet<std::string> types;
    };

    explicit IrOptimizer(Arena* arena = nullptr, OrderedSet<std::string> exportRoots = {},
                         OrderedMap<std::string, Demand> precompiledDemands = {})
        : arena(arena), exportRoots(std::move(exportRoots)), precompiledDemands(std::move(precompiledDemands)) {}

    /** Where the passes build new nodes; only referencedNames runs without one. */
    Arena* arena;
    /** Functions a library build keeps for a foreign caller: reachability roots like `main`. */
    OrderedSet<std::string> exportRoots;
    /** What a package interface's functions need of the program, by function. */
    OrderedMap<std::string, Demand> precompiledDemands;

    /** For each function [precompiled] names, what its code needs of the rest of [program]. */
    OrderedMap<std::string, Demand> demandsOf(const IrProgram& program, const OrderedSet<std::string>& precompiled);

    IrProgram optimize(const IrProgram& program);

    /** Removes the library functions nothing in [program] can reach. */
    IrProgram shakeLibrary(const IrProgram& program);

    /** All names referenced in expressions (vars, calls). */
    OrderedSet<std::string> referencedNames(const std::vector<IrStmt>& body);

    // -- Internals ------------------------------------------------------------------------
    struct ImplicitUses {
        OrderedSet<std::string> members;
        /** Operators applied to values that are not primitive, by declared symbol. */
        OrderedSet<std::string> operators;
        OrderedSet<std::string> types;
    };
    struct Reach {
        OrderedSet<std::string> functions;
        /** Every name read, and for each drop descriptor written, `describedName` of it. */
        OrderedSet<std::string> names;
    };

    /** Function -> its borrowed parameters, which a call may write through. */
    OrderedMap<std::string, OrderedSet<int32_t>> borrowedParams;
    ImplicitUses* implicitSink = nullptr;
    std::function<void(const IrStmt&)> statementSink;
    std::function<void(const IrExprLambda&)> lambdaSink;
    std::function<void(const std::string&, const IrExpr&)> lazySink;
    std::function<void(const IrStmtExchange&)> exchangeSink;
    std::function<void(const IrExprIncDec&)> incrementSink;
    /** While [reach] follows a program, its functions: a variable that is no function is a local that shares one's name. */
    const OrderedMap<std::string, const IrFunction*>* reachedFrom = nullptr;
    /** While [demandsOf] looks at a program, its functions and globals: any other variable is a local. */
    const OrderedSet<std::string>* declaredNames = nullptr;
    bool namesLocal(const std::string& name) const {
        return declaredNames ? !declaredNames->contains(name) : reachedFrom && reachedFrom->contains(name);
    }
    std::function<void(const IrExprCall&)> callSink;

    IrProgram constantFold(const IrProgram& program);
    IrStmt foldStmt(const IrStmt& stmt);
    std::vector<IrStmt> foldStmts(const std::vector<IrStmt>& stmts);
    IrExpr foldExpr(const IrExpr& expr);
    IrExpr tryFoldBinary(const IrExpr& left, IrBinaryOp op, const IrExpr& right, const IrType& resultType);
    IrExpr tryFoldUnary(IrUnaryOp op, const IrExpr& operand, const IrType& resultType);
    IrProgram constantPropagation(const IrProgram& program);
    IrFunction propagateInFunction(const IrFunction& func);
    std::vector<IrStmt> propagateStmts(const std::vector<IrStmt>& stmts, OrderedMap<std::string, IrExpr>& constants);
    static void invalidate(OrderedMap<std::string, IrExpr>& constants, const OrderedSet<std::string>& names);
    OrderedSet<std::string> collectAssigned(const std::vector<IrStmt>& stmts);
    void forEachLambda(const IrStmt& stmt, const std::function<void(const IrExprLambda&)>& action);
    void forEachLazy(const std::vector<IrStmt>& stmts, const std::function<void(const std::string&, const IrExpr&)>& action);
    OrderedSet<std::string> collectExchanged(const IrStmt& stmt);
    OrderedSet<std::string> borrowedArguments(const IrStmt& stmt);
    void forEachCall(const IrStmt& stmt, const std::function<void(const IrExprCall&)>& action);
    void forEachIncrement(const IrStmt& stmt, const std::function<void(const IrExprIncDec&)>& action);
    static bool keepsItsType(const IrType& declared, const IrExpr& value);
    IrExpr propagateExpr(const IrExpr& expr, const OrderedMap<std::string, IrExpr>& constants);
    static bool isConstant(const IrExpr& expr);
    IrProgram deadCodeElimination(const IrProgram& program);
    std::vector<IrStmt> eliminateDeadCode(const std::vector<IrStmt>& body);
    void noteMember(const IrType& receiver, const std::string& member);
    void noteOperator(const IrExprBinary& expr);
    static bool canHoldPack(const IrType& type);
    static std::optional<std::string> ownerName(const IrType& type);
    OrderedSet<std::string> implicitTargetsAmong(const ImplicitUses& uses, const std::vector<std::string>& candidates,
                                                 const OrderedSet<std::string>& visited);
    static std::optional<std::string> declaredName(const IrStmt& stmt);
    static std::string describedName(int64_t descriptor);
    static std::optional<int64_t> describedBranch(const IrStmt& stmt);
    static bool isDescriptorDispatch(const IrFunction& func);
    Reach reach(const IrProgram& program, const std::vector<std::string>& roots);
    IrProgram unusedSymbolElimination(const IrProgram& program);
    IrFunction removeUnusedLocals(const IrFunction& func);
    static bool hasSideEffects(const IrExpr& expr);
    std::vector<IrStmt> removeUnusedDeclsFromBody(const std::vector<IrStmt>& body, const OrderedSet<std::string>& usedVars);
    OrderedSet<std::string> collectReferencedNames(const std::vector<IrStmt>& body);
    void collectReferencedNamesFromStmt(const IrStmt& stmt, OrderedSet<std::string>& names);
    void collectReferencedNamesFromExpr(const IrExpr& expr, OrderedSet<std::string>& names);
    OrderedSet<std::string> collectReferencedNamesFromExpr(const IrExpr& expr);
    OrderedSet<std::string> collectReferencedVarNames(const std::vector<IrStmt>& body);
    void collectReferencedVarNamesFromStmt(const IrStmt& stmt, OrderedSet<std::string>& names);
};

}  // namespace azora
