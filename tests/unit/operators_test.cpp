// Where an operator may be declared: in the implementation of the spec that
// has it, and nowhere else.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

/** What compiling [code] below the operator specs refuses, or nothing. The code starts at line 3. */
std::string refused(const std::string& code) {
    Arena own;
    std::string out;
    std::optional<std::string> stopped = unit::failureOf([&] {
        for (const std::string& error : Compiler().compile(own, "import std.io\nimport std.traits::*\n" + code, false).errors) out += error + "\n";
    });
    return out + stopped.value_or("");
}

const std::string MONEY = "pack Money { var cents: Int }\n";

}  // namespace

TEST(anOperatorBesideItsTypeIsRefused) {
    EXPECT_IN("operator 'oper+' belongs in the implementation of its spec: write 'impl Arithmetic<…> for Money { oper+ &.(…) … }', at line 4",
              refused(MONEY + "oper+ Money&.(rhs: Money&): Money = .(self.cents + rhs.cents)\nfunc main() { }"));
    EXPECT_IN("write 'impl UnaryNeg for Money { oper- &.() … }', at line 4", refused(MONEY + "oper- Money&.(): Money = .(-self.cents)\nfunc main() { }"));
    EXPECT_IN("write 'impl Index<…> for Money { oper[]= !.(…) … }', at line 4", refused(MONEY + "oper[]= Money!.(i: Int, value: Int) { self.cents = value }\nfunc main() { }"));
    EXPECT_IN("write 'bridge impl Arithmetic<…> for Int { oper+ &.(…) … }', at line 3", refused("bridge oper+ Int&.(rhs: Int&): Int\nfunc main() { }"));
}

TEST(anOperatorBesideItsTypeIsReadAsFarAsItGoes) {
    // Without a type of its own, and one another operator gives.
    EXPECT_IN("write 'impl Arithmetic<…> for Type { oper+ &.(…) … }', at line 4", refused(MONEY + "oper+ &.(rhs: Money&): Money = rhs\nfunc main() { }"));
    EXPECT_IN("operator 'oper<' comes from 'oper<=>': write 'impl PartialOrder for Money { oper<=> &.(…) … }', at line 4",
              refused(MONEY + "oper< Money&.(rhs: Money&): Bool = true\nfunc main() { }"));
}

TEST(anOperatorInAPlainImplementationIsRefused) {
    EXPECT_IN("line 5: operator 'oper*' belongs in the implementation of its spec: write 'impl Arithmetic<…> for Money { oper* &.(…) … }'",
              refused(MONEY + "impl Money {\noper* &.(factor: Int): Money = .(self.cents * factor)\n}\nfunc main() { }"));
    // One a loop writes too.
    EXPECT_IN("operator 'oper-' belongs in the implementation of its spec",
              refused(MONEY + "impl Money {\ninline for op in [\"-\"] {\noper$op &.(rhs: Self&): Self = .(self.cents $op rhs.cents)\n}\n}\nfunc main() { }"));
}

TEST(anOperatorInAnotherSpecsImplementationIsRefused) {
    EXPECT_IN("line 5: 'Index' has no 'oper+': it belongs in 'impl Arithmetic<…> for Money'",
              refused(MONEY + "impl Index<Int, Int> for Money {\noper+ &.(rhs: Self&): Self = .(self.cents + rhs.cents)\n}\nfunc main() { }"));
    // The relational ones come from `<=>`, and `!=` from `==`.
    EXPECT_IN("line 6: 'PartialOrder' has no 'oper<': it comes from 'oper<=>', in 'impl PartialOrder for Money'",
              refused("derive PartialEqual for Money\n" + MONEY + "impl PartialOrder for Money {\noper< &.(rhs: Self&): Bool = self.cents < rhs.cents\n}\nfunc main() { }"));
    EXPECT_IN("has no 'oper!=': it comes from 'oper==', in 'impl PartialEqual for Money'",
              refused(MONEY + "impl PartialEqual for Money {\noper== &.(rhs: Self&): Bool = self.cents == rhs.cents\noper!= &.(rhs: Self&): Bool = self.cents != rhs.cents\n}\nfunc main() { }"));
}

TEST(aSpecOfTheProgramsOwnMayHaveOperators) {
    EXPECT_EQ("", refused("spec Shelf<T> { oper[] &.(place: Int): T\nfunc &.size(): Int }\npack Row { var items: Array<Int> }\n"
                          "impl Shelf<Int> for Row {\noper[] &.(place: Int): Int = self.items[place]\nfunc &.size(): Int = self.items.size\n}\n"
                          "func main() { let row = Row([1, 2])\nprintln(row[1]) }"));
}

TEST(castsAreImplementedThroughTheirSpecs) {
    EXPECT_IN("there is no 'oper as'; write 'impl Cast<…> for …' and its 'prop &.castValue', at line 5",
              refused(MONEY + "impl Money {\noper as<U> &.() = self.cents\n}\nfunc main() { }"));
    EXPECT_IN("there is no 'oper as?'; write 'impl CheckedCast<…> for …'", refused(MONEY + "oper as?<U> Money&.(): U = self.cents\nfunc main() { }"));
    EXPECT_IN("there is no 'oper as*'; write 'impl BitCast<…> for …'", refused(MONEY + "oper as*<U> Money&.(): U = self.cents\nfunc main() { }"));
}

TEST(aTypeMayImplementOneSpecForSeveralOperands) {
    const std::string twice = "pack V derives Copy { var x: Int }\nimpl Arithmetic<Int, V> for V { oper* &.(rhs: Int&): V = .(self.x * rhs) }\n"
                              "impl Arithmetic<V, V> for V { oper* &.(rhs: V&): V = .(self.x * rhs.x) }\n"
                              "func<T> square(a: T&): T where T: Arithmetic = a * a\nfunc<T> tripled(a: T&): T where T: Arithmetic<Int, T> = a * 3\n";
    EXPECT_EQ("", refused(twice + "func main() { println(square(V(4)).x + tripled(V(4)).x) }"));
    EXPECT_IN("not Arithmetic<Long, V>", refused(twice + "func<T> long(a: T&) where T: Arithmetic<Long, T> { }\nfunc main() { long(V(4)) }"));
}

TEST(aNumberHasTheOperatorSpecsItsOperatorsAreIn) {
    const std::string sums = "func<T> sum(a: T&, b: T&): T where T: Arithmetic = a + b\nfunc<T> flip(a: T&): T where T: UnaryNeg = -a\n"
                             "func<T> mask(a: T&, b: T&): T where T: Bitwise = a & b\n";
    EXPECT_EQ("", refused(sums + "func main() { println(sum(1, 2) + flip(3) + mask(6, 3))\nprintln(sum(1.5, 2.0) + flip(2.5)) }"));
    // A mixed pair meets in the wider type.
    EXPECT_EQ("", refused(sums + "func<T> widened(a: T&) where T: Arithmetic<Long, Long> { }\nfunc main() { widened(3) }"));
    EXPECT_IN("Float does not implement Bitwise", refused(sums + "func main() { println(mask(1.5, 2.0)) }"));
    EXPECT_IN("UInt does not implement UnaryNeg", refused(sums + "func main() { let n: UInt = 3\nprintln(flip(n)) }"));
}

TEST(anOperatorsBoundOnItsTypesParameterIsTheImplementations) {
    std::string box = "spec Shape { func &.area(): Int }\npack Box<T> { var item: T }\n";
    EXPECT_IN("line 5: 'Box.oper+' requires 'T: Shape', which 'Arithmetic.oper+' does not promise",
              refused(box + "impl Arithmetic<Int, Int> for Box<T> { oper+ &.(rhs: Int): Int where T: Shape { return self.item.area() + rhs } }\nfunc main() { }"));
    EXPECT_EQ("", refused(box + "impl Arithmetic<Int, Int> for Box<T: Shape> { oper+ &.(rhs: Int): Int = self.item.area() + rhs }\nfunc main() { }"));
}

TEST(anOperatorCalledThroughItsSpecIsTheTypesOwn) {
    // Two subscripts of one spec, a type that has only one of them, and a type a scope declares.
    EXPECT_EQ("", refused("scope money { pack Coin { var n: Int }\nimpl Index<Int, Int> for Coin { oper[] &.(index: Int): Int = self.n + index } }\n"
                          "func at(xs: Index<Int, Int>&): Int = xs[2]\nfunc main() { println(at(money::Coin(3))) }"));
}

TEST(aMethodCalledLikeAnOperatorIsAMethod) {
    EXPECT_EQ("", refused(MONEY + "impl Money {\nfunc &.operate(): Int = self.cents\nfunc &.operands(): Int = 2\n}\nfunc main() { println(Money(1).operate() + Money(1).operands()) }"));
}

TEST(aMethodAnswersNoOperatorByItsName) {
    const std::string named = MONEY + "impl Money {\nfunc &.plus(rhs: Self&): Self = .(self.cents + rhs.cents)\nfunc &.equals(rhs: Self&): Bool = true\n"
                                      "func &.index(place: Int): Int = place\nfunc !.indexSet(place: Int, value: Int) { self.cents = value }\n"
                                      "func &.slice(from: Int, to: Int): Int = to\n}\n";
    EXPECT_EQ("", refused(named + "func main() { var a = Money(1)\nprintln(a.plus(a).cents + a.index(2) + a.slice(1, 2))\na.indexSet(0, 1) }"));
    EXPECT_IN("line 12: cannot apply 'PLUS'", refused(named + "func main() { var a = Money(1)\nprintln((a + a).cents) }"));
    EXPECT_IN("line 12: cannot compare two 'Money' values", refused(named + "func main() { var a = Money(1)\nprintln(a == a) }"));
    EXPECT_IN("line 12: 'Money' cannot be indexed - it has no 'oper[]'; write 'impl Index<…> for Money { oper[] &.(index: …): … }'", refused(named + "func main() { var a = Money(1)\nprintln(a[2]) }"));
    EXPECT_IN("line 12: 'Money' cannot be assigned by index - it has no 'oper[]='; write 'impl Index<…> for Money { oper[]= !.(index: …, value: …) … }'", refused(named + "func main() { var a = Money(1)\na[2] = 1 }"));
}

TEST(anAliasOfSpecsIsTheirBounds) {
    const std::string both = "typealias Worth<To> = [Cast<To>, CheckedCast<To>]\n" + MONEY +
                             "impl Cast<Int> for Money { prop &.castValue: Int = self.cents }\n"
                             "impl CheckedCast<Int> for Money { prop &.castValue: Int? = self.cents }\npack Piece { var n: Int }\n"
                             "impl Cast<Int> for Piece { prop &.castValue: Int = self.n }\nfunc<T> show(value: T&) where T: Worth<Int> { }\n";
    EXPECT_EQ("", refused(both + "func main() { show(Money(3)) }"));
    EXPECT_IN("line 10: 'show' does not satisfy its 'where' clause", refused(both + "func main() { show(Piece(3)) }"));
    EXPECT_IN("CheckedCast", refused(both + "func main() { show(Piece(3)) }"));
    // std's own: every cast to one type.
    EXPECT_IN("BitCast", refused(both + "func<T> all(value: T&) where T: FullCast<Int> { }\nfunc main() { all(Money(3)) }"));
    // One may list another, and one without parameters is a plain list.
    EXPECT_EQ("", refused("typealias More<To> = [Worth<To>, Clone]\ntypealias Plain = [Clone, Order]\n" + both +
                          "derive Clone for Money\nfunc<T: More<Int>> twice(value: T&): T = value.clone()\n"
                          "func<T: Plain> larger(a: T&, b: T&): T = if a < b then b.clone() else a.clone()\nfunc main() { twice(Money(3))\nprintln(larger(3, 4)) }"));
    EXPECT_IN("'Loop' lists itself", refused("typealias Loop<T> = [Loop<T>, Clone]\nfunc<T: Loop<Int>> f(value: T&) { }\nfunc main() { f(3) }"));
    EXPECT_IN("'Worth' takes 1 type arguments, got 0", refused(both + "func<T: Worth> f(value: T&) { }\nfunc main() { f(3) }"));
}
