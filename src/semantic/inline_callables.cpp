// Inlining of blocks passed to `inline` parameters (see inline_callables.h).
//
// Runs on the checked tree, so every backend gets it and what is spliced has
// already been resolved. This file finds the calls; inline_expansion.cpp says
// what one of them stands for.
#include "semantic/inline_callables.h"

#include "base/text.h"
#include "frontend/ast_rewriter.h"
#include "ir/ir_type.h"
#include "semantic/inline_expansion.h"

#include <unordered_map>

namespace azora {
namespace InlineCallables {

namespace {

/** A member or function that takes an `inline` block, and its body with the calls inside it already expanded. */
struct Callee {
    const FuncDecl* decl = nullptr;
    /** Whether the declaration has type parameters of its own, or its type has: its body is written in terms of them. */
    bool generic = false;
    bool ready = false;
    bool expanding = false;
    std::vector<Stmt> body;
    BodyNames names;
};

struct Rewriter {
    Arena& arena;
    SymbolTable& table;
    std::unordered_map<std::string, Callee> callees;
    std::unordered_set<std::string> ambiguous;
    std::unordered_set<std::string> properties;

    static std::string key(const std::string& owner, const std::string& name) { return owner + "." + name; }

    void collect(const Program& program) {
        auto consider = [&](const std::string& owner, const FuncDecl& decl, bool generic) {
            if (decl.memberCallStyle == MemberCallStyle::PROPERTY) properties.insert(decl.name);
            if (decl.body.empty()) return;
            bool any = false;
            for (const Param& p : decl.params) any = any || isInlineParam(p);
            if (!any) return;
            std::string k = key(owner, decl.name);
            Callee callee;
            callee.decl = &decl;
            callee.generic = generic || !decl.typeParams.empty() || decl.variadicParam.has_value();
            if (!callees.emplace(k, std::move(callee)).second) ambiguous.insert(k);
        };
        for (const TopLevel& item : program.items) {
            if (const TopLevelFunc* f = as<TopLevelFunc>(item)) {
                consider("", f->decl, false);
            } else if (const TopLevelImpl* impl = as<TopLevelImpl>(item)) {
                const StructType* owner = table.lookupStruct(impl->typeName);
                bool generic = !impl->typeParams.empty() || impl->variadicParam || (owner && !owner->typeParams.empty());
                for (const FuncDecl& m : impl->methods) consider(impl->typeName, m, generic);
            }
        }
        for (const std::string& k : ambiguous) callees.erase(k);
    }

    /** The callee a call's block was checked against, when its body can stand for the call. */
    Callee* calleeOf(const std::vector<Expr>& args) {
        const ExprLambda* block = nullptr;
        for (const Expr& arg : args) {
            if ((block = as<ExprLambda>(arg))) break;
        }
        const SymbolTable::InlineTarget* target = block ? table.lookupInlineTarget(*block) : nullptr;
        if (!target || target->shared) return nullptr;
        auto found = callees.find(key(target->owner, target->name));
        if (found == callees.end()) return nullptr;
        Callee& callee = found->second;
        const FuncDecl& decl = *callee.decl;
        if (callee.generic || callee.expanding || decl.isTask || decl.isReactive || decl.contextualParams > 0 || !returnsNothing(target->function)) {
            return nullptr;
        }
        bool isMember = !target->owner.empty();
        if (isMember && (!decl.declaresReceiver || decl.receiverModifier == ParamModifier::NONE)) return nullptr;
        if (!callee.ready) {
            callee.ready = true;
            callee.expanding = true;
            callee.body = function(decl);
            callee.names = BodyNames::of(arena, callee.body);
            callee.expanding = false;
        }
        return &callee;
    }

    bool returnsNothing(const std::string& function) {
        const FunctionSymbol* symbol = table.lookupFunction(function);
        return symbol && irEquals(symbol->returnType, IrTypes::unit());
    }

    /** A function's body with every expandable call in it expanded. */
    std::vector<Stmt> function(const FuncDecl& decl) {
        std::optional<EnclosingFunction> enclosing;
        auto around = [&]() -> EnclosingFunction& {
            if (!enclosing) {
                enclosing.emplace();
                enclosing->declared = BodyNames::of(arena, decl.body).declared;
                for (const Param& p : decl.params) enclosing->declared.insert(p.name);
                enclosing->declared.insert(decl.receiverName);
            }
            return *enclosing;
        };
        AstRewriter rw(arena);
        // Only statements are walked: a call in the middle of an expression has nowhere to put statements.
        rw.onExpr = [](AstRewriter&, const Expr& e) { return e; };
        rw.onStmt = [&](AstRewriter& w, const Stmt& s) {
            Stmt copy = w.baseStmt(s);
            table.carryLateBinding(s, copy);
            return copy;
        };
        rw.onExpandStmt = [&](AstRewriter& w, const Stmt& s) -> std::vector<Stmt> {
            if (const StmtExprStmt* statement = as<StmtExprStmt>(s)) {
                if (std::optional<std::vector<Stmt>> expanded = expandCall(w, statement->expr, around)) return *expanded;
                return {s};
            }
            return w.baseExpandStmt(s);
        };
        return rw.stmts(decl.body);
    }

    template <typename Around>
    std::optional<std::vector<Stmt>> expandCall(AstRewriter& rw, const Expr& e, Around& around) {
        const ExprMethodCall* method = as<ExprMethodCall>(e);
        const ExprCall* called = as<ExprCall>(e);
        if (called && called->receiver) return std::nullopt;
        if (!method && !called) return std::nullopt;
        const std::vector<Expr>& written = method ? method->args : called->args;
        Callee* callee = calleeOf(written);
        if (!callee) return std::nullopt;
        // The calls inside the block first, so each is expanded in the terms it was written in.
        std::vector<Expr> args = written;
        for (Expr& arg : args) {
            const ExprLambda* block = as<ExprLambda>(arg);
            if (!block) continue;
            ExprLambda c = *block;
            c.body = rw.stmts(c.body);
            arg = make(arena, std::move(c));
        }
        InlineCall call{method ? method->target : Expr{}, args, method ? method->line : called->line, method ? method->column : called->column};
        return expand(arena, table, *callee->decl, callee->body, callee->names, call, around(), properties);
    }

    /** Reports each block of [body] still a closure whose `break` or `continue` leaves it. */
    void checkLeaves(const std::vector<Stmt>& body, std::vector<std::string>& errors) {
        AstRewriter walk(arena);
        walk.onExpr = [&](AstRewriter& w, const Expr& e) {
            if (const ExprLambda* lambda = as<ExprLambda>(e)) {
                if (const SymbolTable::BlockLeave* leave = table.lookupBlockLeave(*lambda)) {
                    errors.push_back("line " + str(leave->line) + ": '" + leave->word +
                                     "' leaves this block, but the call it is given to cannot run it in place, so the block is a closure; "
                                     "write 'return' to leave the block, or walk with a loop");
                }
            }
            return w.baseExpr(e);
        };
        walk.stmts(body);
    }
};

}  // namespace

Program apply(Arena& arena, const Program& program, SymbolTable& table, std::vector<std::string>& errors) {
    if (!table.hasInlineTargets()) return program;
    Rewriter rewriter{arena, table, {}, {}, {}};
    rewriter.collect(program);
    Program out = program;
    auto rewritten = [&](FuncDecl& decl) {
        // A precompiled body is not lowered here, so nothing is spliced into it.
        if (decl.precompiled || decl.body.empty()) return;
        decl.body = rewriter.function(decl);
        if (table.hasBlockLeaves()) rewriter.checkLeaves(decl.body, errors);
    };
    for (TopLevel& item : out.items) {
        if (const TopLevelFunc* f = as<TopLevelFunc>(item)) {
            TopLevelFunc c = *f;
            rewritten(c.decl);
            item = make(arena, std::move(c));
        } else if (const TopLevelImpl* impl = as<TopLevelImpl>(item)) {
            TopLevelImpl c = *impl;
            for (FuncDecl& m : c.methods) rewritten(m);
            item = make(arena, std::move(c));
        }
    }
    return out;
}

}  // namespace InlineCallables
}  // namespace azora
