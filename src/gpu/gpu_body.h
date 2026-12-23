// Renders one GPU function body (or a global constant's value) in the selected
// shader dialect, checking GPU value semantics as it goes.
#pragma once

#include "gpu/gpu_emitter.h"

#include <map>
#include <utility>

namespace azora {

/**
 * Checks GPU value semantics while rendering a function in the selected shader
 * dialect. [resources] (SPIR-V and DXIL only) are the globals this instance's
 * resource parameters are bound to: those targets cannot pass a buffer or a
 * texture, so a function is rendered once per set of resources it is called with.
 */
struct GpuBody {
    GpuBody(GpuEmitter& emitter, const GpuFunction* function, std::string file, std::vector<std::optional<GpuValue>> resources = {},
            std::string symbol = {});

    /** The function's definition. */
    std::string emit();
    /** A global constant's value: a number, vector or matrix, or an array of them written as `[a, b, c]`. */
    GpuValue constant(const Expr& expression, const std::optional<GpuType>& expected);

private:
    GpuEmitter& emitter;
    const GpuFunction* function;
    std::string file;
    std::vector<std::optional<GpuValue>> resources;
    std::string symbol;
    const GpuProgram& program;
    GpuTarget target;
    std::string code;
    std::vector<std::map<std::string, GpuValue>> scopes;
    int localId = 0;
    int indentation = 0;
    int loops = 0;

    GpuSite site(const Expr& expression) const { return GpuSite{file, expression.line()}; }
    GpuSite site(const Stmt& statement) const { return GpuSite{file, statement.line()}; }
    void line(const std::string& text);
    template <class Body>
    bool block(const std::string& header, Body body);
    std::string temporary();
    std::optional<GpuValue> lookup(const std::string& name) const;
    void bind(const std::string& name, const GpuValue& value, const GpuSite& site);
    GpuValue declare(const std::string& name, const GpuValue& initializer, bool mutable_, const GpuSite& site);

    bool statements(const std::vector<Stmt>& statements);
    GpuValue initializer(const Expr& expr, const std::optional<GpuType>& type, const GpuSite& site);
    bool statement(const Stmt& stmt);
    std::string condition(const Expr& expr);
    void loop(const std::string& header, const std::vector<Stmt>& body);
    void forRange(const StmtFor& stmt, const GpuSite& site);
    bool match(const StmtWhen& stmt);
    std::pair<const GpuCase*, std::vector<Expr>> enumPattern(const GpuAggregate& aggregate, const Expr& pattern);
    void assign(const Expr& target, const Expr& expr, const std::optional<TokenType>& compound, const GpuSite& site);
    std::optional<GpuType> annotation(const TypeAnnotation& annotation, const GpuSite& site) const;

    GpuValue expression(const Expr& expr, const std::optional<GpuType>& expected = std::nullopt, bool effectAllowed = false, bool resource = false);
    GpuValue integer(const ExprIntLiteral& expr, const std::optional<GpuType>& expected, const GpuSite& site, bool negated = false);
    GpuValue floating(const ExprDoubleLiteral& expr, const GpuSite& site);
    GpuValue unary(const ExprUnary& expr, const std::optional<GpuType>& expected, const GpuSite& site);
    GpuValue binary(const ExprBinary& expr, const std::optional<GpuType>& expected, const GpuSite& site);
    std::string render(TokenType op, const GpuValue& left, const GpuValue& right, const GpuType& result) const;
    std::string multiply(const GpuValue& left, const GpuValue& right) const;
    std::string spread(const GpuValue& value, int32_t width) const;
    std::string converted(const GpuType& type, const std::string& code) const;
    GpuType checkBinary(TokenType op, const GpuType& left, const GpuType& right, const GpuSite& site) const;
    GpuValue increment(const ExprIncDec& expr, const GpuSite& site);
    GpuValue member(const ExprMember& expr, const GpuSite& site);
    GpuValue index(const ExprIndex& expr, const GpuSite& site);
    const GpuAggregate* staticAggregate(const Expr& target) const;
    GpuValue method(const ExprMethodCall& expr, const GpuSite& site, bool effectAllowed);
    std::optional<std::pair<const GpuAggregate*, std::string>> qualifiedMember(const std::string& name) const;
    GpuValue staticCall(const GpuAggregate& owner, const std::string& name, const std::vector<Expr>& args, const GpuSite& site);
    GpuValue call(const GpuFunction& callee, const std::optional<GpuValue>& receiver, const std::vector<Expr>& args, const GpuSite& site);
    const GpuCase& findCase(const GpuAggregate& aggregate, const std::string& name, const GpuSite& site) const;
    GpuValue makeCase(const GpuAggregate& aggregate, const std::string& name, const std::vector<Expr>& args, const GpuSite& site);
    GpuValue construct(const GpuType& type, const std::vector<Expr>& args, const GpuSite& site);
    std::vector<std::string> arguments(const std::vector<Expr>& args, const std::vector<GpuType>& types, const GpuSite& site);

    std::pair<GpuType, std::vector<std::string>> generic(const std::vector<Expr>& args, bool integers, const GpuSite& site, const std::string& name);
    GpuValue intrinsic(const std::string& name, const std::vector<Expr>& args, const std::optional<GpuType>& expected, bool effectAllowed,
                       const GpuSite& site);
    GpuValue atomic(const std::string& name, const std::vector<Expr>& args, bool effectAllowed, const GpuSite& site);
    GpuValue textureMethod(const GpuValue& texture, const std::string& name, const std::vector<Expr>& args, bool effectAllowed,
                           const GpuSite& site);
};

}  // namespace azora
