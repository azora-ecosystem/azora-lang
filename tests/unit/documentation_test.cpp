#include "unit.h"

#include "driver/source_tools.h"

using namespace azora;

TEST(documentationKeepsAnnotationsParametersAndOwner) {
    auto result = source::documentation("tools.az", R"az(
/** @file tools.az
 * Utilities.
 */
module tools
/** A generic pair.
 * @generic T Element type.
 */
pack Pair<T> {
    /** First element. */
    fin first: T
}
impl Pair<Int> {
    /** Apply an offset.
     * @param offset Added to each element.
     * @return The sum.
     */
    @Since("0.1")
    func &.sum(
        offset: Int = 0
    ): Int {
        /** Implementation detail. */
        fin hidden = 42
        return hidden
    }
}
)az");
    EXPECT_IN("Utilities.", result);
    EXPECT_IN("pack Pair<T> / fin first", result);
    EXPECT_IN("impl Pair<Int> / func &.sum", result);
    EXPECT_IN("@Since(\"0.1\")", result);
    EXPECT_IN("offset: Int = 0", result);
    EXPECT_IN("**Parameter** `offset`", result);
    EXPECT_IN("**Type parameter** `T`", result);
    EXPECT_IN("**Returns** The sum.", result);
    EXPECT_NOT_IN("hidden", result);
    EXPECT_NOT_IN("Implementation detail", result);
}

TEST(documentationIgnoresStringsTestsAndExpressionBodies) {
    auto result = source::documentation("x.az", R"az(
fin example = "/** fake */ func x() {}"
/** A public function. */
func plus(x: Int): Int = x + 24
test "example" {
    /** Test detail */
    fin inside = 1
}
)az");
    EXPECT_IN("func plus(x: Int): Int", result);
    EXPECT_NOT_IN("24", result);
    EXPECT_NOT_IN("Test detail", result);
    EXPECT_NOT_IN("fake", result);
}

TEST(tagsAreCheckedAgainstTheirOwnDeclaration) {
    auto valid = R"az(/** Read a value.
 * @generic T Value type.
 * @param input Input.
 * @return First element.
 */
@Since("0.1")
func<T> first(input: Array<T>): T { return input[0] }
)az";
    EXPECT_IN("First element", source::documentation("a.az", valid, true));
    EXPECT_IN("First element", source::hoverDocumentation(valid, 7));
    EXPECT_EQ("", source::hoverDocumentation(valid, 6));
    for (auto text : {"/** @param y wrong */ func f(x: Int): Int = x",
                      "/** @return wrong */ func f(): Unit {}",
                      "/** @generic U wrong */ pack Box<T> {}",
                      "/** @param x first\n * @param x again */ func f(x: Int) {}"}) {
        EXPECT(unit::failureOf([&]() { source::documentation("a.az", text, true); }));
    }
}
