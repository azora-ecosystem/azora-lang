// Local-name analysis (see local_names.h).
#include "frontend/local_names.h"

namespace azora {

namespace {

struct Names {
    OrderedSet<std::string> all;
    OrderedSet<std::string> closures;

    void add(const std::string& name) { all.add(name); }

    template <typename Declaration>
    void binding(const Declaration& d) {
        all.add(d.name);
        if (is<TypeRefFunction>(d.type.ref) || is<ExprLambda>(d.initializer)) closures.add(d.name);
    }
};

void visitAll(const std::vector<Stmt>& body, Names& names);

void visit(const Stmt& s, Names& names) {
    switch (s.kind()) {
        case StmtKind::VarDecl: names.binding(cast<StmtVarDecl>(s)); break;
        case StmtKind::FinDecl: names.binding(cast<StmtFinDecl>(s)); break;
        case StmtKind::LetDecl: names.binding(cast<StmtLetDecl>(s)); break;
        case StmtKind::InlineFin: names.binding(cast<StmtInlineFin>(s)); break;
        case StmtKind::InlineLet: names.binding(cast<StmtInlineLet>(s)); break;
        case StmtKind::InlineVar: names.binding(cast<StmtInlineVar>(s)); break;
        case StmtKind::RemDecl: names.add(cast<StmtRemDecl>(s).name); break;
        case StmtKind::For: {
            const StmtFor& f = cast<StmtFor>(s);
            names.add(f.name);
            if (f.indexName) names.add(*f.indexName);
            visitAll(f.body, names);
            break;
        }
        case StmtKind::InlineFor: {
            const StmtInlineFor& f = cast<StmtInlineFor>(s);
            names.add(f.name);
            if (f.indexName) names.add(*f.indexName);
            visitAll(f.body, names);
            break;
        }
        case StmtKind::Try: {
            const StmtTry& t = cast<StmtTry>(s);
            if (t.catchName) names.add(*t.catchName);
            visitAll(t.body, names);
            if (t.catchBody) visitAll(*t.catchBody, names);
            break;
        }
        case StmtKind::If:
            visitAll(cast<StmtIf>(s).thenBranch, names);
            if (cast<StmtIf>(s).elseBranch) visitAll(*cast<StmtIf>(s).elseBranch, names);
            break;
        case StmtKind::InlineIf:
            visitAll(cast<StmtInlineIf>(s).thenBranch, names);
            if (cast<StmtInlineIf>(s).elseBranch) visitAll(*cast<StmtInlineIf>(s).elseBranch, names);
            break;
        case StmtKind::DeepInlineIf:
            visitAll(cast<StmtDeepInlineIf>(s).thenBranch, names);
            if (cast<StmtDeepInlineIf>(s).elseBranch) visitAll(*cast<StmtDeepInlineIf>(s).elseBranch, names);
            break;
        case StmtKind::While: visitAll(cast<StmtWhile>(s).body, names); break;
        case StmtKind::Loop: visitAll(cast<StmtLoop>(s).body, names); break;
        case StmtKind::Scope: visitAll(cast<StmtScope>(s).body, names); break;
        case StmtKind::InlineBlock: visitAll(cast<StmtInlineBlock>(s).body, names); break;
        case StmtKind::DeepInlineBlock: visitAll(cast<StmtDeepInlineBlock>(s).body, names); break;
        case StmtKind::Defer: visitAll(cast<StmtDefer>(s).body, names); break;
        case StmtKind::Effect: visitAll(cast<StmtEffect>(s).body, names); break;
        case StmtKind::UsingContext: visitAll(cast<StmtUsingContext>(s).body, names); break;
        case StmtKind::When: {
            const StmtWhen& w = cast<StmtWhen>(s);
            for (const WhenBranch& b : w.branches) visitAll(b.body, names);
            if (w.elseBranch) visitAll(*w.elseBranch, names);
            break;
        }
        case StmtKind::NoInline: visit(cast<StmtNoInline>(s).stmt, names); break;
        default: break;
    }
}

void visitAll(const std::vector<Stmt>& body, Names& names) {
    for (const Stmt& s : body) visit(s, names);
}

}  // namespace

OrderedSet<std::string> localNamesDeclaredIn(const std::vector<Stmt>& body) {
    Names names;
    visitAll(body, names);
    return std::move(names.all);
}

OrderedSet<std::string> closuresDeclaredIn(const std::vector<Stmt>& body) {
    Names names;
    visitAll(body, names);
    return std::move(names.closures);
}

}  // namespace azora
