#include "ir/value_copies.h"

#include "base/ordered.h"
#include "base/text.h"
#include "ir/ir_rewriter.h"
#include "ir/ownership_cleanup.h"

#include <algorithm>
#include <deque>
#include <optional>
#include <utility>

namespace azora {
namespace ValueCopies {

namespace {

using IrRewriting::Rewriter;
using IrRewriting::Stmts;

/** The dispatcher that copies a value by its type's descriptor. */
constexpr const char* CLONE = "__witness_clone";
/** What the name of a type argument nobody named starts with. */
constexpr const char* UNNAMED = "?";

/** What a type parameter nobody names an argument for is copied by: the descriptor the value holding it carries. */
struct Kind {
    std::string name;
    IrExpr descriptor;
};

struct Copier {
    Arena& arena;
    const std::function<bool(const IrType&)>& copied;
    const Facts& facts;
    const std::vector<std::pair<int32_t, IrType>>& describedTypes;
    OrderedMap<std::string, const IrTopLevelStruct*> packs;
    OrderedMap<std::string, const IrVariantShape*> variants;
    OrderedMap<std::string, IrSpecTable*> specs;
    /** The members `clone` a pack writes itself, by the pack's name. */
    OrderedMap<std::string, const IrFunction*> cloners;
    /** The packs that write a `dtor`, which says what becomes of the blocks their pointers lead to. */
    OrderedSet<std::string> destroyed;

    /** The function that copies each type, by its key; one is added before its body is made, for a type may hold itself. */
    OrderedMap<std::string, std::string> names;
    std::vector<IrTopLevel> made;
    /** The unnamed type arguments in the function being made. */
    std::vector<Kind> kinds;
    /** Whether a copy asks a descriptor how. */
    bool described = false;
    /** Whether a tuple's block has an owner, which a copy of it then has too. */
    bool ownsTuples = false;

    // -- Types -------------------------------------------------------------------------------

    /** [type] with [params] replaced by [args]; one without an argument stays named. */
    IrType substituted(const IrType& type, const std::vector<std::string>& params, const std::vector<IrType>& args) {
        if (!type || params.empty()) return type;
        switch (type.kind()) {
            case IrTypeKind::Named: {
                const IrTypeNamed& named = irCast<IrTypeNamed>(type);
                for (size_t i = 0; i < params.size(); i++) {
                    if (params[i] == named.name) return i < args.size() ? args[i] : type;
                }
                std::vector<IrType> own;
                for (const IrType& a : named.args) own.push_back(substituted(a, params, args));
                return make(arena, IrTypeNamed{named.name, std::move(own), named.constArgs});
            }
            case IrTypeKind::Array: {
                const IrTypeArray& array = irCast<IrTypeArray>(type);
                return make(arena, IrTypeArray{substituted(array.element, params, args), array.size, array.lent});
            }
            case IrTypeKind::Nullable: return make(arena, IrTypeNullable{substituted(irCast<IrTypeNullable>(type).inner, params, args)});
            case IrTypeKind::Tuple: {
                const IrTypeTuple& tuple = irCast<IrTypeTuple>(type);
                std::vector<IrType> elements;
                for (const IrType& e : tuple.elements) elements.push_back(substituted(e, params, args));
                return make(arena, IrTypeTuple{std::move(elements), tuple.lent});
            }
            case IrTypeKind::Pointer: {
                const IrTypePointer& pointer = irCast<IrTypePointer>(type);
                return make(arena, IrTypePointer{substituted(pointer.inner, params, args), pointer.mutable_, pointer.stored});
            }
            default: return type;
        }
    }

    /** What a part declared as [shape], stored as [stored], holds in a value whose type parameters are [args]. */
    IrType held(const IrType& shape, const IrType& stored, const std::vector<std::string>& params, const std::vector<IrType>& args) {
        return !shape || params.empty() ? stored : substituted(shape, params, args);
    }

    /** Whether [type] stands for an argument nobody named. */
    static bool unnamed(const IrType& type) {
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        return named && startsWith(named->name, UNNAMED);
    }

    /** Adds the unnamed arguments [type] mentions to [found]. */
    static void mentioned(const IrType& type, OrderedSet<std::string>& found) {
        if (unnamed(type)) {
            found.add(irCast<IrTypeNamed>(type).name);
        } else if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) {
            for (const IrType& a : named->args) mentioned(a, found);
        } else if (const IrTypeArray* array = irAs<IrTypeArray>(type)) {
            mentioned(array->element, found);
        } else if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(type)) {
            mentioned(nullable->inner, found);
        } else if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
            for (const IrType& e : tuple->elements) mentioned(e, found);
        } else if (const IrTypePointer* pointer = irAs<IrTypePointer>(type)) {
            mentioned(pointer->inner, found);
        }
    }

    /** [type] as code may name it: an unnamed argument is erased. */
    IrType spoken(const IrType& type) {
        OrderedSet<std::string> found;
        mentioned(type, found);
        std::vector<std::string> params;
        for (const std::string& name : found) params.push_back(name);
        return params.empty() ? type : substituted(type, params, std::vector<IrType>(params.size(), IrTypes::any()));
    }

    /** Whether a value of [type] is a block of its own, which a copy must have another of. */
    bool owns(const IrType& type) const {
        switch (type.kind()) {
            case IrTypeKind::Array:
            case IrTypeKind::Tuple:
            case IrTypeKind::Function:
                return true;
            case IrTypeKind::Nullable: return owns(irCast<IrTypeNullable>(type).inner);
            case IrTypeKind::Named: {
                const std::string& name = irCast<IrTypeNamed>(type).name;
                return unnamed(type) || packs.contains(name) || variants.contains(name) || specs.contains(name);
            }
            default: return false;
        }
    }

    /** The pointer a [type] is, or may be; none where it is something else. */
    static const IrTypePointer* pointerIn(const IrType& type) {
        const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
        return irAs<IrTypePointer>(optional ? optional->inner : type);
    }

    /**
     * Whether the block the pointer in [field] leads to is [pack]'s own, freed with it: a copy has another one then. A pack's
     * `dtor` settles that itself, and a weak reference owns nothing (as the backends' drops have it).
     */
    bool ownsBlock(const IrTopLevelStruct& pack, const IrField& field) const {
        return field.ownsValue && pointerIn(field.type) && !destroyed.contains(pack.name) && !contains(pack.name, "Weak");
    }

    /** Whether the backends cannot copy a [type] by themselves; [cloning]: each part by its own `clone`, not bit by bit. */
    bool needs(const IrType& type, bool cloning) {
        OrderedSet<std::string> within;
        return needs(type, cloning, within);
    }

    bool needs(const IrType& type, bool cloning, OrderedSet<std::string>& within) {
        switch (type.kind()) {
            case IrTypeKind::Array: return needs(irCast<IrTypeArray>(type).element, cloning, within);
            // Nor do the backends copy a pack that may be missing.
            case IrTypeKind::Nullable: {
                const IrType& inner = irCast<IrTypeNullable>(type).inner;
                return (irIs<IrTypeNamed>(inner) && owns(inner)) || needs(inner, cloning, within);
            }
            // The backends see a tuple as the address of its block, which a copy must not share.
            case IrTypeKind::Tuple: {
                const std::vector<IrType>& elements = irCast<IrTypeTuple>(type).elements;
                return ownsTuples || std::any_of(elements.begin(), elements.end(), [&](const IrType& e) { return owns(e); });
            }
            case IrTypeKind::Named: {
                const IrTypeNamed& named = irCast<IrTypeNamed>(type);
                if (unnamed(type) || specs.contains(named.name) || variants.contains(named.name)) return true;
                const IrTopLevelStruct* const* pack = packs.get(named.name);
                if (!pack || (*pack)->isUnion) return false;
                if (cloning && cloners.contains(named.name)) return true;
                if (!within.add(shown(type))) return false;
                std::vector<IrType> args = arguments(**pack, named, IrExpr{});
                for (size_t i = 0; i < (*pack)->fields.size(); i++) {
                    const IrField& field = (*pack)->fields[i];
                    if (!field.ownsValue) continue;
                    if (ownsBlock(**pack, field)) return true;
                    IrType part = held(field.ownershipType, field.type, (*pack)->typeParams, args);
                    // What an erased slot holds is no part the backends know of.
                    if (needs(part, cloning, within) || irIs<IrTypeTuple>(part) || (owns(part) && !irEquals(part, field.type))) return true;
                }
                return false;
            }
            default: return false;
        }
    }

    /**
     * The type arguments of [value], a [type] of [pack]; one that is not named is
     * described by the value itself, where the pack holds any.
     */
    std::vector<IrType> arguments(const IrTopLevelStruct& pack, const IrTypeNamed& type, const IrExpr& value) {
        std::vector<IrType> out;
        for (size_t i = 0; i < pack.typeParams.size(); i++) {
            if (i < type.args.size() && !irIs<IrTypeAny>(type.args[i])) {
                out.push_back(type.args[i]);
                continue;
            }
            std::string field = OwnershipCleanup::dropField(pack.typeParams[i]);
            bool carried = std::any_of(pack.fields.begin(), pack.fields.end(), [&](const IrField& f) { return f.name == field; });
            if (!carried) {
                out.push_back(IrTypes::any());
                continue;
            }
            std::string name = std::string(UNNAMED) + pack.name + "." + pack.typeParams[i] + "." + std::to_string(names.size());
            out.push_back(make(arena, IrTypeNamed{name, {}}));
            if (value) kinds.push_back(Kind{name, make(arena, IrExprMember{value, field, IrTypes::intType()})});
        }
        return out;
    }

    // -- Code --------------------------------------------------------------------------------

    IrExpr var(const std::string& name, const IrType& type) { return make(arena, IrExprVar{name, type}); }
    IrExpr call(const std::string& name, std::vector<IrExpr> args, const IrType& type) {
        return make(arena, IrExprCall{name, std::move(args), type});
    }
    IrExpr whole(int64_t value) { return make(arena, IrExprIntLiteral{value}); }
    IrExpr cast_(const IrExpr& value, const IrType& type) {
        return irEquals(typeOf(value), type) ? value : IrExpr(make(arena, IrExprNumCast{value, type}));
    }
    IrStmt answer(const IrExpr& value, const IrType& stored) { return make(arena, IrStmtReturn{cast_(value, stored)}); }

    /** How the unnamed argument [name] is copied, as a drop field says it. */
    IrExpr kindOf(const std::string& name) {
        for (size_t i = kinds.size(); i-- > 0;) {
            if (kinds[i].name == name) return kinds[i].descriptor;
        }
        return whole(0);
    }

    /** The witness descriptor of what drop descriptor [drop] describes; -1 for plain data. */
    IrExpr witnessOf(const IrExpr& drop) {
        described = true;
        IrType number = IrTypes::intType();
        IrExpr owned = make(arena, IrExprBinary{drop, IrBinaryOp::GT, whole(0), IrTypes::boolean()});
        IrExpr id = make(arena, IrExprBinary{drop, IrBinaryOp::SUB, whole(1), number});
        return make(arena, IrExprIfExpr{owned, id, make(arena, IrExprIntLiteral{-1}), number});
    }

    /** Whether a [type] stored as [stored], a `T` or a `T?`, is held in a cell. */
    static bool inCell(const IrType& type, const IrType& stored) {
        if (irIs<IrTypeAny>(stored)) return IrTypes::crossesInCell(type);
        const IrTypeNullable* seen = irAs<IrTypeNullable>(type);
        const IrTypeNullable* slot = irAs<IrTypeNullable>(stored);
        return seen && slot && irIs<IrTypeAny>(slot->inner) && IrTypes::crossesInCell(seen->inner);
    }

    /** A copy of [value], a part that holds a [type]. */
    IrExpr copy(const IrExpr& value, const IrType& type, bool cloning) {
        IrType stored = typeOf(value);
        // A number wider than its erased slot is in a cell: read as what it is and stored again, the copy has a cell of its own.
        if (!owns(type)) return inCell(type, stored) ? cast_(cast_(value, type), stored) : value;
        return copyOwned(value, type, cloning);
    }

    /** The same for a [type] that is a block of its own, or a pointer to one. */
    IrExpr copyOwned(const IrExpr& value, const IrType& type, bool cloning) {
        IrType stored = typeOf(value);
        if (unnamed(type)) return cast_(call(CLONE, {witnessOf(kindOf(irCast<IrTypeNamed>(type).name)), cast_(value, IrTypes::any())}, IrTypes::any()), stored);
        OrderedSet<std::string> open;
        mentioned(type, open);
        std::vector<IrExpr> args{value};
        for (const std::string& name : open) args.push_back(kindOf(name));
        return call(function(type, stored, cloning, open), std::move(args), stored);
    }

    /** The function that copies a [type] stored as [stored], given how to copy each of [open]; its code is made once. */
    std::string function(const IrType& type, const IrType& stored, bool cloning, const OrderedSet<std::string>& open) {
        std::string key = shown(type) + " as " + shown(stored) + (cloning ? " cloned" : "");
        if (const std::string* known = names.get(key)) return *known;
        std::string name = "__copy_value_" + std::to_string(names.size());
        names.set(key, name);
        std::vector<Kind> around = std::move(kinds);
        kinds = {};
        std::vector<IrParam> params{{"value", stored}};
        for (const std::string& kind : open) {
            std::string param = "kind" + std::to_string(kinds.size());
            params.emplace_back(param, IrTypes::intType());
            kinds.push_back(Kind{kind, var(param, IrTypes::intType())});
        }
        IrExpr value = var("value", stored);
        // A part that was moved out is null, and its copy is too.
        bool optional = irIs<IrTypeNullable>(stored) || irIs<IrTypeAny>(stored) || irIs<IrTypePointer>(stored);
        IrExpr asked = optional ? value : cast_(value, make(arena, IrTypeNullable{stored}));
        IrExpr absent = make(arena, IrExprBinary{asked, IrBinaryOp::EQ, var("__null", IrTypes::any()), IrTypes::boolean()});
        Stmts body{make(arena, IrStmtIf{absent, {answer(value, stored)}, std::nullopt})};
        fill(body, value, type, cloning);
        IrFunction f{name, std::move(params), stored, std::move(body)};
        f.refParams.add(0);
        made.push_back(make(arena, IrTopLevelFunc{std::move(f)}));
        kinds = std::move(around);
        return name;
    }

    /** Adds to [body] the code that answers a copy of [value], which holds a [type] and is there. */
    void fill(Stmts& body, const IrExpr& value, const IrType& type, bool cloning) {
        IrType stored = typeOf(value);
        if (const IrTypePointer* pointer = pointerIn(type)) {
            fillBlock(body, value, *pointer, stored, cloning);
            return;
        }
        if (irIs<IrTypeArray>(type)) {
            fillArray(body, irIs<IrTypeArray>(stored) ? value : cast_(value, spoken(type)), type, stored, cloning);
            return;
        }
        IrExpr typed = cast_(value, spoken(type));
        if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(type)) {
            // What a `T?` holds is read as it is: a cast would have to say which null it stands for.
            IrType held = spoken(nullable->inner);
            IrExpr present = irIs<IrTypeAny>(held) ? call("__nullCoalesce", {typed, var("__null", held)}, held) : cast_(typed, held);
            bool plain = irIs<IrTypeNamed>(nullable->inner) && owns(nullable->inner) && !needs(nullable->inner, cloning);
            IrExpr made = plain ? call("__isolated", {present}, typeOf(present)) : copy(present, nullable->inner, cloning);
            body.push_back(answer(cast_(made, typeOf(typed)), stored));
            return;
        }
        if (!needs(type, cloning)) {
            body.push_back(answer(call("__isolated", {typed}, typeOf(typed)), stored));
            return;
        }
        if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
            std::vector<IrExpr> parts;
            for (size_t i = 0; i < tuple->elements.size(); i++) {
                IrExpr part = make(arena, IrExprTupleAccess{typed, (int32_t)i, spoken(tuple->elements[i])});
                parts.push_back(tuple->lends(i) ? part : copy(part, tuple->elements[i], cloning));
            }
            IrExprTupleLit copied{std::move(parts), typeOf(typed)};
            for (size_t i = 0; ownsTuples && i < tuple->elements.size(); i++) {
                if (owns(tuple->elements[i]) && !tuple->lends(i)) copied.own(i);
            }
            body.push_back(answer(make(arena, std::move(copied)), stored));
            return;
        }
        const IrTypeNamed& named = irCast<IrTypeNamed>(type);
        if (specs.contains(named.name)) {
            body.push_back(answer(make(arena, IrExprMethodCall{typed, member(named.name), {}, typeOf(typed)}), stored));
        } else if (const IrVariantShape* const* shape = variants.get(named.name)) {
            fillCases(body, typed, named, **shape, stored, cloning);
        } else if (cloning && cloners.contains(named.name)) {
            body.push_back(answer(cloned(typed, named.name), stored));
        } else {
            fillFields(body, typed, named, stored, cloning);
        }
    }

    /** What [value]'s own `clone` answers. */
    IrExpr cloned(const IrExpr& value, const std::string& pack) {
        const IrFunction& function = **cloners.get(pack);
        std::vector<IrExpr> args{value};
        if (const std::vector<std::string>* params = facts.cloners.get(function.name)) {
            const std::vector<IrField>& fields = (*packs.get(pack))->fields;
            for (const std::string& param : *params) {
                std::string field = OwnershipCleanup::dropField(param);
                bool carried = std::any_of(fields.begin(), fields.end(), [&](const IrField& f) { return f.name == field; });
                args.push_back(witnessOf(carried ? IrExpr(make(arena, IrExprMember{value, field, IrTypes::intType()})) : whole(0)));
            }
        }
        return call(function.name, std::move(args), typeOf(value));
    }

    /** An array: its own block first, then a copy of what each slot holds. */
    void fillArray(Stmts& body, const IrExpr& value, const IrType& type, const IrType& stored, bool cloning) {
        const IrType& element = irCast<IrTypeArray>(type).element;
        IrType slot = irCast<IrTypeArray>(typeOf(value)).element;
        if (!owns(element) || (irEquals(slot, element) && !needs(element, cloning))) {
            body.push_back(answer(call("__isolated", {value}, typeOf(value)), stored));
            return;
        }
        IrType number = IrTypes::intType();
        IrExpr items = var("items", typeOf(value));
        IrExpr index = var("index", number);
        body.push_back(make(arena, IrStmtVarDecl{"items", typeOf(value), call("__blockCopy", {value}, typeOf(value))}));
        body.push_back(make(arena, IrStmtVarDecl{"index", number, whole(0)}));
        // Lifted out first: a slot's new value destroys the one it finds there, which is the first array's.
        IrExpr at = call("__lift", {make(arena, IrExprIndex{items, index, slot})}, slot);
        IrExpr size = make(arena, IrExprMember{items, "size", number});
        Stmts loop{make(arena, IrStmtIndexAssign{items, index, copy(at, element, cloning)}),
                   make(arena, IrStmtAssignment{"index", make(arena, IrExprBinary{index, IrBinaryOp::ADD, whole(1), number})})};
        body.push_back(make(arena, IrStmtWhile{make(arena, IrExprBinary{index, IrBinaryOp::LT, size, IrTypes::boolean()}), std::move(loop)}));
        body.push_back(answer(items, stored));
    }

    /** What a pointer leads to: a block with as many slots, and in each a copy of what the first one's holds. */
    void fillBlock(Stmts& body, const IrExpr& value, const IrTypePointer& type, const IrType& stored, bool cloning) {
        const IrTypePointer& known = *pointerIn(stored);
        IrType block(const_cast<IrTypePointer*>(&known));
        const IrType& slot = known.slot();
        IrExpr first = cast_(value, block);
        bool text = irIs<IrTypeString>(type.inner);
        if (!owns(type.inner) && !text && !inCell(type.inner, slot)) {
            body.push_back(answer(call("__blockCopy", {first}, block), stored));
            return;
        }
        IrType number = IrTypes::intType();
        IrExpr items = var("items", block);
        IrExpr index = var("index", number);
        IrExpr at = make(arena, IrExprIndex{first, index, slot});
        IrExpr part = text ? cast_(call("__isolated", {cast_(at, type.inner)}, type.inner), slot) : copy(at, type.inner, cloning);
        Stmts loop{make(arena, IrStmtIndexAssign{items, index, part}),
                   make(arena, IrStmtAssignment{"index", make(arena, IrExprBinary{index, IrBinaryOp::ADD, whole(1), number})})};
        body.push_back(make(arena, IrStmtVarDecl{"items", block, call("__blockLike", {first}, block)}));
        body.push_back(make(arena, IrStmtVarDecl{"slots", number, call("__blockSlots", {first}, number)}));
        body.push_back(make(arena, IrStmtVarDecl{"index", number, whole(0)}));
        body.push_back(make(arena, IrStmtWhile{make(arena, IrExprBinary{index, IrBinaryOp::LT, var("slots", number), IrTypes::boolean()}), std::move(loop)}));
        body.push_back(answer(items, stored));
    }

    /** A variant enum's value: the case it is, built again from copies of its payloads. */
    void fillCases(Stmts& body, const IrExpr& value, const IrTypeNamed& type, const IrVariantShape& shape, const IrType& stored, bool cloning) {
        std::vector<IrWhenBranch> branches;
        for (size_t c = 0; c < shape.cases.size(); c++) {
            const IrVariantCase& known = shape.cases[c];
            std::vector<std::string> bound;
            std::vector<IrType> cells;
            std::vector<std::string> fields{"__tag"};
            std::vector<IrExpr> parts{make(arena, IrExprStringLiteral{known.name})};
            for (size_t i = 0; i < known.payloads.size(); i++) {
                const IrVariantPayload& payload = known.payloads[i];
                std::string name = "part" + std::to_string(c) + "_" + std::to_string(i);
                IrType actual = held(payload.type, payload.cell, shape.typeParams, type.args);
                // Read as what it is where that is known: a `T?` is held as wide as the `Int?` it is.
                bool known = !irEquals(actual, payload.cell) && !unnamed(actual) && !irIs<IrTypeAny>(actual) && irIs<IrTypeNullable>(payload.cell);
                IrType cell = known ? spoken(actual) : payload.cell;
                IrExpr part = cast_(var(name, cell), spoken(actual));
                bound.push_back(name);
                cells.push_back(cell);
                fields.push_back("__" + std::to_string(i));
                parts.push_back(payload.borrowed ? part : copy(part, actual, cloning));
            }
            branches.push_back(IrWhenBranch{{make(arena, IrExprSlotPattern{shape.name, known.name, std::move(bound), std::move(cells)})},
                                            {answer(make(arena, IrExprStructCtor{shape.name, std::move(fields), std::move(parts), typeOf(value)}), stored)}});
        }
        body.push_back(make(arena, IrStmtWhen{value, std::move(branches), std::nullopt}));
        body.push_back(answer(value, stored));
    }

    /** A pack, built again from copies of its fields. */
    void fillFields(Stmts& body, const IrExpr& value, const IrTypeNamed& type, const IrType& stored, bool cloning) {
        const IrTopLevelStruct& pack = **packs.get(type.name);
        std::vector<IrType> args = arguments(pack, type, value);
        std::vector<std::string> fields;
        std::vector<IrExpr> parts;
        for (const IrField& field : pack.fields) {
            IrExpr read = make(arena, IrExprMember{value, field.name, field.type});
            fields.push_back(field.name);
            IrType part = held(field.ownershipType, field.type, pack.typeParams, args);
            if (ownsBlock(pack, field)) {
                parts.push_back(copyOwned(read, part, cloning));
                continue;
            }
            if (field.ownsValue && inCell(part, field.type)) {
                // Given as what it is, it is put in a cell of the copy's own.
                parts.push_back(irIs<IrTypeAny>(field.type) ? IrExpr(make(arena, IrExprMember{value, field.name, part})) : cast_(read, part));
                continue;
            }
            parts.push_back(field.ownsValue ? copy(read, part, cloning) : read);
        }
        body.push_back(answer(make(arena, IrExprStructCtor{pack.name, std::move(fields), std::move(parts), typeOf(value)}), stored));
    }

    /** The member through which a value of [spec] is copied: each pack that implements it answers with a copy of itself. */
    std::string member(const std::string& spec) {
        std::string name = std::string(COPIED_VIEW) + spec;
        IrSpecTable& table = **specs.get(spec);
        for (const IrSpecMethod& m : table.methods) {
            if (m.name == name) return name;
        }
        IrType view = make(arena, IrTypeNamed{spec, {}});
        table.methods.push_back(IrSpecMethod{name, {}, view, {}, false});
        for (IrSpecImpl& impl : table.impls) {
            IrType self = make(arena, IrTypeNamed{impl.typeName, {}});
            std::string function = impl.typeName + "_" + name;
            impl.methodFuncs.set(name, function);
            IrFunction f{function, {{"self", self}}, view, {answer(copy(var("self", self), self, true), view)}};
            f.refParams.add(0);
            made.push_back(make(arena, IrTopLevelFunc{std::move(f)}));
        }
        return name;
    }

    /**
     * `__witness_clone`, which copies a value of the type a descriptor names,
     * for every type a value may carry the descriptor of, and for plain data.
     */
    IrTopLevel cloneDispatcher(const IrFunction* known) {
        IrFunction f = known ? *known : IrFunction{CLONE, {{"__descriptor", IrTypes::intType()}, {"__slot0", IrTypes::any()}}, IrTypes::any(), {}};
        IrExpr descriptor = var(f.params[0].first, IrTypes::intType());
        IrExpr value = var(f.params[1].first, IrTypes::any());
        auto when = [&](IrBinaryOp op, int64_t id, const IrExpr& result) -> IrStmt {
            IrExpr same = make(arena, IrExprBinary{descriptor, op, whole(id), IrTypes::boolean()});
            return make(arena, IrStmtIf{same, {answer(result, IrTypes::any())}, std::nullopt});
        };
        Stmts body{when(IrBinaryOp::LT, 0, value)};
        for (const auto& [id, type] : describedTypes) body.push_back(when(IrBinaryOp::EQ, id, copy(value, type, !copied(type))));
        body.insert(body.end(), f.body.begin(), f.body.end());
        if (!known) {
            body.push_back(make(arena, IrStmtExprStmt{call("__panic", {make(arena, IrExprStringLiteral{"no Clone witness for this generic value"})},
                                                           IrTypes::nothing())}));
            body.push_back(answer(value, IrTypes::any()));
        }
        f.body = std::move(body);
        return make(arena, IrTopLevelFunc{std::move(f)});
    }

    /** What stands for [expr]; none where it is copied by the backends, or no copy. */
    IrExpr instead(Rewriter& all, const IrExpr& expr) {
        if (const IrExprCall* c = as<IrExprCall>(expr)) {
            if (c->name != "__isolated" || c->args.size() != 1) return {};
            IrType type = typeOf(c->args[0]);
            bool cloning = !copied(type);
            if (!needs(type, cloning)) return {};
            return copy(all.expr(c->args[0]), type, cloning);
        }
        if (const IrExprLambda* l = as<IrExprLambda>(expr)) {
            IrExprLambda c = *l;
            c.body = all.all(c.body);
            for (auto& [name, value] : c.captureInitializers) value = all.expr(value);
            for (const std::string& name : c.valueCaptures) {
                if (c.captureInitializers.contains(name)) continue;
                IrType type = typeWithin(l->body, name);
                if (type && needs(type, !copied(type))) c.captureInitializers.set(name, copy(var(name, type), type, !copied(type)));
            }
            return make(arena, std::move(c));
        }
        return {};
    }

    /** The type [body] reads the captured [name] as; none where it does not. */
    IrType typeWithin(const Stmts& body, const std::string& name) {
        IrType found;
        Rewriter look{arena, {}, {}, {}, {}};
        look.entersEffects = true;
        look.instead = [&](const IrExpr& e) -> IrExpr {
            if (const IrExprVar* v = as<IrExprVar>(e); v && v->name == name) found = v->type;
            if (const IrExprLambda* l = as<IrExprLambda>(e)) {
                look.all(l->body);
                return e;
            }
            return found ? e : IrExpr{};
        };
        look.all(body);
        return found;
    }

    Stmts body(const Stmts& stmts) {
        Rewriter each{arena, {}, {}, {}, {}};
        each.entersEffects = true;
        each.instead = [&](const IrExpr& e) { return instead(each, e); };
        Stmts out = each.all(stmts);
        return each.refused ? stmts : out;
    }
};

}  // namespace

Lowered lower(Arena& arena, const IrProgram& program, const std::function<bool(const IrType&)>& copied, const Facts& facts) {
    Lowered lowered{program, false};
    IrProgram& out = lowered.program;
    Copier copier{arena, copied, facts, program.described, {}, {}, {}, {}, {}, {}, {}, {}, false, program.ownsTuples};
    const IrFunction* dispatcher = nullptr;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) copier.packs.set(s->name, s);
    }
    for (const IrVariantShape& shape : program.variants) copier.variants.set(shape.name, &shape);
    for (IrSpecTable& table : out.specTables) copier.specs.set(table.specName, &table);
    for (const IrFunction* f : program.functions()) {
        if (f->name == CLONE) dispatcher = f;
        if (endsWith(f->name, "_dtor")) copier.destroyed.add(f->name.substr(0, f->name.size() - 5));
        if (f->params.empty() || !endsWith(f->name, "_clone")) continue;
        const IrTypeNamed* self = irAs<IrTypeNamed>(f->params[0].second);
        if (self && f->name == self->name + "_clone") copier.cloners.set(self->name, f);
    }
    for (const std::string& spec : facts.specs) {
        if (copier.specs.contains(spec)) copier.member(spec);
    }
    for (IrTopLevel& item : out.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            if (f->function.body.empty()) continue;
            IrTopLevelFunc c = *f;
            c.function.body = copier.body(c.function.body);
            item = make(arena, std::move(c));
        } else if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            IrTopLevelTest c = *t;
            c.body = copier.body(c.body);
            item = make(arena, std::move(c));
        } else if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) {
            Stmts one = copier.body({g->stmt});
            if (one.size() != 1) continue;
            IrTopLevelGlobal c = *g;
            c.stmt = one.front();
            item = make(arena, std::move(c));
        }
    }
    if (copier.described) {
        lowered.described = true;
        bool replaced = false;
        for (IrTopLevel& item : out.items) {
            const IrTopLevelFunc* f = as<IrTopLevelFunc>(item);
            if (!dispatcher || !f || f->function.name != CLONE) continue;
            item = copier.cloneDispatcher(&f->function);
            replaced = true;
        }
        if (!replaced) out.items.push_back(copier.cloneDispatcher(nullptr));
    }
    out.items.insert(out.items.end(), copier.made.begin(), copier.made.end());
    return lowered;
}

}  // namespace ValueCopies
}  // namespace azora
