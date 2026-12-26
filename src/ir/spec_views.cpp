// Which spec parameters a function only looks at.
#include "ir/spec_views.h"

#include "base/failure.h"
#include "ir/ir_optimizer.h"

#include <algorithm>

namespace azora {

/**
 * What one body does with one parameter. The locals declared as the same view
 * (`let same = shape.&`) count as the parameter, wherever they stand.
 */
struct SpecViews::Looker {
    SpecViews& views;
    OrderedSet<std::string> names;
    /** The parameter is given by value, so what it shows is another's to change. */
    bool given = false;
    /** The body may change the pack all the same. */
    bool changes = false;
    /** A name was added that code already passed over may use. */
    bool grew = false;

    bool onlyLooks(const std::vector<IrStmt>& body) {
        do {
            grew = false;
            if (!all(body)) return false;
        } while (grew);
        return true;
    }

    bool all(const std::vector<IrStmt>& stmts) {
        for (const IrStmt& stmt : stmts) {
            if (!looks(stmt)) return false;
        }
        return true;
    }

    bool all(const std::optional<std::vector<IrStmt>>& stmts) { return !stmts || all(*stmts); }

    bool all(const std::vector<IrExpr>& exprs) {
        for (const IrExpr& expr : exprs) {
            if (!looks(expr)) return false;
        }
        return true;
    }

    bool unnamed(const std::vector<IrStmt>& stmts) const {
        OrderedSet<std::string> used = IrOptimizer().referencedNames(stmts);
        for (const std::string& name : names) {
            if (used.contains(name)) return false;
        }
        return true;
    }

    /** `let name = initializer`: either nothing of the view is left in the local, or the local is the view. */
    bool declares(const std::string& name, const IrExpr& initializer, bool owns, bool deferred) {
        if (looks(initializer)) return true;
        if (owns || deferred || !looks(initializer, true)) return false;
        if (names.add(name)) grew = true;
        return true;
    }

    bool looks(const IrStmt& stmt) {
        switch (stmt.kind()) {
        case IrStmtKind::None:
        case IrStmtKind::Break:
        case IrStmtKind::Continue: return true;
        case IrStmtKind::VarDecl: {
            const IrStmtVarDecl& s = cast<IrStmtVarDecl>(stmt);
            return declares(s.name, s.initializer, s.ownsValue, s.lazy || s.reactiveLifetime);
        }
        case IrStmtKind::FinDecl: {
            const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
            return declares(s.name, s.initializer, s.ownsValue, s.lazy || s.reactiveLifetime);
        }
        case IrStmtKind::LetDecl: {
            const IrStmtLetDecl& s = cast<IrStmtLetDecl>(stmt);
            return declares(s.name, s.initializer, s.ownsValue, s.lazy || s.reactiveLifetime);
        }
        case IrStmtKind::Assignment: {
            const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
            return !names.contains(s.name) && looks(s.value);
        }
        case IrStmtKind::Exchange: {
            const IrStmtExchange& s = cast<IrStmtExchange>(stmt);
            return looks(s.left) && looks(s.right);
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
            return looks(s.target) && looks(s.index) && looks(s.value);
        }
        case IrStmtKind::MemberAssign: {
            const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
            return looks(s.target) && looks(s.value);
        }
        case IrStmtKind::Return: return looks(cast<IrStmtReturn>(stmt).value);
        case IrStmtKind::ExprStmt: return looks(cast<IrStmtExprStmt>(stmt).expr, true);
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            return looks(s.condition) && all(s.thenBranch) && all(s.elseBranch);
        }
        case IrStmtKind::Scope: return all(cast<IrStmtScope>(stmt).body);
        case IrStmtKind::Assert: {
            const IrStmtAssert& s = cast<IrStmtAssert>(stmt);
            return looks(s.condition) && looks(s.message);
        }
        case IrStmtKind::Trace: {
            const IrStmtTrace& s = cast<IrStmtTrace>(stmt);
            return looks(s.level) && looks(s.message);
        }
        case IrStmtKind::While: {
            const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
            return looks(s.condition) && all(s.body);
        }
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            return looks(s.start) && looks(s.end) && looks(s.step) && all(s.body);
        }
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
            return looks(s.iterable) && all(s.body);
        }
        case IrStmtKind::Loop: return all(cast<IrStmtLoop>(stmt).body);
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            // What a `when` asks about is compared, and stays where it is.
            if (!looks(s.scrutinee, true) || !all(s.elseBranch)) return false;
            for (const IrWhenBranch& branch : s.branches) {
                if (!all(branch.patterns) || !all(branch.body)) return false;
            }
            return true;
        }
        case IrStmtKind::Throw: return looks(cast<IrStmtThrow>(stmt).value);
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            return all(s.body) && all(s.catchBody);
        }
        case IrStmtKind::Defer: return all(cast<IrStmtDefer>(stmt).body);
        // An effect runs again after the call that set it up.
        case IrStmtKind::Effect: {
            const IrStmtEffect& s = cast<IrStmtEffect>(stmt);
            return looks(s.condition) && unnamed(s.body);
        }
        // A generator goes on running after the call that made it.
        case IrStmtKind::Yield: return false;
        }
        AZORA_UNREACHABLE();
    }

    /**
     * Whether nothing of the view outlives [expr] but, where [looked], the
     * value of [expr] itself: the code around it looks at that and is done.
     */
    bool looks(const IrExpr& expr, bool looked = false) {
        switch (expr.kind()) {
        case IrExprKind::None:
        case IrExprKind::UnitLiteral:
        case IrExprKind::IntLiteral:
        case IrExprKind::DoubleLiteral:
        case IrExprKind::StringLiteral:
        case IrExprKind::EnumLiteral:
        case IrExprKind::BoolLiteral:
        case IrExprKind::CharLiteral:
        case IrExprKind::SlotPattern: return true;
        case IrExprKind::Var: return looked || !names.contains(cast<IrExprVar>(expr).name);
        case IrExprKind::IncDec: return true;
        // A member called through a view is given the pack, never the view.
        case IrExprKind::Member: return looks(cast<IrExprMember>(expr).target, true);
        case IrExprKind::MethodCall: {
            const IrExprMethodCall& e = cast<IrExprMethodCall>(expr);
            if (!looks(e.target, true)) return false;
            if (views.mayChange(typeOf(e.target), e.name)) changed(e.target);
            const IrTypeNamed* spec = irAs<IrTypeNamed>(typeOf(e.target));
            for (size_t i = 0; i < e.args.size(); i++) {
                if (!looks(e.args[i], spec && views.memberLooksOnly(spec->name, e.name, (int32_t)i))) return false;
                if (spec && (views.memberBorrows(spec->name, e.name, (int32_t)i) || views.memberChanges(spec->name, e.name, (int32_t)i))) changed(e.args[i]);
            }
            return true;
        }
        case IrExprKind::Call: return looks(cast<IrExprCall>(expr), looked);
        case IrExprKind::Binary: {
            const IrExprBinary& e = cast<IrExprBinary>(expr);
            bool compares = irIs<IrTypeBool>(e.type);
            return looks(e.left, compares) && looks(e.right, compares);
        }
        case IrExprKind::Unary: return looks(cast<IrExprUnary>(expr).operand);
        case IrExprKind::Index: {
            const IrExprIndex& e = cast<IrExprIndex>(expr);
            return looks(e.target) && looks(e.index);
        }
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
            return looks(e.condition) && looks(e.thenExpr, looked) && looks(e.elseExpr, looked);
        }
        case IrExprKind::CatchExpr: {
            const IrExprCatchExpr& e = cast<IrExprCatchExpr>(expr);
            return looks(e.expr, looked) && looks(e.fallback, looked);
        }
        case IrExprKind::NumCast: {
            const IrExprNumCast& e = cast<IrExprNumCast>(expr);
            // The pack a view shows is read out of it, and the view is done with.
            const IrTypeNamed* shown = irAs<IrTypeNamed>(e.type);
            bool opened = shown && !views.isSpec(e.type) && views.isSpec(typeOf(e.value));
            return looks(e.value, looked || opened);
        }
        case IrExprKind::ArrayLiteral: return all(cast<IrExprArrayLiteral>(expr).elements);
        case IrExprKind::SetLit: return all(cast<IrExprSetLit>(expr).elements);
        case IrExprKind::TupleLit: return all(cast<IrExprTupleLit>(expr).elements);
        case IrExprKind::VariantLit: return all(cast<IrExprVariantLit>(expr).elements);
        case IrExprKind::StructCtor: return all(cast<IrExprStructCtor>(expr).args);
        case IrExprKind::MapLit:
            for (const auto& [key, value] : cast<IrExprMapLit>(expr).entries) {
                if (!looks(key) || !looks(value)) return false;
            }
            return true;
        case IrExprKind::StringTemplate:
            for (const IrTemplatePart& part : cast<IrExprStringTemplate>(expr).parts) {
                if (!part.isLiteral && !looks(part.expr)) return false;
            }
            return true;
        case IrExprKind::TupleAccess: return looks(cast<IrExprTupleAccess>(expr).target);
        case IrExprKind::EnumToString: return looks(cast<IrExprEnumToString>(expr).value);
        case IrExprKind::Await: return looks(cast<IrExprAwait>(expr).value);
        case IrExprKind::Spread: return looks(cast<IrExprSpread>(expr).array);
        // A closure may be called at any time.
        case IrExprKind::Lambda: {
            const IrExprLambda& e = cast<IrExprLambda>(expr);
            for (const std::string& name : names) {
                if (e.byRefCaptures.contains(name) || e.valueCaptures.contains(name)) return false;
            }
            for (const auto& [_, value] : e.captureInitializers) {
                if (!looks(value)) return false;
            }
            return unnamed(e.body);
        }
        }
        AZORA_UNREACHABLE();
    }

    /** What [value] shows is changed. */
    void changed(const IrExpr& value) {
        if (given && !looks(value)) changes = true;
    }

    bool looks(const IrExprCall& call, bool looked) {
        // The ownership pass's marks around an argument and a result are the value itself.
        if (call.name == "__temporary" || call.name == "__temporaryUnlessReturned" || call.name == "__cellResult") {
            return call.args.size() == 1 && looks(call.args[0], looked);
        }
        if (call.name == "__held") return call.args.size() == 2 && looks(call.args[1], looked);
        bool spread = false;
        for (const IrExpr& arg : call.args) spread = spread || is<IrExprSpread>(arg);
        for (size_t i = 0; i < call.args.size(); i++) {
            bool looksOnly = false;
            // What a spread leaves after it has no fixed place.
            if (spread) {
                looksOnly = false;
            } else if (call.receiver) {
                // A closure is told whether it is given a spec's value or lent it, and one it is lent stays where it is.
                const IrTypeFunction* closure = irAs<IrTypeFunction>(typeOf(call.receiver));
                looksOnly = (closure && i < closure->params.size() && views.isSpec(closure->params[i])) || views.closuresLookOnly((int32_t)i);
                if (closure && closure->exclusive.contains((int32_t)i)) changed(call.args[i]);
            } else {
                looksOnly = views.looksOnly(call.name, (int32_t)i) || (i == 0 && call.name == "__isCheck");
                const OrderedSet<int32_t>* borrowed = views.borrowing.get(call.name);
                if ((borrowed && borrowed->contains((int32_t)i)) || views.changes(call.name, (int32_t)i)) changed(call.args[i]);
            }
            if (!looks(call.args[i], looksOnly)) return false;
        }
        return looks(call.receiver);
    }
};

SpecViews::SpecViews(const IrProgram& program, const Facts& given, bool open)
    : openMembers(open), openClosures(open) {
    for (const IrSpecTable& table : program.specTables) {
        specs.add(table.specName);
        for (const IrSpecMethod& method : table.methods) {
            if (method.changesValue) changing.getOrPut(table.specName, {}).add(method.name);
        }
        OrderedMap<std::string, OrderedSet<std::string>>& byMember = members.getOrPut(table.specName, {});
        for (const IrSpecImpl& impl : table.impls) {
            for (const auto& [member, function] : impl.methodFuncs) byMember.getOrPut(member, {}).add(function);
        }
    }
    if (specs.empty()) return;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelGlobal* global = as<IrTopLevelGlobal>(item)) code.push_back(global->stmt);
        if (const IrTopLevelTest* test = as<IrTopLevelTest>(item)) code.insert(code.end(), test->body.begin(), test->body.end());
        if (const IrTopLevelStruct* pack = as<IrTopLevelStruct>(item)) otherTypes.add(pack->name);
        if (const IrTopLevelEnum* choice = as<IrTopLevelEnum>(item)) otherTypes.add(choice->name);
        const IrTopLevelFunc* top = as<IrTopLevelFunc>(item);
        if (!top) continue;
        const IrFunction& f = top->function;
        code.insert(code.end(), f.body.begin(), f.body.end());
        if (!f.exclusiveParams.empty()) borrowing.set(f.name, f.exclusiveParams);
        if (f.isPrecompiled) {
            // Its closures are as unseen as its body.
            openClosures = true;
            if (const OrderedSet<int32_t>* told = given.looked.get(f.name)) known.looked.set(f.name, *told);
            if (const OrderedSet<int32_t>* told = given.changed.get(f.name)) known.changed.set(f.name, *told);
            continue;
        }
        // A task may still run when its call has returned.
        if (f.isTask || f.isReactive || f.body.empty()) continue;
        // A type parameter's erased slot is given a view where its call binds it to a spec.
        OrderedSet<int32_t> candidates;
        for (size_t i = 0; i < f.params.size(); i++) {
            if (isSpec(f.params[i].second) || irIs<IrTypeAny>(f.params[i].second)) candidates.add((int32_t)i);
        }
        if (candidates.empty()) continue;
        known.looked.set(f.name, candidates);
        functions.push_back(&f);
    }
    settle();
}

bool SpecViews::isSpec(const IrType& type) const {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    const IrTypeNamed* named = irAs<IrTypeNamed>(optional ? optional->inner : type);
    return named && specs.contains(named->name);
}

bool SpecViews::mayChange(const IrType& spec, const std::string& member) const {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(spec);
    const IrTypeNamed* named = irAs<IrTypeNamed>(optional ? optional->inner : spec);
    const OrderedSet<std::string>* members = named ? changing.get(named->name) : nullptr;
    return members && members->contains(member);
}

bool SpecViews::mayBeSpec(const IrType& type) const {
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) return !otherTypes.contains(named->name);
    return irIs<IrTypeAny>(type) || irIs<IrTypeNullable>(type);
}

bool SpecViews::looksOnly(const std::string& function, int32_t index) const {
    const OrderedSet<int32_t>* found = known.looked.get(function);
    return found && found->contains(index);
}

bool SpecViews::changes(const std::string& function, int32_t index) const {
    const OrderedSet<int32_t>* found = known.changed.get(function);
    return found && found->contains(index);
}

const OrderedSet<std::string>* SpecViews::implementers(const std::string& spec, const std::string& member) const {
    const OrderedMap<std::string, OrderedSet<std::string>>* byMember = members.get(spec);
    return byMember ? byMember->get(member) : nullptr;
}

bool SpecViews::memberChanges(const std::string& spec, const std::string& member, int32_t index) const {
    const OrderedSet<std::string>* functions = implementers(spec, member);
    return functions && std::any_of(functions->begin(), functions->end(), [&](const std::string& f) { return changes(f, index + 1); });
}

bool SpecViews::memberBorrows(const std::string& spec, const std::string& member, int32_t index) const {
    const OrderedSet<std::string>* functions = implementers(spec, member);
    return functions && std::any_of(functions->begin(), functions->end(), [&](const std::string& f) {
        const OrderedSet<int32_t>* borrowed = borrowing.get(f);
        return borrowed && borrowed->contains(index + 1);
    });
}

bool SpecViews::memberLooksOnly(const std::string& spec, const std::string& member, int32_t index) const {
    if (openMembers) return false;
    const OrderedSet<std::string>* functions = implementers(spec, member);
    if (!functions) return false;
    // An implementer's function takes the pack before the member's own arguments.
    for (const std::string& function : *functions) {
        if (!looksOnly(function, index + 1)) return false;
    }
    return true;
}

bool SpecViews::closuresLookOnly(int32_t index) {
    if (openClosures) return false;
    if (!closures) {
        closures.emplace();
        IrOptimizer walker;
        for (const IrStmt& stmt : code) walker.forEachLambda(stmt, [&](const IrExprLambda& lambda) { closures->push_back(&lambda); });
        settle();
    }
    return !closuresKeep.contains(index);
}

void SpecViews::settle() {
    for (bool changed = true; changed;) {
        changed = false;
        for (const IrFunction* f : functions) {
            OrderedSet<int32_t> found = *known.looked.get(f->name);
            OrderedSet<int32_t> left;
            OrderedSet<int32_t> changing;
            for (int32_t index : found) {
                bool given = !f->exclusiveParams.contains(index) && !f->refParams.contains(index) && !f->shownParams.contains(index);
                Looker looker{*this, {f->params[(size_t)index].first}, given};
                if (looker.onlyLooks(f->body)) left.add(index);
                if (looker.changes) changing.add(index);
            }
            const OrderedSet<int32_t>* before = known.changed.get(f->name);
            if (changing.size() > (before ? before->size() : 0)) {
                known.changed.set(f->name, changing);
                changed = true;
            }
            if (left.size() == found.size()) continue;
            known.looked.set(f->name, left);
            changed = true;
        }
        if (!closures) continue;
        for (size_t at = 0; at < closures->size(); at++) {
            const IrExprLambda& lambda = *(*closures)[at];
            for (size_t i = 0; i < lambda.params.size(); i++) {
                if (closuresKeep.contains((int32_t)i) || !mayBeSpec(lambda.params[i].second)) continue;
                Looker looker{*this, {lambda.params[i].first}};
                if (looker.onlyLooks(lambda.body)) continue;
                closuresKeep.add((int32_t)i);
                changed = true;
            }
        }
    }
}

}  // namespace azora
