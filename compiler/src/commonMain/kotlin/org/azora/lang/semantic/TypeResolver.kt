/*
 * Copyright 2026 AzoraLabs
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

package org.azora.lang.semantic

import org.azora.lang.ir.ctorFactorySymbol
import org.azora.lang.ir.receiverOnlyCtorSymbol
import org.azora.lang.ir.Intrinsics
import org.azora.lang.ir.symbolDenotes
import org.azora.lang.frontend.asRepeatedConstruction
import org.azora.lang.frontend.lambdaReceiverName
import org.azora.lang.frontend.BRACKET_CONSTRUCTOR
import org.azora.lang.frontend.OPTIONAL_UNWRAP
import org.azora.lang.frontend.OwnershipOp
import org.azora.lang.frontend.Param
import org.azora.lang.frontend.ParamModifier
import org.azora.lang.frontend.Capture
import org.azora.lang.frontend.CaptureExclusion
import org.azora.lang.frontend.CaptureMode
import org.azora.lang.frontend.CallableKind
import org.azora.lang.frontend.CastKind
import org.azora.lang.frontend.Expr
import org.azora.lang.frontend.arrayCallLiteral
import org.azora.lang.frontend.tupleCallLiteral
import org.azora.lang.frontend.Literals
import org.azora.lang.frontend.FuncDecl
import org.azora.lang.frontend.MemberCallStyle
import org.azora.lang.frontend.Program
import org.azora.lang.frontend.Stmt
import org.azora.lang.frontend.TokenType
import org.azora.lang.frontend.TopLevel
import org.azora.lang.frontend.TypeAnnotation
import org.azora.lang.frontend.TypeRef
import org.azora.lang.frontend.Visibility
import org.azora.lang.ir.sourceSymbol
import org.azora.lang.frontend.scopePrefix
import org.azora.lang.frontend.scopeQualifiedSpelling
import org.azora.lang.ir.IrType
import org.azora.lang.ir.shown
import kotlin.collections.iterator

/**
 * Semantic Pass 2 -- Type Resolution and Checking.
 *
 * Walks every function body, resolves expression types, and verifies
 * that all type constraints are satisfied (assignments, returns, call args).
 *
 * This pass runs on the CTCE-stabilized AST, so all compile-time constructs
 * (`inline if`, `inline fin`, etc.) have already been evaluated and removed.
 * Any remaining inline constructs are reported as errors.
 *
 * @param table the symbol table populated by [SymbolCollector], used to look up
 *   function signatures and manage local variable scopes
 */
/** What an associative literal builds when nothing says otherwise; see GTC §8.4. */
private const val STANDARD_MAP = "LinkedHashMap"

/** What a valued enum's case value is read through: `key.value`. */
private const val ENUM_VALUE_MEMBER = "value"

/** The operators that answer at their operands' width, which literal arithmetic is built from. */
private val LITERAL_ARITHMETIC = setOf(
    TokenType.PLUS, TokenType.MINUS, TokenType.STAR, TokenType.SLASH, TokenType.PERCENT,
    TokenType.AMP, TokenType.PIPE, TokenType.CARET, TokenType.SHIFT_LEFT, TokenType.SHIFT_RIGHT,
)

/** The operators arithmetic on real literals is built from. */
private val REAL_ARITHMETIC = setOf(TokenType.PLUS, TokenType.MINUS, TokenType.STAR, TokenType.SLASH, TokenType.PERCENT)

/** An expression as itself, not as its spelling: two `2 * 3` may land at different widths. */
private class LiteralSite(val expr: Expr) {
    override fun equals(other: Any?) = other is LiteralSite && other.expr === expr
    override fun hashCode() = expr.hashCode()
}

class TypeResolver(private val table: SymbolTable) {
    private var unsafeContext = false
    private var currentReceiverType: String? = null

    /** The module the impl under resolution was written in, for the privacy check. */
    private var currentModule: String? = null

    /** Where each pack was declared, so a private member can tell same-module from not. */
    private var packModules: Map<String, String?> = emptyMap()
    private var reactiveContext = false
    /** True while resolving an `async func` body; `loop … by …` requires one. */
    private var asyncContext = false

    /** True while resolving an `annot` field's default - the one place `seal` means something. */
    private var inDecoratorFieldDefault = false

    private val errors = mutableListOf<String>()

    /** Literal arithmetic and the integer width the place it lands in asked for ([seedLiteralWidth]). */
    private val literalWidths = mutableMapOf<LiteralSite, IrType>()
    private val unresolved = mutableListOf<SemanticUnresolvedSymbol>()
    val unresolvedSymbols: List<SemanticUnresolvedSymbol> get() = unresolved.toList()
    private data class VariantQualifierKey(
        val line: Int,
        val column: Int,
        val length: Int,
        val variant: String,
    )
    private val redundantQualifiers = linkedMapOf<VariantQualifierKey, SemanticRedundantVariantQualifier>()
    val redundantVariantQualifiers: List<SemanticRedundantVariantQualifier>
        get() = redundantQualifiers.values.toList()
    private var program: Program? = null

    /** [program]'s functions by name, the first declared of each name, made once for that program. */
    private var functionsByNameOf: Program? = null
    private var functionsByName: Map<String, FuncDecl> = emptyMap()

    /** What `program?.functions?.find { it.name == name }` finds, without listing and searching them each time. */
    private fun declaredFunction(name: String): FuncDecl? {
        val current = program ?: return null
        if (functionsByNameOf !== current) {
            functionsByName = HashMap<String, FuncDecl>().also { byName -> for (f in current.functions) byName.getOrPut(f.name) { f } }
            functionsByNameOf = current
        }
        return functionsByName[name]
    }
    // Symbol identity distinguishes shadowed bindings and shared scope exports.
    private val stableArraySizes = mutableListOf<Pair<VariableSymbol, Long>>()
    private data class ClosureBorrow(val source: String, val mode: CaptureMode?, val line: Int)
    // Symbol identity, rather than spelling or data-class equality, keeps
    // shadowed local bindings from inheriting another closure's provenance.
    private val closureBorrows = HashMap<Binding, List<ClosureBorrow>>()

    /**
     * A binding as a key: the one symbol, not every symbol equal to it (two
     * `x`s of one type in two functions are different bindings). A list
     * searched for each binding grew with the program, quadratically.
     */
    private class Binding(val symbol: VariableSymbol) {
        override fun equals(other: Any?): Boolean = other is Binding && other.symbol === symbol
        override fun hashCode(): Int = symbol.hashCode()
    }

    private fun closureBorrowsOf(symbol: VariableSymbol?): List<ClosureBorrow> =
        symbol?.let { closureBorrows[Binding(it)] }.orEmpty()

    private fun rememberClosureBorrows(symbol: VariableSymbol?, value: Expr, merge: Boolean = false) {
        if (symbol == null) return
        val found = escapingBorrows(value)
        val targetScope = table.variableScopeIndex(symbol.name)
        if (targetScope != null && found.any { borrow ->
                borrow.mode != null && (table.variableScopeIndex(borrow.source) ?: targetScope) > targetScope
            }) checkEscapingValue(value, "is stored in a binding that outlives its captured scope")
        val previous = if (merge) closureBorrowsOf(symbol) else emptyList()
        closureBorrows[Binding(symbol)] = (previous + found).distinct()
    }

    /** Borrow provenance follows aliases, branches and stored aggregate values. */
    private fun escapingBorrows(value: Expr): List<ClosureBorrow> = when (value) {
        is Expr.Lambda -> table.lookupLambdaCaptures(value.line, value.column).orEmpty().flatMap { (source, mode) ->
            val line = value.captures.firstOrNull { it.source == source }?.line ?: value.line
            if (mode == CaptureMode.SHARED || mode == CaptureMode.MUTABLE) listOf(ClosureBorrow(source, mode, line))
            else closureBorrowsOf(table.lookupVariable(source))
        }
        is Expr.Identifier -> closureBorrowsOf(table.lookupVariable(value.name))
        is Expr.Grouping -> escapingBorrows(value.expr)
        is Expr.Isolated -> escapingBorrows(value.value)
        is Expr.Cast -> escapingBorrows(value.expr)
        is Expr.NamedArg -> escapingBorrows(value.value)
        is Expr.IfExpr -> escapingBorrows(value.thenExpr) + escapingBorrows(value.elseExpr)
        is Expr.Member -> escapingBorrows(value.target)
        is Expr.Index -> escapingBorrows(value.target)
        is Expr.ArrayLiteral -> value.elements.flatMap(::escapingBorrows)
        is Expr.SetLiteral -> value.elements.flatMap(::escapingBorrows)
        is Expr.InferredMember -> value.ctorArgs.orEmpty().flatMap(::escapingBorrows)
        is Expr.Call -> {
            val struct = table.lookupStruct(value.callee)
            val probe = if (struct != null) {
                (value.args.size..value.args.size + 8).firstNotNullOfOrNull {
                    table.lookupFunction(ctorFactorySymbol(value.callee, it))
                } ?: (value.args.size downTo 1).firstNotNullOfOrNull {
                    table.lookupFunction(ctorFactorySymbol(value.callee, it))?.takeIf { f -> f.isVariadic }
                }
            } else null
            val factory = probe?.let {
                table.lookupFunction(ctorFactorySymbol(value.callee, it.params.size - it.contextualParams)) ?: it
            }?.takeIf { f -> f.params.take(f.contextualParams).all { (_, t) ->
                contextualValues.any { frame -> frame.values.any { it.second == t } }
            } }
            val function = factory ?: table.lookupFunction(value.callee)
            if ((struct != null && factory == null) || value.callee in setOf("tuple", "var")) {
                value.args.flatMap(::escapingBorrows)
            } else if (function?.returnType?.let(::mayStoreClosure) == true) {
                val arguments = if (factory != null) bindCtorArguments(value, factory)?.toList().orEmpty() else value.args
                arguments.flatMapIndexed { index, argument ->
                    val expected = function.params.getOrNull(index + function.contextualParams)?.second
                    // A non-escaping callback may be invoked synchronously to
                    // produce data (sequence/flow builders). Its declaration's
                    // body is checked for escapes; its input borrows are not a
                    // lifetime obligation of that produced data.
                    if (argument == null || (expected is IrType.Function && !expected.isEscaping)) emptyList()
                    else escapingBorrows(argument)
                }
            } else emptyList()
        }
        else -> emptyList()
    }

    private fun mayStoreClosure(type: IrType): Boolean = when (type) {
        is IrType.Function, is IrType.Named, is IrType.Array, is IrType.Map,
        is IrType.Set, is IrType.Tuple, is IrType.Variant, IrType.Any -> true
        is IrType.Nullable -> mayStoreClosure(type.inner)
        else -> false
    }

    private fun checkEscapingValue(value: Expr, what: String) {
        for (borrow in escapingBorrows(value).distinct()) {
            if (borrow.mode == null) {
                errors.add("line ${value.line}: non-escaping callable '${borrow.source}' $what; declare its parameter as escaping")
            } else {
                errors.add(
                    "line ${borrow.line}: this closure $what while borrowing '${borrow.source}' through '${borrow.mode.spelling}', " +
                        "which does not outlive it; write '[${borrow.source}.clone()]' or '[take ${borrow.source}]'",
                )
            }
        }
    }

    private fun reportUndefined(
        internalName: String,
        namespace: SemanticSymbolNamespace,
        line: Int,
        column: Int,
        length: Int,
    ) {
        val sourceName = sourceSymbol(internalName)
        val kind = if (namespace == SemanticSymbolNamespace.FUNCTION) "function" else "variable"
        val message = "line $line: undefined $kind '$sourceName'"
        errors.add(message)
        unresolved.add(
            SemanticUnresolvedSymbol(
                internalName = internalName,
                sourceName = sourceName,
                namespace = namespace,
                line = line,
                column = column,
                length = length.takeIf { it > 0 } ?: sourceName.length,
                renderedMessage = message,
                scopeAlternatives = scopeMembers[sourceName].orEmpty(),
            ),
        )
    }

    /**
     * The program's own scope members by their bare names, each with the
     * qualified spelling that reaches it: `five` → `Const::five`. A bare name
     * outside its scope does not reach the member, and the error says what does.
     * A type's statics (`Byte__limit`) are read through the type, not as a
     * scope's, so they are not offered here.
     */
    private var scopeMembers: Map<String, List<String>> = emptyMap()

    private fun collectScopeMembers(program: Program): Map<String, List<String>> =
        program.items.mapNotNull { item ->
            val mangled = when (item) {
                is TopLevel.Func -> item.decl.name
                is TopLevel.FinDecl -> item.name
                is TopLevel.LetDecl -> item.name
                is TopLevel.VarDecl -> item.name
                else -> null
            } ?: return@mapNotNull null
            if (mangled in program.injectedNames) return@mapNotNull null
            val scope = mangled.scopePrefix() ?: return@mapNotNull null
            if (table.lookupStruct(scope) != null || table.lookupEnum(scope) != null || table.lookupSpec(scope) != null) {
                return@mapNotNull null
            }
            val spelling = mangled.scopeQualifiedSpelling() ?: return@mapNotNull null
            spelling.substringAfterLast("::") to spelling
        }.groupBy({ it.first }, { it.second })

    fun resolve(program: Program): List<String> {
        table.semanticFacts.reset()
        stableArraySizes.clear()
        closureBorrows.clear()
        this.program = program
        table.stability.attach(program)
        scopeMembers = collectScopeMembers(program)
        tupleTemplateMembers = program.tupleTemplates.flatMapTo(mutableSetOf()) { impl -> impl.methods.map { it.name } }
        typePropertyNames = program.typeFunctions.mapTo(mutableSetOf()) { it.name }
        packModules = program.items.filterIsInstance<TopLevel.Pack>()
            .associate { it.name to it.declaringModule }
        program.items.filterIsInstance<TopLevel.Enum>().filter { it.valueType != null }.forEach(::checkEnumValues)
        // A typed top-level value supplies the same expected-value context as a
        // local binding (`fin kind: Kind = .Case`). A lambda additionally needs
        // its declared parameter and receiver types while its body is resolved;
        // otherwise lowering has no callable shape to use.
        for (item in program.items) {
            val declaration: Triple<TypeRef?, Expr, Int> = when (item) {
                is TopLevel.FinDecl -> Triple(item.type, item.initializer, item.line)
                is TopLevel.VarDecl -> Triple(item.type, item.initializer, item.line)
                is TopLevel.LetDecl -> Triple(item.type, item.initializer, item.line)
                else -> continue
            }
            val (annotation, initializer, line) = declaration
            val stabilityOwner = when (item) {
                is TopLevel.FinDecl -> table.stability.enterValue(item.name, item.annotations)
                is TopLevel.VarDecl -> table.stability.enterValue(item.name, item.annotations)
                is TopLevel.LetDecl -> table.stability.enterValue(item.name, item.annotations)
                else -> null
            }
            val declared = annotation?.let { tryResolveType(it, line) }
            seedExpectedValue(initializer, declared)
            val savedParams = expectedLambdaParamTypes
            val savedReceivers = expectedLambdaReceiverTypes
            val savedCallable = expectedLambdaCallable
            if (initializer is Expr.Lambda && declared is IrType.Function) {
                expectedLambdaParamTypes = declared.params
                expectedLambdaReceiverTypes = declared.receivers
                expectedLambdaCallable = declared
            }
            val actual = resolveExpr(initializer)
            rememberClosureBorrows(table.lookupVariable(when (item) {
                is TopLevel.FinDecl -> item.name
                is TopLevel.VarDecl -> item.name
                is TopLevel.LetDecl -> item.name
                else -> ""
            }), initializer)
            checkEscapingValue(initializer, "is stored in global storage")
            if (actual != null) checkIntegerLiteral(initializer, declared ?: actual)
            expectedLambdaParamTypes = savedParams
            expectedLambdaReceiverTypes = savedReceivers
            expectedLambdaCallable = savedCallable
            if (declared != null && actual != null &&
                !isCompatible(declared, adoptLiteralType(initializer, actual, declared))) {
                errors.add("line $line: global initializer expects ${declared.shown()}, got ${actual.shown()}")
            }
            if (item is TopLevel.FinDecl && actual is IrType.Array) {
                table.lookupVariable(item.name)?.let { rememberArraySize(it, initializer, actual) }
            }
            table.stability.leave(stabilityOwner)
        }
        for (bridge in program.items.filterIsInstance<TopLevel.Bridge>()) {
            for (value in bridge.values) {
                val declared = tryResolveType(value.type, value.line) ?: continue
                seedExpectedValue(value.initializer, declared)
                val actual = resolveExpr(value.initializer) ?: continue
                if (!isCompatible(declared, actual)) {
                    errors.add(
                        "line ${value.line}: bridge value '${value.name}' has type ${declared.shown()} but initializer is ${actual.shown()}",
                    )
                }
            }
        }
        for (func in program.functions) {
            val stabilityOwner = table.stability.enterFunction(func)
            resolveFunction(func)
            table.stability.leave(stabilityOwner)
        }
        // Resolve test bodies
        for (test in program.tests) {
            val stabilityOwner = table.stability.enterTest(test)
            table.pushScope()
            val savedTestContext = testContext
            testContext = true
            for (stmt in test.body) resolveStmt(stmt, IrType.Unit)
            testContext = savedTestContext
            table.popScope()
            table.stability.leave(stabilityOwner)
        }
        // Pack defaults are executable expressions too. Callable fields need
        // their declared type as the lambda's inference context.
        for (item in program.items) {
            if (item !is TopLevel.Pack) continue
            val struct = table.lookupStruct(item.name) ?: continue
            val stabilityOwner = table.stability.enterType(item.name, item.annotations)
            table.pushScope()
            // A default may be written in terms of the fields *before* it -
            // `width = when color { … }` - so each is in scope only once it has
            // been declared. What the value is still comes from the
            // construction; this is what lets the expression be typed at all.
            for (i in item.fields.indices) {
                if (i > 0) {
                    table.defineVariable(
                        VariableSymbol(item.fields[i - 1].name, struct.fields[i - 1].type, mutable = false),
                    )
                }
                val initializer = item.fields[i].default ?: continue
                val declared = struct.fields[i].type
                val savedParams = expectedLambdaParamTypes
                val savedReceivers = expectedLambdaReceiverTypes
                val savedCallable = expectedLambdaCallable
                if (initializer is Expr.Lambda && declared is IrType.Function) {
                    expectedLambdaParamTypes = declared.params
                    expectedLambdaReceiverTypes = declared.receivers
                    expectedLambdaCallable = declared
                }
                seedExpectedValue(initializer, declared)
                val actual = resolveExpr(initializer)
                expectedLambdaParamTypes = savedParams
                expectedLambdaReceiverTypes = savedReceivers
                expectedLambdaCallable = savedCallable
                if (actual != null && !isCompatible(declared, adoptLiteralType(initializer, actual, declared))) {
                    errors.add(
                        "line ${item.line}: default for '${item.name}.${item.fields[i].name}' " +
                            "expects ${declared.shown()}, got ${actual.shown()}",
                    )
                }
            }
            table.popScope()
            table.stability.leave(stabilityOwner)
        }
        for (item in program.items) {
            if (item !is TopLevel.Deco) continue
            val struct = table.lookupStruct(item.name) ?: continue
            val stabilityOwner = table.stability.enterType(item.name, item.annotations)
            table.pushScope()
            inDecoratorFieldDefault = true
            for (i in item.fields.indices) {
                if (i > 0 && i - 1 < struct.fields.size) {
                    table.defineVariable(
                        VariableSymbol(item.fields[i - 1].name, struct.fields[i - 1].type, mutable = false),
                    )
                }
                val initializer = item.fields[i].default ?: continue
                seedExpectedValue(initializer, struct.fields.getOrNull(i)?.type)
                resolveExpr(initializer)
            }
            inDecoratorFieldDefault = false
            table.popScope()
            table.stability.leave(stabilityOwner)
        }
        // Resolve impl method bodies (self + declared params in scope)
        for (item in program.items) {
            if (item is TopLevel.Impl) {
                // `@UncheckedCast` opts the whole impl out of body type-checking.
                if (item.annotations.any { it.name == "UncheckedCast" }) continue
                for (method in item.methods) {
                    val mangled = "${item.typeName}_${method.name}"
                    val func = table.lookupFunction(mangled) ?: continue
                    val previousFactOwner = table.semanticFacts.enterOwner(func.name, method.line)
                    val stabilityOwner = table.stability.enterMethod(item, method)
                    table.pushScope()
                    checkParameterDefaults(method.params, func.params)
                    if (method.precompiled) {
                        table.popScope()
                        table.semanticFacts.leaveOwner(previousFactOwner)
                        table.stability.leave(stabilityOwner)
                        continue
                    }
                    for ((index, param) in func.params.withIndex()) {
                        val (name, type) = param
                        val mutable = name != "self" || method.receiverModifier != ParamModifier.SHARED
                        val isReceiver = index == 0 && method.declaresReceiver
                        val shared = if (isReceiver) {
                            method.receiverModifier == ParamModifier.SHARED
                        } else {
                            method.params.getOrNull(index - 1)?.let(::isSharedBorrow) == true
                        }
                        val declaredRef = if (isReceiver) {
                            val names = item.typeParams.ifEmpty { table.lookupStruct(item.typeName)?.typeParams.orEmpty() }
                            TypeRef.Named(item.typeName, names.map { TypeRef.Named(it) })
                        } else {
                            method.params.getOrNull(index - 1)?.type
                        }
                        table.defineVariable(
                            VariableSymbol(
                                name, type, mutable = mutable, sharedBorrow = shared, receiver = isReceiver,
                                declaredRef = declaredRef,
                            ),
                        )
                        table.lookupVariable(name)?.let { table.semanticFacts.declaration(it, method.line) }
                        if (type is IrType.Function && !type.isEscaping) {
                            table.lookupVariable(name)?.let { closureBorrows.getOrPut(Binding(it)) { listOf(ClosureBorrow(name, null, method.line)) } }
                        }
                    }
                    val unnamedReceiverTuple = method.contextualParams > 0 && method.receiverName == "__receiver0"
                    val receiverTupleType = if (unnamedReceiverTuple) {
                        IrType.Tuple(func.params.take(1 + method.contextualParams).map { it.second })
                    } else null
                    if (receiverTupleType != null) {
                        table.defineVariable(VariableSymbol("self", receiverTupleType, mutable = false))
                    }
                    val savedReceiver = currentReceiverType
                    val savedReactive = reactiveContext
                    val savedModule = currentModule
                    val savedMemberName = currentMemberName
                    currentReceiverType = item.typeName
                    currentMemberName = method.name
                    currentModule = item.declaringModule
                    reactiveContext = method.isReactive
                    val savedAsync = asyncContext
                    asyncContext = method.isTask
                    // The receiver is a contextual value under the name it was
                    // declared with: `(anchor: Anchor!).rows()` calling `rows()`
                    // again supplies `anchor`, which is all the body can see.
                    contextualValues.addLast(
                        ContextFrame(
                            listOf(
                                Expr.Identifier(if (receiverTupleType != null) "self" else method.receiverName, method.line, method.column) to
                                    (receiverTupleType ?: IrType.Named(item.typeName)),
                            ) + func.params.drop(1).take(method.contextualParams).map { (name, type) ->
                                Expr.Identifier(name, method.line, method.column) to type
                            },
                            prefersMembers = false,
                        ),
                    )
                    val savedUndeclaredReturn = undeclaredReturnOf
                    val savedOrigins = declaredOrigins
                    undeclaredReturnOf = undeclaredReturnName(method)
                    checkBorrowOrigins(method, receiver = method.receiverName)
                    declaredOrigins = returnedBorrowOrigins((method.returnType as? TypeAnnotation.Explicit)?.ref)
                    val savedSuspendable = enterSuspendable(method)
                    val savedBorrowed = borrowedNames
                    borrowedNames = borrowedNamesOf(
                        method,
                        receiver = method.receiverName.takeIf { method.receiverModifier != ParamModifier.NONE },
                    )
                    val savedShared = sharedBorrowedNames
                    sharedBorrowedNames = sharedBorrowedNamesOf(method, receiver = method.receiverName)
                    val savedMethodMoves = movedBindings.toMap()
                    movedBindings.clear()
                    val savedMethodTypeParams = currentFuncTypeParams
                    currentFuncTypeParams = method.typeParams.toSet() + table.lookupStruct(item.typeName)?.typeParams.orEmpty()
                    val savedMethodBounds = currentTypeParamBounds
                    // The type's parameters carry the type's bounds, and those
                    // the member's own clause adds for them (`where T: Shape`
                    // in `impl Box<T>`): inside the member, they hold.
                    val ownerParams = table.lookupStruct(item.typeName)?.typeParams.orEmpty()
                    val typeBounds = declaredBounds(ownerParams, genericDeclarations[item.typeName]?.whereClause)
                    val memberOwnerBounds = declaredBounds(ownerParams - method.typeParams.toSet(), method.whereClause)
                    currentTypeParamBounds = ownerParams.associateWith { param ->
                        typeBounds[param].orEmpty() + memberOwnerBounds[param].orEmpty()
                    } + declaredBounds(method.typeParams, method.whereClause)
                    val savedGenericReturn = nonNullGenericReturn
                    nonNullGenericReturn = (method.returnType as? TypeAnnotation.Explicit)?.ref?.let(::isNonNullGenericPosition) == true
                    resolveBody(method.body, func.returnType)
                    nonNullGenericReturn = savedGenericReturn
                    currentFuncTypeParams = savedMethodTypeParams
                    currentTypeParamBounds = savedMethodBounds
                    movedBindings.clear()
                    movedBindings.putAll(savedMethodMoves)
                    borrowedNames = savedBorrowed
                    sharedBorrowedNames = savedShared
                    leaveSuspendable(savedSuspendable)
                    declaredOrigins = savedOrigins
                    undeclaredReturnOf = savedUndeclaredReturn
                    contextualValues.removeLast()
                    currentReceiverType = savedReceiver
                    currentMemberName = savedMemberName
                    currentModule = savedModule
                    reactiveContext = savedReactive
                    asyncContext = savedAsync
                    table.popScope()
                    table.semanticFacts.leaveOwner(previousFactOwner)
                    table.stability.leave(stabilityOwner)
                }
            }
        }
        return errors
    }

    /**
     * `Alias__member` under the type the alias names, or null.
     *
     * `Vec3f::zero` reaches here as `Vec3f__zero`, and the member lives on the
     * specialization `Vec3f` is an alias for. The alias table is the only place that
     * correspondence exists by this point - the aliases are generated too late for
     * monomorphization to have rewritten the name.
     */
    private fun throughTypeAlias(name: String): String? {
        val separator = name.indexOf("__")
        if (separator <= 0) return null
        val owner = name.substring(0, separator)
        val target = (table.lookupAlias(owner) as? TypeRef.Named)?.name ?: return null
        if (target == owner) return null
        return target + name.substring(separator)
    }

    /** `Self` inside an impl names the type the impl is on. */
    private fun selfToReceiver(name: String): String =
        if (name == "Self") currentReceiverType ?: name else name

    /** True when [type] names a compile-time type property (`deepinline prop`). */
    /**
     * The type of [expr] as far as a local lookup can tell.
     *
     * Only used to notice that something is a union before its member access is
     * resolved, so an identifier is enough - and resolving the expression here
     * would report its errors twice.
     */
    private fun inferredTargetType(expr: Expr): IrType? =
        (expr as? Expr.Identifier)?.let { table.lookupVariable(it.name)?.type }

    /** Names the union [type] refers to, if it is one. */
    private fun unionNameOf(type: IrType?): String? =
        (type as? IrType.Named)?.name?.takeIf { table.lookupStruct(it)?.isUnion == true }

    private fun isTypeProperty(type: TypeRef.Named): Boolean =
        TypeFunctionEvaluator.declarationNameFor(type, typePropertyNames) != null

    /** Names of every declared type property; filled in when [resolve] starts. */
    private var typePropertyNames: Set<String> = emptySet()

    private fun validateSignatureType(ref: TypeRef, line: Int, typeParams: Set<String>): Boolean {
        var valid = true

        fun visit(type: TypeRef) {
            when (type) {
                is TypeRef.Named -> {
                    val known = org.azora.lang.frontend.TypeFunctionCall.isCall(type) ||
                        type.name == "*" ||
                        type.name in typeParams ||
                        // `promote<T, U>` reads as a generic type but names a
                        // `deepinline prop`; only the declaration set can tell.
                        isTypeProperty(type) ||
                        IrType.isPrimitiveName(type.name) ||
                        // `IrType.Array` is the compiler's own; naming it needs an
                        // import no more than naming `Int` does.
                        type.name == Intrinsics.ARRAY ||
                        table.lookupStruct(type.name) != null ||
                        table.lookupEnum(type.name) != null ||
                        table.lookupFail(type.name) != null ||
                        table.lookupSpec(type.name) != null ||
                        table.lookupAlias(type.name) != null ||
                        table.lookupSlot(type.name) != null
                    if (!known) {
                        errors.add("line $line: undefined type '${type.displayName()}'")
                        valid = false
                    }
                    type.args.forEach(::visit)
                }
                is TypeRef.Array -> visit(type.element)
                is TypeRef.Map -> {
                    visit(type.key)
                    visit(type.value)
                }
                is TypeRef.Set -> visit(type.element)
                is TypeRef.Function -> {
                    type.params.forEach(::visit)
                    type.receivers.forEach(::visit)
                    visit(type.ret)
                }
                is TypeRef.Tuple -> type.elements.forEach(::visit)
                is TypeRef.Nullable -> visit(type.inner)
                is TypeRef.Failable -> visit(type.ok)
                is TypeRef.Pointer -> visit(type.inner)
                is TypeRef.Reference -> visit(type.inner)
                is TypeRef.Const -> {}
            }
        }

        visit(ref)
        return valid
    }

    private fun resolveFunction(func: FuncDecl) {
        val symbol = table.lookupFunction(func.name) ?: return
        val typeParams = func.typeParams.toSet()
        var signatureValid = true
        for (param in func.params) {
            if (!validateSignatureType(param.type, func.line, typeParams)) signatureValid = false
        }
        val explicitReturn = func.returnType as? TypeAnnotation.Explicit
        if (explicitReturn != null &&
            !validateSignatureType(explicitReturn.ref, func.line, typeParams)
        ) {
            signatureValid = false
        }
        if (!signatureValid) return
        val previousFactOwner = table.semanticFacts.enterOwner(symbol.name, func.line)

        table.pushScope()

        // A const type parameter (`func<I: Int> axis`) is an integer the body may
        // read. Its value is only known at a call site, but its type is not, so it is
        // in scope here - otherwise the declaration cannot be checked at all.
        for (constParam in func.constParams) {
            table.defineVariable(VariableSymbol(constParam, IrType.Int, mutable = false))
        }
        checkParameterDefaults(func.params, symbol.params)
        // Its body was checked when its package was compiled; a caller still
        // lowers the defaults it leaves out, so those were resolved above.
        if (func.precompiled) {
            table.popScope()
            table.semanticFacts.leaveOwner(previousFactOwner)
            return
        }

        // Register parameters as local variables
        for (i in symbol.params.indices) {
            val (name, type) = symbol.params[i]
            // Only an exclusive borrow (`x!`) lets the callee write through it.
            val modifier = func.params.getOrNull(i)?.modifier ?: ParamModifier.NONE
            val mutable = modifier.writable
            val shared = func.params.getOrNull(i)?.let(::isSharedBorrow) == true
            val ref = func.params.getOrNull(i)?.type as? TypeRef.Named
            table.defineVariable(VariableSymbol(name, type, mutable, sharedBorrow = shared,
                nonNullGeneric = ref?.name in func.typeParams, declaredRef = func.params.getOrNull(i)?.type))
            table.lookupVariable(name)?.let { table.semanticFacts.declaration(it, func.line) }
            if (type is IrType.Function && !type.isEscaping) {
                table.lookupVariable(name)?.let { closureBorrows.getOrPut(Binding(it)) { listOf(ClosureBorrow(name, null, func.line)) } }
            }
        }

        // `T ?! ErrSet` enforcement: track the function's declared error set so that
        // `fail`/`throw` of an error variant can be checked against it.
        val savedFailSets = declaredFailSets
        declaredFailSets = (func.returnType as? TypeAnnotation.Explicit)
            ?.ref?.let { (it as? TypeRef.Failable)?.errSets }
        val savedUnsafe = unsafeContext
        val savedReceiver = currentReceiverType
        val savedFuncTypeParams = currentFuncTypeParams
        val savedReactive = reactiveContext
        unsafeContext = func.isUnsafe
        currentReceiverType = null
        currentFuncTypeParams = func.typeParams.toSet()
        val savedTypeParamBounds = currentTypeParamBounds
        currentTypeParamBounds = declaredBounds(func.typeParams, func.whereClause)
        reactiveContext = func.isReactive
        asyncContext = func.isTask
        val savedTestContext = testContext
        // A test-scope declaration may use its siblings: it is already test-only.
        if (program?.testScopeMembers?.containsKey(func.name) == true) testContext = true
        val savedUndeclaredReturn = undeclaredReturnOf
        val savedOrigins = declaredOrigins
        val savedMoves = movedBindings.toMap()
        movedBindings.clear()
        undeclaredReturnOf = undeclaredReturnName(func)
        checkBorrowOrigins(func, receiver = null)
        declaredOrigins = returnedBorrowOrigins((func.returnType as? TypeAnnotation.Explicit)?.ref)
        val savedSuspendable = enterSuspendable(func)
        val savedBorrowed = borrowedNames
        borrowedNames = borrowedNamesOf(func, receiver = null)
        val savedShared = sharedBorrowedNames
        sharedBorrowedNames = sharedBorrowedNamesOf(func, receiver = null)
        val savedGenericReturn = nonNullGenericReturn
        nonNullGenericReturn = (func.returnType as? TypeAnnotation.Explicit)?.ref?.let(::isNonNullGenericPosition) == true
        resolveBody(func.body, symbol.returnType)
        nonNullGenericReturn = savedGenericReturn
        borrowedNames = savedBorrowed
        sharedBorrowedNames = savedShared
        leaveSuspendable(savedSuspendable)
        declaredOrigins = savedOrigins
        undeclaredReturnOf = savedUndeclaredReturn
        movedBindings.clear()
        movedBindings.putAll(savedMoves)
        currentReceiverType = savedReceiver
        currentFuncTypeParams = savedFuncTypeParams
        currentTypeParamBounds = savedTypeParamBounds
        unsafeContext = savedUnsafe
        reactiveContext = savedReactive
        testContext = savedTestContext
        declaredFailSets = savedFailSets

        table.popScope()
        table.semanticFacts.leaveOwner(previousFactOwner)
    }

    /**
     * Each parameter default, resolved where it is written and against the
     * parameter's type.
     *
     * A default is lowered at every call site that leaves it out, so nothing
     * else ever checked one: an undefined name in it passed `azora check` and
     * stopped code generation with "undefined function or variable" and no
     * line (2026-11-20). It is resolved before the parameters are in scope,
     * because the call site that evaluates it has none of them.
     */
    private fun checkParameterDefaults(params: List<Param>, resolved: List<Pair<String, IrType>>) {
        // By name: a receiver, a contextual parameter or `self` may stand before the written ones.
        val types = resolved.toMap()
        params.forEach { param ->
            val default = param.defaultValue ?: return@forEach
            val declared = types[param.name] ?: return@forEach
            seedExpectedValue(default, declared)
            seedLiteralWidth(default, declared)
            val actual = resolveExpr(default) ?: return@forEach
            if (!isCompatible(declared, adoptLiteralType(default, actual, declared))) {
                errors.add(
                    "line ${default.line}: the default of '${param.name}' is ${actual.shown()}, " +
                        "but the parameter is ${declared.shown()}",
                )
            }
        }
    }

    /** Error sets declared by the function currently being resolved. */
    private var declaredFailSets: List<String>? = null

    /**
     * The borrow origins the current function's return type names, or null when
     * it returns no borrow or names no origin.
     *
     * `func first(a: String&, b: String&): String&|a|` promises the caller that
     * what comes back is borrowed from `a` and nothing else, so a `return b`
     * breaks the signature even though both have the same type.
     */
    private var declaredOrigins: List<String>? = null

    /** The `|a, b|` on a returned borrow, looking through `?!` and `?`. */
    private fun returnedBorrowOrigins(ref: TypeRef?): List<String>? = when (ref) {
        is TypeRef.Reference -> ref.origins.takeIf { it.isNotEmpty() }
        is TypeRef.Failable -> returnedBorrowOrigins(ref.ok)
        is TypeRef.Nullable -> returnedBorrowOrigins(ref.inner)
        else -> null
    }

    /** Every origin named anywhere in [ref], including inside a tuple or generic. */
    private fun allBorrowOrigins(ref: TypeRef?): List<String> = when (ref) {
        null -> emptyList()
        is TypeRef.Reference -> ref.origins + allBorrowOrigins(ref.inner)
        is TypeRef.Failable -> allBorrowOrigins(ref.ok)
        is TypeRef.Nullable -> allBorrowOrigins(ref.inner)
        is TypeRef.Array -> allBorrowOrigins(ref.element)
        is TypeRef.Set -> allBorrowOrigins(ref.element)
        is TypeRef.Map -> allBorrowOrigins(ref.key) + allBorrowOrigins(ref.value)
        is TypeRef.Tuple -> ref.elements.flatMap { allBorrowOrigins(it) }
        is TypeRef.Named -> ref.args.flatMap { allBorrowOrigins(it) }
        is TypeRef.Pointer -> allBorrowOrigins(ref.inner)
        is TypeRef.Function -> ref.params.flatMap { allBorrowOrigins(it) } + allBorrowOrigins(ref.ret)
        else -> emptyList()
    }

    /**
     * Checks that every origin a signature names is something it can borrow from.
     *
     * An origin is a promise about *which input* the result points into, so it
     * has to name one - a parameter passed by borrow, or the receiver. A name
     * that is not there, or one passed by value, cannot outlive the call and so
     * cannot be an origin.
     */
    private fun checkBorrowOrigins(decl: FuncDecl, receiver: String?) {
        val declared = allBorrowOrigins((decl.returnType as? TypeAnnotation.Explicit)?.ref)
        if (declared.isEmpty()) return
        val borrowed = decl.params
            .filter { it.type is TypeRef.Reference || it.modifier != ParamModifier.NONE }
            .map { it.name }.toSet() + listOfNotNull(receiver)
        for (origin in declared.distinct()) {
            if (origin in borrowed) continue
            val byValue = decl.params.any { it.name == origin }
            errors.add(
                if (byValue) {
                    "line ${decl.line}: '${decl.name}' cannot borrow from '$origin' - it is passed by value, " +
                        "so it does not outlive the call; declare it as a borrow to return one"
                } else {
                    "line ${decl.line}: '${decl.name}' names borrow origin '$origin', which is not one of " +
                        "its borrowed parameters" + (if (borrowed.isEmpty()) "" else " (${borrowed.joinToString(", ")})")
                },
            )
        }
    }

    /**
     * The binding a returned borrow reads from, or null when it is not rooted in
     * one - a temporary, a call result, or anything else with no named source.
     */
    private fun borrowRoot(expr: Expr): String? = when (expr) {
        is Expr.Identifier -> expr.name
        is Expr.Isolated -> if (expr.op.isBorrow) borrowRoot(expr.value) else null
        is Expr.Member -> borrowRoot(expr.target)
        is Expr.Index -> borrowRoot(expr.target)
        else -> null
    }

    /**
     * Checks a `return` against the origins its signature named.
     *
     * Only a return rooted in a named binding is judged: anything else has no
     * origin to compare, and rejecting it here would be guessing.
     */
    private fun checkReturnedOrigin(value: Expr, line: Int) {
        val declared = declaredOrigins ?: return
        for (branch in returnedBranches(value)) {
            val root = borrowRoot(branch) ?: continue
            if (root in declared) continue
            if (table.lookupVariable(root) == null) continue
            errors.add(
                "line $line: returns a borrow of '$root', but the signature says the result is " +
                    "borrowed from ${declared.joinToString(" or ") { "'$it'" }}",
            )
        }
    }

    /**
     * Names bound to a borrow by the current signature - borrowed parameters and
     * a borrowed receiver.
     *
     * A borrow owns nothing, so these are the names that cannot give a value
     * away. A borrow held by a local binding is tracked separately, in
     * [activeBorrows], because that one has a lifetime to reason about.
     */
    private var borrowedNames: Set<String> = emptySet()

    /** The subset of [borrowedNames] bound by a *shared* borrow, which cannot be written. */
    private var sharedBorrowedNames: Set<String> = emptySet()

    /**
     * Borrowed parameters of the suspendable function being resolved.
     *
     * Empty for an ordinary function: nothing there suspends, so a borrow lives
     * for the whole call and needs no tracking.
     */
    private var suspendableBorrows: Set<String> = emptySet()

    /** Whether the walk has passed a suspension point in the current body. */
    private var pastSuspension = false

    /** Borrows already reported past a suspension, so each is named once. */
    private val reportedSuspended = mutableSetOf<String>()

    /**
     * Records that the walk has reached an `await` or a `delay` (§15).
     *
     * Everything after one runs at a later time, on the far side of a
     * suspension, which is what makes a borrow taken before it unprovable.
     */
    private fun noteSuspension() {
        if (suspendableBorrows.isNotEmpty()) pastSuspension = true
    }

    /**
     * Rejects reading a borrowed parameter after a suspension (§15).
     *
     * The caller's value has to stay alive and unmoved for as long as the task
     * stays suspended, and nothing in the signature says it does. Rather than
     * assume it, the three ways to make the lifetime explicit are offered.
     */
    private fun checkBorrowAcrossSuspension(name: String, line: Int) {
        if (!pastSuspension || name !in suspendableBorrows) return
        if (!reportedSuspended.add(name)) return
        errors.add(
            "line $line: '$name' is borrowed across a suspension point - the caller's value " +
                "may not outlive it; transfer ownership with 'take $name', create an independent " +
                "value with '$name.clone()', or end the borrow before the suspension",
        )
    }

    /** Saved suspension state, so a nested body restores what enclosed it. */
    private data class SuspensionState(val borrows: Set<String>, val past: Boolean, val reported: Set<String>)

    private fun enterSuspendable(decl: FuncDecl): SuspensionState {
        val saved = SuspensionState(suspendableBorrows, pastSuspension, reportedSuspended.toSet())
        suspendableBorrows = suspendableBorrowsOf(decl)
        pastSuspension = false
        reportedSuspended.clear()
        return saved
    }

    private fun leaveSuspendable(saved: SuspensionState) {
        suspendableBorrows = saved.borrows
        pastSuspension = saved.past
        reportedSuspended.clear()
        reportedSuspended.addAll(saved.reported)
    }

    /** Every name [decl] binds to a shared borrow: its shared parameters and receiver. */
    private fun sharedBorrowedNamesOf(decl: FuncDecl, receiver: String?): Set<String> =
        decl.params.filter(::isSharedBorrow)
            .mapTo(mutableSetOf()) { it.name }
            .also { names -> if (decl.receiverModifier == ParamModifier.SHARED) receiver?.let(names::add) }

    /**
     * Whether [param] is a shared borrow: written `p&`, or typed `T&`. A `T!`
     * is a borrow too, but an exclusive one, which may be written through.
     */
    private fun isSharedBorrow(param: Param): Boolean = when (param.modifier) {
        ParamModifier.SHARED -> true
        ParamModifier.EXCLUSIVE -> false
        ParamModifier.NONE -> (param.type as? TypeRef.Reference)?.kind == TypeRef.RefKind.BORROWED
    }

    private fun borrowedNamesOf(decl: FuncDecl, receiver: String?): Set<String> =
        decl.params.filter { it.type is TypeRef.Reference || it.modifier != ParamModifier.NONE }
            .mapTo(mutableSetOf()) { it.name }
            .also { names -> receiver?.let(names::add) }

    /** The borrowed parameters [decl] suspends with, or none when it cannot suspend. */
    private fun suspendableBorrowsOf(decl: FuncDecl): Set<String> =
        if (!decl.isTask) emptySet()
        else decl.params
            .filter { it.type is TypeRef.Reference || it.modifier != ParamModifier.NONE }
            .map { it.name }
            .toSet()

    /** The values a `return` may actually yield, looking through `if`/`else`. */
    private fun returnedBranches(value: Expr): List<Expr> = when (value) {
        is Expr.IfExpr -> returnedBranches(value.thenExpr) + returnedBranches(value.elseExpr)
        else -> listOf(value)
    }

    /** Type parameters of the function currently being resolved (erased to `Any` in types). */
    private var currentFuncTypeParams: Set<String> = emptySet()

    /**
     * The specs each type parameter in scope is declared to conform to, with
     * what they imply. A parameter in [currentFuncTypeParams] and absent here
     * (a lambda's) is declared to conform to nothing.
     */
    private var currentTypeParamBounds: Map<String, Set<Bounds.Bound>> = emptyMap()

    /**
     * The optional bindings a test has proven non-null where resolution is now,
     * by name, each with the binding it was proven for (TYPE_DIP §2.1,
     * [OptionalNarrowing]). A read of that same binding is its inner type.
     */
    private var narrowed: Map<String, VariableSymbol> = emptyMap()

    /** Receivers of `.require()` / `.take()`: they name the optional itself, so they are never narrowed. */
    private val unwrapReceivers = mutableListOf<Expr.Identifier>()

    /** The bindings [condition] proves non-null when it evaluates to [outcome]. */
    private fun narrowedBy(condition: Expr, outcome: Boolean): Map<String, VariableSymbol> =
        OptionalNarrowing.proven(condition, outcome).mapNotNull { name ->
            table.lookupVariable(name)?.takeIf(OptionalNarrowing::narrowable)?.let { name to it }
        }.toMap()

    /** Runs [block] with what [condition] proves when it is [outcome] added to [narrowed]. */
    private inline fun <R> narrowing(condition: Expr, outcome: Boolean, block: () -> R): R {
        val saved = narrowed
        narrowed = saved + narrowedBy(condition, outcome)
        try {
            return block()
        } finally {
            narrowed = saved
        }
    }

    /**
     * Runs [block] with nothing narrowed - a lambda's body. Its bindings are
     * its own (a capture is a new one), and a `return` in it leaves the
     * lambda, so what it proves must not leak out either.
     */
    private inline fun <R> unnarrowed(block: () -> R): R {
        val saved = narrowed
        narrowed = emptyMap()
        try {
            return block()
        } finally {
            narrowed = saved
        }
    }

    private fun declaredBounds(typeParams: Collection<String>, clause: Expr?): Map<String, Set<Bounds.Bound>> =
        Bounds.declared(typeParams, clause).mapValues { (param, specs) -> Bounds.implied(specs, table, subject = param) }

    /** The type parameters in scope as the constraint evaluator assumes them. */
    private fun assumedTypeParams(): Map<String, Set<Bounds.Bound>?> =
        currentFuncTypeParams.associateWith { currentTypeParamBounds[it].orEmpty() }
    private var nonNullGenericReturn = false

    private fun isNonNullGenericPosition(ref: TypeRef): Boolean =
        ref is TypeRef.Named && ref.args.isEmpty() && ref.name in currentFuncTypeParams

    /**
     * The type of the member [name] declared on the meta-type, or null.
     *
     * `Type` is the type of a type, so its members are what a type parameter can
     * be asked. Read from the declaration rather than from the method table: a
     * `bridge` member has no body, so it registers a name and no callable, and
     * the declared result is the only place its type is written down.
     */
    private fun typeMetaMember(name: String): IrType? {
        val declaring = program?.items?.filterIsInstance<TopLevel.Impl>()?.firstOrNull { impl ->
            (impl.typeName == "Type" || impl.typeName.endsWith("__Type")) &&
                impl.methods.any { it.name == name }
        }
        val member = declaring?.methods?.first { it.name == name }
            // A scope's members are lifted out of their impl, so the meta-type's
            // are reached the same way any other scope member is.
            ?: program?.functions?.firstOrNull {
                it.memberCallStyle == MemberCallStyle.PROPERTY &&
                    (it.name == name || it.name.endsWith("__$name"))
            }
            ?: return null
        return (member.returnType as? TypeAnnotation.Explicit)?.let { tryResolveType(it.ref, 0) }
    }

    /**
     * The result of a meta-type member when its declaration did not reach here.
     *
     * `impl Type` lives in the standard library, and injection is driven by what
     * a program refers to - nothing refers to the meta-type by name, so the
     * declaration is not pulled in and [typeMetaMember] finds nothing to read.
     * The member's own contract is what stands in until it is.
     */
    private fun typeMetaMemberFallback(name: String): IrType? = when (name) {
        "typeName" -> IrType.String
        else -> null
    }

    /**
     * True while resolving something a test-scope declaration may be used from:
     * a `test` block, or another declaration that is itself in a test scope.
     */
    private var testContext = false

    /**
     * A `scope test` member is ordinary code that only tests may refer to.
     *
     * Enforcing it at the call site is what makes the scope a visibility rule
     * rather than a naming convention - the fixture is emitted like any other
     * declaration, and cannot be reached by the program it exists to test.
     */
    /**
     * One open lambda body, and what it is allowed to see of the scope around it.
     *
     * @property floor the scope depth the lambda's own bindings start at; anything
     *   declared below it (but above the globals in scope 0) belongs to the
     *   enclosing scope and needs a capture
     * @property defaultMode the ownership-header default, applied lazily to used free variables
     * @property excluded hard fences which the default may never capture
     * @property inferred source names actually selected by that default
     */
    private data class LambdaFrame(
        val floor: Int,
        val defaultMode: CaptureMode?,
        val excluded: Map<String, CaptureExclusion> = emptyMap(),
        val inferred: MutableMap<String, CaptureMode> = linkedMapOf(),
    )

    private val lambdaFrames = mutableListOf<LambdaFrame>()

    /**
     * A lambda reaches the scope around it only through its capture list.
     *
     * Capture is never implicit: `[=]`, `[&]`, `[!]`, and `[take]` ask
     * for it, and writing no capture section asks for none (LAMBDA_CONTEXT_CAPTURE_DIP.MD
     * §4.5). Globals are not captured - they belong to the program, not to the
     * scope the closure was made in - so scope 0 is always visible.
     */
    private fun checkCapture(name: String, line: Int): CaptureMode? {
        if (lambdaFrames.isEmpty()) return null
        val index = table.variableScopeIndex(name) ?: return null
        if (index == 0) return null
        val outer = table.lookupVariable(name) ?: return null
        // Outermost first, and *every* frame the binding has to cross - not just
        // the innermost. A value read two closures deep passes two boundaries,
        // and each closure can only hand on what it captured itself. Recording
        // it on the innermost frame alone leaves the outer closure without the
        // binding, so the inner environment is built where the name does not
        // exist: the read then falls back to a module global, which either
        // fails to link or silently yields nothing.
        var mode: CaptureMode? = null
        for (frame in lambdaFrames) {
            if (index >= frame.floor) continue
            val already = frame.inferred[name]
            if (already != null) {
                mode = already
                continue
            }
            val exclusion = frame.excluded[name]
            if (exclusion != null) {
                errors.add(
                    "line $line: '$name' is excluded from this lambda's captures by " +
                        "'without $name' at line ${exclusion.line}; remove that fence, pass the value, " +
                        "or supply it as a receiver",
                )
                return null
            }
            val default = frame.defaultMode
            if (default == null) {
                errors.add(
                    "line $line: '$name' is not in scope - a lambda with no capture list cannot " +
                        "reach the scope around it; write '[$name.&]' to reference it, " +
                        "'[$name.!]' to write it, '[$name]' to copy it, or '[&]' to capture " +
                        "what the body reads",
                )
                return null
            }
            val capture = Capture(name, name, default, line)
            checkCaptureMode(capture, outer.type)
            frame.inferred[name] = default
            mode = default
        }
        val selected = mode ?: return null
        table.defineVariable(capturedSymbol(Capture(name, name, selected, line), outer))
        return selected
    }

    private fun capturedSymbol(capture: Capture, outer: VariableSymbol): VariableSymbol = when (capture.mode) {
        CaptureMode.SHARED -> VariableSymbol(capture.name, outer.type, mutable = false, valueMutable = false)
        CaptureMode.MUTABLE -> VariableSymbol(
            capture.name,
            outer.type,
            mutable = outer.mutable,
            valueMutable = outer.valueMutable,
        )
        CaptureMode.COPY, CaptureMode.CLONE, CaptureMode.MOVE ->
            VariableSymbol(capture.name, outer.type, mutable = true, valueMutable = true)
    }

    private fun requireTestCaller(name: String, line: Int): Boolean {
        if (testContext) return true
        val visibility = program?.testScopeMembers?.get(name) ?: return true
        val reach = when (visibility.reach) {
            Visibility.Reach.CONFINED -> "this file"
            Visibility.Reach.PROTECTED -> "this folder"
            Visibility.Reach.PUBLIC -> "any file"
        }
        errors.add(
            "line $line: '${name.substringAfterLast("__")}' is declared in a 'test scope' " +
                "and can only be used from a test in $reach",
        )
        return false
    }

    /**
     * [args] with a trailing lambda moved onto the last parameter.
     *
     * `k { … }` where `k(a: Int = 3, body: () -> R)` writes the lambda in the
     * position of `a`. Read positionally that is what it is - but a block after
     * the parentheses is the *body* argument by construction, and the earlier
     * parameters are exactly what defaults are for. Naming it here lets the
     * ordinary named-argument path fill the gap, so the rule lives in one place
     * and is the same for free functions and methods.
     *
     * Only applies when the call is short an argument and the last parameter
     * actually takes a function, so a genuinely positional lambda is untouched.
     */
    private fun bindTrailingLambda(
        args: List<Expr>,
        params: List<Pair<String, IrType>>,
        offset: Int,
    ): List<Expr> {
        val declared = params.size - offset
        if (args.size >= declared || args.isEmpty()) return args
        if (args.last() !is Expr.Lambda) return args
        if (params.last().second !is IrType.Function) return args
        if (args.any { it is Expr.NamedArg && it.name == params.last().first }) return args
        val lambda = args.last()
        return args.dropLast(1) + Expr.NamedArg(params.last().first, lambda, lambda.line, lambda.column)
    }

    /**
     * A method call's arguments placed against the method's own parameters.
     *
     * The result is indexed by parameter, excluding `self`, and holds `null`
     * wherever the call supplied nothing - which the caller then accepts or
     * rejects depending on whether that parameter has a default. Named and
     * positional arguments mix as they do at a free call: a named one takes its
     * parameter, a positional one fills the leftmost parameter no name claimed.
     *
     * Returns `null` when the call is malformed and an error has been reported.
     */
    private fun positionMethodArguments(
        expr: Expr.MethodCall,
        func: FunctionSymbol,
        declared: Int,
    ): List<Expr?>? {
        val supplied = bindTrailingLambda(expr.args, func.params, offset = 1)
        if (supplied.none { it is Expr.NamedArg }) {
            if (supplied.size > declared) return supplied
            return supplied + List(declared - supplied.size) { null }
        }
        val names = func.params.drop(1).map { it.first }
        val slots = arrayOfNulls<Expr>(declared)
        for (argument in supplied) {
            if (argument !is Expr.NamedArg) continue
            val index = names.indexOf(argument.name)
            if (index < 0) {
                errors.add("line ${expr.line}: method '${expr.name}' has no parameter '${argument.name}'")
                return null
            }
            if (slots[index] != null) {
                errors.add("line ${expr.line}: parameter '${argument.name}' given twice")
                return null
            }
            slots[index] = argument.value
        }
        var next = 0
        for (argument in supplied) {
            if (argument is Expr.NamedArg) continue
            while (next < slots.size && slots[next] != null) next++
            if (next >= slots.size) {
                errors.add("line ${expr.line}: too many arguments for method '${expr.name}'")
                return null
            }
            slots[next] = argument
        }
        return slots.toList()
    }

    /**
     * The `.Name` a receiver chain starts from, if it starts from one.
     *
     * `.Circle.radius` and `.Circle(1).area()` both hang off a single `.Name`,
     * and it is that head - not the member read from it - whose type the
     * position has to state.
     */
    private fun inferredHead(expr: Expr): Expr.InferredMember? {
        var head: Expr = expr
        while (true) {
            head = when (head) {
                is Expr.MethodCall -> head.target
                is Expr.Member -> head.target
                else -> break
            }
        }
        return head as? Expr.InferredMember
    }

    /**
     * Records [expected] for a `.`-headed receiver chain, if that is what
     * [argument] is.
     */
    private fun seedInferredReceiver(argument: Expr, expected: IrType?) {
        val stated = (expected as? IrType.Nullable)?.inner ?: expected
        val owner = when (stated) {
            is IrType.Named -> stated.name
            is IrType.Array -> Intrinsics.ARRAY
            else -> null
        } ?: return
        inferredHead(argument)?.let { head ->
            table.defineInferredMember(head, owner)
            constructionTypeOf(stated)?.let { table.defineInferredConstruction(head, it) }
        }
    }

    /**
     * Records [expected] for every `.Name` that can *become* the value of [expr].
     *
     * A value does not always come from one place. Both arms of an
     * if-expression produce the whole expression's value, and so do both sides
     * of a `catch` or a `??` - each written at a position the expected type
     * governs just as much as a bare value would be. Seeding all of them is
     * what lets a member be named without repeating its type on every arm:
     *
     *     fin c: Color = if warm { .Red } else { .Blue }
     *
     * A `when` expression desugars to a chain of if-expressions before this
     * runs, so it is covered by the same walk.
     */
    private fun seedExpectedValue(expr: Expr, expected: IrType?) {
        if (expected == null) return
        recordRedundantVariantQualifier(expr, expected)
        when (expr) {
            is Expr.Grouping -> seedExpectedValue(expr.expr, expected)
            is Expr.IfExpr -> {
                seedExpectedValue(expr.thenExpr, expected)
                seedExpectedValue(expr.elseExpr, expected)
            }
            is Expr.CatchExpr -> {
                seedExpectedValue(expr.expr, expected)
                seedExpectedValue(expr.fallback, expected)
            }
            is Expr.NullCoalesce -> {
                seedExpectedValue(expr.left, expected)
                seedExpectedValue(expr.right, expected)
            }
            // `alloc .(…)` - what the allocation points at is what the
            // construction inside it builds, so the expectation passes through
            // the pointer. A slot's type may be a primitive, which is a name the
            // ordinary receiver seeding does not carry.
            is Expr.Alloc -> {
                val pointee = (expected as? IrType.Pointer)?.inner ?: expected
                elementOwnerName(pointee)?.let { owner ->
                    inferredHead(expr.value)?.let { table.defineInferredMember(it, owner) }
                }
                // `alloc [10, 20, 30]` - the literal is the run of slots the
                // pointer points at, as `alloc .(…)`'s arguments are, not one
                // pointee built from a literal.
                val slots = expr.value is Expr.ArrayLiteral && pointee != null && pointee !is IrType.Array
                seedExpectedValue(expr.value, if (slots) IrType.Array(pointee!!) else pointee)
            }
            // `.[…; count]` - the count is a number of its own; the expectation
            // belongs to the construction being repeated.
            is Expr.Binary -> {
                val repeated = asRepeatedConstruction(expr)
                if (repeated != null) seedExpectedValue(repeated.first, expected)
                else if (isLiteralArithmetic(expr) || isRealLiteralArithmetic(expr)) seedLiteralWidth(expr, expected)
                else seedInferredReceiver(expr, expected)
            }
            // `-(2 * 3)` - the sign is literal arithmetic too.
            is Expr.Unary -> if (isLiteralArithmetic(expr) || isRealLiteralArithmetic(expr)) seedLiteralWidth(expr, expected)
                else seedInferredReceiver(expr, expected)
            is Expr.NamedArg -> seedExpectedValue(expr.value, expected)
            is Expr.ArrayLiteral -> {
                expr.contextualType = typeRefOf(expected)
                val element = (expected as? IrType.Array)?.element
                if (element != null) expr.elements.forEach { seedExpectedValue(it, element) }
            }
            is Expr.SetLiteral -> {
                val element = (expected as? IrType.Set)?.element
                if (element != null) expr.elements.forEach { seedExpectedValue(it, element) }
            }
            is Expr.MapLit -> {
                expr.contextualType = typeRefOf(expected)
                val map = expected as? IrType.Map
                if (map != null) {
                    expr.entries.forEach { (key, value) ->
                        seedExpectedValue(key, map.key)
                        seedExpectedValue(value, map.value)
                    }
                }
            }
            is Expr.TupleLit -> {
                val tuple = expected as? IrType.Tuple
                if (tuple != null && tuple.elements.size == expr.elements.size) {
                    expr.contextualType = typeRefOf(tuple)
                    expr.elements.zip(tuple.elements).forEach { (element, type) ->
                        seedExpectedValue(element, type)
                    }
                }
            }
            else -> seedInferredReceiver(expr, expected)
        }
    }

    /** Whether [expr] gets its type solely by spelling an enum/slot owner. */
    private fun isExplicitVariantReference(expr: Expr): Boolean = when (expr) {
        is Expr.Member -> {
            val target = expr.target as? Expr.Identifier
            target != null && (
                expr.name in table.lookupEnum(target.name).orEmpty() ||
                    table.lookupSlot(target.name)?.any { (name, payload) ->
                        name == expr.name && payload.isEmpty()
                    } == true
                )
        }
        is Expr.MethodCall -> {
            val target = expr.target as? Expr.Identifier
            target != null && table.lookupSlot(target.name)?.any { (name, _) -> name == expr.name } == true
        }
        else -> false
    }

    /**
     * Records an explicit enum/slot owner only when the same compiler context
     * that resolves `.Case` has already supplied its exact expected type.
     *
     * This is intentionally beside [seedExpectedValue]: arguments, returns,
     * typed bindings, field assignments, constructor fields, `when` patterns,
     * equality operands and every branch of an expected-value expression all
     * pass through that function. The editor therefore receives the compiler's
     * answer instead of recreating these contexts from source text.
     */
    private fun recordRedundantVariantQualifier(expr: Expr, expected: IrType) {
        val expectedOwner = when (expected) {
            is IrType.Named -> expected.name
            is IrType.Nullable -> (expected.inner as? IrType.Named)?.name
            else -> null
        } ?: return
        val explicit = when (expr) {
            is Expr.Member -> (expr.target as? Expr.Identifier)?.let { Triple(it, expr.name, false) }
            is Expr.MethodCall -> (expr.target as? Expr.Identifier)?.let { Triple(it, expr.name, true) }
            else -> null
        } ?: return
        val (target, variant, called) = explicit
        val owner = table.canonicalTypeName(target.name)
        if (table.canonicalTypeName(expectedOwner) != owner) return

        val valid = if (called) {
            table.lookupSlot(target.name)?.any { (name, _) -> name == variant } == true
        } else {
            variant in table.lookupEnum(target.name).orEmpty() ||
                table.lookupSlot(target.name)?.any { (name, payload) -> name == variant && payload.isEmpty() } == true
        }
        if (!valid) return

        val qualifier = sourceSymbol(target.name)
        val occurrence = SemanticRedundantVariantQualifier(
            qualifier = qualifier,
            variant = variant,
            line = target.line,
            column = target.column,
            length = target.length + 1, // include the member dot; the fix replaces `Type.` with `.`.
        )
        // getOrPut, not putIfAbsent: the latter is a JVM-only extension and this
        // file is commonMain, so it does not resolve on Kotlin/Wasm.
        redundantQualifiers.getOrPut(
            VariantQualifierKey(
                occurrence.line,
                occurrence.column,
                occurrence.length,
                occurrence.variant,
            ),
        ) { occurrence }
    }

    /** The name of the type a slot holds, declared or primitive. */
    private fun elementOwnerName(type: IrType?): String? = when (type) {
        is IrType.Named -> type.name
        null -> null
        else -> type.toString().takeIf { IrType.isPrimitiveName(it) }
    }

    /**
     * Resolves `.Name` against the type expected where it was written.
     *
     * Records the type it chose so lowering reads the same answer rather than
     * deriving it a second time from a context it no longer has.
     */
    private fun resolveInferredMember(expr: Expr.InferredMember, expected: IrType?): IrType? {
        val stated = (expected as? IrType.Nullable)?.inner ?: expected
        val owner = when (stated) {
            is IrType.Named -> stated.name
            // `.()` where an `Array<T>` is expected is an `Array<T>()`.
            is IrType.Array -> Intrinsics.ARRAY
            // An annotation argument was matched to its field before this pass,
            // so the type it chose is already recorded.
            else -> table.lookupInferredMember(expr)
        }
        // `::name(args)` - the expected type's static, else the enclosing scope's.
        expr.scopeCall?.let { written ->
            val static = owner?.let { inferredStatic(it, expr.name) }
                ?: return resolveExpr(written)
            table.defineInferredMember(expr, owner)
            return resolveExpr(Expr.Call(static, expr.ctorArgs.orEmpty(), expr.line, expr.column, expr.length))
        }
        // `::name` - the expected type's static value, else the enclosing scope's.
        expr.scopeRead?.let { written ->
            val static = owner?.let { table.inferredStaticValue(it, expr.name) }
                ?: return resolveExpr(written)
            table.defineInferredMember(expr, owner)
            return resolveExpr(Expr.Identifier(static, expr.line, expr.column, expr.length))
        }
        // The arguments the position states go with the construction, so a
        // `.()` returned as an `Array<Int>` builds one of `Int`s.
        constructionTypeOf(stated)?.let { table.defineInferredConstruction(expr, it) }
        if (owner == null) {
            errors.add(
                "line ${expr.line}: cannot tell what '.${expr.name}' belongs to here - " +
                    "nothing states the type at this position, so write it: 'Type.${expr.name}'",
            )
            return null
        }
        table.defineInferredMember(expr, owner)
        if (expr.name.isNotEmpty()) table.stability.inferred(owner, expr.name, expr.line, expr.column)
        expr.ctorArgs?.let { args ->
            // The name a type is registered under, which is not always the one it
            // is written by: a type declared in a scope is keyed by its qualified
            // name. Written source resolves through the import that named it, and
            // `.()` has no written name to resolve - so the type the position
            // expects is matched to the declaration it stands for here.
            val declared = if (table.lookupStruct(owner) != null) {
                owner
            } else {
                table.allStructNames().firstOrNull { it.substringAfterLast("__") == owner } ?: owner
            }
            // `.(a, b)` builds the type; `.Variant(a)` builds one of its variants.
            return if (expr.name.isEmpty()) {
                val typeArgs = (table.lookupInferredConstruction(expr) as? TypeRef.Named)?.args.orEmpty()
                resolveExpr(Expr.Call(declared, args, expr.line, expr.column, declared.length, typeArgs))
            } else {
                resolveExpr(
                    Expr.MethodCall(
                        Expr.Identifier(owner, expr.line, expr.column, owner.length),
                        expr.name, args, expr.line, expr.column,
                    ),
                )
            }
        }
        return resolveExpr(
            Expr.Member(
                Expr.Identifier(owner, expr.line, expr.column, owner.length),
                expr.name,
                expr.line,
                expr.column,
                expr.length,
            ),
        )
    }

    /** The static `name` declared on [owner] (`Owner::name`), by the name a call uses, or null. */
    private fun inferredStatic(owner: String, name: String): String? = table.inferredStatic(owner, name)

    /** The type a `.(…)` builds where [type] is expected, with its arguments, or null. */
    private fun constructionTypeOf(type: IrType?): TypeRef? = when (type) {
        is IrType.Array -> TypeRef.Named(
            Intrinsics.ARRAY,
            listOf(typeRefOf(type.element)) + listOfNotNull(type.size?.let { TypeRef.Const(it) }),
        )
        is IrType.Named -> type.takeIf { it.args.isNotEmpty() }?.let { typeRefOf(it) }
        else -> null
    }

    private fun requireReactiveCaller(function: FunctionSymbol, line: Int): Boolean {
        if (!function.isReactive || reactiveContext) return true
        errors.add(
            "line $line: reactive function '${function.name.substringAfterLast("__")}' " +
                "can only be called from a 'react func' or 'react async func'",
        )
        return false
    }

    /**
     * The type a field really has, given the arguments on the referring type.
     *
     * A field declared as a type parameter resolves to `Any`, so `Box<Double>.value`
     * would otherwise type as `Any` and be consumed as an opaque word. The
     * referring type still carries `Double`, which is the answer.
     */
    private fun substituteFieldType(
        struct: StructType,
        fieldName: String,
        referring: IrType.Named,
        declared: IrType,
    ): IrType {
        return struct.field(fieldName)?.let { instantiateField(struct, referring, it) } ?: declared
    }

    /**
     * Whether [name] on [ownerType] is reachable from where we are.
     *
     * A leading underscore makes a member private to the type and module that
     * declare it.
     */
    private fun canAccessMember(ownerType: String, name: String, visibility: Visibility): Boolean = when {
        // A leading underscore keeps a member inside the module that declares
        // the type. An `impl` written elsewhere - an extension, or another
        // package's addition - sees only the public surface.
        name.startsWith("_") -> currentReceiverType == ownerType && inOwningModule(ownerType)
        visibility.reach == Visibility.Reach.CONFINED -> currentReceiverType == ownerType
        else -> true
    }

    private fun inOwningModule(ownerType: String): Boolean {
        val owner = packModules[ownerType] ?: return true // unknown provenance: don't invent a rule
        return owner == currentModule
    }

    private fun reportInaccessible(line: Int, kind: String, ownerType: String, name: String, visibility: Visibility) {
        val reason =
            if (name.startsWith("_")) "private $kind '$name' of $ownerType - the leading underscore keeps the member inside the type and module that declare $ownerType"
            else "confined $kind '$name' of $ownerType"
        errors.add("line $line: cannot access $reason")
    }

    /**
     * Expected parameter types for a lambda argument, inferred from context (the
     * function-parameter type the lambda is passed as). Each untyped lambda
     * parameter - the implicit `it`, or an explicitly named `{ it -> … }` /
     * `{ a, b -> … }` - is seeded from the entry at its position. Consumed by
     * `Expr.Lambda` resolution.
     */
    private var expectedLambdaParamTypes: List<IrType>? = null
    private var expectedLambdaReceiverTypes: List<IrType>? = null
    private var expectedLambdaCallable: IrType.Function? = null
    /**
     * A value whose members are callable bare, and whether it was opened on purpose.
     *
     * [prefersMembers] separates the two ways a receiver becomes contextual. A
     * `with` block and a receiver lambda name one deliberately, so a member of it
     * answers a bare call before a pack of the same name would - which is what
     * lets a pack and a builder share a name. A method's own receiver is implicit,
     * and must not shadow: the pack's constructor is written inside exactly the
     * member that would have taken it.
     */
    private class ContextFrame(val values: List<Pair<Expr, IrType>>, val prefersMembers: Boolean)

    private val contextualValues = ArrayDeque<ContextFrame>()

    /** The member being resolved, so a bare call to it is not read as itself. */
    private var currentMemberName: String? = null

    /**
     * When non-null, return-value types inside the body being resolved are appended here
     * (used to infer a lambda's return type from its body, after locals are in scope).
     * When null, `return` statements are validated against the enclosing function's declared type.
     */
    private var lambdaReturnTypes: MutableList<IrType>? = null

    /**
     * The `func`/`prop` being checked, when it omitted its return type.
     *
     * An omitted return type means `Unit`, so a `return <value>` inside is a type
     * error either way - but the useful thing to say is "declare the return
     * type", not "expected Unit". Null when the declaration wrote one.
     */
    private var undeclaredReturnOf: String? = null

    /**
     * [undeclaredReturnOf] for [decl] - its name when it wrote no return type.
     *
     * An operator is left out: its result is fixed by the operator's contract
     * rather than written by the author, so it still reads its type from its
     * body (see SymbolCollector.undeclaredReturnType).
     */
    private fun undeclaredReturnName(decl: FuncDecl): String? =
        decl.name.takeIf { !decl.returnTypeDeclared && !it.startsWith("oper") }

    /**
     * The synthetic name of an inherited lambda receiver.
     *
     * A lambda that inherits its receivers never names them, but every later pass
     * has to agree on what they are called; deriving the name from the lambda's
     * own position keeps the frontend and IR generator in step without threading
     * a counter between them.
     */
    private fun lambdaReceiverRef(lambda: Expr.Lambda, index: Int, count: Int): Expr.Identifier =
        Expr.Identifier(
            if (count == 1) "self" else lambdaReceiverName(lambda.line, lambda.column, index),
            lambda.line,
            lambda.column,
        )

    private fun inferredContexts(expected: List<IrType>): List<Pair<Expr, IrType>>? {
        if (expected.isEmpty()) return emptyList()
        val available = contextualValues.asReversed().flatMap { it.values }
        val used = mutableSetOf<Int>()
        return expected.map { wanted ->
            val index = available.indices.firstOrNull {
                it !in used && isCompatible(wanted, available[it].second)
            } ?: return null
            used.add(index)
            available[index]
        }
    }

    private fun resolveCallableArguments(
        label: String,
        function: IrType.Function,
        args: List<Expr>,
        line: Int,
        explicitReceivers: List<IrType> = emptyList(),
    ): IrType? {
        if (function.variadic) {
            args.forEachIndexed { index, argument ->
                val expected = function.params.getOrNull(index) ?: function.params.lastOrNull()
                resolveContextualArgument(argument, expected) ?: return null
            }
            return function.ret
        }
        // A contextual receiver is not an argument. A call's arguments are its
        // parameters; receivers come from a `with` block or from the receiver call
        // syntax (`2.scale(7)`, `[2, 3].add()`), never from the argument list.
        if (args.size != function.params.size) {
            val receiverNote = if (function.receivers.isEmpty()) {
                ""
            } else {
                " - its ${function.receivers.size} contextual receiver(s) are supplied by " +
                    "'with' or by a receiver call, not as arguments"
            }
            errors.add(
                "line $line: '$label' expects ${function.params.size} argument(s), " +
                    "got ${args.size}$receiverNote",
            )
            return null
        }
        for (i in args.indices) {
            val actual = resolveContextualArgument(args[i], function.params[i]) ?: return null
            if (!isCompatible(function.params[i], adoptLiteralType(args[i], actual, function.params[i]))) {
                errors.add("line $line: arg ${i + 1} of '$label': expected ${function.params[i].shown()}, got ${actual.shown()}")
            }
        }
        // Receivers written at the call - `2.scale(7)` supplies one, `[2, 3].add()`
        // supplies as many as the brackets hold.
        if (explicitReceivers.isNotEmpty()) {
            if (explicitReceivers.size != function.receivers.size) {
                errors.add(
                    "line $line: '$label' takes ${function.receivers.size} contextual receiver(s), " +
                        "got ${explicitReceivers.size}",
                )
                return null
            }
            for (i in function.receivers.indices) {
                if (!isCompatible(function.receivers[i], explicitReceivers[i])) {
                    errors.add(
                        "line $line: receiver ${i + 1} of '$label': " +
                            "expected ${function.receivers[i].shown()}, got ${explicitReceivers[i].shown()}",
                    )
                }
            }
            return function.ret
        }
        if (function.receivers.isNotEmpty() && inferredContexts(function.receivers) == null) {
            errors.add(
                "line $line: '$label' requires contextual receiver(s) " +
                    function.receivers.joinToString(", ") +
                    "; supply them with 'with', or write them as a receiver call",
            )
            return null
        }
        return function.ret
    }

    /** Resolves one argument with the callable type expected at that position. */
    /**
     * The capture default a block gets from the position it is passed to.
     *
     * `MUTABLE` while resolving an argument to an `inline` callable: an inlined
     * body reads and writes what surrounds it, which is what a capture list
     * would otherwise have to spell out.
     */
    private var inlineCallableDefault: CaptureMode? = null

    /**
     * Each written parameter of [factory] paired with the argument filling it.
     *
     * Named and positional arguments mix freely, as they do everywhere else: a
     * named one takes its own parameter, and a positional one fills the leftmost
     * parameter no name has claimed. A slot left null was not written and takes
     * the ctor's default. Null is returned when an argument names nothing.
     */
    private fun bindCtorArguments(expr: Expr.Call, factory: FunctionSymbol): Array<Expr?>? {
        val written = factory.paramNames.drop(factory.contextualParams)
        if (!factory.isVariadic && expr.args.size > written.size) {
            errors.add("line ${expr.line}: '${expr.callee}' takes ${written.size} arguments, got ${expr.args.size}")
            return null
        }
        val slots = arrayOfNulls<Expr>(maxOf(written.size, expr.args.size))
        // A block written after the arguments fills the trailing callable, which
        // is what lets `Button(action: 7) { … }` leave `key` to its default.
        var args = expr.args
        val trailingSlot = written.size - 1
        if (args.isNotEmpty() && args.last() is Expr.Lambda && trailingSlot >= 0 &&
            factory.params.getOrNull(factory.contextualParams + trailingSlot)?.second is IrType.Function
        ) {
            slots[trailingSlot] = args.last()
            args = args.dropLast(1)
        }
        for (argument in args) {
            if (argument !is Expr.NamedArg) continue
            val index = written.indexOf(argument.name)
            if (index < 0) {
                errors.add("line ${expr.line}: '${expr.callee}' has no parameter '${argument.name}'")
                return null
            }
            if (slots[index] != null) {
                errors.add("line ${expr.line}: parameter '${argument.name}' given twice in '${expr.callee}'")
                return null
            }
            slots[index] = argument.value
        }
        var next = 0
        for (argument in args) {
            if (argument is Expr.NamedArg) continue
            while (next < slots.size && slots[next] != null) next++
            if (next >= slots.size) {
                errors.add("line ${expr.line}: '${expr.callee}' takes ${written.size} arguments")
                return null
            }
            slots[next] = argument
        }
        return slots
    }

    /**
     * [type] with the type parameters a call stated replaced by what it stated.
     *
     * A signature is written in terms of its parameters; a call that names them
     * has said what those are. Substituting here is what turns `value: T` into
     * `value: Rect` at the one call site that wrote `<Rect>`, so an argument can
     * be seeded with a type the declaration alone could not supply.
     */
    private fun withStatedTypeArgs(ref: TypeRef, stated: Map<String, TypeRef>): TypeRef {
        if (stated.isEmpty()) return ref
        return when (ref) {
            is TypeRef.Named ->
                stated[ref.name] ?: ref.copy(args = ref.args.map { withStatedTypeArgs(it, stated) })
            is TypeRef.Array -> ref.copy(element = withStatedTypeArgs(ref.element, stated))
            is TypeRef.Nullable -> ref.copy(inner = withStatedTypeArgs(ref.inner, stated))
            is TypeRef.Reference -> ref.copy(inner = withStatedTypeArgs(ref.inner, stated))
            is TypeRef.Pointer -> ref.copy(inner = withStatedTypeArgs(ref.inner, stated))
            is TypeRef.Function -> ref.copy(
                params = ref.params.map { withStatedTypeArgs(it, stated) },
                ret = withStatedTypeArgs(ref.ret, stated),
                receivers = ref.receivers.map { withStatedTypeArgs(it, stated) },
            )
            else -> ref
        }
    }

    private fun resolveContextualArgument(argument: Expr, expected: IrType?): IrType? {
        // `.Name` takes the type it is being passed to.
        if (argument is Expr.InferredMember) {
            return resolveInferredMember(argument, expected)
        }
        // `.().height(64.0)` - the dot heads a chain, so the expected type has
        // to reach past the calls to the receiver they are called on. A builder
        // chain returns its own type, so the head is the type expected at the
        // end; if a call in between returns something else, the ordinary check
        // on the result still catches it. An argument that branches carries the
        // same expectation into each arm.
        seedExpectedValue(argument, expected)
        val savedParams = expectedLambdaParamTypes
        val savedReceivers = expectedLambdaReceiverTypes
        val savedCallable = expectedLambdaCallable
        val savedInline = inlineCallableDefault
        if (argument is Expr.Lambda && expected is IrType.Function) {
            expectedLambdaParamTypes = expected.params
            expectedLambdaReceiverTypes = expected.receivers
            expectedLambdaCallable = expected
            if (expected.isInline) inlineCallableDefault = CaptureMode.MUTABLE
        }
        return try {
            val resolved = resolveExpr(argument)
            // The body has now expanded a capture default to the exact free
            // bindings it selected, so escaping is checked without treating a
            // default as though it captured the whole surrounding scope.
            if (expected is IrType.Function && expected.isEscaping) {
                checkEscapingValue(argument, "is passed to an escaping parameter")
            }
            resolved
        } finally {
            expectedLambdaParamTypes = savedParams
            expectedLambdaReceiverTypes = savedReceivers
            expectedLambdaCallable = savedCallable
            inlineCallableDefault = savedInline
        }
    }

    /**
     * Whether [type] names a type parameter that nothing bound.
     *
     * A parameter left over from a declaration is not a type any value has; it
     * stands for one the caller has yet to choose.
     */
    private fun isUnboundTypeParam(type: IrType): Boolean {
        val named = type as? IrType.Named ?: return false
        if (named.args.isNotEmpty()) return false
        // A spec is a type in its own right, not a variable standing for one.
        return table.lookupStruct(named.name) == null && table.lookupEnum(named.name) == null &&
            table.lookupSpec(named.name) == null
    }

    /** If [expr] is `ErrSet.Variant`, returns the error-set name; otherwise null. */
    private fun failSetOf(expr: Expr): String? {
        val m = expr as? Expr.Member ?: return null
        val id = m.target as? Expr.Identifier ?: return null
        return if (table.lookupFail(id.name) != null) id.name else null
    }

    /**
     * Resolves a list of statements, sharing one scope across every scope block
     * in the body.
     *
     * Sibling scopes see each other's bindings; the ordinary code between them
     * does not. That is what makes a scope a place to group related work rather
     * than just an extra pair of braces.
     */
    private fun resolveBody(stmts: List<Stmt>, returnType: IrType) {
        val hasScopes = stmts.any { it is Stmt.Scope && it.shared }

        if (!hasScopes) {
            for (stmt in stmts) resolveStmt(stmt, returnType)
            return
        }

        // Bindings that persist from one scope block to the next.
        val scopeScope = mutableMapOf<String, VariableSymbol>()

        for (stmt in stmts) {
            if (stmt is Stmt.Scope && stmt.shared) {
                table.pushScope()
                for ((_, sym) in scopeScope) table.defineVariable(sym)
                // `scope unsafe { }` is still the boundary it was; sharing the
                // scope must not quietly drop the opt-in.
                val savedUnsafe = unsafeContext
                if (stmt.unsafe) unsafeContext = true
                for (s in stmt.body) resolveStmt(s, returnType)
                unsafeContext = savedUnsafe
                table.exportCurrentScope(scopeScope)
                table.popScope()
            } else {
                resolveStmt(stmt, returnType)
            }
        }
    }

    private fun resolveStmt(stmt: Stmt, returnType: IrType) {
        // A borrow passed straight to a call ends when the statement does.
        // Bindings claim theirs first, in resolveBinding.
        pendingBorrows.clear()
        // What a statement's own blocks proved ends with it; only an `if`
        // that cannot fall through one way proves something for the rest of
        // the block (TYPE_DIP §2.1).
        val saved = narrowed
        resolveStmtInner(stmt, returnType)
        narrowed = saved + ((stmt as? Stmt.If)?.let(::narrowedAfter) ?: emptyMap())
        pendingBorrows.clear()
    }

    /**
     * What is proven after `if c { … } else { … }` when one branch cannot
     * fall through: the outcome of `c` the other branch runs under.
     */
    private fun narrowedAfter(stmt: Stmt.If): Map<String, VariableSymbol> {
        val thenExits = OptionalNarrowing.exits(stmt.thenBranch)
        val elseExits = stmt.elseBranch?.let(OptionalNarrowing::exits) ?: false
        return when {
            thenExits && !elseExits -> narrowedBy(stmt.condition, false)
            elseExits && !thenExits -> narrowedBy(stmt.condition, true)
            else -> emptyMap()
        }
    }

    private fun resolveStmtInner(stmt: Stmt, returnType: IrType) {
        when (stmt) {
            is Stmt.Import -> Unit // resolved by library injection before semantics
            // `var` and `val` both rebind; only `var` may be mutated through.
            is Stmt.VarDecl ->
                resolveBinding(stmt.name, stmt.type, stmt.initializer, stmt.line, mutable = true, valueMutable = stmt.valueMutable, hasStorageEffects = stmt.lazy)
            is Stmt.RemDecl -> {
                if (!reactiveContext) {
                    errors.add("line ${stmt.line}: '${stmt.kind.spelling}' requires a 'react func' or 'react async func'")
                }
                resolveBinding(
                    stmt.name,
                    stmt.type,
                    stmt.initializer,
                    stmt.line,
                    mutable = stmt.binding.nameRebindable,
                    valueMutable = stmt.binding.valueMutable,
                    hasStorageEffects = true,
                )
            }
            is Stmt.Effect -> {
                if (!reactiveContext) {
                    errors.add("line ${stmt.line}: 'effect' requires a 'react func' or 'react async func'")
                }
                stmt.dependencies?.forEach(::resolveExpr)
                resolveBody(stmt.body, returnType)
            }
            is Stmt.UsingContext -> {
                val values = stmt.values.mapNotNull { value ->
                    resolveExpr(value)?.let { value to it }
                }
                contextualValues.addLast(ContextFrame(values, prefersMembers = true))
                table.pushScope()
                resolveBody(stmt.body, returnType)
                table.popScope()
                contextualValues.removeLast()
            }
            is Stmt.FinDecl ->
                resolveBinding(
                    stmt.name, stmt.type, stmt.initializer, stmt.line, mutable = false, valueMutable = false,
                    hasStorageEffects = stmt.lazy, synthesized = stmt.synthesized,
                )
            is Stmt.Assignment -> {
                checkCapture(stmt.name, stmt.line)
                val varSym = table.lookupVariable(stmt.name)
                if (varSym == null) {
                    reportUndefined(
                        stmt.name,
                        SemanticSymbolNamespace.VALUE,
                        stmt.line,
                        stmt.column,
                        stmt.name.length,
                    )
                    return
                }
                if (varSym.loopVariable) {
                    errors.add(loopVariableWrite(stmt.name, stmt.line))
                    return
                }
                if (!varSym.mutable) {
                    // A `let`/`fin` that gave its value away can never receive
                    // another, so it stays unusable for the rest of its scope.
                    errors.add("line ${stmt.line}: cannot reassign immutable binding '${stmt.name}'")
                    return
                }
                // `var`/`val` may be rebound after a move, which makes the name
                // usable again - the ownership model's whole distinction between
                // the rebindable and fixed keywords after a `take`.
                if (!isBoundInsideCurrentLambda(stmt.name)) movedBindings.remove(stmt.name)
                // `a += b` on a type that declares an in-place `oper+=` never
                // becomes `a = a + b`, so checking the desugaring would demand
                // an `oper+` the type is entitled not to have. The lowerer makes
                // the same decision from the same table.
                if (resolvesInPlace(stmt.compoundOp, stmt.value, varSym.type)) return
                // `total += 1 << 70` - the operand meets the target's value, as in `total + (1 << 70)`.
                if (stmt.compoundOp == null) seedExpectedValue(stmt.value, varSym.type) else seedLiteralWidth(stmt.value, varSym.type)
                val valueType = resolveExpr(stmt.value) ?: return
                // Replacing an owner's value hands it the new one. A borrow
                // binding (`var x: T& = …`) is re-pointed instead: nothing moves.
                val borrowBinding = varSym.sharedBorrow || stmt.name in borrowedNames || borrowBindings.any { it === varSym }
                if (stmt.compoundOp == null && !borrowBinding) {
                    checkByValueTransfer(stmt.value, valueType, stmt.line, storeInto = stmt.name)
                }
                rememberClosureBorrows(varSym, stmt.value, merge = true)
                if (table.variableScopeIndex(stmt.name) == 0) checkEscapingValue(stmt.value, "is stored in global storage")
                if ((varSym.nonNullGeneric && valueType is IrType.Nullable) ||
                    !isCompatible(varSym.type, adoptLiteralType(stmt.value, valueType, varSym.type))) {
                    errors.add("line ${stmt.line}: cannot assign $valueType to '${stmt.name}' of type ${varSym.type}")
                }
            }
            is Stmt.LetDecl ->
                resolveBinding(stmt.name, stmt.type, stmt.initializer, stmt.line, mutable = false, valueMutable = true, hasStorageEffects = stmt.lazy)
            is Stmt.DeepInlineBlock -> errors.add("line ${stmt.line}: deepinline block could not be evaluated at compile time")
            is Stmt.NoInline -> resolveStmt(stmt.stmt, returnType)
            is Stmt.InlineBlock -> errors.add("line ${stmt.line}: inline block could not be evaluated at compile time")
            is Stmt.InlineFin -> errors.add("line ${stmt.line}: inline fin '${stmt.name}' could not be evaluated at compile time")
            is Stmt.InlineLet -> errors.add("line ${stmt.line}: inline let '${stmt.name}' could not be evaluated at compile time")
            is Stmt.InlineVar -> errors.add("line ${stmt.line}: inline var '${stmt.name}' could not be evaluated at compile time")
            is Stmt.InlineAssignment -> errors.add("line ${stmt.line}: inline assignment '${stmt.name}' could not be evaluated at compile time")
            is Stmt.Return -> {
                if (stmt.value == null) {
                    if (returnType != IrType.Unit) {
                        errors.add("line ${stmt.line}: missing return value, expected $returnType")
                    }
                } else {
                    // `return .()` / `return .Name` - the function's declared
                    // return type is what the dot means, and it is already
                    // written above the body.
                    // Resolved once: `return .(…, take items)` reads its arguments,
                    // and reading them twice would read a taken value.
                    val inferred = (stmt.value as? Expr.InferredMember)?.let { resolveInferredMember(it, returnType) ?: return }
                    if (inferred == null) seedExpectedValue(stmt.value!!, returnType)
                    checkReturnedOrigin(stmt.value!!, stmt.line)
                    // Returning a closure is one of the four ways it escapes: the
                    // scope it captured from is gone by the time it is called.
                    val valueType = inferred ?: resolveExpr(stmt.value) ?: return
                    checkEscapingValue(stmt.value!!, "is returned")
                    val capturing = lambdaReturnTypes
                    if (capturing != null) {
                        // Inferring a lambda's return type - record it, skip declared-type checking.
                        capturing.add(valueType)
                    } else if ((nonNullGenericReturn && valueType is IrType.Nullable) ||
                        !isCompatible(returnType, adoptLiteralType(stmt.value!!, valueType, returnType))) {
                        val undeclared = undeclaredReturnOf
                        if (undeclared != null && returnType == IrType.Unit) {
                            errors.add(
                                "line ${stmt.line}: '$undeclared' returns $valueType but declares no return type - " +
                                    "an omitted return type means Unit, it is not inferred; " +
                                    "declare it as ': $valueType'",
                            )
                        } else {
                            errors.add("line ${stmt.line}: return type mismatch: expected ${returnType.shown()} but got ${valueType.shown()}")
                        }
                    }
                }
            }
            is Stmt.ExprStmt -> resolveExpr(stmt.expr)
            is Stmt.If -> {
                val condType = resolveExpr(stmt.condition) ?: return
                if (condType != IrType.Bool) {
                    errors.add("line ${stmt.line}: if condition must be Bool, got $condType")
                }
                table.pushScope()
                val thenMoves = narrowing(stmt.condition, true) {
                    inBranch { for (s in stmt.thenBranch) resolveStmt(s, returnType) }
                }
                table.popScope()
                if (stmt.elseBranch != null) {
                    table.pushScope()
                    val elseMoves = narrowing(stmt.condition, false) {
                        inBranch { for (s in stmt.elseBranch) resolveStmt(s, returnType) }
                    }
                    table.popScope()
                    // A value every path gives away is gone whichever path ran,
                    // so unlike a one-sided move this one outlives the branch.
                    for ((name, line) in thenMoves) elseMoves[name]?.let { movedBindings[name] = minOf(line, it) }
                }
            }
            is Stmt.InlineIf -> errors.add("line ${stmt.line}: inline if condition could not be evaluated at compile time")
            is Stmt.InlineFor -> errors.add("line ${stmt.line}: inline for range could not be evaluated at compile time")
            is Stmt.DeepInlineIf -> errors.add("line ${stmt.line}: deepinline if condition could not be evaluated at compile time")
            is Stmt.Scope -> {
                table.pushScope()
                val savedUnsafe = unsafeContext
                if (stmt.unsafe) unsafeContext = true
                resolveBody(stmt.body, returnType)
                unsafeContext = savedUnsafe
                table.popScope()
            }
            is Stmt.Assert -> {
                val condType = resolveExpr(stmt.condition) ?: return
                if (condType != IrType.Bool) {
                    errors.add("line ${stmt.line}: assert condition must be Bool, got $condType")
                }
                val msgType = resolveExpr(stmt.message) ?: return
                if (msgType != IrType.String) {
                    errors.add("line ${stmt.line}: assert message must be String, got $msgType")
                }
            }
            is Stmt.Trace -> {
                val level = stmt.level ?: defaultTraceLevel(stmt.line)
                val levelType = resolveExpr(level) ?: return
                if (levelType != IrType.Named("LogLevel")) {
                    errors.add("line ${stmt.line}: trace level must be LogLevel, got $levelType")
                }
                val msgType = resolveExpr(stmt.message) ?: return
                if (msgType != IrType.String) {
                    errors.add("line ${stmt.line}: trace message must be String, got $msgType")
                }
            }
            is Stmt.While -> {
                val condType = resolveExpr(stmt.condition)
                if (condType != null && condType != IrType.Bool) {
                    errors.add("line ${stmt.line}: while condition must be Bool, got $condType")
                }
                table.pushScope()
                narrowing(stmt.condition, true) { inLoop { resolveBody(stmt.body, returnType) } }
                table.popScope()
            }
            is Stmt.For -> {
                when (val iter = stmt.iterable) {
                    is Expr.Range -> {
                        val row = resolveWalk(stmt, iter) ?: return
                        table.pushScope()
                        // Fixed like every other loop's row: the counter is the
                        // loop's, and writing the binding never advanced it.
                        table.defineVariable(
                            VariableSymbol(
                                stmt.name,
                                loopRowType(stmt, row),
                                mutable = false,
                                valueMutable = false,
                                loopVariable = true,
                                declaredRef = table.lookupRangeBounds(iter)?.takeIf { row.isErased() },
                            ),
                        )
                        stmt.indexName?.let { index ->
                            table.defineVariable(
                                VariableSymbol(index, IrType.Int, mutable = false, valueMutable = false, loopVariable = true),
                            )
                        }
                        inLoop { resolveBody(stmt.body, returnType) }
                        table.popScope()
                    }
                    else -> {
                        val iterType = resolveExpr(iter)
                        if (iterType == null) return
                    // A range value walks as its literal would (RANGE_DIP §6).
                    val rangeBound = (iterType as? IrType.Named)
                        ?.takeIf { it.name.substringAfterLast("__") == Intrinsics.RANGE && it.args.size == 1 }
                        ?.args?.single()
                    if (rangeBound != null) {
                        val (row, param) = resolveRangeValueWalk(stmt, rangeBound) ?: return
                        table.pushScope()
                        table.defineVariable(
                            VariableSymbol(
                                stmt.name,
                                loopRowType(stmt, row),
                                mutable = false,
                                valueMutable = false,
                                loopVariable = true,
                                declaredRef = param?.let { TypeRef.Named(it) },
                            ),
                        )
                        stmt.indexName?.let { index ->
                            table.defineVariable(
                                VariableSymbol(index, IrType.Int, mutable = false, valueMutable = false, loopVariable = true),
                            )
                        }
                        inLoop { resolveBody(stmt.body, returnType) }
                        table.popScope()
                        return
                    }
                    // An iterator walks itself: it says when there is a row and
                    // what the row is, which is all `for` needs.
                    val walked = (iterType as? IrType.Named)?.name?.let { owner ->
                        table.lookupMethod(owner, "next")
                            ?.let { table.lookupFunction(it) }
                            ?.takeIf { table.lookupMethod(owner, "hasNext") != null }
                            ?.returnType
                    }
                    if (walked != null) {
                        table.pushScope()
                        table.defineVariable(
                            VariableSymbol(stmt.name, loopRowType(stmt, walked), mutable = false, loopVariable = true),
                        )
                        stmt.indexName?.let { index ->
                            table.defineVariable(
                                VariableSymbol(index, IrType.Int, mutable = false, valueMutable = false, loopVariable = true),
                            )
                        }
                        inLoop { resolveBody(stmt.body, returnType) }
                        table.popScope()
                        return
                    }
                    // A collection that says it is `Indexed` walks by position.
                    val positional = indexedElementType(table, iterType)
                    if (positional != null) {
                        table.pushScope()
                        table.defineVariable(
                            VariableSymbol(stmt.name, loopRowType(stmt, positional), mutable = false, loopVariable = true),
                        )
                        stmt.indexName?.let { index ->
                            table.defineVariable(
                                VariableSymbol(index, IrType.Int, mutable = false, valueMutable = false, loopVariable = true),
                            )
                        }
                        inLoop { resolveBody(stmt.body, returnType) }
                        table.popScope()
                        return
                    }
                    if (iterType !is IrType.Array && iterType !is IrType.Set) {
                        errors.add(
                            "line ${stmt.line}: for loop iterable must be a range, an array, an " +
                                "iterator, or an Indexed collection, got ${iterType.shown()}",
                        )
                        return
                    }
                    table.pushScope()
                    val elementType = when (iterType) {
                        is IrType.Array -> iterType.element
                        is IrType.Set -> iterType.element
                        else -> error("unreachable")
                    }
                    table.defineVariable(
                        VariableSymbol(stmt.name, loopRowType(stmt, elementType), mutable = false, loopVariable = true),
                    )
                    stmt.indexName?.let { index ->
                        table.defineVariable(
                            VariableSymbol(index, IrType.Int, mutable = false, valueMutable = false, loopVariable = true),
                        )
                    }
                    inLoop { resolveBody(stmt.body, returnType) }
                        table.popScope()
                    }
                }
            }
            is Stmt.Loop -> {
                // `loop xs by 5.seconds { … }` waits between passes, and waiting
                // means suspending. In a plain function there is nothing to
                // suspend - the wait would block whoever called it - so the form
                // is only meaningful where suspension is.
                if (stmt.everySeconds != null && !asyncContext) {
                    errors.add(
                        "line ${stmt.line}: 'loop … by …' waits between passes, which suspends - " +
                            "declare the function 'async func' (or 'react async func')",
                    )
                }
                stmt.everySeconds?.let { resolveExpr(it) }
                table.pushScope()
                inLoop { resolveBody(stmt.body, returnType) }
                table.popScope()
            }
            is Stmt.Break -> {
                if (stmt.value != null) {
                    resolveExpr(stmt.value)
                    errors.add(
                        "line ${stmt.line}: a break value is only valid in a for-expression; " +
                            "use 'break value' inside 'for … else …'",
                    )
                }
            }
            is Stmt.Continue -> { /* no type constraint */ }
            is Stmt.Exchange -> resolveExchange(stmt)
            is Stmt.IndexAssign -> {
                if (!checkValueMutable(stmt.target, stmt.line, "assign by index")) return
                // `p.*[i] = v` writes the i-th slot of the buffer, for the same
                // reason `p.*[i]` reads it - see [bufferPointerType].
                val targetType = bufferPointerType(stmt.target)
                    ?: resolveExpr(stmt.target) ?: return
                // A pack's own `oper[]=`, or the one a spec declares.
                if (targetType is IrType.Named) {
                    val mangled = table.lookupMethod(targetType.name, "indexSet")
                    val params = if (mangled != null) {
                        table.lookupFunction(mangled)?.let { instantiateMember(table, targetType, it) }
                            ?.params?.map { it.second }?.takeLast(2).orEmpty()
                    } else {
                        table.lookupSpecMethod(targetType.name, "indexSet")
                            ?.let { instantiateSpecMember(table, targetType, it) }?.paramTypes
                    }
                    if (params == null) {
                        errors.add(
                            "line ${stmt.line}: '${targetType.shown()}' cannot be assigned by index - " +
                                "it declares no 'oper[]= ${targetType.name}!.(index: …, value: …)'",
                        )
                        return
                    }
                    subscriptArgument(stmt.index, params.getOrNull(0), targetType, stmt.line) ?: return
                    subscriptArgument(stmt.value, params.getOrNull(1), targetType, stmt.line, "value") ?: return
                    return
                }
                // Map index-assign: `map[key] = value`.
                if (targetType is IrType.Map) {
                    seedExpectedValue(stmt.index, targetType.key)
                    seedExpectedValue(stmt.value, targetType.value)
                    resolveExpr(stmt.index) ?: return
                    resolveExpr(stmt.value) ?: return
                    return
                }
                // Pointer index-assign: `ptr[i] = value` (C++-style *(ptr+i) = value).
                if (targetType is IrType.Pointer) {
                    if (!targetType.mutable) {
                        errors.add("line ${stmt.line}: cannot write through '$targetType' - use a mutable '^' pointer")
                        return
                    }
                    seedExpectedValue(stmt.value, targetType.inner)
                    val indexType = resolveExpr(stmt.index) ?: return
                    if (!IrType.isInteger(indexType)) {
                        errors.add("line ${stmt.line}: pointer index must be an integer, got $indexType")
                    }
                    val valueType = resolveExpr(stmt.value) ?: return
                    if (!isCompatible(targetType.inner, adoptLiteralType(stmt.value, valueType, targetType.inner))) {
                        errors.add("line ${stmt.line}: cannot assign $valueType through pointer to ${targetType.inner}")
                    }
                    return
                }
                // Primitive set index-assign: `s[i] = value` (list-backed, by position).
                if (targetType is IrType.Set) {
                    seedExpectedValue(stmt.value, targetType.element)
                    resolveExpr(stmt.index) ?: return
                    resolveExpr(stmt.value) ?: return
                    return
                }
                val indexType = resolveExpr(stmt.index) ?: return
                if (targetType !is IrType.Array) {
                    errors.add("line ${stmt.line}: cannot index-assign to $targetType (not an array)")
                    return
                }
                if (indexType != IrType.Int) {
                    errors.add("line ${stmt.line}: array index must be Int, got $indexType")
                    return
                }
                seedExpectedValue(stmt.value, targetType.element)
                val valueType = resolveExpr(stmt.value) ?: return
                if (!isCompatible(targetType.element, adoptLiteralType(stmt.value, valueType, targetType.element))) {
                    errors.add("line ${stmt.line}: cannot assign $valueType to array of ${targetType.element}")
                }
                // The array owns its elements: storing one gives it away.
                checkByValueTransfer(stmt.value, valueType, stmt.line, storeInto = "${ownedPlaceSpelling(stmt.target) ?: "the array"}[…]")
                val integer = targetType.element as? IrType.Integer
                val literal = untypedIntLiteral(stmt.value)
                if (integer != null && literal != null && !integerLiteralFits(literal, integer)) {
                    errors.add("line ${stmt.line}: array element $literal does not fit $integer")
                }
                rememberClosureBorrows(borrowRoot(stmt.target)?.let(table::lookupVariable), stmt.value, merge = true)
            }
            is Stmt.DerefAssign -> {
                val target = resolveExpr(stmt.target) ?: return
                if (target !is IrType.Pointer) {
                    errors.add("line ${stmt.line}: cannot dereference-assign to $target (not a pointer)")
                    return
                }
                seedExpectedValue(stmt.value, target.inner)
                val valueType = resolveExpr(stmt.value) ?: return
                if (!isCompatible(target.inner, adoptLiteralType(stmt.value, valueType, target.inner))) {
                    errors.add("line ${stmt.line}: cannot assign $valueType through pointer to ${target.inner}")
                }
                // `p.^ = v` writes through the pointer, which a `T*` does not permit.
                // The sigil at the write site already says which one this is.
                if (target is IrType.Pointer && !target.mutable) {
                    errors.add(
                        "line ${stmt.line}: cannot write through '$target' - " +
                            "a read-only pointer. Allocate it with 'alloc^' to get a '${target.inner}^'",
                    )
                }
            }
            is Stmt.MemberAssign -> {
                unionNameOf(inferredTargetType(stmt.target))?.let { requireUnsafeForUnion(it, stmt.line) }
                if (!checkValueMutable(stmt.target, stmt.line, "assign to member '${stmt.name}'")) return
                val resolvedTarget = resolveExpr(stmt.target) ?: return
                if (resolvedTarget is IrType.Pointer && !resolvedTarget.mutable) {
                    errors.add("line ${stmt.line}: cannot write through '$resolvedTarget' - use a mutable '^' pointer")
                    return
                }
                // Auto-deref: assigning through a pointer writes through it (`p.v = x` == `(*p).v = x`).
                var targetType = if (resolvedTarget is IrType.Pointer) resolvedTarget.inner else resolvedTarget
                // The field states what the value must be, so a `.()` or `.Variant`
                // on the right can be read before it is resolved rather than after,
                // when the position that gave it a type is gone.
                (targetType as? IrType.Named)
                    ?.let { table.lookupStruct(it.name)?.field(stmt.name)?.type }
                    ?.let { seedExpectedValue(stmt.value, it) }
                val valueType = resolveExpr(stmt.value) ?: return
                if (targetType is IrType.Named) {
                    var field = table.lookupStruct(targetType.name)?.field(stmt.name)
                    if (field == null) {
                        val dereferenced = userDerefType(targetType)
                        if (dereferenced != null) {
                            targetType = dereferenced
                            field = table.lookupStruct(targetType.name)?.field(stmt.name)
                        }
                    }
                    if (field == null) {
                        errors.add("line ${stmt.line}: no member '${stmt.name}' on pack ${sourcePackTypeName(targetType.name)}")
                        return
                    }
                    val selfTarget = stmt.target as? Expr.Identifier
                    if (selfTarget?.name == "self" && table.lookupVariable("self")?.mutable == false) {
                        errors.add("line ${stmt.line}: cannot mutate '${stmt.name}' through an immutable 'self&' receiver (use 'self!')")
                        return
                    }
                    if (!canAccessMember(targetType.name, stmt.name, field.visibility)) {
                        reportInaccessible(stmt.line, "field", targetType.name, stmt.name, field.visibility)
                        return
                    }
                    if (!field.mutable) {
                        errors.add("line ${stmt.line}: cannot assign to immutable field '${stmt.name}' of struct ${targetType.name}")
                        return
                    }
                    if (!isCompatible(field.type, adoptLiteralType(stmt.value, valueType, field.type))) {
                        errors.add("line ${stmt.line}: cannot assign $valueType to field '${stmt.name}' of type ${field.type}")
                    }
                    // A field that owns its value takes it over (§10 "moving into an existing mutable field").
                    if (field.typeRef !is TypeRef.Reference) {
                        val owner = ownedPlaceSpelling(stmt.target) ?: "the value"
                        checkByValueTransfer(stmt.value, valueType, stmt.line, storeInto = "$owner.${stmt.name}")
                    }
                    val root = borrowRoot(stmt.target)
                    val fieldType = field.type as? IrType.Function
                    if (fieldType?.isEscaping == true || root in borrowedNames ||
                        (root != null && table.variableScopeIndex(root) == 0)) {
                        checkEscapingValue(stmt.value, "is stored in a field that outlives the call")
                    }
                    rememberClosureBorrows(root?.let(table::lookupVariable), stmt.value, merge = true)
                } else {
                    errors.add("line ${stmt.line}: cannot assign member '${stmt.name}' on $targetType (not a struct)")
                }
            }
            is Stmt.When -> {
                val scrutineeType = resolveExpr(stmt.scrutinee) ?: return
                val scrutineeSlot = (scrutineeType as? IrType.Named)?.name?.takeIf { table.lookupSlot(it) != null }
                for (branch in stmt.branches) {
                    var handledBySlot = false
                    for (pattern in branch.patterns) {
                        val parts = SlotPatterns.parts(pattern, scrutineeSlot) ?: continue
                        val slotVariants = table.lookupSlot(parts.slot)
                        if (slotVariants != null) {
                            val variant = slotVariants.find { it.first == parts.variant }
                            if (variant != null) {
                                table.pushScope()
                                for (i in parts.bindings.indices) {
                                    val bindName = (parts.bindings[i] as? Expr.Identifier)?.name
                                    if (bindName != null && i < variant.second.size) {
                                        table.defineVariable(VariableSymbol(bindName, variant.second[i], mutable = true))
                                    }
                                }
                                inBranch { resolveBody(branch.body, returnType) }
                                table.popScope()
                                handledBySlot = true
                                break
                            }
                        }
                    }
                    if (handledBySlot) continue
                    for (pattern in branch.patterns) {
                        // What is being matched is what a pattern's `.Name`
                        // belongs to - the scrutinee is the type statement, so
                        // a branch never has to repeat it.
                        seedExpectedValue(pattern, scrutineeType)
                        resolveExpr(pattern) ?: return
                    }
                    table.pushScope()
                    inBranch { resolveBody(branch.body, returnType) }
                    table.popScope()
                }
                if (stmt.elseBranch != null) {
                    table.pushScope()
                    inBranch { resolveBody(stmt.elseBranch, returnType) }
                    table.popScope()
                } else {
                    // Exhaustiveness check for enum/slot
                    val scrutType: IrType? = scrutineeType
                    if (scrutType != null) {
                        val allVariants = if (scrutType is IrType.Named) {
                            table.lookupSlot(scrutType.name)?.map { it.first }
                                ?: table.lookupEnum(scrutType.name)
                        } else null
                        if (allVariants != null && scrutType is IrType.Named) {
                            val covered = mutableSetOf<String>()
                            for (branch in stmt.branches) {
                                for (pattern in branch.patterns) {
                                    extractVariantName(pattern, table)?.let { covered.add(it) }
                                }
                            }
                            val missing = allVariants.filter { it !in covered && it != "_" }
                            if (missing.isNotEmpty()) {
                                errors.add("line ${stmt.line}: non-exhaustive when: missing variants ${missing.joinToString(", ")}")
                            }
                        }
                    }
                }
            }
            is Stmt.Throw -> {
                resolveExpr(stmt.value)
                // `T!E` enforcement: a thrown error variant must belong to the declared set E.
                val thrownSet = failSetOf(stmt.value)
                if (thrownSet != null && declaredFailSets != null && thrownSet !in declaredFailSets.orEmpty()) {
                    val declared = declaredFailSets.orEmpty().let {
                        if (it.size == 1) "!${it.single()}" else "![${it.joinToString(", ")}]"
                    }
                    errors.add("line ${stmt.line}: function declares '$declared' but throws error from '$thrownSet'")
                }
            }
            is Stmt.Panic -> { resolveExpr(stmt.message) }
            is Stmt.Yield -> { resolveExpr(stmt.value) }
            is Stmt.Try -> {
                table.pushScope()
                resolveBody(stmt.body, returnType)
                table.popScope()
                if (stmt.catchBody != null) {
                    table.pushScope()
                    if (stmt.catchName != null) {
                        table.defineVariable(VariableSymbol(stmt.catchName, IrType.Any, mutable = false))
                    }
                    resolveBody(stmt.catchBody, returnType)
                    table.popScope()
                }
            }
            is Stmt.Defer -> {
                table.pushScope()
                resolveBody(stmt.body, returnType)
                table.popScope()
            }
            is Stmt.InlineAssert -> errors.add("line ${stmt.line}: inline assert could not be evaluated at compile time")
            is Stmt.InlineTrace -> errors.add("line ${stmt.line}: inline trace could not be evaluated at compile time")
        }
    }

    /**
     * The width `Byte(4)` reads its literal at, or null when the call is a call.
     *
     * The named type has to *be* written as a literal - `bridge pack
     * Byte(IntLiteral)` - and the one argument has to be that literal. Anything
     * else is an ordinary constructor call and resolves as one.
     */
    private fun literalWidthOf(expr: Expr.Call): IrType? {
        if (expr.receiver != null || expr.args.size != 1) return null
        // The name may be an alias: `Long` is `Int<64>`, and what says it is
        // written as a literal is the type the alias names.
        val named = IrType.aliases[expr.callee] as? TypeRef.Named
        val kind = table.lookupStruct(named?.name ?: expr.callee)?.literalKind ?: return null
        val matches = when (expr.args.single()) {
            // `4` is an integer literal; whether the width that reads it is
            // signed is the width's business, not the literal's.
            is Expr.IntLiteral -> kind == Literals.INT || kind == Literals.UINT
            is Expr.DoubleLiteral -> kind == Literals.REAL
            else -> return null
        }
        val width = IrType.aliases[expr.callee]?.let { IrType.resolve(it) }
            ?: if (IrType.isPrimitiveName(expr.callee)) IrType.fromName(expr.callee)
            else IrType.Named(expr.callee)
        if (!matches) {
            errors.add(
                "line ${expr.line}: '${expr.callee}' is written as a $kind, " +
                    "and this is not one",
            )
        }
        checkIntegerLiteral(expr.args.single(), width)
        return width
    }

    private fun defaultTraceLevel(line: Int): Expr {
        val first = table.lookupEnum("LogLevel")?.firstOrNull() ?: "Debug"
        return Expr.Member(Expr.Identifier("LogLevel", line), first, line)
    }

    /**
     * `.[args; count]` - the type of `count` values built the same way.
     *
     * Returns null when the left side does not name a type, which leaves an
     * ordinary `f() * 2` to be multiplication as it always was.
     *
     * Two kinds of thing can be repeated. An array is filled - that is what an
     * array *is*, `count` slots - and anything else needs a `ctor` that said it
     * takes a repetition, because building one value `count` times is not the
     * same as building one and only the author knows what the count means.
     */
    private fun resolveRepeatedConstruction(construct: Expr, count: Expr, line: Int): IrType? {
        // `alloc .[…; count]` - `count` slots of what the pointer points at.
        // The slot type was settled when the expectation was seeded, so it is
        // read back rather than derived again from a context that is gone.
        if (construct is Expr.Alloc) {
            val countType = resolveExpr(count) ?: return null
            if (countType != IrType.Int && countType != IrType.Long) return null
            val element = repeatedElementType(construct.value) ?: return null
            return IrType.Pointer(element, mutable = construct.mutable)
        }
        val call = when (construct) {
            is Expr.Call -> construct
            is Expr.InferredMember -> table.inferredConstructionCall(construct) ?: return null
            else -> return null
        }
        val countType = resolveExpr(count) ?: return null
        if (countType != IrType.Int && countType != IrType.Long) return null
        val owner = IrType.Named(call.callee, call.typeArgs.map { IrType.resolve(it, emptySet()) })
        if (table.lookupFunction(ctorFactorySymbol(call.callee, call.args.size + 1, repeated = true)) != null) {
            call.args.forEach { resolveExpr(it) }
            return owner
        }
        val factory = table.lookupTypeStatic(owner.name, BRACKET_CONSTRUCTOR)
        val element = if (owner.name == "Array") owner.args.firstOrNull() ?: IrType.Any
            else literalFactoryTypes(table, owner, factory ?: return null).first
        if (call.args.isNotEmpty()) {
            val value = call.args.singleOrNull() ?: (typeRefOf(element) as? TypeRef.Named)?.let {
                Expr.Call(it.name, call.args, line, typeArgs = it.args)
            } ?: return null
            val actual = resolveContextualArgument(value, element) ?: return null
            if (!isCompatible(element, actual)) errors.add("line $line: expected $element in repeated construction, got $actual")
        }
        return if (owner.name == "Array") IrType.Array(element) else owner
    }

    /**
     * `p.*` where `p` is a pointer to something that cannot itself be indexed.
     *
     * Answers the pointer's own type, so the index that follows reads a slot of
     * the buffer rather than trying to index a single value. Null for anything
     * else, which leaves the deref to mean what it says.
     */
    private fun bufferPointerType(target: Expr): IrType? {
        val deref = target as? Expr.Deref ?: return null
        val pointer = resolveExpr(deref.target) as? IrType.Pointer ?: return null
        return if (isIndexableType(pointer.inner)) null else pointer
    }

    /** Whether `x[i]` means something for a value of this type on its own. */
    private fun isIndexableType(type: IrType): Boolean = when (type) {
        is IrType.Array, is IrType.Map, is IrType.Set, is IrType.Pointer -> true
        IrType.String -> true
        is IrType.Named -> table.lookupMethod(type.name, "index") != null
        else -> false
    }

    /** What one slot of an allocated repetition holds, or null if nothing said. */
    private fun repeatedElementType(construct: Expr): IrType? {
        val name = when (construct) {
            is Expr.InferredMember -> table.lookupInferredMember(construct)
            is Expr.Call -> construct.callee
            else -> null
        } ?: return null
        return elementTypeNamed(name)
    }

    /**
     * The slot type a name stands for.
     *
     * A type parameter names no type of its own - generics are erased - so a
     * buffer of `T` is a buffer of anything, which is also what the declared
     * `T*` field it is assigned to resolves to. Anything declared keeps its name.
     */
    private fun elementTypeNamed(name: String): IrType = when {
        IrType.isPrimitiveName(name) -> IrType.fromName(name)
        table.lookupStruct(name) != null -> IrType.Named(name)
        else -> IrType.Any
    }

    private fun resolveExpr(expr: Expr): IrType? {
        val type = resolveExprInner(expr)
        if (table.semanticFacts.enabled) {
            val visible = table.visibleVariables()
            // A call evaluated at compile time is still the call that was written.
            table.semanticFacts.foldedCall(expr)?.let { call ->
                table.lookupFunction(call.callee)?.let { table.semanticFacts.callable(call, it) }
                table.semanticFacts.expression(call, type, visible)
            }
            table.semanticFacts.expression(expr, type, visible)
        }
        return type
    }

    private fun resolveExprInner(expr: Expr): IrType? {
        return when (expr) {
            // Reached with no expected type: `.Name` on its own says nothing.
            is Expr.InferredMember -> resolveInferredMember(expr, null)
            is Expr.MapEntryArg -> {
                errors.add(
                    "line ${expr.line}: 'key: value' is only an argument of a macro that takes " +
                        "'[...\${key: value}]' - no macro arm matched this invocation",
                )
                null
            }
            is Expr.IntLiteral -> IrType.defaultInt
            is Expr.DoubleLiteral -> IrType.defaultFloat
            is Expr.StringLiteral -> IrType.String
            is Expr.BoolLiteral -> IrType.Bool
            is Expr.NullLiteral -> IrType.Nullable(IrType.Nothing)
            is Expr.CharLiteral -> IrType.Char
            is Expr.Identifier -> {
                checkNotMoved(expr.name, expr.line)
                checkNotMutablyBorrowed(expr.name, expr.line)
                checkBorrowAcrossSuspension(expr.name, expr.line)
                checkCapture(expr.name, expr.line)
                val found = table.lookupVariable(expr.name)
                    ?: throughTypeAlias(expr.name)?.let { table.lookupVariable(it) }
                // `using self { purge (keys, values) }` names its receiver once
                // and reaches into it for the rest of the form - that is
                // the whole point of `using`, and the names inside it are
                // already qualified by the line they are written on. A member it
                // opens stands closer than a global of the same name, and a
                // parameter or local closer than either.
                val openedMember = if (found == null || table.isGlobalOnly(expr.name)) {
                    contextualValues.asReversed()
                        .filter { it.prefersMembers }
                        .firstNotNullOfOrNull { frame ->
                            frame.values.firstNotNullOfOrNull { (_, type) ->
                                (type as? IrType.Named)?.let { table.lookupStruct(it.name)?.field(expr.name) }
                            }
                        }
                } else null
                val sym = if (openedMember != null) null else found
                if (sym == null) {
                    val opened = openedMember
                    // Otherwise a bare name inside a member resolves to
                    // parameters and locals only. A field belongs to the
                    // receiver, and reading it as though it stood on its own is
                    // what let `self.offset = offset - size` mean two different
                    // things by the same word on one line.
                    val receiverField = currentReceiverType?.let { table.lookupStruct(it)?.field(expr.name) }
                    when {
                        opened != null -> opened.type
                        // Kotlin-compatible Unit is both a type and the single
                        // value inhabiting it.  It needs no declaration in the
                        // value table: the compiler supplies the singleton.
                        expr.name == "Unit" -> IrType.Unit
                        receiverField != null -> {
                            errors.add(
                                "line ${expr.line}: '${sourceSymbol(expr.name)}' is a field of " +
                                    "$currentReceiverType - write 'self.${sourceSymbol(expr.name)}'",
                            )
                            null
                        }
                        else -> {
                            reportUndefined(
                                expr.name,
                                SemanticSymbolNamespace.VALUE,
                                expr.line,
                                expr.column,
                                expr.length,
                            )
                            null
                        }
                    }
                } else {
                    table.semanticFacts.reference(expr, sym)
                    // A test proved this binding non-null here (TYPE_DIP §2.1),
                    // unless the read is the optional `.require()` asks.
                    if (narrowed[expr.name] === sym && unwrapReceivers.none { it === expr }) {
                        (sym.type as IrType.Nullable).inner
                    } else sym.type
                }
            }
            is Expr.UpperScopeAccess -> {
                val selectedScope = table.variableScopeIndexInUpperScope(expr.name, expr.depth)
                val crossedLambda = selectedScope != null && selectedScope != 0 &&
                    lambdaFrames.any { selectedScope < it.floor }
                if (crossedLambda) {
                    errors.add(
                        "line ${expr.line}: upper-scope access cannot bypass a lambda capture boundary; " +
                            "capture '${expr.name}' after ';' and use a capture alias when it is shadowed",
                    )
                    return null
                }
                val sym = table.lookupVariableInUpperScope(expr.name, expr.depth)
                if (sym == null) {
                    val colons = "::".repeat(expr.depth)
                    errors.add("line ${expr.line}: '${expr.name}' not found at scope depth $colons")
                    null
                } else sym.type
            }
            is Expr.Unary -> {
                val operandType = resolveExpr(expr.operand) ?: return null
                // A user type answers `-x`, `!x` and `~x` through the operator it
                // declared. Checked before the built-in rules, which reject any
                // non-numeric operand outright - that rejection is what made a
                // declared unary operator dead code.
                if (operandType is IrType.Named) {
                    unaryOverloadName(expr.op)?.let { operName ->
                        table.lookupUnaryOperator(operandType.name, operName)?.let { mangled ->
                            return table.lookupFunction(mangled)?.returnType ?: operandType
                        }
                    }
                }
                when (expr.op) {
                    TokenType.MINUS -> {
                        // Any (an erased generic T) negates at runtime.
                        if (!IrType.isNumeric(operandType) && operandType != IrType.Any) {
                            errors.add("line ${expr.line}: cannot negate $operandType")
                            null
                        } else operandType
                    }
                    TokenType.BANG -> {
                        if (operandType != IrType.Bool) {
                            errors.add("line ${expr.line}: '!' requires Bool, got $operandType")
                            null
                        } else IrType.Bool
                    }
                    TokenType.TILDE -> {
                        if (!IrType.isInteger(operandType)) {
                            errors.add("line ${expr.line}: '~' requires integer, got $operandType")
                            null
                        } else operandType
                    }
                    else -> { errors.add("line ${expr.line}: unknown unary op ${expr.op}"); null }
                }
            }
            is Expr.IncDec -> {
                val targetType = resolveExpr(expr.target) ?: return null
                if (expr.op != TokenType.PLUS_PLUS && expr.op != TokenType.MINUS_MINUS) {
                    errors.add("line ${expr.line}: invalid increment operator ${expr.op}")
                    return null
                }
                if (!IrType.isInteger(targetType) && targetType !in IrType.floatTypes && targetType != IrType.Any) {
                    errors.add("line ${expr.line}: ${expr.op} requires a numeric target, got $targetType")
                    return null
                }
                val incremented = (expr.target as? Expr.Identifier)?.let { table.lookupVariable(it.name) }
                if (incremented?.loopVariable == true) {
                    errors.add(loopVariableWrite(incremented.name, expr.line))
                    return null
                }
                if (!checkValueMutable(expr.target, expr.line, "increment or decrement")) return null
                if (expr.target !is Expr.Identifier) {
                    errors.add("line ${expr.line}: increment expressions currently require a variable target")
                    return null
                }
                targetType
            }
            is Expr.Binary -> {
                // `.[args; count]` builds `count` values, so the `*` joins a
                // construction to a count rather than multiplying two numbers.
                asRepeatedConstruction(expr)?.let { (construct, count) ->
                    resolveRepeatedConstruction(construct, count, expr.line)?.let { return it }
                }
                // `fin x: Cent = 4_611_686_018_427_387_904 * 8` - literals alone,
                // landing where a width was asked for: each literal is read at it,
                // and so is the result. With no width asked for they are `Int`s,
                // as below.
                if (isLiteralArithmetic(expr) || isRealLiteralArithmetic(expr)) literalWidths[LiteralSite(expr)]?.let { width ->
                    seedLiteralWidth(expr.left, width)
                    seedLiteralWidth(expr.right, width)
                    val left = resolveExpr(expr.left) ?: return null
                    val right = resolveExpr(expr.right) ?: return null
                    return resolveBinaryType(
                        expr.op,
                        adoptLiteralType(expr.left, left, width),
                        adoptLiteralType(expr.right, right, width),
                        expr.line,
                        operand = expr.right,
                        receiverExpr = expr.left,
                    )
                }
                // `c == .Red` - a comparison states the type of whichever side
                // is written as a bare `.Name`, because the other side has one.
                // This is also how a `when` expression's patterns are typed:
                // each branch condition is an equality on the scrutinee, built
                // by the parser before this pass runs.
                val equality = expr.op == TokenType.EQUAL_EQUAL || expr.op == TokenType.BANG_EQUAL
                // Only the side that needs telling waits for the other, so
                // neither is resolved twice and no error is reported twice.
                // Literal arithmetic on one side is read at the other side's
                // width (`seed * (1 << 70)`), as a lone literal there would be.
                val literalLeft = (isLiteralArithmetic(expr.left) || isRealLiteralArithmetic(expr.left)) && !isLiteralValue(expr.right)
                val fromRight = equality && inferredHead(expr.left) != null && inferredHead(expr.right) == null
                val leftType: IrType
                val rightType: IrType
                if (fromRight || literalLeft) {
                    rightType = resolveExpr(expr.right) ?: return null
                    if (fromRight) seedExpectedValue(expr.left, rightType) else seedLiteralWidth(expr.left, rightType)
                    leftType = resolveExpr(expr.left) ?: return null
                } else {
                    leftType = resolveExpr(expr.left) ?: return null
                    if (equality) seedExpectedValue(expr.right, leftType)
                    if (!isLiteralValue(expr.left)) seedLiteralWidth(expr.right, leftType)
                    // `x != null && use(x)`: the right operand runs only when
                    // the left one came out as the operator needs.
                    val outcome = OptionalNarrowing.rightOperandOutcome(expr)
                    rightType = (if (outcome == null) resolveExpr(expr.right)
                        else narrowing(expr.left, outcome) { resolveExpr(expr.right) }) ?: return null
                }
                if (equality && inferredHead(expr.right) == null && !isExplicitVariantReference(expr.right)) {
                    // Either operand can supply the other's enum type. The
                    // pre-resolution seed above handles the right side. A
                    // separately typed right operand can also make a qualifier
                    // on the left redundant (`FileKind.File == kind`). An
                    // explicit or inferred variant is deliberately not such an
                    // anchor: suggesting both sides of `Kind.A == Kind.B` would
                    // let fix-all create the ambiguous `.A == .B`.
                    seedExpectedValue(expr.left, rightType)
                }
                resolveBinaryType(
                    expr.op,
                    adoptLiteralType(expr.left, leftType, rightType),
                    adoptLiteralType(expr.right, rightType, leftType),
                    expr.line,
                    operand = expr.right,
                    receiverExpr = expr.left,
                )
            }
            is Expr.Call -> {
                // `Array(a, b, c)` - what `arr![a, b, c]` expands to. An array is
                // the compiler's own aggregate, so making one needs no library and
                // no import; the library only declares what an array offers.
                if (expr.callee == Intrinsics.ARRAY && expr.receiver == null) {
                    return resolveExpr(arrayCallLiteral(expr))
                }
                // `Tuple<A, B>(a, b)` is `(a, b)`, the stated arguments typing
                // its elements as a binding's type would.
                if (expr.callee == Intrinsics.TUPLE && expr.receiver == null) {
                    val literal = tupleCallLiteral(expr) ?: run {
                        errors.add("line ${expr.line}: a tuple has at least two elements, got ${expr.args.size}")
                        return null
                    }
                    if (expr.typeArgs.isNotEmpty()) {
                        val stated = tryResolveType(TypeRef.Named(Intrinsics.TUPLE, expr.typeArgs), expr.line) ?: return null
                        seedExpectedValue(literal, stated)
                        val built = resolveExpr(literal) ?: return null
                        if (!isCompatible(stated, adoptLiteralType(literal, built, stated))) {
                            errors.add("line ${expr.line}: '${stated.shown()}' cannot be built from ${built.shown()}")
                            return null
                        }
                        return stated
                    }
                    return resolveExpr(literal)
                }
                // `Byte(4)` - a literal read at a width, not a call. The type
                // says it is written as a literal (`bridge pack Byte(IntLiteral)`),
                // and `4` is already one, so naming the width is the whole
                // difference between this and writing `4`.
                literalWidthOf(expr)?.let { return it }
                if (expr.callee == "__purge" && expr.args.size == 1) {
                    val value = expr.args.single()
                    // purge itself consumes ownership; callers do not spell
                    // take a second time. Use the same alias/lifetime checks
                    // as every other move, including use after destruction.
                    if (value is Expr.Isolated && value.op == OwnershipOp.TAKE) resolveExpr(value)
                    else resolveOwnershipOp(Expr.Isolated(value, expr.line, op = OwnershipOp.TAKE))
                    return IrType.Unit
                }
                // `delay <ms>` parses as a call; it suspends like an `await`.
                if (expr.callee == "__delay") noteSuspension()
                // Value call `receiver(args)` - the receiver must be a function value.
                expr.receiver?.let { recv ->
                    val recvType = resolveExpr(recv)
                    if (recvType is IrType.Function) {
                        return resolveCallableArguments("callable value", recvType, expr.args, expr.line)
                    }
                    for (arg in expr.args) resolveExpr(arg)
                    if (recvType != null && recvType != IrType.Any) {
                        errors.add("line ${expr.line}: value of type '$recvType' is not callable")
                    }
                    return IrType.Any
                }
                if (expr.callee == "__defaultLogLevel") return IrType.Named("LogLevel")
                if (expr.callee == "__reflect") {
                    errors.add("line ${expr.line}: reflect is compile-time-only and must be followed by .hasAnnot<D> or .annotMeta<D>")
                    return null
                }
                if (expr.callee == "__hasAnnot" || expr.callee == "__annotMeta") {
                    errors.add("line ${expr.line}: '${if (expr.callee == "__hasAnnot") "hasAnnot" else "annotMeta"}' is a compile-time-only property and must be used inside inline code")
                    return null
                }
                // Struct construction: `Name(args)` where Name is a pack. Inside an
                // impl, `Self(…)` builds the type the impl is on - the same meaning
                // `Self` already has in a signature, now in expression position.
                val calleeName = selfToReceiver(expr.callee)
                // A member of a receiver in scope answers a bare call before a
                // free function or a pack of the same name: inside `impl Text` or
                // `using anchor { … }` the member is what was meant, and reaching
                // past it to something free would need the free one to be named.
                //
                // The exception is the member the call is written inside, which
                // must not shadow itself - that is what lets `Label(value)` in
                // `func Label[self: Self!](…)` still build the pack.
                val contextualCallee = expr.callee.substringAfterLast("__")
                for (frame in contextualValues.asReversed()) {
                    for ((ctxExpr, ctxType) in frame.values) {
                    if (ctxType !is IrType.Named) continue
                    // A member answers before a free function when it belongs to
                    // the type the call is written in, or to a receiver a `with`
                    // opened. Anything else in scope is incidental, and reaching
                    // into it would change what an ordinary call means.
                    if (!frame.prefersMembers && ctxType.name != currentReceiverType) continue
                    if (ctxType.name == currentReceiverType && contextualCallee == currentMemberName) continue
                    val mangled = table.lookupMethod(ctxType.name, contextualCallee) ?: continue
                    // Only a member that is really there and really callable: a
                    // requirement no implementation answered, or a property, is
                    // not what a call with arguments was reaching for.
                    val member = table.lookupFunction(mangled) ?: continue
                    if (member.isBodyless || member.memberCallStyle == MemberCallStyle.PROPERTY) continue
                    // The receiver a `with` opened was named to be reached into,
                    // and that is what `with` is for. `self` was not: a method is
                    // the receiver's as much as a field is, so calling one bare
                    // reads as a free function and hides which object it acts on.
                    if (!frame.prefersMembers) {
                        errors.add(
                            "line ${expr.line}: '$contextualCallee' is a member of " +
                                "${ctxType.name} - write 'self.$contextualCallee(…)'",
                        )
                        return null
                    }
                    return resolveExpr(
                        Expr.MethodCall(ctxExpr, contextualCallee, expr.args, expr.line, expr.column),
                    )
                    }
                }
                val struct = table.lookupStruct(calleeName)
                if (struct != null) {
                    // `HashSet<Double>()` is checked against the pack's `where`
                    // clause as the type `HashSet<Double>` written anywhere is:
                    // by `BoundChecker`, which reads every written type.
                    // A declared `ctor` answers before the fields do: it takes the
                    // arguments it declared rather than one per field, and yields
                    // whatever it says it yields. One that reads a receiver from
                    // scope only applies where that receiver is in scope, so the
                    // same name still constructs the pack everywhere else.
                    // A named argument may name a later parameter, so binding one
                    // needs every slot - the factory that takes them all.
                    // A named argument or a trailing block may fill a slot past
                    // one left to its default, so the count written says nothing
                    // about which parameters it reaches. Any factory found tells
                    // how many there are, and that one binds them all.
                    val probe = (expr.args.size..expr.args.size + 8).firstNotNullOfOrNull {
                        table.lookupFunction("__ctor_${calleeName}_$it")
                    // A variadic ctor's last parameter takes however many arguments
                    // are left, so it answers a call *wider* than its own arity -
                    // `.(1, 2, 3)` reaches `ctor .(...args: T)`, which has one.
                    } ?: (expr.args.size downTo 1).firstNotNullOfOrNull { arity ->
                        table.lookupFunction("__ctor_${calleeName}_$arity")?.takeIf { it.isVariadic }
                    }
                    // `ctor .()` answers a call that writes no arguments, ahead
                    // of a ctor whose parameters all have defaults. It yields the
                    // value it fills, which is typed as the fields below type it.
                    val receiverOnly = expr.args.isEmpty() && receiverOnlyCtorSymbol(calleeName, table) != null
                    val factory = probe?.takeUnless { receiverOnly }?.let {
                        table.lookupFunction(
                            "__ctor_${calleeName}_${it.paramNames.size - it.contextualParams}",
                        ) ?: it
                    }
                    val ownerType = IrType.Named(calleeName, expr.typeArgs.map { IrType.resolve(it) },
                        expr.typeArgs.map { (it as? TypeRef.Const)?.value })
                    if (receiverOnly) {
                        val symbol = receiverOnlyCtorSymbol(calleeName, table)!!
                        val constructor = table.lookupFunction(symbol)!!
                        if (constructor.returnType != IrType.Unit) {
                            return instantiateMember(table, ownerType, constructor).returnType
                        }
                    }
                    val typedFactory = factory?.let { instantiateMember(table, ownerType, it) }
                    // A ctor's `where` clause is decided for the type arguments
                    // this construction chooses, as a generic call's is.
                    if (factory?.whereClause != null && !constructorConstraintHolds(ownerType, factory.whereClause, expr.line)) return null
                    if (typedFactory != null) {
                        val factory = typedFactory
                        val scoped = factory.params.take(factory.contextualParams).all { (_, t) ->
                            contextualValues.any { frame -> frame.values.any { it.second == t } }
                        }
                        if (scoped) {
                            if (!requireReactiveCaller(factory, expr.line)) return null
                            // Each argument is resolved against the parameter it
                            // fills, so a block passed for `children: Anchor&.() -> R`
                            // learns the receiver it is to inherit.
                            val slots = bindCtorArguments(expr, factory) ?: return null
                            for ((i, argument) in slots.withIndex()) {
                                val parameterIndex = factory.contextualParams + i
                                val variadicSlot = factory.isVariadic && parameterIndex >= factory.params.lastIndex
                                val parameterType = factory.params.getOrNull(
                                    if (variadicSlot) factory.params.lastIndex else parameterIndex,
                                )?.second
                                val expected = if (variadicSlot) (parameterType as? IrType.Array)?.element else parameterType
                                // A parameter nobody wrote still takes its default,
                                // and that default is an expression the call site
                                // will lower - so it is typed here like any other.
                                val value = argument ?: factory.defaults[factory.contextualParams + i]
                                if (value == null) {
                                    // A variadic parameter is the last one and takes
                                    // however many arguments are left, none included:
                                    // `ArrayList<T>()` is an empty list, not a call
                                    // missing its argument.
                                    val variadicSlot = factory.isVariadic &&
                                        factory.contextualParams + i == factory.params.lastIndex
                                    if (variadicSlot) continue
                                    errors.add(
                                        "line ${expr.line}: '${expr.callee}' has no argument for " +
                                            "'${factory.paramNames[factory.contextualParams + i]}' " +
                                            "and it has no default",
                                    )
                                    return null
                                }
                                val actual = resolveContextualArgument(value, expected) ?: return null
                                if (parameterIndex !in factory.sharedParams && parameterIndex !in factory.exclusiveParams &&
                                    parameterIndex !in factory.returnedParams) checkByValueTransfer(value, actual, expr.line, construction = true)
                                if (expected != null && !isCompatible(expected, adoptLiteralType(value, actual, expected))) {
                                    errors.add("line ${expr.line}: arg ${i + 1} of '${expr.callee}': expected ${expected.shown()}, got ${actual.shown()}")
                                }
                            }
                            table.semanticFacts.callable(expr, factory)
                            table.stability.constructor(factory.name, calleeName, expr.line, expr.column)
                            return factory.returnType
                        }
                    }
                    if (struct.isBridge) {
                        errors.add("line ${expr.line}: compiler bridge pack '${expr.callee}' cannot be constructed directly")
                        return null
                    }
                    if (struct.isUnion) {
                        requireUnsafeForUnion(calleeName, expr.line)
                        return resolveUnionCtor(expr, struct)
                    }
                    if (expr.args.size > struct.fields.size) {
                        errors.add("line ${expr.line}: '${expr.callee}' has ${struct.fields.size} fields, got ${expr.args.size} arguments")
                        return null
                    }
                    // Named and positional arguments mix freely: a named argument goes
                    // to its own field, and a positional one fills the leftmost field
                    // no name has claimed. `Size(width: 2, 3)` and `Size(2, height: 3)`
                    // both mean the same thing.
                    // Which fields this construction left to their default. A
                    // default may be written in terms of the fields before it,
                    // and only here is it known what those hold.
                    val defaulted = mutableSetOf<Int>()
                    val effectiveArgs = if (expr.args.any { it is Expr.NamedArg }) {
                        val slots = arrayOfNulls<Expr>(struct.fields.size)
                        for (argument in expr.args) {
                            if (argument !is Expr.NamedArg) continue
                            val index = struct.fields.indexOfFirst { it.name == argument.name }
                            if (index < 0) {
                                errors.add("line ${expr.line}: '${expr.callee}' has no field '${argument.name}'")
                                return null
                            }
                            if (slots[index] != null) {
                                errors.add("line ${expr.line}: field '${argument.name}' given twice in '${expr.callee}'")
                                return null
                            }
                            slots[index] = argument.value
                        }
                        var next = 0
                        for (argument in expr.args) {
                            if (argument is Expr.NamedArg) continue
                            while (next < slots.size && slots[next] != null) next++
                            if (next >= slots.size) {
                                errors.add("line ${expr.line}: too many arguments for '${expr.callee}'")
                                return null
                            }
                            slots[next] = argument
                        }
                        struct.fields.mapIndexed { index, field ->
                            slots[index] ?: run {
                                defaulted.add(index)
                                field.default
                            } ?: run {
                                errors.add(
                                    "line ${expr.line}: missing field '${field.name}' in " +
                                        "'${expr.callee}' (no default)",
                                )
                                return null
                            }
                        }
                    } else {
                        // Positional - pad omitted trailing fields with their defaults (`Pack<T>()`).
                        val padded = expr.args.toMutableList()
                        for (i in expr.args.size until struct.fields.size) {
                            val d = struct.fields[i].default
                                ?: run { errors.add("line ${expr.line}: missing field '${struct.fields[i].name}' in '${expr.callee}' (no default)"); return null }
                            defaulted.add(i)
                            padded.add(d)
                        }
                        padded
                    }
                    // `Box(7)` is a `Box<Int>`: what the call does not state, its
                    // arguments do, through the fields they fill. Arguments typed
                    // on their own go first, so a literal does not decide what a
                    // typed argument says.
                    val typeParamSet = struct.typeParams.toSet()
                    val bindings = mutableMapOf<String, List<TypeRef>>()
                    struct.typeParams.zip(expr.typeArgs).forEach { (param, arg) ->
                        if (!arg.isHole) bindings[param] = listOf(arg)
                    }
                    val argTypes = arrayOfNulls<IrType>(effectiveArgs.size)
                    for (i in effectiveArgs.indices) {
                        val argument = effectiveArgs[i]
                        val fieldType = struct.fields[i].type
                        // Storing a closure in a field escapes it - but only where
                        // the field says it keeps the callable. A callable type is
                        // non-escaping by default (§4.7), and a field that merely
                        // holds one for the life of a value it is itself part of
                        // outlives nothing the closure borrowed.
                        val argType = if (i in defaulted) {
                            // The default came from the declaration, so the
                            // fields it may name are the ones declared before
                            // it - the same scope it was checked in there.
                            table.pushScope()
                            for (j in 0 until i) {
                                table.defineVariable(
                                    VariableSymbol(struct.fields[j].name, struct.fields[j].type, mutable = false),
                                )
                            }
                            try {
                                resolveContextualArgument(argument, fieldType)
                            } finally {
                                table.popScope()
                            }
                        } else {
                            resolveContextualArgument(argument, fieldType)
                        } ?: return null
                        argTypes[i] = argType
                        if (i !in defaulted && struct.fields[i].typeRef !is TypeRef.Reference) {
                            checkByValueTransfer(argument, argType, expr.line, construction = true)
                        }
                        if (struct.typeParams.isEmpty()) {
                            if (!isCompatible(fieldType, adoptLiteralType(argument, argType, fieldType))) {
                                errors.add("line ${expr.line}: field '${struct.fields[i].name}' of '${expr.callee}': expected ${fieldType.shown()}, got ${argType.shown()}")
                            }
                        }
                    }
                    if (struct.typeParams.isEmpty()) return IrType.Named(struct.name)
                    for (literalsToo in listOf(false, true)) {
                        for (i in effectiveArgs.indices) {
                            val argument = effectiveArgs[i]
                            val untyped = untypedIntLiteral(argument) != null || isUntypedDoubleLiteral(argument)
                            if (untyped != literalsToo || i in defaulted) continue
                            val written = struct.fields[i].typeRef ?: continue
                            unifyTypeArguments(written, argTypes[i] ?: continue, typeParamSet, bindings)
                        }
                    }
                    // Each field is checked as the arguments made it: a `Box<Int>`
                    // holds an `Int`, whether the call said so or the call's
                    // arguments did.
                    for (i in effectiveArgs.indices) {
                        if (i in defaulted) continue
                        val written = struct.fields[i].typeRef ?: continue
                        if (mentionsUnbound(written, typeParamSet, bindings)) continue
                        val expected = IrType.resolve(substituteTypeParams(written, bindings))
                        // Inside generic code a binding can itself be a type
                        // parameter, which the argument holds erased: neither side
                        // names a type to compare yet.
                        if (namesTypeParameter(expected)) continue
                        val actual = argTypes[i] ?: continue
                        if (!isCompatible(expected, adoptLiteralType(effectiveArgs[i], actual, expected))) {
                            errors.add(
                                "line ${expr.line}: field '${struct.fields[i].name}' of '${expr.callee}': " +
                                    "expected ${expected.shown()}, got ${actual.shown()}",
                            )
                        }
                    }
                    // The type arguments ride along so a later field read knows
                    // what a generic pack's erased slot actually holds. Left
                    // unstated when one could not be told, rather than guessed.
                    val args = struct.typeParams.map { bindings[it]?.singleOrNull() }
                    // `Box(value)` is the `Box<T>` its arguments make it, and
                    // answers to the pack's bounds as the written type does.
                    if (expr.typeArgs.isEmpty() && null !in args) {
                        val tpSet = currentFuncTypeParams +
                            (currentReceiverType?.let { table.lookupStruct(it)?.typeParams?.toSet() } ?: emptySet())
                        validateGenericInstantiation(TypeRef.Named(struct.name, args.filterNotNull()), tpSet, expr.line)
                    }
                    // Generic code building one from its own type parameters'
                    // values answers for them (a written `Box<U>(x)` is BoundChecker's).
                    if (expr.typeArgs.isEmpty()) {
                        checkPassedOn(
                            struct.name, struct.typeParams, genericDeclarations[struct.name]?.whereClause,
                            effectiveArgs.indices.filter { it !in defaulted }.mapNotNull { i ->
                                struct.fields.getOrNull(i)?.typeRef?.let { PassedArgument(it, effectiveArgs[i], argTypes[i]) }
                            },
                            decided = concretelyBound(struct.typeParams, bindings), line = expr.line, writable = true,
                        )
                    }
                    return IrType.Named(
                        struct.name,
                        if (null in args) emptyList() else args.map { IrType.resolve(it!!) },
                    )
                }
                val func = table.lookupFunction(expr.callee)
                // `convert::toString(x)` is a compiler builtin (special-cased in
                // CTCE and every backend); it stringifies any value. A program's
                // own `toString` is an ordinary function with its own signature.
                if (func == null && symbolDenotes(expr.callee, Intrinsics.TO_STRING)) {
                    expr.args.forEach { resolveExpr(it) ?: return null }
                    return IrType.String
                }
                if (func != null) table.semanticFacts.callable(expr, func)
                if (func == null) {
                    // Maybe a lambda stored in a variable. Calling it reads it, so
                    // a nested lambda captures it the way it would capture any
                    // other value it names - `content(index)` inside a child block
                    // needs `content` in that block's environment.
                    val v = table.lookupVariable(expr.callee)
                    if (v != null && (v.type is IrType.Function || v.type == IrType.Any)) checkCapture(expr.callee, expr.line)
                    if (v != null && v.type is IrType.Function) {
                        return resolveCallableArguments(expr.callee, v.type, expr.args, expr.line)
                    }
                    // A function value whose concrete type was erased to `Any` (e.g. a
                    // loop variable over `Array<(Int) -> Int>`, whose element type
                    // erases). Trust it is callable; the result type is unknown.
                    if (v != null && (v.type == IrType.Any || v.type is IrType.Function)) {
                        for (arg in expr.args) { resolveExpr(arg) ?: return null }
                        return IrType.Any
                    }
                    // Inside `using value { … }`, a bare call may be an extension method
                    // on a contextual value: `using c { bump() }` == `c.bump()`.
                    // A scope-qualified call reaches its contextual receiver too:
                    // `yield(1)` names the member `yield`, and the scope only
                    // says where it was declared, not what it is called on.
                    val contextualName = expr.callee.substringAfterLast("__")
                    for ((ctxExpr, ctxType) in contextualValues.asReversed().flatMap { it.values }) {
                        if (ctxType is IrType.Named && table.lookupMethod(ctxType.name, contextualName) != null) {
                            return resolveExpr(Expr.MethodCall(ctxExpr, contextualName, expr.args, expr.line, expr.column))
                        }
                    }
                    // A spec says what a value can do, not how to make one, so it
                    // has no constructor; the types that implement it do.
                    if (table.lookupSpec(expr.callee) != null) {
                        val implementers = table.allConformances()
                            .filter { it.contractName == expr.callee && table.lookupStruct(it.typeName) != null }
                            .map { sourcePackTypeName(it.typeName) }
                            .distinct()
                        errors.add(
                            "line ${expr.line}: '${sourceSymbol(expr.callee)}' is a spec, and a spec cannot be " +
                                "constructed" + if (implementers.isEmpty()) "" else
                                "; construct a type that implements it, such as " +
                                    implementers.joinToString(" or ") { "'$it'" },
                        )
                        return null
                    }
                    reportUndefined(
                        expr.callee,
                        SemanticSymbolNamespace.FUNCTION,
                        expr.line,
                        expr.column,
                        expr.length,
                    )
                    return null
                }
                if (func.isUnsafe && !unsafeContext) {
                    errors.add("line ${expr.line}: call to unsafe '${expr.callee}' requires an unsafe block or unsafe function")
                    return null
                }
                val printCall = func.isBridge && (
                    symbolDenotes(expr.callee, Intrinsics.PRINTLN) ||
                        symbolDenotes(expr.callee, Intrinsics.PRINT)
                    )
                if (!requireReactiveCaller(func, expr.line)) return null
                if (!requireTestCaller(func.name, expr.line)) return null
                // Handle named arguments - reorder to param order
                // Named and positional arguments mix freely at a call, as they do at a
                // constructor: a named one takes its parameter, a positional one fills
                // the leftmost parameter no name has claimed.
                val callArgs = if (func.isVariadic) expr.args
                    else bindTrailingLambda(expr.args, func.params, offset = 0)
                val effectiveArgs = if (callArgs.any { it is Expr.NamedArg } && func.paramNames.isNotEmpty()) {
                    val slots = arrayOfNulls<Expr>(func.paramNames.size)
                    for (argument in callArgs) {
                        if (argument !is Expr.NamedArg) continue
                        val index = func.paramNames.indexOf(argument.name)
                        if (index < 0) {
                            errors.add("line ${expr.line}: '${expr.callee}' has no parameter '${argument.name}'")
                            return null
                        }
                        if (slots[index] != null) {
                            errors.add("line ${expr.line}: parameter '${argument.name}' given twice")
                            return null
                        }
                        slots[index] = argument.value
                    }
                    var next = 0
                    for (argument in callArgs) {
                        if (argument is Expr.NamedArg) continue
                        while (next < slots.size && slots[next] != null) next++
                        if (next >= slots.size) {
                            errors.add("line ${expr.line}: too many arguments for '${expr.callee}'")
                            return null
                        }
                        slots[next] = argument
                    }
                    // A gap is the parameter's default, not a missing argument.
                    // Substituting the default expression keeps the list
                    // positional, so every check below still lines argument `i`
                    // up with parameter `i`. Gaps with no default stay null and
                    // are caught by the arity check.
                    slots.indices.mapNotNull { slots[it] ?: func.defaults[it] }
                } else {
                    callArgs
                }
                // Check arg count.
                val hasSpread = effectiveArgs.any { it is Expr.Spread }
                if (func.isVariadic) {
                    // Variadic: min args = params - 1 (all but the variadic param).
                    val minArgs = func.params.size - 1
                    if (effectiveArgs.take(minArgs).any { it is Expr.Spread }) {
                        errors.add(
                            "line ${expr.line}: spread cannot fill fixed parameters of variadic '${expr.callee}' yet; " +
                                "pass the fixed arguments separately",
                        )
                        return null
                    }
                    if (effectiveArgs.size < minArgs) {
                        errors.add("line ${expr.line}: '${expr.callee}' expects at least $minArgs args, got ${effectiveArgs.size}")
                        return null
                    }
                } else if (hasSpread) {
                    // A spread arg fills remaining params - skip the count check (runtime handles correctness).
                } else if (effectiveArgs.size > func.params.size) {
                    errors.add("line ${expr.line}: '${expr.callee}' expects ${func.params.size} args, got ${effectiveArgs.size}")
                    return null
                } else if (effectiveArgs.size < func.params.size) {
                    val minArgs = func.params.size - func.defaults.size
                    if (effectiveArgs.size < minArgs) {
                        errors.add("line ${expr.line}: '${expr.callee}' expects at least $minArgs args, got ${effectiveArgs.size}")
                        return null
                    }
                }
                val isGeneric = func.typeParams.isNotEmpty()
                // `put<Rect>(…)` states what `T` is, so every parameter written in
                // terms of `T` states its type too. Seeding an argument with that
                // is what lets one be written `.(…)`, and what lets a nested call
                // whose own parameter is `Store<T>` infer its argument in turn.
                // Read from the declaration rather than the symbol: a type
                // parameter erases to `Any` in a resolved signature, and what is
                // needed here is the shape the author wrote.
                val statedDecl = if (expr.typeArgs.isEmpty() || func.typeParams.isEmpty()) null
                else declaredFunction(expr.callee)
                // A hole is an argument the caller did not write, so it states
                // nothing: `add<Short, _, Long>(…)` pins two and leaves one to
                // the argument at that position.
                val stated = statedDecl
                    ?.let { func.typeParams.zip(expr.typeArgs).filterNot { (_, arg) -> arg.isHole }.toMap() }
                    ?: emptyMap()
                val argTypes = mutableListOf<IrType>()
                // Resolve a spread source once: its element type checks the
                // arguments, while its own array type determines cardinality.
                val spreadSizes = mutableMapOf<Int, Long?>()
                for (i in effectiveArgs.indices) {
                    val arg = effectiveArgs[i]
                    val declaredType = func.params.getOrNull(i)?.second
                        ?: func.params.lastOrNull()?.second
                        ?: IrType.Any
                    val written = if (func.isVariadic && i >= func.params.lastIndex) {
                        (declaredType as? IrType.Array)?.element ?: declaredType
                    } else {
                        declaredType
                    }
                    val paramType = statedDecl?.params?.getOrNull(i)
                        ?.let { IrType.resolve(withStatedTypeArgs(it.type, stated)) }
                        ?: written
                    val argType = if (arg is Expr.Spread) {
                        val array = resolveSpreadArray(arg) ?: return null
                        spreadSizes[i] = knownSpreadSize(arg.array, array)
                        array.element
                    } else resolveContextualArgument(arg, paramType) ?: return null
                    argTypes.add(argType)
                    if (printCall) (undisplayable(argType) ?: unshownParameter(arg))?.let {
                        errors.add("line ${expr.line}: cannot print $it")
                        return null
                    }
                    // `f(x)` where the parameter is `p!` borrows x exclusively, so
                    // the callee may write through it - which a `val`/`fin` binding
                    // does not permit.
                    if (i in func.exclusiveParams || i in func.sharedParams) {
                        checkNotGivenToBorrow(arg, i, func, expr.callee, expr.line)
                    }
                    if (i in func.exclusiveParams) {
                        checkValueMutable(
                            arg,
                            expr.line,
                            "borrow mutably for parameter '${func.paramNames.getOrNull(i) ?: (i + 1).toString()}'",
                        )
                    } else if (i !in func.sharedParams) {
                        checkLend(arg, i, func, expr.callee, expr.line)
                        if (!isLend(arg)) checkByValueTransfer(arg, argType, expr.line)
                    }
                    if (!isGeneric) {
                        if (!isCompatible(paramType, adoptLiteralType(effectiveArgs[i], argType, paramType))) {
                            errors.add("line ${expr.line}: arg ${i + 1} of '${expr.callee}': expected ${paramType.shown()}, got ${argType.shown()}")
                        }
                    }
                }
                // Generic function: infer type params from args for a precise return type.
                if (isGeneric) {
                    val funcDecl = declaredFunction(expr.callee)
                    if (funcDecl != null) {
                        val bindings = mutableMapOf<String, List<TypeRef>>()
                        for ((index, typeParam) in func.typeParams.withIndex()) {
                            expr.typeArgs.getOrNull(index)
                                ?.takeUnless { it.isHole }
                                ?.let { bindings[typeParam] = listOf(it) }
                        }
                        // A parameter written around a type parameter binds it from
                        // the argument's matching part - `Box<T>` against a
                        // `Box<Int>` - and an argument whose type the call itself
                        // states goes first, so `max(5, n)` with `n: Long` reads
                        // `T` as `Long` rather than as the literal's default.
                        val typeParamSet = func.typeParams.toSet()
                        for (literalsToo in listOf(false, true)) {
                            for (i in funcDecl.params.indices) {
                                if (funcDecl.params[i].variadic || i >= argTypes.size) continue
                                val argument = effectiveArgs.getOrNull(i)
                                val untyped = argument != null &&
                                    (untypedIntLiteral(argument) != null || isUntypedDoubleLiteral(argument))
                                if (untyped != literalsToo) continue
                                unifyTypeArguments(funcDecl.params[i].type, argTypes[i], typeParamSet, bindings)
                            }
                        }
                        for (i in funcDecl.params.indices) {
                            val paramRef = funcDecl.params[i].type
                            if (paramRef is TypeRef.Named && paramRef.name in func.typeParams && i < argTypes.size) {
                                bindings.getOrPut(paramRef.name) { listOf(typeRefOf(argTypes[i])) }
                            } else if (funcDecl.params[i].variadic && paramRef is TypeRef.Array &&
                                (paramRef.element as? TypeRef.Named)?.name !in func.typeParams
                            ) {
                                // `...entries: MapEntry<K, V>` binds through each entry.
                                argTypes.drop(i).forEach { unifyTypeArguments(paramRef.element, it, typeParamSet, bindings) }
                            } else if (funcDecl.params[i].variadic && paramRef is TypeRef.Array) {
                                val element = paramRef.element as? TypeRef.Named
                                if (element != null && element.name in func.typeParams) {
                                    val variadicArgs = argTypes.drop(i)
                                    if (funcDecl.variadicParam == element.name) {
                                        // `func<...T>` preserves each argument type as a heterogeneous pack.
                                        bindings[element.name] = variadicArgs.map(::typeRefOf)
                                    } else if (variadicArgs.isNotEmpty()) {
                                        // `func<T>(...values: T)` is homogeneous: infer one T and
                                        // reject mixed arguments instead of leaving T unresolved.
                                        val explicit = bindings[element.name]
                                            ?.singleOrNull()
                                            ?.let { IrType.resolve(it) }
                                        val inferred = explicit ?: variadicArgs.first()
                                        val mismatch = variadicArgs.firstOrNull { !isCompatible(inferred, it) }
                                        if (mismatch != null) {
                                            errors.add(
                                                "line ${expr.line}: variadic arguments for '${expr.callee}' " +
                                                    "must share a type, got $inferred and $mismatch",
                                            )
                                            return null
                                        }
                                        bindings.getOrPut(element.name) { listOf(typeRefOf(inferred)) }
                                    }
                                }
                            }
                        }
                        // `wrap(4)` is `wrap<Int>(4)` from here on: lowering reads
                        // what was inferred rather than inferring it again. Only a
                        // call that wrote no type arguments, and only once every
                        // parameter is bound to a single type.
                        expr.inferredTypeArgs = func.typeParams
                            .map { bindings[it]?.singleOrNull() }
                            .takeIf { expr.typeArgs.isEmpty() && funcDecl.variadicParam == null && null !in it }
                            ?.filterNotNull()
                        checkCallConstraints(expr, func, bindings, funcDecl.variadicParam, argTypes, spreadSizes)
                        // A call that wrote its type arguments is `BoundChecker`'s.
                        if (expr.typeArgs.isEmpty()) checkPassedOn(
                            expr.callee, func.typeParams, func.whereClause,
                            funcDecl.params.withIndex().filterNot { it.value.variadic }.mapNotNull { (i, param) ->
                                effectiveArgs.getOrNull(i)?.takeUnless { it is Expr.Spread }
                                    ?.let { PassedArgument(param.type, it, argTypes.getOrNull(i)) }
                            },
                            decided = concretelyBound(func.typeParams, bindings),
                            line = expr.line,
                            writable = true,
                        )
                        val retRef = func.returnTypeRef
                        if (retRef != null) {
                            try {
                                val resolved = TypeFunctionEvaluator.resolve(
                                    retRef,
                                    program?.typeFunctions.orEmpty(),
                                    substitutions = bindings,
                                )
                                if (resolved !is TypeRef.Named || !org.azora.lang.frontend.TypeFunctionCall.isCall(resolved)) {
                                    return IrType.resolve(resolved)
                                }
                            } catch (error: IllegalStateException) {
                                errors.add("line ${expr.line}: ${error.message}")
                                return null
                            }
                        }
                    }
                }
                if (expr.callee == "async") {
                    val thunk = argTypes.firstOrNull()
                    val result = (thunk as? IrType.Function)?.ret ?: IrType.Any
                    IrType.Task(result)
                } else if (func.isTask) {
                    IrType.Task(func.returnType)
                } else {
                    func.returnType
                }
            }
            is Expr.Grouping -> resolveExpr(expr.expr)
            is Expr.Range -> resolveRangeValue(expr)
            is Expr.ArrayLiteral -> {
                resolveArrayLiteral(expr)
            }
            is Expr.SetLiteral -> {
                if (expr.elements.isEmpty()) {
                    errors.add("line ${expr.line}: cannot infer element type of an empty set literal")
                    null
                } else {
                    val elemType = resolveExpr(expr.elements[0]) ?: return null
                    for (i in 1 until expr.elements.size) {
                        val type = resolveExpr(expr.elements[i]) ?: return null
                        if (type != elemType) {
                            errors.add("line ${expr.line}: set elements must share a type, got $elemType and $type")
                            return null
                        }
                    }
                    IrType.Set(elemType)
                }
            }
            is Expr.Index -> {
                // `p.*[i]` on a `T*` reads the i-th slot of the buffer: the deref
                // and the index are one operation, which is what replaced
                // `(*p)[i]`. Only when the pointee is not itself indexable - a
                // `Array<T>*` is dereferenced and then indexed, as written.
                val targetType = bufferPointerType(expr.target)
                    ?: resolveExpr(expr.target) ?: return null
                // A pack's own `oper[]`, or the one a spec declares - `xs[i]` on a
                // `List<Int>` is the spec's subscript, typed by the receiver's
                // arguments and dispatched like any member of it.
                if (targetType is IrType.Named) {
                    val mangled = table.lookupMethod(targetType.name, "index")
                    if (mangled != null) {
                        val operator = table.lookupFunction(mangled)?.let { instantiateMember(table, targetType, it) }
                        val key = subscriptArgument(expr.index, operator?.params?.lastOrNull()?.second, targetType, expr.line)
                            ?: return null
                        checkOperatorBound("oper[]", mangled, key, expr.line, expr.index, targetType, expr.target)
                        return operator?.returnType ?: IrType.Any
                    }
                    val required = table.lookupSpecMethod(targetType.name, "index")
                        ?.let { instantiateSpecMember(table, targetType, it) }
                    if (required != null) {
                        subscriptArgument(expr.index, required.paramTypes.firstOrNull(), targetType, expr.line)
                            ?: return null
                        return required.returnType
                    }
                }
                // Map indexing: `map[key]` - key may be any type.
                if (targetType is IrType.Map) {
                    resolveExpr(expr.index) ?: return null
                    return targetType.value
                }
                // Pointer indexing: `ptr[i]` → the i-th element (C++-style *(ptr+i)).
                if (targetType is IrType.Pointer) {
                    resolveExpr(expr.index) ?: return null
                    return targetType.inner
                }
                // String indexing: `s[i]` → the i-th character.
                if (targetType == IrType.String) {
                    val idxType = resolveExpr(expr.index) ?: return null
                    if (idxType != IrType.Int) {
                        errors.add("line ${expr.line}: string index must be Int, got $idxType")
                        return null
                    }
                    return IrType.Char
                }
                // A type that declares no subscript cannot be indexed. Only a type
                // parameter nothing has bound is left to the value it turns out to be.
                if (targetType is IrType.Named) {
                    resolveExpr(expr.index) ?: return null
                    if (isUnboundTypeParam(targetType)) return IrType.Any
                    errors.add(
                        "line ${expr.line}: '${targetType.shown()}' cannot be indexed - " +
                            "it declares no 'oper[] ${targetType.name}&.(index: …): …'",
                    )
                    return null
                }
                val indexType = resolveExpr(expr.index) ?: return null
                if (indexType != IrType.Int) {
                    errors.add("line ${expr.line}: array index must be Int, got $indexType")
                    return null
                }
                // Primitive sets are list-backed, so `s[i]` indexes by position (like an array).
                if (targetType !is IrType.Array && targetType !is IrType.Set) {
                    errors.add("line ${expr.line}: cannot index into $targetType (not an array)")
                    return null
                }
                if (targetType is IrType.Array) targetType.element else (targetType as IrType.Set).element
            }
            is Expr.Member -> {
                // `T.member` where `T` is a type parameter: the member is one of
                // `Type`'s, declared in the standard library. What is readable and
                // what it yields come from that declaration, not from a list here.
                // Checked before anything looks at the target, which is a type
                // rather than an expression and would not resolve as one.
                if ((expr.target as? Expr.Identifier)?.name in currentFuncTypeParams) {
                    (typeMetaMember(expr.name) ?: typeMetaMemberFallback(expr.name))?.let { return it }
                }
                movablePath(expr)?.let { checkNotMoved(it, expr.line) }
                // A union member read reinterprets storage; see requireUnsafeForUnion.
                unionNameOf(inferredTargetType(expr.target))?.let { requireUnsafeForUnion(it, expr.line) }
                // Enum variant: `Color.Red` → Named type carrying the enum identity
                // (enables exhaustiveness checking in `when`; runtime value is still a string).
                if (expr.target is Expr.Identifier) {
                    val variants = table.lookupEnum(expr.target.name)
                    if (variants != null) {
                        if (expr.name in variants) return IrType.Named(table.canonicalTypeName(expr.target.name))
                        errors.add("line ${expr.line}: enum '${expr.target.name}' has no variant '${expr.name}'")
                        return null
                    }
                }
                // Error-set variant: `ErrSet.Variant` → string value "Variant"
                if (expr.target is Expr.Identifier) {
                    val errs = table.lookupFail(expr.target.name)
                    if (errs != null) {
                        if (expr.name in errs) return IrType.String
                        errors.add("line ${expr.line}: error-set '${expr.target.name}' has no variant '${expr.name}'")
                        return null
                    }
                }
                // Slot no-payload construction: SlotName.Variant (no parens)
                if (expr.target is Expr.Identifier) {
                    val slotVariants = table.lookupSlot(expr.target.name)
                    if (slotVariants != null) {
                        val variant = slotVariants.find { it.first == expr.name }
                        if (variant != null && variant.second.isEmpty()) {
                            return IrType.Named(table.canonicalTypeName(expr.target.name))
                        }
                    }
                }
                val resolvedTarget = resolveExpr(expr.target) ?: return null
                // Auto-deref: member access on a pointer reads through it (`p.v` == `(*p).v`).
                val targetType = if (resolvedTarget is IrType.Pointer) resolvedTarget.inner else resolvedTarget
                // `key.value` - the fixed value a valued enum's case carries.
                if (expr.name == ENUM_VALUE_MEMBER && targetType is IrType.Named) {
                    table.lookupEnumValues(targetType.name)?.let { return it.type }
                }
                // `pair.0` - a tuple's components are positional.
                val position = expr.name.toIntOrNull()
                if (targetType is IrType.Tuple && position != null) {
                    if (position !in targetType.elements.indices) {
                        errors.add("line ${expr.line}: tuple index $position out of bounds (tuple has ${targetType.elements.size} elements)")
                        return null
                    }
                    return targetType.elements[position]
                }
                when {
                    // How many an aggregate holds is native to it - the backends
                    // all know, and no library declares it. An array belongs in
                    // this list as much as a map, a set or a string does.
                    expr.name in setOf("length", "size") &&
                        (
                            targetType is IrType.Map || targetType is IrType.Set ||
                                targetType is IrType.Array || targetType == IrType.String
                            ) -> IrType.Int
                    // A member `impl … for Tuple<...T>` provides, for a shape not yet
                    // specialized: it will be, and this read is resolved again then.
                    targetType is IrType.Tuple && declaredAggregateMember(targetType, expr.name) == null &&
                        demandTupleMember(targetType, expr.name) -> IrType.Any
                    declaredAggregateMember(targetType, expr.name) != null -> {
                        if (aggregateFieldIsUnsafe(targetType, expr.name) && !unsafeContext) {
                            errors.add(
                                "line ${expr.line}: '${expr.name}' is an unsafe member of " +
                                    "'$targetType' and is only readable inside an 'unsafe' " +
                                    "block or an 'unsafe func'",
                            )
                            return null
                        }
                        declaredAggregateMember(targetType, expr.name)
                    }
                    targetType is IrType.Named -> {
                        // Spec-typed value: a property/requirement declared by the spec
                        // (e.g. `map.size` where `map: Map<K,V>` - a spec) resolves to
                        // the spec's declared prop type and dispatches to the impl.
                        val specProp = table.lookupSpecProp(targetType.name, expr.name)
                        if (specProp != null) {
                            table.stability.specMember(targetType.name, expr.name, expr.line, expr.column)
                            return table.lookupSpecMethod(targetType.name, expr.name)
                                ?.let { instantiateSpecMember(table, targetType, it).returnType } ?: specProp
                        }
                        val struct = table.lookupStruct(targetType.name)
                        // A conditional field belongs to some layouts and not others,
                        // so membership is asked of the specialization. An application
                        // that is not yet concrete falls back to the template.
                        if (!specializedLayoutHasField(targetType, expr.name)) {
                            errors.add(
                                "line ${expr.line}: no member '${expr.name}' on $targetType",
                            )
                            return null
                        }
                        val field = struct?.field(expr.name)
                        // `unsafe fin data: T*` - the obligation the field carries
                        // travels with it, so reading it needs the scope that
                        // accepts one.
                        if (field?.isUnsafe == true && !unsafeContext) {
                            errors.add(
                                "line ${expr.line}: '${expr.name}' is an unsafe member of " +
                                    "'${targetType.name}' and is only readable inside an " +
                                    "'unsafe' block or an 'unsafe func'",
                            )
                            return null
                        }
                        if (field != null) {
                            table.stability.field(targetType.name, expr.name, expr.line, expr.column)
                            if (!canAccessMember(targetType.name, expr.name, field.visibility)) {
                                reportInaccessible(expr.line, "field", targetType.name, expr.name, field.visibility)
                                null
                            } else {
                                substituteFieldType(struct, expr.name, targetType, field.type)
                            }
                        } else {
                            // Check for a computed property/callback member.
                            val mangled = table.lookupMethod(targetType.name, expr.name)
                            if (mangled != null) {
                                table.stability.member(mangled, targetType.name, expr.name, expr.line, expr.column)
                                val func = table.lookupFunction(mangled)
                                if (func != null && func.params.size == 1 && func.memberCallStyle != MemberCallStyle.METHOD) {
                                    if (!canAccessMember(targetType.name, expr.name, func.visibility)) {
                                        reportInaccessible(expr.line, "property", targetType.name, expr.name, func.visibility)
                                        null
                                    } else {
                                        // A property is available where its bounds on
                                        // the type's parameters hold, as a method is.
                                        checkOwnerBound(expr.name, targetType, func, expr.target, expr.line)
                                        instantiateMember(table, targetType, func).returnType
                                    }
                                }
                                else {
                                    errors.add("line ${expr.line}: member '${expr.name}' on ${targetType.name} requires a method call")
                                    null
                                }
                            } else {
                                val dereferenced = userDerefType(targetType)
                                val derefField = dereferenced?.let { table.lookupStruct(it.name)?.field(expr.name) }
                                val derefMethod = dereferenced?.let { table.lookupMethod(it.name, expr.name) }
                                when {
                                    derefField != null -> {
                                        table.stability.field(dereferenced.name, expr.name, expr.line, expr.column)
                                        derefField.type
                                    }
                                    derefMethod != null -> {
                                        table.stability.member(derefMethod, dereferenced.name, expr.name, expr.line, expr.column)
                                        val func = table.lookupFunction(derefMethod)
                                        if (func != null && func.params.size == 1 &&
                                            func.memberCallStyle != MemberCallStyle.METHOD
                                        ) func.returnType
                                        else {
                                            errors.add("line ${expr.line}: member '${expr.name}' on ${dereferenced.name} requires a method call")
                                            null
                                        }
                                    }
                                    else -> {
                                        errors.add("line ${expr.line}: no member '${expr.name}' on pack ${sourcePackTypeName(targetType.name)}")
                                        null
                                    }
                                }
                            }
                        }
                    }
                    // An erased generic is `Any`, and which concrete type it will
                    // be is not known here - `element.hash` inside a container
                    // over `T` is the case that matters. A method call on `Any`
                    // already defers to runtime and so does a comparison
                    // (`resolveBinaryType`); a property has to, for the same
                    // reason and on the same grounds.
                    targetType == IrType.Any -> IrType.Any
                    // `Hash`'s member on a built-in. A primitive's `Hash` conformance
                    // states the conformance in std; the value comes from the
                    // backend rather than from a written member, so there is
                    // nothing in the method table to find.
                    expr.name == "hash" && targetType !is IrType.Named -> {
                        hashRefusal(targetType)?.let { reason ->
                            // The reason a floating-point field cannot derive `Hash`, too.
                            val why = if (IrType.isNumeric(targetType) && !IrType.isInteger(targetType)) {
                                ": equal values must hash equally, and NaN is not equal to itself"
                            } else ""
                            errors.add("line ${expr.line}: cannot hash a '${targetType.shown()}' value - $reason$why")
                            return null
                        }
                        IrType.ULong
                    }
                    else -> {
                        // A primitive receiver keys the method table by its source
                        // type name (`impl Int { prop seconds[self&] }`), the same
                        // way a method call on one does. Without this a property
                        // extension on Int would parse and lower but never resolve.
                        val mangled = table.lookupMethod(targetType.toString(), expr.name)
                        mangled?.let { table.stability.member(it, targetType.toString(), expr.name, expr.line, expr.column) }
                        val prop = mangled?.let { table.lookupFunction(it) }
                        if (prop != null && prop.params.size == 1 && prop.memberCallStyle != MemberCallStyle.METHOD) {
                            prop.returnType
                        } else if (prop != null) {
                            errors.add("line ${expr.line}: member '${expr.name}' on $targetType requires a method call")
                            null
                        } else {
                            errors.add("line ${expr.line}: no member '${expr.name}' on $targetType")
                            null
                        }
                    }
                }
            }
            is Expr.MethodCall -> {
                // `y.require()` / `y.take()` ask the optional itself, narrowed or not.
                if (expr.name in OPTIONAL_UNWRAP && expr.args.isEmpty()) {
                    (expr.target as? Expr.Identifier)?.let { unwrapReceivers += it }
                }
                // `#expr` (oper#) - hash; returns ULong regardless of operand type
                // (the operand may be a generic K erased to Any, whose concrete type
                // supplies oper# at runtime).
                if (expr.name == "oper#") {
                    resolveExpr(expr.target)
                    return IrType.ULong
                }
                // `x.clone()` - the `Clone` member. Compiler-provided for any
                // conforming type that does not write one, so it resolves here
                // rather than needing a body per type. A clone of a T is a T.
                if (expr.name == "clone" && expr.args.isEmpty()) {
                    resolveDefaultClone(expr)?.let { return it }
                }
                // `opt.require()` / `opt.take()` - the optional's value, without
                // the optional. Both are the read half of moving out of an
                // optional (§17); the IR generator adds the guard and the write
                // that empties it. Typed here rather than looked up so that
                // every optional has them, whatever it wraps.
                if (expr.name in OPTIONAL_UNWRAP && expr.args.isEmpty()) {
                    val targetType = inferredTargetType(expr.target)
                    if (targetType is IrType.Nullable) {
                        resolveExpr(expr.target)
                        return targetType.inner
                    }
                    // `take` is an ordinary method name a type may declare, so
                    // anything that is not an optional goes to the usual lookup.
                    // Nothing else declares `require`, so say what went wrong.
                    if (expr.name == "require" && targetType != null) {
                        errors.add(
                            "line ${expr.line}: 'require()' needs an optional, but " +
                                "${(expr.target as? Expr.Identifier)?.name ?: "the value"} is $targetType",
                        )
                        return targetType
                    }
                }
                // Slot construction: SlotName.Variant(args) - check BEFORE resolving target
                if (expr.target is Expr.Identifier) {
                    val slotVariants = table.lookupSlot(expr.target.name)
                    if (slotVariants != null) {
                        val variant = slotVariants.find { it.first == expr.name }
                        if (variant != null) {
                            if (expr.args.size != variant.second.size) {
                                errors.add("line ${expr.line}: '${expr.name}' expects ${variant.second.size} payload args, got ${expr.args.size}")
                                return null
                            }
                            for (i in expr.args.indices) {
                                val resolved = resolveContextualArgument(expr.args[i], variant.second[i]) ?: return null
                                // `Shape.Circle(2.0)` - an unsuffixed literal takes the
                                // payload's width, as it does a field's or a parameter's.
                                val at = adoptLiteralType(expr.args[i], resolved, variant.second[i])
                                if (!isCompatible(variant.second[i], at)) {
                                    errors.add("line ${expr.line}: payload ${i+1} of '${expr.name}': expected ${variant.second[i].shown()}, got ${at.shown()}")
                                }
                            }
                            return IrType.Named(table.canonicalTypeName(expr.target.name))
                        }
                    }
                }
                // User-defined method on a struct: obj.method(args) -> Type_method(self, args)
                val targetType = resolveExpr(expr.target) ?: return null
                if (targetType is IrType.Named) {
                    val mangled = table.lookupMethod(targetType.name, expr.name)
                    if (mangled != null) {
                        val func = instantiateMember(table, targetType, table.lookupFunction(mangled)!!)
                        table.semanticFacts.callable(expr, func, targetType)
                        table.stability.member(mangled, targetType.name, expr.name, expr.line, expr.column)
                        if (!requireReactiveCaller(func, expr.line)) return null
                if (!requireTestCaller(func.name, expr.line)) return null
                        if (func.memberCallStyle == MemberCallStyle.PROPERTY) {
                            errors.add("line ${expr.line}: property '${expr.name}' must be accessed without parentheses")
                            return null
                        }
                        if (!canAccessMember(targetType.name, expr.name, func.visibility)) {
                            reportInaccessible(expr.line, "method", targetType.name, expr.name, func.visibility)
                            return null
                        }
                        // A member that changes its receiver needs a receiver that may
                        // be changed, as a `p!` argument does.
                        if (0 in func.exclusiveParams &&
                            !checkValueMutable(expr.target, expr.line, "call '${expr.name}', which changes its receiver,")
                        ) return null
                        // `self`, and anything the member reads from the block the
                        // call sits in, are not written at the call.
                        val declared = func.params.size - 1 - func.contextualParams
                        // Methods take named arguments and defaults on the same
                        // terms as free functions: `self` is parameter 0, so a
                        // method's own parameters are offset by one throughout.
                        val positioned = positionMethodArguments(expr, func, declared) ?: return null
                        if (positioned.size > declared) {
                            errors.add("line ${expr.line}: method '${expr.name}' expects $declared args, got ${positioned.size}")
                            return null
                        }
                        // A method's own type parameters are inferred from the
                        // call, exactly as a generic free function's are, so a
                        // declared type naming one cannot be compared literally.
                        val methodIsGeneric = func.typeParams.isNotEmpty()
                        // A written argument sits past `self` and past whatever the
                        // member reads from the block the call sits in.
                        val writtenFrom = 1 + func.contextualParams
                        val memberBindings = mutableMapOf<String, List<TypeRef>>()
                        val memberArguments = mutableListOf<PassedArgument>()
                        for (i in positioned.indices) {
                            val argument = positioned[i] ?: continue
                            val parameter = i + writtenFrom
                            val paramType = func.params[parameter].second
                            val argType = resolveContextualArgument(argument, paramType) ?: return null
                            if (methodIsGeneric && func.whereClause != null) {
                                func.paramTypeRefs.getOrNull(parameter)?.let {
                                    unifyTypeArguments(it, argType, func.typeParams.toSet(), memberBindings)
                                    memberArguments.add(PassedArgument(it, argument, argType))
                                }
                            }
                            if (!methodIsGeneric && !isCompatible(paramType, adoptLiteralType(argument, argType, paramType))) {
                                errors.add("line ${expr.line}: arg ${i + 1} of '${expr.name}': expected ${paramType.shown()}, got ${argType.shown()}")
                            }
                            // A method's borrowed parameters ask what a function's do.
                            if (parameter in func.exclusiveParams || parameter in func.sharedParams) {
                                checkNotGivenToBorrow(argument, parameter, func, expr.name, expr.line)
                            }
                            if (parameter in func.exclusiveParams) {
                                checkValueMutable(
                                    argument,
                                    expr.line,
                                    "borrow mutably for parameter '${func.paramNames.getOrNull(parameter) ?: (i + 1).toString()}'",
                                )
                            } else if (parameter !in func.sharedParams) {
                                // By value, a method's parameter owns what it gets, as a function's does.
                                checkLend(argument, parameter, func, expr.name, expr.line)
                                if (!isLend(argument)) checkByValueTransfer(argument, argType, expr.line)
                            }
                        }
                        for (i in positioned.indices) {
                            if (positioned[i] == null && !func.defaults.containsKey(i + writtenFrom)) {
                                errors.add(
                                    "line ${expr.line}: method '${expr.name}' has no argument for " +
                                        "'${func.params[i + writtenFrom].first}' and it has no default",
                                )
                                return null
                            }
                        }
                        // A method's own bounds, decided for the types its
                        // arguments bind - as a generic function's are.
                        if (memberBindings.isNotEmpty()) {
                            checkMemberConstraints(expr.name, func.typeParams, func.whereClause, memberBindings, expr.line)
                        }
                        checkPassedOn(
                            expr.name, func.typeParams, func.whereClause, memberArguments,
                            decided = concretelyBound(func.typeParams, memberBindings), line = expr.line, writable = false,
                        )
                        // ...and its bounds on the type's own parameters, for the receiver.
                        checkOwnerBound(expr.name, targetType, func, expr.target, expr.line)
                        // Every receiver the member reads must actually be in scope.
                        for (i in 0 until func.contextualParams) {
                            val needed = func.params[i + 1].second
                            val inScope = contextualValues.any { frame ->
                                frame.values.any { it.second == needed }
                            }
                            if (!inScope) {
                                errors.add(
                                    "line ${expr.line}: '${expr.name}' reads a '${needed}' from the block it is " +
                                        "called in, and there is none - open one with 'with'",
                                )
                                return null
                            }
                        }
                        return func.returnType
                    }
                    val dereferenced = userDerefType(targetType)
                    if (dereferenced != null) {
                        val derefMethod = table.lookupMethod(dereferenced.name, expr.name)
                        if (derefMethod != null) {
                            table.stability.member(derefMethod, dereferenced.name, expr.name, expr.line, expr.column)
                            val func = table.lookupFunction(derefMethod)!!
                            if (func.memberCallStyle == MemberCallStyle.PROPERTY) {
                                errors.add("line ${expr.line}: property '${expr.name}' must be accessed without parentheses")
                                return null
                            }
                            for (i in expr.args.indices) {
                                resolveContextualArgument(expr.args[i], func.params.getOrNull(i + 1)?.second)
                                    ?: return null
                            }
                            return func.returnType
                        }
                    }
                    val callableField = table.lookupStruct(targetType.name)?.field(expr.name)
                        ?.type as? IrType.Function
                    if (callableField != null) {
                        return resolveCallableArguments(
                            "${sourcePackTypeName(targetType.name)}.${expr.name}",
                            callableField,
                            expr.args,
                            expr.line,
                        )
                    }
                    // Spec-typed value: dispatch to a method declared by the spec
                    // (e.g. `list.get(0)` where `list: List<T>`). The concrete impl
                    // is selected at runtime; here we type-check against the spec.
                    val specMethod = table.lookupSpecMethod(targetType.name, expr.name)
                        ?.let { instantiateSpecMember(table, targetType, it) }
                    if (specMethod != null) {
                        table.stability.specMember(targetType.name, expr.name, expr.line, expr.column)
                        if (specMethod.isProperty) {
                            errors.add("line ${expr.line}: property '${expr.name}' must be accessed without parentheses")
                            return null
                        }
                        if (expr.args.size != specMethod.paramTypes.size) {
                            errors.add("line ${expr.line}: method '${expr.name}' expects ${specMethod.paramTypes.size} args, got ${expr.args.size}")
                            return null
                        }
                        if (specMethod.receiver == ParamModifier.EXCLUSIVE &&
                            !checkValueMutable(expr.target, expr.line, "call '${expr.name}', which changes its receiver,")
                        ) return null
                        val specBindings = mutableMapOf<String, List<TypeRef>>()
                        val specArguments = mutableListOf<PassedArgument>()
                        // A member's own type parameters are bound by the call, as a
                        // concrete member's are: its declared type is not compared literally.
                        val specMemberIsGeneric = specMethod.typeParams.isNotEmpty()
                        for (i in expr.args.indices) {
                            val paramType = specMethod.paramTypes[i]
                            val argType = resolveContextualArgument(expr.args[i], paramType) ?: return null
                            if (!specMemberIsGeneric && !isCompatible(paramType, adoptLiteralType(expr.args[i], argType, paramType))) {
                                errors.add("line ${expr.line}: arg ${i + 1} of '${expr.name}': expected ${paramType.shown()}, got ${argType.shown()}")
                            }
                            if (specMethod.whereClause != null) {
                                specMethod.paramTypeRefs.getOrNull(i)?.let {
                                    unifyTypeArguments(it, argType, specMethod.typeParams.toSet(), specBindings)
                                    specArguments.add(PassedArgument(it, expr.args[i], argType))
                                }
                            }
                        }
                        checkPassedOn(
                            expr.name, specMethod.typeParams, specMethod.whereClause, specArguments,
                            decided = concretelyBound(specMethod.typeParams, specBindings), line = expr.line, writable = false,
                        )
                        // The spec's own bound on the member answers for a call
                        // through a spec-typed value: no one implementation is named.
                        if (specBindings.isNotEmpty()) {
                            checkMemberConstraints(
                                expr.name, specMethod.typeParams, specMethod.whereClause, specBindings, expr.line,
                            )
                        }
                        // ...and its bounds on the spec's own parameters, for the receiver.
                        checkSpecOwnerBound(expr.name, targetType, specMethod.whereClause, expr.target, expr.line)
                        return specMethod.returnType
                    }
                }
                // Primitive impl targets use their source type name as the
                // method-table key (`impl Int { … }`). They are native
                // IR types rather than Named packs, but otherwise follow the
                // same call contract: an implicit receiver followed by args.
                if (targetType is IrType.Tuple) {
                    val mangled = table.lookupMethod(tupleMemberOwner(targetType), expr.name)
                    if (mangled == null && demandTupleMember(targetType, expr.name)) {
                        expr.args.forEach { resolveExpr(it) }
                        return IrType.Any
                    }
                }
                if (targetType !is IrType.Named) {
                    val mangled = (targetType as? IrType.Tuple)?.let { table.lookupMethod(tupleMemberOwner(it), expr.name) }
                        ?: table.lookupMethod(targetType.toString(), expr.name)
                    if (mangled != null) {
                        table.stability.member(mangled, targetType.toString(), expr.name, expr.line, expr.column)
                        val func = table.lookupFunction(mangled)!!
                        if (!requireReactiveCaller(func, expr.line)) return null
                if (!requireTestCaller(func.name, expr.line)) return null
                        val declared = func.params.size - 1
                        if (expr.args.size != declared) {
                            errors.add("line ${expr.line}: method '${expr.name}' expects $declared args, got ${expr.args.size}")
                            return null
                        }
                        for (i in expr.args.indices) {
                            val paramType = func.params[i + 1].second
                            val argType = resolveContextualArgument(expr.args[i], paramType) ?: return null
                            if (!isCompatible(paramType, adoptLiteralType(expr.args[i], argType, paramType))) {
                                errors.add("line ${expr.line}: arg ${i + 1} of '${expr.name}': expected ${paramType.shown()}, got ${argType.shown()}")
                            }
                        }
                        return func.returnType
                    }
                }
                // Universal infix (`a @to b` → `to(a, b)`): a free function that
                // applies to any receiver. Checked after real methods so those win.
                val infixFn = table.lookupUniversalInfix(expr.name)?.let { table.lookupFunction(it) }
                if (infixFn != null) {
                    if (!requireReactiveCaller(infixFn, expr.line)) return null
                    if (!requireTestCaller(infixFn.name, expr.line)) return null
                    val declared = infixFn.params.size - 1 // exclude the receiver `self`
                    if (expr.args.size != declared) {
                        errors.add("line ${expr.line}: infix '${expr.name}' expects $declared operand(s), got ${expr.args.size}")
                        return null
                    }
                    for (i in expr.args.indices) {
                        val argType = resolveExpr(expr.args[i]) ?: return null
                        val paramType = infixFn.params[i + 1].second
                        if (!isCompatible(paramType, argType)) {
                            errors.add("line ${expr.line}: operand ${i + 1} of '${expr.name}': expected ${paramType.shown()}, got ${argType.shown()}")
                        }
                    }
                    return infixFn.returnType
                }
                // Builtin string methods
                if (targetType == IrType.String) {
                    return resolveStringMethod(expr.name, expr.args, expr.line)
                }
                // Builtin array methods
                if (targetType is IrType.Array) {
                    if (expr.name in setOf("add", "insert", "remove", "fill") &&
                        !checkValueMutable(expr.target, expr.line, "resize an array")) return null
                    return resolveArrayMethod(expr.name, expr.args, targetType, expr.line)
                }
                if (targetType is IrType.Set) {
                    return resolveSetMethod(expr.name, expr.args, expr.line)
                }
                if (targetType is IrType.Map) {
                    return resolveMapMethod(expr.name, expr.args, targetType, expr.line)
                }
                boundMemberType(expr)?.let { return it }
                resolveBuiltinMethod(targetType, expr.name, expr.args, expr.line)
            }
            is Expr.StringTemplate -> {
                for (part in expr.parts) {
                    if (part is Expr.StringTemplatePart.Expr) {
                        // Primitives, enums and collections format themselves at
                        // runtime. A pack does not, so one that never says how it
                        // prints is refused here - the alternative is its private
                        // layout (`{__type=Vec2, x=1, y=2}`) reaching program
                        // output.
                        val partType = resolveExpr(part.expr)
                        (undisplayable(partType) ?: unshownParameter(part.expr))
                            ?.let { errors.add("line ${expr.line}: cannot interpolate $it") }
                    }
                }
                IrType.String
            }
            is Expr.TupleLit -> {
                // Each element is read at the width the expected tuple gives its
                // position, as a lone literal is at the width its binding gives it.
                val expectedElements = (expr.contextualType?.let { tryResolveType(it, expr.line) } as? IrType.Tuple)
                    ?.elements?.takeIf { it.size == expr.elements.size }
                val types = expr.elements.mapIndexed { i, element ->
                    val own = resolveExpr(element) ?: return null
                    expectedElements?.get(i)?.let { adoptLiteralType(element, own, it) } ?: own
                }
                IrType.Tuple(types)
            }
            is Expr.VariantLit -> {
                val types = expr.elements.map { resolveExpr(it) ?: return null }
                IrType.Variant(types)
            }
            is Expr.TupleAccess -> {
                val targetType = resolveExpr(expr.target) ?: return null
                when (targetType) {
                    is IrType.Tuple -> {
                        if (expr.index !in targetType.elements.indices) {
                            errors.add("line ${expr.line}: tuple index ${expr.index} out of bounds (tuple has ${targetType.elements.size} elements)")
                            return null
                        }
                        targetType.elements[expr.index]
                    }
                    is IrType.Named -> {
                        // Nominal tuple pack (`__Tuple_<types>`): `.0`/`.1` access a
                        // numeric-named field, permitted via `@EnforceNumFields`.
                        val field = table.lookupStruct(targetType.name)?.field(expr.index.toString())
                        if (field != null) {
                            field.type
                        } else {
                            errors.add("line ${expr.line}: cannot use '.${expr.index}' on $targetType (no such field)")
                            null
                        }
                    }
                    else -> {
                        errors.add("line ${expr.line}: cannot use '.${expr.index}' on $targetType (not a tuple)")
                        null
                    }
                }
            }
            is Expr.CatchExpr -> {
                val t1 = resolveExpr(expr.expr) ?: return null
                if (t1 != IrType.Nothing) seedExpectedValue(expr.fallback, t1)
                val t2 = resolveExpr(expr.fallback) ?: return null
                joinExpressionTypes(t1, t2, expr.line, "catch")
            }
            is Expr.TryPropagate -> resolveExpr(expr.expr)
            is Expr.Seal -> {
                // A seal is a rule about *applications* of a decorator, so it
                // has nothing to govern anywhere else - allowing it there would
                // read as a promise the compiler never checks.
                if (!inDecoratorFieldDefault) {
                    errors.add(
                        "line ${expr.line}: 'seal' marks a decorator field default that an " +
                            "application may not override, so it belongs on a branch of an " +
                            "'annot' field's default and nowhere else",
                    )
                }
                resolveExpr(expr.value)
            }
            is Expr.IfExpr -> {
                val conditionType = resolveExpr(expr.condition) ?: return null
                if (conditionType != IrType.Bool) {
                    errors.add("line ${expr.line}: if condition must be Bool, got $conditionType")
                }
                val t1 = narrowing(expr.condition, true) { resolveExpr(expr.thenExpr) } ?: return null
                val t2 = narrowing(expr.condition, false) { resolveExpr(expr.elseExpr) } ?: return null
                // A literal branch states no width: it reads at the other
                // branch's, so `if first { 0.0 } else { distance }` is a Double.
                val then = literalAdopting(expr.thenExpr, t1, t2)
                val otherwise = literalAdopting(expr.elseExpr, t2, t1)
                joinExpressionTypes(then, otherwise, expr.line, "if")
            }
            is Expr.NamedArg -> resolveExpr(expr.value)
            is Expr.MapLit -> {
                val expected = expr.contextualType?.let { tryResolveType(it, expr.line) }
                val target = expected as? IrType.Map
                if (expected != null && expected != IrType.Any && !isUnboundTypeParam(expected) && target == null) {
                    return resolveEntriesFactoryLiteral(expr, expected)
                }
                var keyType: IrType? = target?.key
                var valType: IrType? = target?.value
                for ((k, v) in expr.entries) {
                    val key = resolveExpr(k) ?: return null
                    val value = resolveExpr(v) ?: return null
                    if (keyType == null) keyType = key
                    if (valType == null) valType = value
                    if (!isCompatible(keyType!!, adoptLiteralType(k, key, keyType!!)) ||
                        !isCompatible(valType!!, adoptLiteralType(v, value, valType!!))) {
                        errors.add("line ${expr.line}: associative literal entries must have consistent key and value types")
                        return null
                    }
                }
                if (keyType == null || valType == null) {
                    errors.add("line ${expr.line}: cannot infer key and value types of empty associative literal")
                    return null
                }
                // Nothing said what to build, so it is the standard map:
                // GTC §8.4's backing implementation, as a sequence without a
                // context builds the `Array` that table names. The compiler's
                // structural map answers only where the library is absent, as
                // in a stage test with no standard library.
                standardMapTarget(keyType!!, valType!!)?.let { standard ->
                    expr.contextualType = typeRefOf(standard)
                    return resolveEntriesFactoryLiteral(expr, standard)
                }
                val resolved = IrType.Map(keyType!!, valType!!)
                expr.contextualType = typeRefOf(resolved)
                resolved
            }
            is Expr.Alloc -> {
                val inner = resolveExpr(allocatedConstruction(table, expr.value)) ?: return null
                // alloc [a, b, c] → pointer to the element type (buffer), not pointer to array.
                val pointee = (inner as? IrType.Array)?.element ?: inner
                IrType.Pointer(pointee, mutable = expr.mutable)
            }
            is Expr.Deref -> {
                val target = resolveExpr(expr.target) ?: return null
                when (target) {
                    is IrType.Pointer -> target.inner
                    is IrType.Named -> {
                        val mangled = table.lookupMethod(target.name, "operDeref")
                        table.lookupFunction(mangled ?: "")?.returnType ?: IrType.Any
                    }
                    else -> IrType.Any
                }
            }
            is Expr.Isolated -> resolveOwnershipOp(expr)
            is Expr.Await -> {
                val t = resolveExpr(expr.value).also { noteSuspension() } ?: return null
                when (t) {
                    is IrType.Task -> t.result
                    is IrType.Function -> t.ret // legacy `await task { ... }`
                    else -> {
                        errors.add("line ${expr.line}: await requires a task, got $t")
                        null
                    }
                }
            }
            is Expr.Inject -> IrType.Named(expr.typeName)
            is Expr.Spread -> {
                resolveSpreadArray(expr)?.element
            }
            is Expr.Cast -> {
                val source = resolveExpr(expr.expr) ?: return null
                if ((expr.targetType as? TypeRef.Reference)?.kind == TypeRef.RefKind.MUTABLE &&
                    !checkValueMutable(expr.expr, expr.line, "borrow mutably through a reference cast")) return null
                val target = resolveDeclaredType(expr.targetType)
                if (!enumCastAllowed(expr, source, target)) return null
                // A dynamic cast (`x as? T`) may fail, so its result is `T?`.
                if (expr.kind == CastKind.DYNAMIC && target !is IrType.Nullable) IrType.Nullable(target) else target
            }
            is Expr.IsCheck -> {
                resolveExpr(expr.expr) ?: return null
                IrType.Bool
            }
            is Expr.InlineForArgs -> {
                errors.add("line ${expr.line}: 'inline for' argument was not expanded at compile time")
                null
            }
            is Expr.InCheck -> {
                resolveExpr(expr.value) ?: return null
                resolveExpr(expr.collection) ?: return null
                IrType.Bool
            }
            is Expr.NullCoalesce -> {
                val leftType = resolveExpr(expr.left) ?: return null
                seedExpectedValue(
                    expr.right,
                    if (leftType is IrType.Nullable) leftType.inner else leftType,
                )
                val rightType = resolveExpr(expr.right) ?: return null
                // A null literal contributes no possible non-null result.
                if (leftType == IrType.Nullable(IrType.Nothing)) rightType
                else if (leftType is IrType.Nullable) leftType.inner else leftType
            }
            is Expr.SafeMember -> {
                val targetType = resolveExpr(expr.target) ?: return null
                val inner = if (targetType is IrType.Nullable) targetType.inner else targetType
                if (expr.name in setOf("length", "size") && (inner is IrType.Array || inner == IrType.String)) {
                    IrType.Nullable(IrType.Int)
                } else if (inner is IrType.Named) {
                    val field = table.lookupStruct(inner.name)?.field(expr.name)
                    if (field != null && !canAccessMember(inner.name, expr.name, field.visibility)) {
                        reportInaccessible(expr.line, "field", inner.name, expr.name, field.visibility)
                        null
                    } else {
                        IrType.Nullable(field?.type ?: IrType.Any)
                    }
                } else {
                    IrType.Nullable(IrType.Any)
                }
            }
            is Expr.Lambda -> {
                val savedLambdaTypeParams = currentFuncTypeParams
                currentFuncTypeParams = currentFuncTypeParams + expr.typeParams
                // Infer the implicit `it` parameter's type from context when available.
                val expectedParams = expectedLambdaParamTypes
                val expectedReceivers = expectedLambdaReceiverTypes
                val expectedCallable = expectedLambdaCallable
                val bracketReceivers = expr.receivers
                val bracketCaptures = expr.captures
                val exclusions = expr.captureExclusions
                val duplicateReceiver = bracketReceivers.groupBy { it.name }.entries.firstOrNull { it.value.size > 1 }
                if (duplicateReceiver != null) {
                    errors.add("line ${expr.line}: duplicate lambda receiver '${duplicateReceiver.key}'")
                }
                val duplicateCaptureName = bracketCaptures.groupBy { it.name }.entries.firstOrNull { it.value.size > 1 }
                if (duplicateCaptureName != null) {
                    errors.add("line ${expr.line}: duplicate lambda capture name '${duplicateCaptureName.key}'")
                }
                val duplicateCaptureSource = bracketCaptures.groupBy { it.source }.entries.firstOrNull { it.value.size > 1 }
                if (duplicateCaptureSource != null) {
                    errors.add("line ${expr.line}: binding '${duplicateCaptureSource.key}' is captured more than once")
                }
                val receiverNames = bracketReceivers.mapTo(mutableSetOf()) { it.name }
                bracketCaptures.firstOrNull { it.name in receiverNames }?.let {
                    errors.add("line ${it.line}: '${it.name}' cannot be both a receiver and a capture")
                }
                val duplicateExclusion = exclusions.groupBy { it.source }.entries.firstOrNull { it.value.size > 1 }
                if (duplicateExclusion != null) {
                    errors.add("line ${duplicateExclusion.value[1].line}: '${duplicateExclusion.key}' is excluded more than once")
                }
                exclusions.firstOrNull { it.source in receiverNames }?.let {
                    errors.add("line ${it.line}: '${it.source}' cannot be both a receiver name and a capture exclusion")
                }
                exclusions.forEach { exclusion ->
                    val scope = table.variableScopeIndex(exclusion.source)
                    if (scope == null || scope == 0) {
                        errors.add(
                            "line ${exclusion.line}: 'without ${exclusion.source}' must name a local binding " +
                                "in the scope around this lambda",
                        )
                    }
                }
                val paramTypes = expr.params.mapIndexed { i, p ->
                    val expected = expectedParams?.getOrNull(i)
                    if (p.type == TypeRef.Named("Any") && expected != null) expected
                    else resolveDeclaredType(p.type)
                }
                val declaredReceivers = bracketReceivers.mapIndexed { i, p ->
                    val expected = expectedReceivers?.getOrNull(i)
                    if (p.type == TypeRef.Named("Any") && expected != null) expected
                    else resolveDeclaredType(p.type)
                }
                // `sequence { yield(1) }` - a lambda passed where contextual
                // receivers are expected inherits them even though it names none. The
                // body cannot refer to them by name, but a call inside it can take them
                // as its own contextual receivers, which is what the builder APIs rely on.
                val inheritsReceivers = bracketReceivers.isEmpty() && !expectedReceivers.isNullOrEmpty()
                val receiverTypes = if (inheritsReceivers) expectedReceivers!! else declaredReceivers
                receiverTypes.groupBy { it }.entries.firstOrNull { it.value.size > 1 }?.let {
                    errors.add(
                        "line ${expr.line}: contextual receiver type '${it.key}' occurs more than once; " +
                            "wrap each role in a distinct nominal type or make one an ordinary parameter",
                    )
                }
                // `{ body }` with no parameter list carries the parser's implicit `it`.
                // Where the expected callable takes no parameters there is nothing for
                // `it` to stand for, so it is dropped rather than reported as an arity
                // mismatch against a lambda the author never gave parameters to.
                val implicitItOnly = expr.params.size == 1 &&
                    expr.params[0].name == "it" &&
                    expr.params[0].type == TypeRef.Named("Any")
                val dropsImplicitIt = implicitItOnly && expectedParams != null && expectedParams.isEmpty()
                // A bare `{ body }` that never reads `it` declares no parameters. If
                // the expected callable takes some, they are its parameters - the
                // body simply ignores them - so they are supplied here rather than
                // reported as an arity mismatch against a list the author never
                // wrote. `it` is the name when there is exactly one, so a body that
                // does read `it` has already been given it by the parser.
                val suppliedParams: List<Param> = if (
                    !expr.paramsWritten && expr.params.isEmpty() && !expectedParams.isNullOrEmpty()
                ) {
                    expectedParams.indices.map { i ->
                        Param(if (expectedParams.size == 1) "it" else "__arg$i", TypeRef.Named("Any", synthesized = true))
                    }
                } else emptyList()
                val effectiveParams = when {
                    dropsImplicitIt -> emptyList()
                    suppliedParams.isNotEmpty() -> suppliedParams
                    else -> expr.params
                }
                val effectiveParamTypes = when {
                    dropsImplicitIt -> emptyList()
                    suppliedParams.isNotEmpty() -> expectedParams!!
                    else -> paramTypes
                }
                // Only the outer call seeds these; nested lambdas resolve on their own.
                expectedLambdaParamTypes = null
                expectedLambdaReceiverTypes = null
                expectedLambdaCallable = null
                // Each capture is resolved against the scope around the lambda, then
                // bound inside it under the name the body uses - the alias where one
                // was written, the source name otherwise.
                val captureTypes = bracketCaptures.map { capture ->
                    val outer = table.lookupVariable(capture.source)
                    if (outer == null) {
                        errors.add(
                            "line ${capture.line}: cannot capture '${capture.source}' - " +
                                "no such binding in the scope around this lambda",
                        )
                    }
                    if (outer != null) checkCaptureMode(capture, outer.type)
                    capture to (outer?.type ?: IrType.Any)
                }
                table.pushScope()
                // The index of the scope just pushed - the lambda's own bindings live
                // here, and anything below it belongs to the scope around the lambda.
                val captureFloor = table.scopeDepth() - 1
                for ((capture, type) in captureTypes) {
                    val outer = table.lookupVariable(capture.source)
                    table.defineVariable(
                        if (outer != null) capturedSymbol(capture, outer)
                        else VariableSymbol(capture.name, type),
                    )
                }
                for (i in effectiveParams.indices) {
                    table.defineVariable(VariableSymbol(effectiveParams[i].name, effectiveParamTypes[i]))
                }
                for (i in bracketReceivers.indices) {
                    table.defineVariable(VariableSymbol(bracketReceivers[i].name, receiverTypes[i], mutable = false))
                }
                if (inheritsReceivers) {
                    receiverTypes.forEachIndexed { i, t ->
                        table.defineVariable(
                            VariableSymbol(
                                if (receiverTypes.size == 1) "self" else lambdaReceiverName(expr.line, expr.column, i),
                                t,
                                mutable = false,
                            ),
                        )
                    }
                    if (receiverTypes.size > 1) {
                        table.defineVariable(VariableSymbol("self", IrType.Tuple(receiverTypes), mutable = false))
                    }
                }
                // Resolve the body with locals in scope, capturing return-value types to infer retType.
                val captured = mutableListOf<IrType>()
                val savedReturns = lambdaReturnTypes
                lambdaReturnTypes = captured
                // A lambda's receivers are in scope for its body the same way `with`
                // makes a value's extensions callable bare, so `[sk: Sink!]{ push(1) }`
                // and an inherited receiver both reach `push` without naming it.
                val bodyContexts = receiverTypes.mapIndexed { i, t ->
                    val ref = if (inheritsReceivers) {
                        lambdaReceiverRef(expr, i, receiverTypes.size)
                    } else {
                        Expr.Identifier(bracketReceivers[i].name, expr.line, expr.column)
                    }
                    ref as Expr to t
                }
                if (bodyContexts.isNotEmpty()) {
                    contextualValues.addLast(ContextFrame(bodyContexts, prefersMembers = true))
                }
                lambdaFrames.add(
                    LambdaFrame(
                        floor = captureFloor,
                        // A block passed to an `inline` callable is not a
                        // closure: it is substituted where it was written, so it
                        // reaches the scope around it the way a loop body does
                        // and needs no capture list to say so.
                        defaultMode = expr.captureDefault ?: inlineCallableDefault,
                        excluded = exclusions.associateBy { it.source },
                    ),
                )
                val savedReactive = reactiveContext
                val contextualKind = if (expr.kind == CallableKind.FUNC &&
                    expectedCallable?.kind in setOf(CallableKind.REACT, CallableKind.REACT_TASK)) {
                    CallableKind.REACT
                } else expr.kind
                reactiveContext = contextualKind == CallableKind.REACT || contextualKind == CallableKind.REACT_TASK
                val unitResult = expectedCallable?.ret == IrType.Unit
                val resolvedBody = if (unitResult) expr.body.map { statement ->
                    if (statement is Stmt.Return && statement.implicit && statement.value != null)
                        Stmt.ExprStmt(statement.value, statement.line, statement.column, statement.length)
                    else statement
                } else expr.body
                unnarrowed { resolveBody(resolvedBody, IrType.Unit) }
                reactiveContext = savedReactive
                val frame = lambdaFrames.removeAt(lambdaFrames.size - 1)
                if (bodyContexts.isNotEmpty()) contextualValues.removeLast()
                lambdaReturnTypes = savedReturns
                table.popScope()
                val retType = if (unitResult) IrType.Unit else captured.firstOrNull() ?: IrType.Unit
                if (unitResult && captured.any { it != IrType.Unit }) {
                    errors.add("line ${expr.line}: a Unit lambda cannot explicitly return a value")
                }
                val type = IrType.Function(
                    effectiveParamTypes,
                    retType,
                    variadic = expr.variadic,
                    receivers = receiverTypes,
                    kind = contextualKind,
                )
                table.defineLambdaType(expr.line, expr.column, type)
                val resolvedCaptures = linkedMapOf<String, CaptureMode>()
                bracketCaptures.forEach { resolvedCaptures[it.source] = it.mode }
                frame.inferred.forEach { (name, mode) ->
                    if (name !in resolvedCaptures) resolvedCaptures[name] = mode
                }
                table.defineLambdaCaptures(expr.line, expr.column, resolvedCaptures)
                currentFuncTypeParams = savedLambdaTypeParams
                type
            }
            // `a[start:stop:step]` → the target's `slice` method return type (or Any).
            is Expr.Slice -> {
                resolveExpr(expr.target)
                expr.start?.let { resolveExpr(it) }
                expr.stop?.let { resolveExpr(it) }
                expr.step?.let { resolveExpr(it) }
                IrType.Any
            }
            // Macros are expanded before type resolution; a MetaInvoke here is a bug.
            is Expr.MetaInvoke -> error("MetaInvoke '${expr.name}' reached TypeResolver at line ${expr.line}")
        }
    }

    /** Return type of a user-defined `impl deref`, guarded against cycles/erasure. */
    private fun userDerefType(type: IrType.Named): IrType.Named? {
        val method = table.lookupMethod(type.name, "operDeref") ?: return null
        val result = table.lookupFunction(method)?.returnType as? IrType.Named ?: return null
        return result.takeIf { it.name != type.name && it != IrType.Named("Any") }
    }

    private fun sourcePackTypeName(internalName: String, visiting: Set<String> = emptySet()): String {
        if (!internalName.startsWith("__Tuple_") || internalName in visiting) return internalName
        val tuple = table.lookupStruct(internalName) ?: return internalName
        val nextVisiting = visiting + internalName
        return tuple.fields.joinToString(", ", "Tuple<", ">") { field ->
            sourceTypeName(field.type, nextVisiting)
        }
    }

    private fun sourceTypeName(type: IrType, visiting: Set<String>): String = when (type) {
        is IrType.Named -> sourcePackTypeName(type.name, visiting)
        else -> type.toString()
    }

    /**
     * Type-checks a builtin method call on a receiver of [receiverType].
     * Currently supports a small set of array methods (`add`, `isEmpty`, `isNotEmpty`).
     */
    /** Type-checks a builtin string method. */
    private fun resolveStringMethod(name: String, args: List<Expr>, line: Int): IrType? {
        return when (name) {
            "toUpperCase", "toLowerCase", "trim" -> {
                if (args.isNotEmpty()) { errors.add("line $line: '$name' expects 0 arguments"); return null }
                IrType.String
            }
            "contains", "startsWith", "endsWith" -> {
                if (args.size != 1) { errors.add("line $line: '$name' expects 1 argument"); return null }
                resolveExpr(args[0]) ?: return null
                IrType.Bool
            }
            "replace" -> {
                if (args.size != 2) { errors.add("line $line: 'replace' expects 2 arguments"); return null }
                resolveExpr(args[0]) ?: return null; resolveExpr(args[1]) ?: return null
                IrType.String
            }
            "split" -> {
                if (args.size != 1) { errors.add("line $line: 'split' expects 1 argument"); return null }
                resolveExpr(args[0]) ?: return null
                IrType.Array(IrType.String)
            }
            "indexOf" -> {
                if (args.size != 1) { errors.add("line $line: 'indexOf' expects 1 argument"); return null }
                resolveExpr(args[0]) ?: return null
                IrType.Int
            }
            else -> { errors.add("line $line: no method '$name' on String"); null }
        }
    }

    /** Type-checks a builtin array method. */
    private fun resolveArrayMethod(name: String, args: List<Expr>, arrType: IrType.Array, line: Int): IrType? {
        return when (name) {
            "fill" -> {
                // `arr().fill<T>(count)` - pre-allocates `count` slots; returns the array.
                if (args.size != 1) { errors.add("line $line: 'fill' expects 1 argument"); return null }
                resolveExpr(args[0]) ?: return null
                arrType
            }
            "add" -> {
                if (args.size != 1) { errors.add("line $line: 'add' expects 1 argument"); return null }
                val added = resolveExpr(args[0]) ?: return null
                // The array owns what it holds: adding a value gives it away.
                checkByValueTransfer(args[0], added, line)
                IrType.Unit
            }
            "insert" -> {
                if (args.size != 2) { errors.add("line $line: 'insert' expects 2 arguments"); return null }
                resolveExpr(args[0]) ?: return null
                val inserted = resolveExpr(args[1]) ?: return null
                checkByValueTransfer(args[1], inserted, line)
                IrType.Unit
            }
            "remove", "removeAt" -> {
                if (args.size != 1) { errors.add("line $line: 'remove' expects 1 argument"); return null }
                resolveExpr(args[0]) ?: return null
                if (name == "removeAt") arrType.element else IrType.Unit
            }
            "removeFirst", "removeLast", "pop" -> {
                if (args.isNotEmpty()) { errors.add("line $line: '$name' expects no arguments"); return null }
                arrType.element
            }
            "clear" -> {
                if (args.isNotEmpty()) { errors.add("line $line: 'clear' expects no arguments"); return null }
                IrType.Unit
            }
            "contains" -> {
                if (args.size != 1) { errors.add("line $line: 'contains' expects 1 argument"); return null }
                resolveExpr(args[0]) ?: return null
                IrType.Bool
            }
            "indexOf" -> {
                if (args.size != 1) { errors.add("line $line: 'indexOf' expects 1 argument"); return null }
                resolveExpr(args[0]) ?: return null
                IrType.Int
            }
            else -> {
                // A member declared as a property on the aggregate is read without
                // parentheses, so say that rather than "no method".
                if (declaredAggregateProperty(arrType, name)) {
                    errors.add("line $line: property '$name' must be accessed without parentheses")
                } else {
                    errors.add("line $line: no method '$name' on array")
                }
                null
            }
        }
    }

    private fun resolveBuiltinMethod(receiverType: IrType, name: String, args: List<Expr>, line: Int): IrType? {
        if (receiverType is IrType.Array) return resolveArrayMethod(name, args, receiverType, line)
        if (receiverType is IrType.Set) return resolveSetMethod(name, args, line)
        if (receiverType is IrType.Map) return resolveMapMethod(name, args, receiverType, line)
        if (receiverType == IrType.String) return resolveStringMethod(name, args, line)
        // `Channel` methods: `send`/`close` → Unit, `receive` → the element (typed as Any).
        if (receiverType is IrType.Named && receiverType.name == "Channel") {
            return when (name) {
                "send", "close" -> IrType.Unit
                "receive" -> IrType.Any
                else -> { errors.add("line $line: no method '$name' on Channel"); null }
            }
        }
        // An erased generic is `Any`, and which concrete type it will be is not
        // known here - `value.display(formatter)` inside `format<T>` is the case
        // that matters. Property access on `Any` already defers to runtime and
        // so does comparison; a method call has to, on the same grounds, and the
        // interpreter dispatches it from the `__type` the value carries.
        if (receiverType == IrType.Any) {
            args.forEach { resolveExpr(it) }
            return IrType.Any
        }
        // `2.scale(7)` - the receiver call. `scale` is not a method on Int; it is a
        // callable whose contextual receiver the target supplies. This is the same
        // spelling an extension method uses, and it reads the same way, which is
        // why a receiver is written here rather than passed as a leading argument.
        val callable = table.lookupVariable(name)?.type as? IrType.Function
        if (callable != null && callable.receivers.size == 1) {
            return resolveCallableArguments(
                name,
                callable,
                args,
                line,
                explicitReceivers = listOf(receiverType),
            )
        }
        errors.add("line $line: no method '$name' on $receiverType")
        return null
    }

    private fun resolveSetMethod(name: String, args: List<Expr>, line: Int): IrType? = when (name) {
        "add", "remove", "contains" -> {
            if (args.size != 1) { errors.add("line $line: '$name' expects 1 argument"); null }
            else {
                val element = resolveExpr(args[0]) ?: return null
                if (name == "add") checkByValueTransfer(args[0], element, line)
                IrType.Bool
            }
        }
        "clear" -> {
            if (args.isNotEmpty()) { errors.add("line $line: 'clear' expects 0 arguments"); null }
            else IrType.Unit
        }
        else -> {
            if (declaredAggregateProperty(IrType.Set(IrType.Any), name)) {
                errors.add("line $line: property '$name' must be accessed without parentheses")
            } else {
                errors.add("line $line: no method '$name' on set")
            }
            null
        }
    }

    private fun resolveMapMethod(name: String, args: List<Expr>, map: IrType.Map, line: Int): IrType? = when (name) {
        "get" -> {
            if (args.size != 1) { errors.add("line $line: 'get' expects 1 argument"); null }
            else { resolveExpr(args[0]); map.value }
        }
        "put" -> {
            if (args.size != 2) { errors.add("line $line: 'put' expects 2 arguments"); null }
            else {
                resolveExpr(args[0])?.let { checkByValueTransfer(args[0], it, line) }
                resolveExpr(args[1])?.let { checkByValueTransfer(args[1], it, line) }
                IrType.Unit
            }
        }
        "containsKey" -> {
            if (args.size != 1) { errors.add("line $line: 'containsKey' expects 1 argument"); null }
            else { resolveExpr(args[0]); IrType.Bool }
        }
        "clear" -> {
            if (args.isNotEmpty()) { errors.add("line $line: 'clear' expects 0 arguments"); null }
            else IrType.Unit
        }
        else -> {
            if (declaredAggregateProperty(map, name)) {
                errors.add("line $line: property '$name' must be accessed without parentheses")
            } else {
                errors.add("line $line: no method '$name' on map")
            }
            null
        }
    }

    /**
     * An operator member's own bound, decided for the operand it is applied
     * to: `oper+ <U: Shape> &.(x: U&)` applied to a `NoShape` is refused, as
     * the same member written as a method is.
     */
    private fun checkOperatorBound(
        name: String,
        mangled: String,
        operand: IrType,
        line: Int,
        operandExpr: Expr? = null,
        /** The value the operator is applied to, which decides its owner's parameters. */
        receiver: IrType? = null,
        receiverExpr: Expr? = null,
    ) {
        val func = table.lookupFunction(mangled) ?: return
        val clause = func.whereClause ?: return
        (receiver as? IrType.Named)?.let { checkOwnerBound(name, it, func, receiverExpr, line) }
        if (func.typeParams.isEmpty()) return
        // Parameter 0 is the receiver; the operand is the one after it.
        val pattern = func.paramTypeRefs.getOrNull(1) ?: return
        val bindings = mutableMapOf<String, List<TypeRef>>()
        unifyTypeArguments(pattern, operand, func.typeParams.toSet(), bindings)
        if (bindings.isNotEmpty()) checkMemberConstraints(name, func.typeParams, clause, bindings, line)
        if (operandExpr != null) {
            checkPassedOn(
                name, func.typeParams, clause, listOf(PassedArgument(pattern, operandExpr, operand)),
                decided = concretelyBound(func.typeParams, bindings), line = line, writable = false,
            )
        }
    }

    /**
     * A member's `where` clause about its owner's type parameters - `impl
     * Box<T: Shape>`, or `func &.measure() where T: Shape` in `impl Box<T>` -
     * decided for the receiver. `Box<NoShape>` has no `measure`, as a call
     * binding a member's own parameter to the wrong type is refused; generic
     * code whose receiver is a `Box<U>` must declare `U: Shape` itself.
     *
     * [func] is the member as registered: its parameter 0 is the receiver,
     * written over the owner's own parameters (`Box<T>`).
     */
    /**
     * A spec member's `where` clause about its spec's type parameters - `func
     * &.keys(): List<K> where K: Clone` in `spec Map<K, V>` (GENERICS_DIP §5.3,
     * R-10) - decided for a spec-typed receiver, as [checkOwnerBound] decides a
     * type's member for its receiver: `Map<String, Res>` has no `keys` when
     * `Res` is not `Clone`, and generic code holding a `Map<K2, V2>` declares
     * `K2: Clone` itself.
     */
    private fun checkSpecOwnerBound(name: String, receiver: IrType.Named, clause: Expr?, receiverExpr: Expr?, line: Int) {
        clause ?: return
        val specParams = table.lookupSpec(receiver.name)?.typeParams ?: return
        val params = specParams.filter { clauseMentions(clause, it) }
        if (params.isEmpty()) return
        val pattern = TypeRef.Named(receiver.name, specParams.map { TypeRef.Named(it) })
        val bindings = mutableMapOf<String, List<TypeRef>>()
        unifyTypeArguments(pattern, receiver, params.toSet(), bindings)
        if (bindings.isNotEmpty()) checkMemberConstraints(name, params, clause, bindings, line)
        if (receiverExpr != null) {
            checkPassedOn(
                name, params, clause, listOf(PassedArgument(pattern, receiverExpr, receiver)),
                decided = concretelyBound(params, bindings), line = line, writable = false,
            )
        }
    }

    private fun checkOwnerBound(name: String, receiver: IrType.Named, func: FunctionSymbol, receiverExpr: Expr?, line: Int) {
        val clause = func.whereClause ?: return
        val ownerParams = table.lookupStruct(receiver.name)?.typeParams ?: return
        val params = ownerParams.filter { it !in func.typeParams && clauseMentions(clause, it) }
        if (params.isEmpty()) return
        val pattern = unborrowed(func.paramTypeRefs.firstOrNull())?.takeIf { it is TypeRef.Named && it.args.isNotEmpty() }
            ?: TypeRef.Named(receiver.name, ownerParams.map { TypeRef.Named(it) })
        val bindings = mutableMapOf<String, List<TypeRef>>()
        unifyTypeArguments(pattern, receiver, params.toSet(), bindings)
        if (bindings.isNotEmpty()) checkMemberConstraints(name, params, clause, bindings, line)
        if (receiverExpr != null) {
            checkPassedOn(
                name, params, clause, listOf(PassedArgument(pattern, receiverExpr, receiver)),
                decided = concretelyBound(params, bindings), line = line, writable = false,
            )
        }
    }

    /**
     * `a..b`, `a..<b` or `a>..b` as a value: a `Range<T>` of the bounds' one
     * type, which has an order (RANGE_DIP §4). An unsuffixed literal takes the
     * other bound's type. The `T` decided is recorded for lowering, which
     * builds `Range<T>(a, b, …)` from it.
     */
    private fun resolveRangeValue(expr: Expr.Range): IrType? {
        val fromOwn = resolveExpr(expr.from) ?: return null
        val toOwn = resolveExpr(expr.to) ?: return null
        val from = adoptLiteralType(expr.from, fromOwn, toOwn)
        val to = adoptLiteralType(expr.to, toOwn, from)
        if (from != to && !from.isErased() && !to.isErased()) {
            errors.add(
                "line ${expr.line}: range bounds must have one type, got ${from.shown()} and ${to.shown()}; " +
                    "convert one, as in 'a as ${to.shown()}'",
            )
            return null
        }
        val bound = if (from.isErased()) to else from
        val ref: TypeRef = if (bound.isErased()) {
            // A type parameter of the code doing the asking: only as good as
            // its declared bounds, as anything handed a bounded parameter is.
            val declared = (unborrowed(declaredRefOf(expr.from) ?: declaredRefOf(expr.to)) as? TypeRef.Named)
                ?.takeIf { it.args.isEmpty() && it.name in currentFuncTypeParams }
            if (declared != null) {
                val has = currentTypeParamBounds[declared.name].orEmpty()
                if (!Bounds.includes(has, Bounds.Bound(PARTIAL_ORDER)) && !Bounds.includes(has, Bounds.Bound(ORDER))) {
                    errors.add(
                        "line ${expr.line}: a range of '${declared.name}' needs an order, and '${declared.name}' " +
                            "is not declared to have one; add 'where ${declared.name}: PartialOrder'",
                    )
                    return null
                }
                declared
            } else {
                errors.add(
                    "line ${expr.line}: cannot tell which type the bounds of this range are; " +
                        "give them a declared type, as in 'fin a: Int = …'",
                )
                return null
            }
        } else {
            if (!isOrdered(bound)) {
                errors.add(
                    "line ${expr.line}: '${bound.shown()}' has no order, so 'a..b' cannot be a range of it; " +
                        "a range needs 'PartialOrder'",
                )
                return null
            }
            typeRefOf(bound)
        }
        table.defineRangeBounds(expr, ref)
        return IrType.Named(Intrinsics.RANGE, listOf(bound))
    }

    /**
     * A call on a value of a bounded type parameter, typed as the bound's spec
     * declares the member (`x.reaches(…)` is a `Bool` where `T: Step`) rather
     * than left `Any`; the value's own type is erased, `Self` with it. Null
     * when the receiver is no such value or no bound declares the member.
     */
    private fun boundMemberType(expr: Expr.MethodCall): IrType? {
        val param = (unborrowed(declaredRefOf(expr.target)) as? TypeRef.Named)
            ?.takeIf { it.args.isEmpty() && it.name in currentFuncTypeParams }?.name ?: return null
        val sig = currentTypeParamBounds[param].orEmpty().firstNotNullOfOrNull { bound ->
            table.lookupSpecMethod(bound.spec, expr.name)
        } ?: return null
        if (sig.isProperty || sig.paramTypes.size != expr.args.size) return null
        expr.args.forEach { resolveExpr(it) ?: return null }
        fun erased(type: IrType): IrType = when {
            type is IrType.Named && type.name == "Self" -> IrType.Any
            type is IrType.Nullable -> IrType.Nullable(erased(type.inner))
            else -> type
        }
        return erased(sig.returnType)
    }

    /**
     * The row type of `for x in a..b [by s]` (RANGE_DIP §6): the bounds' one
     * type `T`, which must be `Step`, walked by a step of its `S` - the one
     * written, or its unit. An unsuffixed literal takes the row's declared
     * type or the other bound's. Bounds of a type parameter walk in generic
     * code through its `Step` bound. The decided `T` is recorded for lowering.
     */
    private fun resolveWalk(stmt: Stmt.For, range: Expr.Range): IrType? {
        val declared = stmt.declaredType?.let { runCatching { IrType.resolve(it, currentFuncTypeParams) }.getOrNull() }
        val fromOwn = resolveExpr(range.from) ?: return null
        val toOwn = resolveExpr(range.to) ?: return null
        val from = adoptLiteralType(range.from, fromOwn, declared ?: toOwn)
        val to = adoptLiteralType(range.to, toOwn, declared ?: from)
        if (from != to && !from.isErased() && !to.isErased()) {
            errors.add(
                "line ${stmt.line}: range bounds must have one type, got ${from.shown()} and ${to.shown()}; " +
                    "convert one, as in 'a as ${to.shown()}'",
            )
            return null
        }
        val row = if (from.isErased()) to else from
        if (row.isErased()) {
            // Generic code: both bounds of one type parameter.
            val params = listOf(range.from, range.to).map { typeParamOf(it) }
            val param = params.firstOrNull { it != null }
            if (param == null || params.any { it != param }) {
                errors.add(
                    "line ${stmt.line}: cannot tell which type this range's bounds are; give them a declared type, " +
                        "as in 'fin a: Int = …'",
                )
                return null
            }
            val stride = walkStride(stmt, row, param) ?: return null
            table.defineRangeBounds(range, TypeRef.Named(param))
            stride.ref?.let { table.defineWalkStride(range, it) }
            return row
        }
        val stride = walkStride(stmt, row, null) ?: return null
        table.defineRangeBounds(range, typeRefOf(row))
        stride.ref?.let { table.defineWalkStride(range, it) }
        return row
    }

    /** What a walk steps by: its `S`, or no ref when generic code walks by an unknown `S`'s unit. */
    private class WalkStride(val ref: TypeRef?)

    /**
     * The `S` a walk over [row] - or over the type parameter [param] - steps
     * by, after checking that it steps and that a written `by s` is an `S`.
     * Null, with the error reported, when it cannot walk.
     */
    private fun walkStride(stmt: Stmt.For, row: IrType, param: String?): WalkStride? {
        val shown = param ?: row.shown()
        val stride: IrType? = if (param != null) {
            val bound = currentTypeParamBounds[param].orEmpty().firstOrNull { it.spec.substringAfterLast("__") == Intrinsics.STEP }
            if (bound == null) {
                errors.add(
                    "line ${stmt.line}: cannot walk a 'Range<$param>': '$param' is not bounded by 'Step'; " +
                        "write 'where $param: Step'",
                )
                return null
            }
            bound.args.firstOrNull()?.let { runCatching { IrType.resolve(it, currentFuncTypeParams) }.getOrNull() }
        } else {
            // An `Int` range is the language's own counter loop, which needs no
            // declaration - it walks with or without std loaded.
            (if (row == IrType.Int) IrType.Int else strideOfType(row)) ?: run {
                errors.add("line ${stmt.line}: cannot walk a 'Range<$shown>': '$shown' does not implement 'Step'")
                return null
            }
        }
        val step = stmt.step ?: return WalkStride(stride?.let(::typeRefOf))
        val written = resolveExpr(step) ?: return null
        if (stride == null) {
            // `T: Step` says T steps, not by what: a written step cannot be checked.
            val stepType = adoptLiteralType(step, written, written)
            errors.add(
                "line ${stmt.line}: 'by ${stepText(step)}' is a ${stepType.shown()}, but '$param: Step' does not say " +
                    "what '$param' steps by; write 'where $param: Step<${stepType.shown()}>'",
            )
            return null
        }
        val stepType = adoptLiteralType(step, written, stride)
        if (stepType != stride) {
            errors.add(
                "line ${stmt.line}: 'by ${stepText(step)}' is a ${stepType.shown()}, but a " +
                    "'Range<$shown>' steps by ${stride.shown()}",
            )
            return null
        }
        return WalkStride(typeRefOf(stride))
    }

    /** The type parameter [expr] is declared as - `a` where `a: T` - or null. */
    private fun typeParamOf(expr: Expr): String? =
        (unborrowed(declaredRefOf(expr)) as? TypeRef.Named)
            ?.takeIf { it.args.isEmpty() && it.name in currentFuncTypeParams }?.name

    /**
     * `for x in r [by s]` over a `Range<T>` value: the row type, `T` - erased
     * in generic code, where [param] names it - or null with the error
     * reported. The decided `T` and `S` are recorded for lowering.
     */
    private fun resolveRangeValueWalk(stmt: Stmt.For, bound: IrType): Pair<IrType, String?>? {
        val param = if (bound.isErased()) {
            val declared = unborrowed(declaredRefOf(stmt.iterable)) as? TypeRef.Named
            (declared?.args?.singleOrNull() as? TypeRef.Named)
                ?.takeIf { it.args.isEmpty() && it.name in currentFuncTypeParams }?.name
                ?: run {
                    errors.add(
                        "line ${stmt.line}: cannot tell which type this range's bounds are; give it a declared type, " +
                            "as in 'fin r: Range<Int> = …'",
                    )
                    return null
                }
        } else null
        val stride = walkStride(stmt, bound, param) ?: return null
        table.defineRangeBounds(stmt.iterable, param?.let { TypeRef.Named(it) } ?: typeRefOf(bound))
        stride.ref?.let { table.defineWalkStride(stmt.iterable, it) }
        return bound to param
    }

    /** The `S` [type] steps by - its `Step<S>` argument - or null when it does not step. */
    private fun strideOfType(type: IrType): IrType? {
        val name = (type as? IrType.Named)?.name ?: type.toString()
        val conformance = table.allConformances().firstOrNull {
            it.typeName == name && it.contractName.substringAfterLast("__") == Intrinsics.STEP
        } ?: return null
        return conformance.typeArgs.firstOrNull()?.let { runCatching { IrType.resolve(it, emptySet()) }.getOrNull() } ?: type
    }

    /** Whether values of [type] have an order a range can stand on: a built-in that compares, or a `PartialOrder`. */
    private fun isOrdered(type: IrType): Boolean = when {
        IrType.isNumeric(type) || type == IrType.Char || type == IrType.Bool || type == IrType.String -> true
        type is IrType.Named -> table.allConformances().any {
            it.typeName == type.name && it.contractName.substringAfterLast("__") == PARTIAL_ORDER
        }
        else -> false
    }

    /** Whether [clause] names [param] anywhere: `T is Shape`, `N in 2..4`, `(...T).size`. */
    private fun clauseMentions(clause: Expr, param: String): Boolean = when (clause) {
        is Expr.Identifier -> clause.name == param
        is Expr.Grouping -> clauseMentions(clause.expr, param)
        is Expr.Binary -> clauseMentions(clause.left, param) || clauseMentions(clause.right, param)
        is Expr.Unary -> clauseMentions(clause.operand, param)
        is Expr.IsCheck -> clauseMentions(clause.expr, param)
        is Expr.InCheck -> clauseMentions(clause.value, param) || clauseMentions(clause.collection, param)
        is Expr.Member -> clauseMentions(clause.target, param)
        is Expr.Range -> clauseMentions(clause.from, param) || clauseMentions(clause.to, param)
        is Expr.Spread -> clauseMentions(clause.array, param)
        else -> false
    }

    /** The parameters [bindings] binds to a type the evaluator can decide. */
    private fun concretelyBound(typeParams: List<String>, bindings: Map<String, List<TypeRef>>): Set<String> =
        typeParams.filterTo(HashSet()) { param ->
            bindings[param]?.singleOrNull()?.let(::concreteConstraintBinding) != null
        }

    private val HASHED = "__hashed"

    private val ORDER = "Order"
    private val PARTIAL_ORDER = "PartialOrder"

    /**
     * The first part of a tuple or array (at any depth) that `==` cannot
     * compare, by the rule `==` applies to the part on its own, or null.
     */
    private fun incomparablePart(type: IrType): String? = when (type) {
        is IrType.Tuple -> type.elements.firstNotNullOfOrNull(::incomparablePart)
        is IrType.Array -> incomparablePart(type.element)
        is IrType.Nullable -> incomparablePart(type.inner)
        is IrType.Named -> type.name.takeUnless { comparesEqual(it) }
        else -> null
    }

    /**
     * Why a value of [type] - not a pack, which answers with its own `hash`
     * member - cannot be hashed, or null when it can or it cannot be told.
     * Decided by the rule a `Hash` bound uses, so `x.hash` and `HashSet<T>`
     * agree: `Double` is not `Hash`, a tuple is when its parts are.
     */
    private fun hashRefusal(type: IrType): String? {
        if (table.lookupSpec("Hash") == null) return null
        val binding = ConstraintEvaluator.bindingOf(typeRefOf(type)) ?: return null
        val clause = Expr.IsCheck(Expr.Identifier(HASHED, 0), "Hash", 0)
        val outcome = ConstraintEvaluator.evaluate(clause, mapOf(HASHED to binding), table, assumedTypeParams())
        return (outcome as? ConstraintEvaluator.Outcome.Violated)?.reason?.substringAfter(": ")
    }

    /** Maps an operator token to the impl method name used for operator overloading. */
    private fun operatorMethodName(op: TokenType): String? = when (op) {
        TokenType.PLUS -> "plus"
        TokenType.MINUS -> "minus"
        TokenType.STAR -> "times"
        TokenType.SLASH -> "div"
        TokenType.PERCENT -> "mod"
        TokenType.EQUAL_EQUAL -> "equals"
        else -> null
    }

    /** The `impl oper<OP> for Type` method name for [op] (e.g. PLUS → "oper+"). */
    private fun operOverloadName(op: TokenType): String? = when (op) {
        TokenType.PLUS -> "oper+"
        TokenType.MINUS -> "oper-"
        TokenType.STAR -> "oper*"
        TokenType.SLASH -> "oper/"
        TokenType.PERCENT -> "oper%"
        TokenType.EQUAL_EQUAL -> "oper=="
        TokenType.BANG_EQUAL -> "oper!="
        TokenType.LESS -> "oper<"
        TokenType.LESS_EQUAL -> "oper<="
        TokenType.GREATER -> "oper>"
        TokenType.GREATER_EQUAL -> "oper>="
        TokenType.TILDE -> "oper~"
        else -> null
    }

    /** Extracts the variant name from a when pattern expression (Color.Red → "Red"). */
    private fun extractVariantName(pattern: Expr, table: SymbolTable): String? {
        return when (pattern) {
            is Expr.Member -> pattern.name
            is Expr.MethodCall -> pattern.name
            // `.Red` names the same variant `Color.Red` does; leaving it out
            // here would call an exhaustive `when` non-exhaustive for having
            // written its patterns the short way.
            is Expr.InferredMember -> pattern.name
            is Expr.StringLiteral -> pattern.value
            else -> null
        }
    }

    /** Checks if an initializer type is compatible with a declared type (nullable widening, Any from null). */
    private fun isCompatible(declared: IrType, actual: IrType): Boolean {
        // Nullable values may reach an erased Any position (for example
        // println), but cannot satisfy a non-null primitive or generic T.
        // Null is the nullable bottom value. Raw pointers retain their null
        // representation for FFI and uninitialized backing storage.
        if (actual == IrType.Nullable(IrType.Nothing)) {
            return declared is IrType.Nullable || declared is IrType.Pointer || declared == IrType.Any
        }
        if (actual is IrType.Nullable && declared !is IrType.Nullable && declared != IrType.Any) return false
        // Identity ignores type arguments, so storage can stay erased (IrNode's
        // `Named`); what may be stored where is still decided by them.
        if (typeArgumentsConflict(declared, actual)) return false
        if (declared == actual) return true
        // A readonly view may discard write capability. Pointees remain
        // invariant: recursively weakening nested pointers would let a caller
        // store a readonly pointer into a slot that promises a mutable one.
        if (declared is IrType.Pointer && actual is IrType.Pointer) {
            return (!declared.mutable || actual.mutable) &&
                declared.inner == actual.inner &&
                !typeArgumentsConflict(declared.inner, actual.inner)
        }
        // `Nothing` is the uninhabited bottom type. An expression with this
        // type never produces a value, so it is valid in every value position
        // without converting into or pretending to contain the destination.
        // The direction is intentional: no ordinary value is assignable *to*
        // Nothing.
        if (actual == IrType.Nothing) return true
        // In particular, the erased `Any` used internally for a null literal
        // must not leak through the general Any compatibility rule below.
        // Kotlin-compatible `Nothing` is non-null; only `Nothing?` contains null.
        if (declared == IrType.Nothing) return false
        // `Array<T>` against `Array<Int>`, where `T` is a type parameter nothing
        // bound. A generic function with no arguments has nothing to infer from
        // - `emptyArray<T>()` is the whole point of being empty - so the
        // position it is used in is what decides, and an unbound parameter
        // unifies with whatever is expected there.
        if (declared is IrType.Array && actual is IrType.Array && isUnboundTypeParam(actual.element)) {
            return true
        }
        if (declared is IrType.Named && actual is IrType.Named &&
            declared.name == actual.name && declared.args.size == actual.args.size &&
            actual.args.isNotEmpty() && actual.args.any(::isUnboundTypeParam)
        ) {
            return declared.args.indices.all { i ->
                isUnboundTypeParam(actual.args[i]) || isCompatible(declared.args[i], actual.args[i])
            }
        }
        // `escaping` describes the *position*, not the value: a lambda has no
        // opinion about whether it will be kept, and it is the parameter or field
        // that says so. Comparing the two would reject every closure written for
        // an escaping position, which is the only way one is ever supplied.
        // `escaping` and `inline` describe the *position*, not the value: a block
        // has no opinion about whether it will be kept or substituted, and it is
        // the parameter that says so. Comparing them would reject every block
        // written for such a position, which is the only way one is supplied.
        if (declared is IrType.Function && actual is IrType.Function &&
            (declared.isEscaping != actual.isEscaping || declared.isInline != actual.isInline)
        ) {
            return isCompatible(
                declared.copy(isEscaping = false, isInline = false),
                actual.copy(isEscaping = false, isInline = false),
            )
        }
        // `react (…) -> R` says the callable *may* use reactive state, so a plain
        // callable satisfies it: a block that reads no `remember` is a valid
        // reactive block. The converse does not hold - a reactive callable cannot
        // be passed where a plain one is wanted, because the caller would run it
        // outside any owner.
        if (declared is IrType.Function && actual is IrType.Function &&
            declared.kind != actual.kind && declared.kind.accepts(actual.kind)
        ) {
            return isCompatible(
                declared.copy(kind = actual.kind),
                actual,
            )
        }
        if (declared is IrType.Function && actual is IrType.Function) {
            return declared.kind == actual.kind && declared.variadic == actual.variadic &&
                declared.params.size == actual.params.size && declared.receivers.size == actual.receivers.size &&
                declared.params.indices.all { declared.params[it] == actual.params[it] &&
                    !typeArgumentsConflict(declared.params[it], actual.params[it]) } &&
                declared.receivers.indices.all { declared.receivers[it] == actual.receivers[it] &&
                    !typeArgumentsConflict(declared.receivers[it], actual.receivers[it]) } &&
                isCompatible(declared.ret, actual.ret)
        }
        // An unsized array slot (`[T]`) accepts any sized array of the same element
        // (`Array<T, N>`); a sized slot still requires an exact-size match (handled
        // by the `==` check above).
        if (declared is IrType.Array && actual is IrType.Array &&
            isCompatible(declared.element, actual.element) &&
            (declared.size == null || declared.size == actual.size)
        ) return true
        // An enum value (Named, known enum) is usable wherever a String is expected.
        if (declared == IrType.String && actual is IrType.Named && table.lookupEnum(actual.name) != null) return true
        // Node upcast: a child node is compatible with its parent (walk the parent chain).
        if (declared is IrType.Named && actual is IrType.Named) {
            if (actual.name == declared.name) return true
        }
        // Spec conformance: a pack that implements a spec is usable wherever that
        // spec type is expected (e.g. returning `ArrayList<T>` for `List<T>`, just
        // as a class implementing an interface is returned as the interface), and
        // so is a value of a spec that refines it.
        if (declared is IrType.Named && actual is IrType.Named &&
            table.lookupSpec(declared.name) != null &&
            conformsAsSpec(declared, actual)
        ) return true
        // null (Any) is compatible with any Nullable type
        if (actual == IrType.Any && declared is IrType.Nullable) return true
        // non-nullable is compatible with its nullable version
        if (declared is IrType.Nullable && declared.inner == actual) return true
        // Any is compatible with anything
        if (declared == IrType.Any || actual == IrType.Any) return true
        // A value of type T is assignable to a `Var<…>` (Variant) when T is one of its alternatives.
        if (declared is IrType.Variant && actual in declared.elements) return true
        return false
    }

    /**
     * True when [declared] and [actual] are uses of the same generic types whose
     * type arguments disagree - a check `==` cannot make, since a `Named` type's
     * identity leaves its type arguments out.
     *
     * Type arguments are invariant: a `Box<Int>` is no `Box<String>`, and no
     * `Box<Int?>` either, since whoever held it as the second could store a null
     * into the first. A type parameter nothing has bound yet, and the erased
     * `Any`, agree with anything; so does a use written without arguments
     * (`Box` in `Box()`), which says nothing about them.
     */
    private fun typeArgumentsConflict(declared: IrType, actual: IrType): Boolean = when {
        declared is IrType.Named && actual is IrType.Named ->
            declared.name == actual.name && declared.args.isNotEmpty() && actual.args.isNotEmpty() &&
                (declared.args.size != actual.args.size ||
                    declared.args.indices.any { !typeArgumentsAgree(declared.args[it], actual.args[it]) })
        declared is IrType.Nullable && actual is IrType.Nullable -> typeArgumentsConflict(declared.inner, actual.inner)
        declared is IrType.Nullable -> typeArgumentsConflict(declared.inner, actual)
        declared is IrType.Array && actual is IrType.Array -> typeArgumentsConflict(declared.element, actual.element)
        declared is IrType.Pointer && actual is IrType.Pointer -> typeArgumentsConflict(declared.inner, actual.inner)
        declared is IrType.Tuple && actual is IrType.Tuple ->
            declared.elements.size == actual.elements.size &&
                declared.elements.indices.any { typeArgumentsConflict(declared.elements[it], actual.elements[it]) }
        declared is IrType.Function && actual is IrType.Function ->
            declared.params.size == actual.params.size &&
                (declared.params.indices.any { typeArgumentsConflict(declared.params[it], actual.params[it]) } ||
                    typeArgumentsConflict(declared.ret, actual.ret))
        else -> false
    }

    /**
     * Binds the type parameters [params] that [pattern] mentions to the parts of
     * [actual] in the same position: `Box<T>` against a `Box<Int>` binds `T` to
     * `Int`, `(T) -> U` against `(Int) -> String` binds both, and `T?` against
     * an `Int` binds `T` to `Int`. A parameter keeps the first binding it gets;
     * a part of [actual] without the pattern's shape binds nothing, and the
     * argument check after inference reports the mismatch.
     */
    private fun unifyTypeArguments(
        pattern: TypeRef,
        actual: IrType,
        params: Set<String>,
        bindings: MutableMap<String, List<TypeRef>>,
    ) {
        fun bind(name: String) {
            if (actual == IrType.Any || isUnboundTypeParam(actual)) return
            bindings.getOrPut(name) { listOf(typeRefOf(actual)) }
        }
        when (pattern) {
            is TypeRef.Named -> when {
                pattern.args.isEmpty() && pattern.name in params -> bind(pattern.name)
                pattern.args.isEmpty() -> Unit
                actual is IrType.Named -> {
                    val seenAs = if (sameTypeName(pattern.name, actual.name)) actual
                    else seenAsSpec(actual, pattern.name)
                    seenAs?.args?.zip(pattern.args)?.forEach { (part, inner) -> unifyTypeArguments(inner, part, params, bindings) }
                }
                actual is IrType.Array && pattern.name == Intrinsics.ARRAY ->
                    pattern.args.firstOrNull()?.let { unifyTypeArguments(it, actual.element, params, bindings) }
                actual is IrType.Task && pattern.name == "Task" ->
                    pattern.args.firstOrNull()?.let { unifyTypeArguments(it, actual.result, params, bindings) }
                actual is IrType.Tuple && pattern.name == "Tuple" && pattern.args.size == actual.elements.size ->
                    pattern.args.zip(actual.elements).forEach { (inner, part) -> unifyTypeArguments(inner, part, params, bindings) }
                else -> Unit
            }
            is TypeRef.Array -> if (actual is IrType.Array) unifyTypeArguments(pattern.element, actual.element, params, bindings)
            is TypeRef.Nullable -> unifyTypeArguments(pattern.inner, (actual as? IrType.Nullable)?.inner ?: actual, params, bindings)
            is TypeRef.Reference -> unifyTypeArguments(pattern.inner, actual, params, bindings)
            is TypeRef.Pointer -> if (actual is IrType.Pointer) unifyTypeArguments(pattern.inner, actual.inner, params, bindings)
            is TypeRef.Tuple -> if (actual is IrType.Tuple && actual.elements.size == pattern.elements.size) {
                pattern.elements.zip(actual.elements).forEach { (inner, part) -> unifyTypeArguments(inner, part, params, bindings) }
            }
            is TypeRef.Map -> if (actual is IrType.Map) {
                unifyTypeArguments(pattern.key, actual.key, params, bindings)
                unifyTypeArguments(pattern.value, actual.value, params, bindings)
            }
            is TypeRef.Set -> if (actual is IrType.Set) unifyTypeArguments(pattern.element, actual.element, params, bindings)
            is TypeRef.Function -> if (actual is IrType.Function && actual.params.size == pattern.params.size) {
                pattern.params.zip(actual.params).forEach { (inner, part) -> unifyTypeArguments(inner, part, params, bindings) }
                unifyTypeArguments(pattern.ret, actual.ret, params, bindings)
            }
            is TypeRef.Failable -> unifyTypeArguments(pattern.ok, actual, params, bindings)
            is TypeRef.Const -> Unit
        }
    }

    /** Whether [ref] names a type parameter of [params] that [bindings] leaves unbound. */
    private fun mentionsUnbound(ref: TypeRef, params: Set<String>, bindings: Map<String, List<TypeRef>>): Boolean {
        var unbound = false
        fun visit(type: TypeRef) {
            when (type) {
                is TypeRef.Named -> {
                    if (type.args.isEmpty() && type.name in params && bindings[type.name]?.singleOrNull() == null) unbound = true
                    type.args.forEach(::visit)
                }
                is TypeRef.Array -> visit(type.element)
                is TypeRef.Nullable -> visit(type.inner)
                is TypeRef.Reference -> visit(type.inner)
                is TypeRef.Pointer -> visit(type.inner)
                is TypeRef.Tuple -> type.elements.forEach(::visit)
                is TypeRef.Map -> { visit(type.key); visit(type.value) }
                is TypeRef.Set -> visit(type.element)
                is TypeRef.Function -> { type.params.forEach(::visit); visit(type.ret); type.receivers.forEach(::visit) }
                is TypeRef.Failable -> visit(type.ok)
                is TypeRef.Const -> Unit
            }
        }
        visit(ref)
        return unbound
    }

    /** Whether [type] still names a type parameter anywhere inside it. */
    private fun namesTypeParameter(type: IrType): Boolean = when (type) {
        is IrType.Named -> isUnboundTypeParam(type) || type.args.any(::namesTypeParameter)
        is IrType.Array -> namesTypeParameter(type.element)
        is IrType.Nullable -> namesTypeParameter(type.inner)
        is IrType.Pointer -> namesTypeParameter(type.inner)
        is IrType.Tuple -> type.elements.any(::namesTypeParameter)
        is IrType.Map -> namesTypeParameter(type.key) || namesTypeParameter(type.value)
        is IrType.Set -> namesTypeParameter(type.element)
        is IrType.Function -> type.params.any(::namesTypeParameter) || namesTypeParameter(type.ret) ||
            type.receivers.any(::namesTypeParameter)
        is IrType.Task -> namesTypeParameter(type.result)
        is IrType.Variant -> type.elements.any(::namesTypeParameter)
        else -> false
    }

    /** [ref] with each type parameter [bindings] binds replaced by what it is bound to. */
    private fun substituteTypeParams(ref: TypeRef, bindings: Map<String, List<TypeRef>>): TypeRef =
        TypeFunctionEvaluator.resolve(ref, program?.typeFunctions.orEmpty(), substitutions = bindings)

    /** Whether a name as written and a name as resolved denote one declaration. */
    private fun sameTypeName(written: String, resolved: String): Boolean =
        written == resolved || table.canonicalTypeName(written) == resolved

    /** [actual] seen as the spec [spec] it implements or refines, with that spec's arguments. */
    private fun seenAsSpec(actual: IrType.Named, spec: String): IrType.Named? {
        val canonical = table.canonicalTypeName(spec)
        if (table.lookupSpec(canonical) == null) return null
        if (table.lookupSpec(actual.name) != null) return asAncestorSpec(table, actual, canonical, mutableSetOf())
        return table.allConformances()
            .filter { it.typeName == actual.name && it.contractName == canonical }
            .firstNotNullOfOrNull { conformedSpec(actual, it) }
    }

    /**
     * Resolves one operand of a subscript against the parameter the operator
     * declares for it, as a call's argument is: `bag["x"]` on a bag indexed by
     * `Int` is rejected rather than handed to the operator anyway.
     */
    private fun subscriptArgument(
        operand: Expr,
        expected: IrType?,
        owner: IrType,
        line: Int,
        role: String = "index",
    ): IrType? {
        seedExpectedValue(operand, expected)
        val actual = resolveExpr(operand) ?: return null
        if (expected == null) return actual
        if (!isCompatible(expected, adoptLiteralType(operand, actual, expected))) {
            errors.add(
                "line $line: the $role of a '${owner.shown()}' subscript must be ${expected.shown()}, got ${actual.shown()}",
            )
            return null
        }
        return actual
    }

    /**
     * Whether a value of [actual] can stand where the spec [declared] is
     * expected: it implements the spec, or is a spec that refines it - with the
     * spec's arguments the ones the value provides. An `ArrayList<Int>` is a
     * `List<Int>` and not a `List<String>`; a `MutableList<Int>` is a `List<Int>`.
     */
    private fun conformsAsSpec(declared: IrType.Named, actual: IrType.Named): Boolean {
        if (table.lookupSpec(actual.name) != null) {
            if (declared.name !in table.specAndAncestors(actual.name)) return false
            val seenAs = asAncestorSpec(table, actual, declared.name, mutableSetOf()) ?: return true
            return !typeArgumentsConflict(declared, seenAs)
        }
        val ways = table.allConformances().filter { it.typeName == actual.name && it.contractName == declared.name }
        return ways.any { way ->
            val seenAs = conformedSpec(actual, way) ?: return@any true
            !typeArgumentsConflict(declared, seenAs)
        }
    }

    /** Whether two type arguments of one generic type name the same type (see [typeArgumentsConflict]). */
    private fun typeArgumentsAgree(declared: IrType, actual: IrType): Boolean = when {
        declared == IrType.Any || actual == IrType.Any -> true
        isUnboundTypeParam(declared) || isUnboundTypeParam(actual) -> true
        typeArgumentsConflict(declared, actual) -> false
        declared is IrType.Nullable && actual is IrType.Nullable -> typeArgumentsAgree(declared.inner, actual.inner)
        declared is IrType.Array && actual is IrType.Array ->
            typeArgumentsAgree(declared.element, actual.element) &&
                (declared.size == null || actual.size == null || declared.size == actual.size)
        else -> declared == actual
    }

    /**
     * Finds the value type of two expression branches.
     *
     * A `Nothing` arm never reaches the join, so the other arm alone determines
     * the result. This is the same rule that lets Kotlin infer `T` for an
     * expression whose other branch throws. For ordinary arms we preserve the
     * compatible wider side. Unrelated ordinary arms retain Azora's existing
     * first-arm inference; changing that broader least-upper-bound policy is
     * separate from making Nothing a bottom type.
     */
    /** [type] of the branch [branch], or [other]'s when the branch is a bare literal of the same family. */
    private fun literalAdopting(branch: Expr, type: IrType, other: IrType): IrType = when {
        isUntypedDoubleLiteral(branch) && other in IrType.floatTypes -> other
        isUntypedIntLiteral(branch) && IrType.isInteger(other) && IrType.isInteger(type) -> other
        else -> type
    }

    private fun joinExpressionTypes(first: IrType, second: IrType, line: Int, construct: String): IrType? = when {
        first == IrType.Nothing -> second
        second == IrType.Nothing -> first
        first == IrType.Nullable(IrType.Nothing) -> if (second is IrType.Nullable) second else IrType.Nullable(second)
        second == IrType.Nullable(IrType.Nothing) -> if (first is IrType.Nullable) first else IrType.Nullable(first)
        isCompatible(first, second) -> first
        isCompatible(second, first) -> second
        else -> first
    }

    /** If [t] is a nullable wrapper around a numeric type, return its inner type; else [t]. */
    private fun unwrapNullableNumeric(t: IrType): IrType =
        if (t is IrType.Nullable && IrType.isNumeric(t.inner)) t.inner else t

    /** Promotes two numeric types to their common supertype (wider wins). */
    private fun promote(a: IrType, b: IrType): IrType? {
        if (a == b) return a
        if (a in IrType.floatTypes || b in IrType.floatTypes) {
            // Float promotion: Float < Double < Quad
            if (a == IrType.Quad || b == IrType.Quad) return IrType.Quad
            if (a == IrType.Double || b == IrType.Double) return IrType.Double
            return IrType.Float
        }
        // Preserve arbitrary widths; named widths are aliases, not an exhaustive set.
        val ra = (a as? IrType.Integer)?.bits ?: if (IrType.isInteger(a)) 64 else return null
        val rb = (b as? IrType.Integer)?.bits ?: if (IrType.isInteger(b)) 64 else return null
        return if (ra >= rb) a else b
    }


    /** The operand-type key an operator overload is registered under. */
    private fun operandKeyOf(type: IrType): String? = when (type) {
        is IrType.Named -> type.name
        is IrType.Pointer -> operandKeyOf(type.inner)
        is IrType.Nullable -> operandKeyOf(type.inner)
        else -> type.toString()
    }

    /**
     * True when a `op=` will be answered by the type's in-place operator.
     *
     * The operand is still resolved, because it is a real expression whatever
     * happens to the assignment; only the desugared binary operation is skipped.
     */
    private fun resolvesInPlace(compoundOp: TokenType?, desugared: Expr, targetType: IrType): Boolean {
        val op = compoundOp ?: return false
        val named = targetType as? IrType.Named ?: return false
        val binary = desugared as? Expr.Binary ?: return false
        val member = compoundAssignMemberName(op) ?: return false
        val operandType = resolveExpr(binary.right) ?: return false
        val mangled = table.lookupOperator(named.name, member, operandKeyOf(operandType), literalOperandOf(binary.right))
            ?: return false
        checkOperatorBound(member, mangled, operandType, binary.line, binary.right, named, binary.left)
        return true
    }

    /** `PLUS` → `oper+=`, and the rest of the compound-assignment family. */
    private fun compoundAssignMemberName(op: TokenType): String? = when (op) {
        TokenType.PLUS -> "oper+="
        TokenType.MINUS -> "oper-="
        TokenType.STAR -> "oper*="
        TokenType.SLASH -> "oper/="
        TokenType.PERCENT -> "oper%="
        TokenType.AMP -> "oper&="
        TokenType.PIPE -> "oper|="
        TokenType.CARET -> "oper^="
        TokenType.SHIFT_LEFT -> "oper<<="
        TokenType.SHIFT_RIGHT -> "oper>>="
        else -> null
    }

    /**
     * Whether [typeName] has said what equality means for it.
     *
     * Satisfied by a declared `oper==` (against itself or anything else), by a
     * stated `PartialEqual`/`Equal` conformance, or by being an enum - a
     * payload-free case is a name and compares as one. Everything not a pack
     * keeps the built-in comparison.
     */
    private fun comparesEqual(typeName: String): Boolean {
        if (table.lookupEnum(typeName) != null) return true
        if (table.lookupSlot(typeName) != null) return true
        // The member itself, not the conformance. An operator member of a spec
        // is optional (`SymbolCollector.isOperatorMember`), so `impl PartialEqual
        // for Vec2` with an empty body records the capability while supplying no
        // `==` - and accepting that here would put back the silent fallback this
        // rule exists to remove. Derivation generates a real member, so
        // `derive Equal for Vec2` still passes.
        if (table.lookupOperator(typeName, "oper==", null) != null) return true
        // A pack the resolver has never seen declared is not this rule's business.
        return table.lookupStruct(typeName) == null
    }

    private fun resolveBinaryType(
        op: TokenType,
        left: IrType,
        right: IrType,
        line: Int,
        operand: Expr? = null,
        /** The left operand as written: the receiver of a pack's operator. */
        receiverExpr: Expr? = null,
    ): IrType? {
        // An operator may also be declared with a primitive on the left - `2 * vec`
        // is `impl oper* for Int` taking a Vec. Such an overload must name its
        // operand, so only the operand-keyed member is consulted: nothing here can
        // shadow the built-in arithmetic of `2 * 3`.
        if (left !is IrType.Named && IrType.isNumeric(left)) {
            operOverloadName(op)?.let { operName ->
                val key = operandKeyOf(right)
                if (key != null && key != left.toString()) {
                    table.lookupMethod(left.toString(), "$operName@$key")?.let { mangled ->
                        checkOperatorBound(operName, mangled, right, line, operand)
                        return table.lookupFunction(mangled)?.returnType
                    }
                    // `2.0 * v` with the operator on `Double`: the literal on the
                    // left states no width, so it is read at the primitive that
                    // declares the operator, as the lowerer reads it.
                    literalOperandOf(receiverExpr)?.let { literal ->
                        table.lookupLiteralReceiverOperator(operName, key, literal)?.let { (_, mangled) ->
                            checkOperatorBound(operName, mangled, right, line, operand)
                            return table.lookupFunction(mangled)?.returnType
                        }
                    }
                }
            }
        }
        // Operator overloading on user types.
        if (left is IrType.Named) {
            // A declared operator wins; otherwise `<` `<=` `>` `>=` come from
            // `<=>` and `!=` from `==` (the comparison DIP, §5.4/§5.5). All the
            // rewrites answer Bool.
            when (val plan = comparisonPlan(op, left.name, operandKeyOf(right), table, literalOperandOf(operand))) {
                is ComparisonPlan.Direct -> {
                    checkOperatorBound(operOverloadName(op) ?: "operator", plan.mangled, right, line, operand, left, receiverExpr)
                    return table.lookupFunction(plan.mangled)?.returnType
                }
                is ComparisonPlan.Spaceship, is ComparisonPlan.NegatedEquals -> return IrType.Bool
                null -> Unit
            }
            // Legacy same-type named-method overloads (e.g. `func plus(ref self, …)`).
            if (left == right) {
                val methodName = operatorMethodName(op)
                if (methodName != null) {
                    val mangled = table.lookupMethod(left.name, methodName)
                    if (mangled != null) return table.lookupFunction(mangled)?.returnType
                }
                if (op == TokenType.BANG_EQUAL) {
                    val eqMangled = table.lookupMethod(left.name, "equals")
                    if (eqMangled != null) return IrType.Bool
                }
            }
        }
        // Pointer arithmetic: Pointer(T) + Int -> Pointer(T), Pointer(T) - Int -> Pointer(T),
        // Pointer(T) - Pointer(T) -> Int, Pointer(T) ==/!= Pointer(T)|null -> Bool.
        if (left is IrType.Pointer) {
            return when {
                op == TokenType.MINUS && right is IrType.Pointer -> IrType.Int // pointer distance
                op == TokenType.PLUS || op == TokenType.MINUS ->
                    if (IrType.isInteger(right)) left else { errors.add("line $line: pointer arithmetic requires Int offset, got $right"); null }
                op == TokenType.EQUAL_EQUAL || op == TokenType.BANG_EQUAL ->
                    if (right is IrType.Pointer || right == IrType.Any || right == IrType.Nullable(IrType.Nothing)) IrType.Bool else { errors.add("line $line: pointer comparison requires Pointer or null, got $right"); null }
                else -> { errors.add("line $line: unsupported pointer operation '$op'"); null }
            }
        }
        if ((left == IrType.Any || left == IrType.Nullable(IrType.Nothing)) && right is IrType.Pointer && (op == TokenType.EQUAL_EQUAL || op == TokenType.BANG_EQUAL)) {
            return IrType.Bool
        }
        if (IrType.isInteger(left) && right is IrType.Pointer && op == TokenType.PLUS) {
            return right // Int + Pointer → Pointer
        }
        // Unwrap nullable numeric operands for primitive operations so that
        // e.g. `Int? + Int` type-checks (the null-conditional operators rely on this).
        val left = unwrapNullableNumeric(left)
        val right = unwrapNullableNumeric(right)
        return when (op) {
            TokenType.PLUS -> {
                if (left == IrType.String || right == IrType.String) IrType.String
                else if (IrType.isNumeric(left) && IrType.isNumeric(right)) promote(left, right)
                else if (left == IrType.Any || right == IrType.Any) IrType.Any // erased generics
                else { errors.add("line $line: cannot apply '$op' to $left and $right"); null }
            }
            TokenType.STAR -> {
                if ((left == IrType.String && right == IrType.Int) ||
                    (left == IrType.Int && right == IrType.String)) IrType.String
                else if (IrType.isNumeric(left) && IrType.isNumeric(right)) promote(left, right)
                else if (left == IrType.Any || right == IrType.Any) IrType.Any
                else { errors.add("line $line: cannot apply '$op' to $left and $right"); null }
            }
            TokenType.MINUS, TokenType.SLASH, TokenType.PERCENT -> {
                if (IrType.isNumeric(left) && IrType.isNumeric(right)) promote(left, right)
                else if (left == IrType.Any || right == IrType.Any) IrType.Any
                else { errors.add("line $line: cannot apply '$op' to $left and $right"); null }
            }
            TokenType.EQUAL_EQUAL, TokenType.BANG_EQUAL -> {
                // Equality is allowed between identical types, against null (which
                // resolves to Any), or between a nullable type and its inner type.
                // An erased generic (e.g. `V?` from `map.get(k)`) is `Any` or
                // `Any?`; either compares against anything at runtime.
                val leftBare = if (left is IrType.Nullable) left.inner else left
                val rightBare = if (right is IrType.Nullable) right.inner else right
                val nullCompare = leftBare == IrType.Any || rightBare == IrType.Any ||
                    left == IrType.Nullable(IrType.Nothing) || right == IrType.Nullable(IrType.Nothing)
                val nullableMatch = (left is IrType.Nullable && left.inner == right) ||
                    (right is IrType.Nullable && right.inner == left)
                // A pack that never said what equal means used to compare anyway,
                // and the backends did not agree on what that meant: the
                // interpreter compared structurally and LLVM compared addresses,
                // so the same program answered differently under `az run` and
                // `az build`. It is an error now, and the message says how to fix
                // it. Everything else the branch accepts is unaffected.
                val bareNamed = leftBare as? IrType.Named
                // A tuple or an array compares part by part, each part by its
                // own `==`: a part that has none makes the whole incomparable.
                if ((left == right || nullableMatch) && !nullCompare && bareNamed == null) {
                    incomparablePart(leftBare)?.let { part ->
                        errors.add(
                            "line $line: cannot compare two '${leftBare.shown()}' values - its part '$part' does not " +
                                "implement PartialEqual; add 'derive Equal for $part', or declare " +
                                "'oper== $part&.(rhs: $part&): Bool'",
                        )
                        return null
                    }
                }
                if (left == right && bareNamed != null && !nullCompare && !comparesEqual(bareNamed.name)) {
                    errors.add(
                        "line $line: cannot compare two '${bareNamed.name}' values - " +
                            "${bareNamed.name} does not implement PartialEqual; add " +
                            "'derive Equal for ${bareNamed.name}' to compare it field by field, " +
                            "or declare 'oper== ${bareNamed.name}&.(rhs: ${bareNamed.name}&): Bool'",
                    )
                    return null
                }
                if (left == right || nullCompare || nullableMatch) {
                    IrType.Bool
                } else {
                    errors.add("line $line: cannot compare $left and $right")
                    null
                }
            }
            TokenType.LESS, TokenType.LESS_EQUAL, TokenType.GREATER, TokenType.GREATER_EQUAL -> {
                // Any (e.g. an erased generic T) compares at runtime. The
                // built-ins std declares `Order` - numbers, `Char`, `Bool`
                // (`false < true`) and `String` (by code point) - compare.
                val anyInvolved = left == IrType.Any || right == IrType.Any
                val ordered = IrType.isNumeric(left) || left == IrType.Char || left == IrType.Bool || left == IrType.String
                if (!anyInvolved && (left != right || !ordered)) {
                    errors.add("line $line: cannot compare $left and $right with '$op'")
                    null
                } else IrType.Bool
            }
            // `a <=> b` on a built-in: the integers, `Char`, `Bool` and `String`
            // are totally ordered and answer `Compare`; the floating-point types
            // are not - a NaN relates to nothing - and answer `PartialCompare`.
            // Which one comes back is the whole totality claim, so it is decided
            // here rather than left to the operand types to agree on.
            TokenType.SPACESHIP -> {
                val comparable = left == right &&
                    (IrType.isNumeric(left) || left == IrType.Char ||
                        left == IrType.Bool || left == IrType.String)
                when {
                    left == IrType.Any || right == IrType.Any -> IrType.Named("PartialCompare")
                    !comparable -> {
                        errors.add("line $line: cannot compare $left and $right with '<=>'")
                        null
                    }
                    left in IrType.floatTypes -> IrType.Named("PartialCompare")
                    else -> IrType.Named("Compare")
                }
            }
            TokenType.AND_AND, TokenType.OR_OR -> {
                if (left != IrType.Bool || right != IrType.Bool) {
                    errors.add("line $line: '$op' requires Bool operands, got $left and $right")
                    null
                } else IrType.Bool
            }
            TokenType.AMP, TokenType.PIPE, TokenType.CARET, TokenType.SHIFT_LEFT, TokenType.SHIFT_RIGHT -> {
                if (!IrType.isInteger(left) || !IrType.isInteger(right)) {
                    errors.add("line $line: '$op' requires integer operands, got $left and $right")
                    null
                } else left
            }
            else -> { errors.add("line $line: unknown binary op $op"); null }
        }
    }

    /**
     * The type an expression takes on when it is an untyped numeric literal.
     *
     * `0` is written the same whether it means an `Int`, a `UInt` or a `Double`, so a
     * literal in a position that wants a numeric type is that type - `var x: Double = 0`
     * and `x == 0` both read naturally. Only literals are adopted this way: a typed
     * `Int` value still needs an explicit `as`, so the conversion stays where it can
     * be seen in the source.
     */
    private fun resolveArrayLiteral(expr: Expr.ArrayLiteral): IrType? {
        val expected = expr.contextualType?.let { tryResolveType(it, expr.line) }
        val target = expected as? IrType.Array
        if (expected != null && expected != IrType.Any && !isUnboundTypeParam(expected) && target == null) {
            return resolveFactoryLiteral(expr, expected)
        }
        // An element type nobody has bound - a type parameter, erased to `Any` -
        // says nothing about the elements, so they say what it is.
        var element = target?.element?.takeUnless { it == IrType.Any || isUnboundTypeParam(it) }
        if (element == null && expr.elements.isEmpty() && target != null) return target
        if (element == null && expr.elements.isEmpty()) {
            errors.add("line ${expr.line}: cannot infer element type of empty sequence literal; provide Array<T> or another collection context")
            return null
        }
        for (value in expr.elements) {
            element?.let { seedExpectedValue(value, it) }
            val own = resolveExpr(value) ?: return null
            if (element == null) {
                // Inner literal lengths describe values, not distinct element types.
                element = if (own is IrType.Array) own.copy(size = null) else own
            }
            val adopted = adoptLiteralType(value, own, element!!)
            if (!literalElementCompatible(element!!, adopted)) {
                errors.add("line ${value.line}: collection element must have type ${element.shown()}, got ${own.shown()}")
                return null
            }
            val integer = element as? IrType.Integer
            val literal = untypedIntLiteral(value)
            if (integer != null && literal != null && !integerLiteralFits(literal, integer)) {
                errors.add("line ${value.line}: collection element $literal does not fit $integer")
                return null
            }
        }
        val resolved = IrType.Array(element!!, expr.elements.size.toLong())
        expr.contextualType = typeRefOf(resolved)
        return resolved
    }

    private fun integerLiteralFits(value: Long, type: IrType.Integer): Boolean {
        if (type.bits >= 64) return type.signed || value >= 0
        return if (type.signed) value in -(1L shl (type.bits - 1)) until (1L shl (type.bits - 1))
        else value >= 0 && value < (1L shl type.bits)
    }

    /** Literal lowering currently converts numeric constants, not boxed/spec values. */
    /**
     * `[…]` whose target is not array storage: the target type's variadic
     * constructor builds it, and every element becomes one of its arguments.
     */
    private fun resolveFactoryLiteral(expr: Expr.ArrayLiteral, target: IrType): IrType? {
        val named = target as? IrType.Named
        val factory = named?.let { table.lookupTypeStatic(it.name, BRACKET_CONSTRUCTOR) }
        if (named == null || factory == null) {
            errors.add(
                "line ${expr.line}: type '$target' has no variadic constructor for a '[…]' literal; " +
                    "declare 'ctor .(...elements: T)' in its impl (a spec: 'ctor .(...elements: T): Self { … }') " +
                    "or construct it explicitly",
            )
            return null
        }
        if (!factoryConstraintHolds(named, factory, expr.line)) return null
        val (element, built) = literalFactoryTypes(table, named, factory)
        if (!isCompatible(target, built)) {
            errors.add("line ${expr.line}: the variadic constructor of '$target' builds $built, not $target")
            return null
        }
        for (value in expr.elements) {
            seedExpectedValue(value, element)
            val own = resolveExpr(value) ?: return null
            if (!isCompatible(element, adoptLiteralType(value, own, element))) {
                errors.add("line ${value.line}: an element of a '$target' literal must have type ${element.shown()}, got ${own.shown()}")
                return null
            }
        }
        expr.literalFactory = factory.name
        return target
    }

    /**
     * `[key: value, …]` whose target is not map storage: the target type's
     * associative factory builds it from one `(key, value)` entry per pair.
     */
    /**
     * `LinkedHashMap<K, V>` as this program names it - hidden behind its
     * module's identity when the program never imported it - or null when the
     * standard library is not loaded or defines no factory for it.
     */
    private fun standardMapTarget(key: IrType, value: IrType): IrType.Named? {
        val name = table.allStructNames()
            .firstOrNull { it == STANDARD_MAP || it.endsWith("__$STANDARD_MAP") }
            ?: return null
        val factory = table.lookupTypeStatic(name, BRACKET_CONSTRUCTOR) ?: return null
        if (!takesEntries(factory)) return null
        return IrType.Named(name, listOf(key, value))
    }

    /** A bracket constructor takes `[k: v, …]` when its declared element is a pair. */
    private fun takesEntries(factory: FunctionSymbol): Boolean {
        val declared = factory.paramTypeRefs.firstOrNull()?.let { (it as? TypeRef.Array)?.element ?: it }
        return declared is TypeRef.Tuple && declared.elements.size == 2
    }

    private fun resolveEntriesFactoryLiteral(expr: Expr.MapLit, target: IrType): IrType? {
        val named = target as? IrType.Named
        val factory = named?.let { table.lookupTypeStatic(it.name, BRACKET_CONSTRUCTOR) }?.takeIf(::takesEntries)
        if (named == null || factory == null) {
            errors.add(
                "line ${expr.line}: type '$target' has no variadic constructor for a '[k: v]' literal; " +
                    "declare 'ctor .(...entries: (K, V))' in its impl (a spec: 'ctor .(...entries: (K, V)): Self { … }') " +
                    "or construct it explicitly",
            )
            return null
        }
        if (!factoryConstraintHolds(named, factory, expr.line)) return null
        val (entry, built) = literalFactoryTypes(table, named, factory)
        val (keyType, valueType) = (entry as IrType.Tuple).elements
        if (!isCompatible(target, built)) {
            errors.add("line ${expr.line}: the variadic constructor of '$target' builds $built, not $target")
            return null
        }
        for ((key, value) in expr.entries) {
            seedExpectedValue(key, keyType)
            val ownKey = resolveExpr(key) ?: return null
            if (!isCompatible(keyType, adoptLiteralType(key, ownKey, keyType))) {
                errors.add("line ${key.line}: a key of a '$target' literal must have type ${keyType.shown()}, got ${ownKey.shown()}")
                return null
            }
            seedExpectedValue(value, valueType)
            val ownValue = resolveExpr(value) ?: return null
            if (!isCompatible(valueType, adoptLiteralType(value, ownValue, valueType))) {
                errors.add("line ${value.line}: a value of a '$target' literal must have type ${valueType.shown()}, got ${ownValue.shown()}")
                return null
            }
        }
        expr.literalFactory = factory.name
        return target
    }

    /**
     * A generic callee's `where` clause, decided for the type arguments this
     * call binds: `code(2.5)` against `where T: Hash` is rejected because
     * `Double` is not `Hash`. A call whose arguments are still generic, or a
     * clause the evaluator cannot decide, is accepted - the enclosing code's
     * own bounds answer for it.
     */
    private fun checkCallConstraints(
        expr: Expr.Call,
        func: FunctionSymbol,
        bindings: Map<String, List<TypeRef>>,
        variadicParam: String?,
        argTypes: List<IrType>,
        spreadSizes: Map<Int, Long?>,
    ) {
        val clause = func.whereClause ?: return
        val decided = mutableMapOf<String, ConstraintEvaluator.Binding>()
        for (param in func.typeParams) {
            if (param == variadicParam) {
                var size: Long? = 0
                val elements = mutableListOf<ConstraintEvaluator.Binding?>()
                for (index in (func.params.size - 1).coerceAtLeast(0) until argTypes.size) {
                    val count = if (index in spreadSizes) spreadSizes[index] else 1L
                    size = if (size == null || count == null || count < 0 || size > Long.MAX_VALUE - count) null
                        else size + count
                    if (count == 0L) continue
                    // A runtime spread might be empty: its nonconforming type
                    // alone cannot disprove the universal element-wise bound.
                    elements.add(if (count == null) null else concreteConstraintBinding(typeRefOf(argTypes[index])))
                }
                decided[param] = ConstraintEvaluator.Binding.Pack(size, elements)
                continue
            }
            val ref = bindings[param]?.singleOrNull() ?: continue
            decided[param] = concreteConstraintBinding(ref) ?: continue
        }
        val outcome = ConstraintEvaluator.evaluate(clause, decided, table)
        if (outcome is ConstraintEvaluator.Outcome.Violated) {
            errors.add("line ${expr.line}: '${expr.callee}' does not satisfy its 'where' clause here: ${outcome.reason}")
        }
    }

    /**
     * A generic member's `where` clause for the type arguments a call binds. A
     * parameter no argument binds, or one bound to a type parameter of the
     * calling code, is left to that code's own bounds.
     */
    private fun checkMemberConstraints(
        name: String,
        typeParams: List<String>,
        whereClause: Expr?,
        bindings: Map<String, List<TypeRef>>,
        line: Int,
    ) {
        val clause = whereClause ?: return
        val decided = mutableMapOf<String, ConstraintEvaluator.Binding>()
        for (param in typeParams) {
            val ref = bindings[param]?.singleOrNull() ?: continue
            decided[param] = concreteConstraintBinding(ref) ?: continue
        }
        val outcome = ConstraintEvaluator.evaluate(clause, decided, table)
        if (outcome is ConstraintEvaluator.Outcome.Violated) {
            errors.add("line $line: '$name' does not satisfy its 'where' clause here: ${outcome.reason}")
        }
    }

    /** An argument as a bound sees it: the parameter type it fills, the expression, and its resolved type. */
    private data class PassedArgument(val parameter: TypeRef, val argument: Expr, val type: IrType?)

    /**
     * Generic code handing [callee]'s bounded type parameter a value of one of
     * its own type parameters, or of a type built from them. The resolver
     * erases a type parameter to `Any`, so which one it is comes from the
     * arguments' declared types ([declaredRefOf]); the code has to declare the
     * bound itself, as a written `Box<U>` does (`BoundChecker`).
     *
     * A bounded parameter that only an erased value fills, and no declared
     * type tells, is refused: the bound could not be decided at all. The four
     * witness specs are left to lowering, which decides them with what it
     * knows of the lowered arguments and says the same.
     */
    private fun checkPassedOn(
        callee: String,
        typeParams: List<String>,
        clause: Expr?,
        arguments: List<PassedArgument>,
        decided: Set<String>,
        line: Int,
        /** Whether the use can write the type arguments (`twice<U>(x)`); a member call cannot. */
        writable: Boolean,
    ) {
        if (clause == null || typeParams.isEmpty()) return
        // What each of the callee's parameters is here, where a declaration
        // tells: `Conv<T>` asked of it reads `T` as the caller's type.
        val passedRefs = typeParams.mapNotNull { param ->
            arguments.firstNotNullOfOrNull { passed ->
                declaredRefOf(passed.argument)?.let { bindRef(passed.parameter, it, param) }
            }?.let { ref -> unborrowed(ref)?.let { param to it } }
        }.toMap()
        for (param in typeParams) {
            if (param in decided) continue
            val required = Bounds.required(clause, param)
            if (required.isEmpty()) continue
            val ref = passedRefs[param]
            val bare = (unborrowed(ref) as? TypeRef.Named)?.takeIf { it.args.isEmpty() && it.name in currentFuncTypeParams }
            when {
                bare != null -> {
                    val has = currentTypeParamBounds[bare.name].orEmpty()
                    for (bound in required) {
                        // A bound whose arguments name a parameter nothing here
                        // tells is asked of its spec alone.
                        val spec = Bounds.withDefaults(Bounds.substituted(bound, passedRefs), bare.name, table)
                            .let { if (it.args.any { arg -> mentionsAny(arg, typeParams.toSet() - passedRefs.keys) }) Bounds.Bound(it.spec) else it }
                        if (Bounds.includes(has, spec, table)) continue
                        val shown = Bounds.shown(spec)
                        errors.add(
                            "line $line: '$param' of '$callee' must be $shown, and '${bare.name}' is not declared to be; " +
                                "add 'where ${bare.name}: $shown'",
                        )
                    }
                }
                ref != null -> {
                    val binding = ConstraintEvaluator.bindingOf(ref) ?: continue
                    val outcome = ConstraintEvaluator.evaluate(clause, mapOf(param to binding), table, assumedTypeParams())
                    if (outcome is ConstraintEvaluator.Outcome.Violated) {
                        errors.add("line $line: '$callee' does not satisfy its 'where' clause here: ${outcome.reason}")
                    }
                }
                required.all { isWitnessSpec(it.spec) } -> {}
                arguments.any { it.type.isErased() && bindsBare(it.parameter, param) } -> errors.add(
                    "line $line: cannot tell which type '$param' of '$callee' is here, so its bound " +
                        "'$param: ${required.joinToString(", ") { Bounds.shown(it) }}' cannot be checked; " +
                        if (writable) "write it, as in '$callee<…>(…)'" else "give the argument a declared type, as in 'fin value: Type = …'",
                )
            }
        }
    }

    /** Whether [ref] names one of [names] as a type. */
    private fun mentionsAny(ref: TypeRef, names: Set<String>): Boolean = when (ref) {
        is TypeRef.Named -> (ref.args.isEmpty() && ref.name in names) || ref.args.any { mentionsAny(it, names) }
        is TypeRef.Reference -> mentionsAny(ref.inner, names)
        is TypeRef.Nullable -> mentionsAny(ref.inner, names)
        is TypeRef.Pointer -> mentionsAny(ref.inner, names)
        is TypeRef.Array -> mentionsAny(ref.element, names)
        is TypeRef.Tuple -> ref.elements.any { mentionsAny(it, names) }
        is TypeRef.Function -> ref.params.any { mentionsAny(it, names) } || mentionsAny(ref.ret, names)
        else -> false
    }

    private fun isWitnessSpec(spec: String): Boolean =
        Bounds.shown(spec) in setOf(
            Witnesses.HASH, Witnesses.EQUAL, Witnesses.ORDER, Witnesses.CLONE, Witnesses.PARTIAL_ORDER, Witnesses.DISPLAY,
            Witnesses.STEP,
        )

    private fun IrType?.isErased(): Boolean = this == IrType.Any || this == IrType.Nullable(IrType.Any)

    /** Whether the parameter type [pattern] is [param] itself, borrowed or optional. */
    private fun bindsBare(pattern: TypeRef, param: String): Boolean = when (val bare = unborrowed(pattern)) {
        is TypeRef.Named -> bare.args.isEmpty() && bare.name == param
        is TypeRef.Nullable -> bindsBare(bare.inner, param)
        else -> false
    }

    private fun unborrowed(ref: TypeRef?): TypeRef? = if (ref is TypeRef.Reference) unborrowed(ref.inner) else ref

    /**
     * The type [expr]'s value was declared with, where the resolved type
     * erased it: a binding's, a field's (through its owner's arguments), a
     * call's that returns one of the type arguments it wrote. Null when no
     * declaration says.
     */
    private fun declaredRefOf(expr: Expr): TypeRef? = when (expr) {
        is Expr.Identifier -> table.lookupVariable(expr.name)?.declaredRef
        is Expr.Grouping -> declaredRefOf(expr.expr)
        // `take x`, `lend x`, `x.&`: still `x`'s value, of `x`'s type.
        is Expr.Isolated -> declaredRefOf(expr.value)
        is Expr.Member -> fieldRefOf(expr.target, expr.name)
        // `xs[i]` where `xs: Array<U>` holds a `U`.
        is Expr.Index -> when (val array = unborrowed(declaredRefOf(expr.target))) {
            is TypeRef.Array -> array.element
            is TypeRef.Named -> array.args.firstOrNull()?.takeIf { array.name == Intrinsics.ARRAY }
            else -> null
        }
        is Expr.MethodCall -> if (expr.name == "clone" && expr.args.isEmpty()) declaredRefOf(expr.target)
            else memberReturnRef(expr.target, expr.name, expr.args)
        is Expr.Call -> returnedRefOf(expr)
            // `f(x)` through a value declared `(U&) -> U`.
            ?: (unborrowed(table.lookupVariable(expr.callee)?.declaredRef) as? TypeRef.Function)?.ret
        // Both branches declared alike: the expression is of that type.
        is Expr.IfExpr -> declaredRefOf(expr.thenExpr)?.takeIf { it == declaredRefOf(expr.elseExpr) }
        // `pair.0` where `pair: (U, Int)`.
        is Expr.TupleAccess -> (unborrowed(declaredRefOf(expr.target)) as? TypeRef.Tuple)?.elements?.getOrNull(expr.index)
        // `maybe ?? fallback` where `maybe: U?` and `fallback: U`.
        is Expr.NullCoalesce -> declaredRefOf(expr.right)?.takeIf { right ->
            val left = unborrowed(declaredRefOf(expr.left))
            left != null && ((left as? TypeRef.Nullable)?.inner ?: left) == right
        }
        else -> null
    }

    private fun fieldRefOf(target: Expr, field: String): TypeRef? {
        val declared = unborrowed(declaredRefOf(target))
        // `pair.0` reads a tuple's element by position.
        if (declared is TypeRef.Tuple) return field.toIntOrNull()?.let { declared.elements.getOrNull(it) }
        val owner = declared as? TypeRef.Named ?: return null
        val struct = table.lookupStruct(owner.name)
        // Not a field: a property, read as `list.first`.
        val ref = struct?.fields?.firstOrNull { it.name == field }?.typeRef
            ?: return memberReturnRef(target, field, emptyList())
        if (owner.args.size != struct.typeParams.size) return ref.takeIf { struct.typeParams.isEmpty() }
        return substituteTypeParams(ref, struct.typeParams.zip(owner.args).associate { (param, arg) -> param to listOf(arg) })
    }

    /** A member's declared signature, in terms of its owner's and its own type parameters. */
    private class MemberSignature(
        val returned: TypeRef,
        val ownerParams: List<String>,
        val memberParams: List<String>,
        /** The parameters a call writes arguments for, in order. */
        val params: List<TypeRef>,
    )

    /**
     * What `target.name(args)` (or the property `target.name`) returns, by its
     * declaration: the owner's type arguments put in place, and a member's own
     * returned type parameter told by its arguments' declared types.
     */
    private fun memberReturnRef(target: Expr, name: String, args: List<Expr>): TypeRef? {
        val owner = unborrowed(declaredRefOf(target)) as? TypeRef.Named ?: return null
        val signature = table.lookupMethod(owner.name, name)?.let(table::lookupFunction)?.let { func ->
            func.returnTypeRef?.let { returned ->
                MemberSignature(
                    returned, table.lookupStruct(owner.name)?.typeParams.orEmpty(), func.typeParams,
                    func.paramTypeRefs.drop(1 + func.contextualParams),
                )
            }
        } ?: table.lookupSpecMethod(owner.name, name)?.takeIf { it.owner == owner.name }?.let { sig ->
            sig.returnTypeRef?.let { returned ->
                MemberSignature(returned, table.lookupSpec(owner.name)?.typeParams.orEmpty(), sig.typeParams, sig.paramTypeRefs)
            }
        } ?: return null
        if (owner.args.size != signature.ownerParams.size) return null
        val returned = substituteTypeParams(
            signature.returned,
            signature.ownerParams.zip(owner.args).associate { (param, arg) -> param to listOf(arg) },
        )
        val own = (unborrowed(returned) as? TypeRef.Named)?.takeIf { it.args.isEmpty() && it.name in signature.memberParams }
        if (own != null) {
            if (args.any { it is Expr.NamedArg || it is Expr.Spread }) return null
            return signature.params.zip(args).firstNotNullOfOrNull { (pattern, argument) ->
                declaredRefOf(argument)?.let { bindRef(pattern, it, own.name) }
            }
        }
        return returned.takeUnless { mentionsAny(it, signature.memberParams) }
    }

    private fun mentionsAny(ref: TypeRef, names: List<String>): Boolean = when (ref) {
        is TypeRef.Named -> (ref.args.isEmpty() && ref.name in names) || ref.args.any { mentionsAny(it, names) }
        is TypeRef.Reference -> mentionsAny(ref.inner, names)
        is TypeRef.Nullable -> mentionsAny(ref.inner, names)
        is TypeRef.Pointer -> mentionsAny(ref.inner, names)
        is TypeRef.Array -> mentionsAny(ref.element, names)
        is TypeRef.Tuple -> ref.elements.any { mentionsAny(it, names) }
        is TypeRef.Failable -> mentionsAny(ref.ok, names)
        is TypeRef.Function -> ref.params.any { mentionsAny(it, names) } || mentionsAny(ref.ret, names)
        else -> false
    }

    /**
     * What a generic call returns when it returns a value of one of its type
     * parameters: the type argument written (`get<U>(…)`), or the one its
     * arguments' declared types bind (`ident(x)` with `x: U`).
     */
    private fun returnedRefOf(call: Expr.Call): TypeRef? {
        if (call.receiver != null) return null
        val func = table.lookupFunction(call.callee) ?: return null
        val returned = unborrowed(func.returnTypeRef) as? TypeRef.Named ?: return null
        val index = func.typeParams.indexOf(returned.name)
        if (returned.args.isNotEmpty() || index < 0) return null
        call.typeArgs.getOrNull(index)?.takeUnless { it.isHole }?.let { return it }
        if (call.args.any { it is Expr.NamedArg || it is Expr.Spread }) return null
        return func.paramTypeRefs.zip(call.args).firstNotNullOfOrNull { (pattern, argument) ->
            declaredRefOf(argument)?.let { bindRef(pattern, it, returned.name) }
        }
    }

    /** What [param] stands for when a value declared [actual] fills a parameter declared [pattern]. */
    private fun bindRef(pattern: TypeRef, actual: TypeRef, param: String): TypeRef? {
        val p = unborrowed(pattern) ?: return null
        val a = unborrowed(actual) ?: return null
        return when (p) {
            is TypeRef.Named -> when {
                p.args.isEmpty() && p.name == param -> a
                p.name == Intrinsics.ARRAY && a is TypeRef.Array && p.args.isNotEmpty() -> bindRef(p.args[0], a.element, param)
                a is TypeRef.Named && sameTypeName(p.name, a.name) && a.args.size == p.args.size ->
                    p.args.zip(a.args).firstNotNullOfOrNull { (inner, part) -> bindRef(inner, part, param) }
                else -> null
            }
            is TypeRef.Nullable -> bindRef(p.inner, (a as? TypeRef.Nullable)?.inner ?: a, param)
            is TypeRef.Array -> when (a) {
                is TypeRef.Array -> bindRef(p.element, a.element, param)
                is TypeRef.Named -> a.args.firstOrNull()?.takeIf { a.name == Intrinsics.ARRAY }?.let { bindRef(p.element, it, param) }
                else -> null
            }
            is TypeRef.Tuple -> (a as? TypeRef.Tuple)?.takeIf { it.elements.size == p.elements.size }
                ?.let { tuple -> p.elements.zip(tuple.elements).firstNotNullOfOrNull { (inner, part) -> bindRef(inner, part, param) } }
            else -> null
        }
    }

    private fun resolveSpreadArray(expr: Expr.Spread): IrType.Array? {
        val source = resolveExpr(expr.array) ?: return null
        if (source is IrType.Array) return source
        errors.add("line ${expr.line}: spread requires an array, got $source")
        return null
    }

    /** A mutable array's type size can outlive a resize, so it is not its live count. */
    private fun knownSpreadSize(source: Expr, type: IrType.Array): Long? = when (source) {
        is Expr.Grouping -> knownSpreadSize(source.expr, type)
        is Expr.Identifier -> table.lookupVariable(source.name)?.let { variable ->
            stableArraySizes.firstOrNull { it.first === variable }?.second
        }
        is Expr.ArrayLiteral -> source.elements.size.toLong()
        is Expr.Call -> {
            // A signature alone is not proof: a resized array can retain N in
            // Array<T, N>. Qualify a fresh literal result without earlier
            // control flow; more complex producers remain undecided.
            val body = declaredFunction(source.callee)?.body
            val literal = (body?.lastOrNull() as? Stmt.Return)?.value as? Expr.ArrayLiteral
            literal?.elements?.size?.toLong()?.takeIf { body.dropLast(1).all { it is Stmt.ExprStmt } }
        }
        else -> null // Mutable fields, casts and other aliases need cardinality tracking.
    }

    private fun rememberArraySize(variable: VariableSymbol, initializer: Expr, type: IrType.Array) {
        if (variable.mutable || variable.valueMutable || variable.hasStorageEffects) return
        knownSpreadSize(initializer, type)?.let { stableArraySizes.add(variable to it) }
    }

    private fun concreteConstraintBinding(ref: TypeRef): ConstraintEvaluator.Binding? {
        val named = ref as? TypeRef.Named
        if (named != null && (named.name == "Any" || named.name in currentFuncTypeParams)) return null
        return ConstraintEvaluator.bindingOf(ref)
    }

    /**
     * A factory's `where` clause decided for the target's type arguments. A
     * clause, or an argument, the evaluator cannot decide is accepted - a
     * literal inside a generic still names its own parameters.
     */
    private fun factoryConstraintHolds(target: IrType.Named, factory: FunctionSymbol, line: Int): Boolean {
        val clause = factory.whereClause ?: return true
        val bindings = mutableMapOf<String, ConstraintEvaluator.Binding>()
        for ((index, param) in factory.typeParams.withIndex()) {
            val binding = target.constArgs.getOrNull(index)?.let { ConstraintEvaluator.Binding.Const(it) }
                ?: target.args.getOrNull(index)?.takeUnless { it == IrType.Any }
                    ?.let { ConstraintEvaluator.bindingOf(typeRefOf(it)) }
                ?: return true
            bindings[param] = binding
        }
        val outcome = ConstraintEvaluator.evaluate(clause, bindings, table)
        if (outcome is ConstraintEvaluator.Outcome.Violated) {
            errors.add("line $line: a '$target' literal does not satisfy its constructor's 'where' clause: ${outcome.reason}")
            return false
        }
        return true
    }

    /**
     * A constructor's `where` clause for the pack [owner] a construction builds:
     * the pack's type parameters take the construction's type arguments. One not
     * written (still to be inferred) leaves the clause to the code that names it.
     */
    private fun constructorConstraintHolds(owner: IrType.Named, clause: Expr, line: Int): Boolean {
        val params = table.lookupStruct(owner.name)?.typeParams ?: return true
        val bindings = mutableMapOf<String, ConstraintEvaluator.Binding>()
        for ((index, param) in params.withIndex()) {
            val argument = owner.args.getOrNull(index)?.takeUnless { it == IrType.Any } ?: return true
            // Still generic in the enclosing code's own parameters: its bounds answer.
            if (argument is IrType.Named && argument.name in currentFuncTypeParams) return true
            bindings[param] = ConstraintEvaluator.bindingOf(typeRefOf(argument)) ?: return true
        }
        val outcome = ConstraintEvaluator.evaluate(clause, bindings, table)
        if (outcome is ConstraintEvaluator.Outcome.Violated) {
            errors.add("line $line: '${owner.shown()}' does not satisfy its constructor's 'where' clause: ${outcome.reason}")
            return false
        }
        return true
    }

    private fun literalElementCompatible(expected: IrType, actual: IrType): Boolean =
        expected == actual || actual == IrType.Nothing ||
            (expected is IrType.Array && actual is IrType.Array &&
                (expected.size == null || expected.size == actual.size) &&
                literalElementCompatible(expected.element, actual.element))

    private fun adoptLiteralType(expr: Expr, own: IrType, wanted: IrType): IrType {
        checkIntegerLiteral(expr, wanted)
        // `1.0` is written the same whether it means a `Double` or a `Float`, so an
        // unsuffixed real literal takes the floating-point type asked for.
        if (own in IrType.floatTypes && wanted in IrType.floatTypes && isUntypedDoubleLiteral(expr)) return wanted
        // So does arithmetic on real literals alone.
        if (own in IrType.floatTypes && wanted in IrType.floatTypes && isRealLiteralArithmetic(expr)) return wanted
        if (!IrType.isInteger(own) || !IrType.isNumeric(wanted)) return own
        // Arithmetic on literals alone takes an integer width the same way. Not
        // a float's: `7 / 2` is integer division, whatever it lands in.
        if (isLiteralArithmetic(expr)) return if (IrType.isInteger(wanted)) wanted else own
        if (!isUntypedIntLiteral(expr)) return own
        // `4` is an `IntLiteral` until something says which width to read it
        // at. A declared type, a parameter, a cast or a named width all say so;
        // where nothing does, it is an `Int`, which is what `add(4, 5)` means
        // by `add<Int, Int>`.
        return wanted
    }

    private fun checkIntegerLiteral(expr: Expr, type: IrType) {
        val integer = type as? IrType.Integer ?: return
        if (isLiteralArithmetic(expr)) return literalLeaves(expr).forEach { checkIntegerLiteral(it, type) }
        val text = integerLiteralText(expr) ?: return
        val negative = text.startsWith("-")
        val magnitude = text.removePrefix("-").trimStart('0').ifEmpty { "0" }
        // Compare decimal digits, not the truncated Long carried beside a
        // wide literal. This also checks the full ULong/Cent/UCent ranges.
        var power = "1"
        repeat(integer.bits - if (integer.signed) 1 else 0) {
            var carry = 0
            power = power.reversed().map { c ->
                val doubled = c.digitToInt() * 2 + carry
                carry = doubled / 10
                ('0'.code + doubled % 10).toChar()
            }.joinToString("").let { if (carry == 0) it else it + carry }.reversed()
        }
        val upperExclusive = if (integer.signed && negative) {
            // Negative signed values also include -2^(width-1).
            magnitude.length < power.length || magnitude.length == power.length && magnitude <= power
        } else magnitude.length < power.length || magnitude.length == power.length && magnitude < power
        if ((!integer.signed && negative && magnitude != "0") || !upperExclusive) {
            val message = "line ${expr.line}: integer literal $text does not fit $integer"
            if (message !in errors) errors.add(message)
        }
    }

    private fun integerLiteralText(expr: Expr): String? = when (expr) {
        is Expr.IntLiteral -> expr.magnitude ?: expr.text ?: expr.value.toString()
        is Expr.Grouping -> integerLiteralText(expr.expr)
        is Expr.Unary -> when (expr.op) {
            TokenType.MINUS -> integerLiteralText(expr.operand)?.let { if (it.startsWith("-")) it.drop(1) else "-$it" }
            TokenType.PLUS -> integerLiteralText(expr.operand)
            else -> null
        }
        else -> null
    }

    /**
     * True for a real literal.
     *
     * Every one is untyped: a literal states no width and is read at whatever
     * the place it lands in says.
     */
    private fun isUntypedDoubleLiteral(expr: Expr): Boolean = when (expr) {
        is Expr.DoubleLiteral -> true
        is Expr.Grouping -> isUntypedDoubleLiteral(expr.expr)
        // A conditional whose every answer is a literal is a literal too: none
        // of its branches states a width, so the place it lands in does.
        is Expr.IfExpr -> isUntypedDoubleLiteral(expr.thenExpr) && isUntypedDoubleLiteral(expr.elseExpr)
        is Expr.Unary ->
            expr.op in setOf(TokenType.MINUS, TokenType.PLUS) && isUntypedDoubleLiteral(expr.operand)
        else -> false
    }

    /**
     * The value of an integer literal, or null.
     *
     * Every integer literal is untyped: the width comes from where it lands.
     */
    /** Whether [expr] is an integer literal, or a conditional choosing between them. */
    private fun isUntypedIntLiteral(expr: Expr): Boolean = when (expr) {
        is Expr.IfExpr -> isUntypedIntLiteral(expr.thenExpr) && isUntypedIntLiteral(expr.elseExpr)
        is Expr.Grouping -> isUntypedIntLiteral(expr.expr)
        else -> untypedIntLiteral(expr) != null
    }

    private fun untypedIntLiteral(expr: Expr): Long? = when (expr) {
        is Expr.IntLiteral -> expr.value
        is Expr.Grouping -> untypedIntLiteral(expr.expr)
        is Expr.Unary -> when (expr.op) {
            TokenType.MINUS -> untypedIntLiteral(expr.operand)?.let { -it }
            TokenType.PLUS -> untypedIntLiteral(expr.operand)
            else -> null
        }
        else -> null
    }

    /**
     * Whether [expr] is arithmetic on integer literals alone:
     * `4_611_686_018_427_387_904 * 8`, `(1 << 100) - 1`, `-(2 + 3)`.
     *
     * Nothing in it states a width, so it is read as a lone literal is: at the
     * integer type of the place it lands in, every literal in it included.
     */
    private fun isLiteralArithmetic(expr: Expr): Boolean = when (expr) {
        is Expr.Grouping -> isLiteralArithmetic(expr.expr)
        is Expr.Binary -> expr.op in LITERAL_ARITHMETIC && isLiteralOperand(expr.left) && isLiteralOperand(expr.right)
        is Expr.Unary -> (expr.op == TokenType.MINUS || expr.op == TokenType.PLUS) && isLiteralArithmetic(expr.operand)
        else -> false
    }

    /** A lone integer literal, or arithmetic on literals alone. */
    private fun isLiteralOperand(expr: Expr): Boolean = untypedIntLiteral(expr) != null || isLiteralArithmetic(expr)

    /**
     * Whether [expr] is arithmetic on real literals: `0.5 * 3`,
     * `(if a then 1.0 else 0.0) - (if b then 1.0 else 0.0)`. It is read at the
     * floating-point type of the place it lands in, as a lone real literal is.
     * An integer literal may stand beside a real one; integer arithmetic inside
     * may not, since `(7 / 2) * 1.0` divides integers.
     */
    private fun isRealLiteralArithmetic(expr: Expr): Boolean = when (expr) {
        is Expr.Grouping -> isRealLiteralArithmetic(expr.expr)
        is Expr.Binary -> expr.op in REAL_ARITHMETIC && isRealOperand(expr.left) && isRealOperand(expr.right) &&
            (untypedIntLiteral(expr.left) == null || untypedIntLiteral(expr.right) == null)
        is Expr.Unary -> (expr.op == TokenType.MINUS || expr.op == TokenType.PLUS) && isRealLiteralArithmetic(expr.operand)
        else -> false
    }

    private fun isRealOperand(expr: Expr): Boolean =
        isUntypedDoubleLiteral(expr) || untypedIntLiteral(expr) != null || isRealLiteralArithmetic(expr)

    /** Any literal, or arithmetic on literals alone: what takes its type from where it lands. */
    private fun isLiteralValue(expr: Expr): Boolean = isLiteralOperand(expr) || isRealOperand(expr)

    /** The literals literal arithmetic is built from; a lone literal is its own. */
    private fun literalLeaves(expr: Expr): List<Expr> = when {
        untypedIntLiteral(expr) != null -> listOf(expr)
        expr is Expr.Grouping -> literalLeaves(expr.expr)
        expr is Expr.Unary -> literalLeaves(expr.operand)
        expr is Expr.Binary -> literalLeaves(expr.left) + literalLeaves(expr.right)
        else -> emptyList()
    }

    /** Records [width] as what literal arithmetic [expr] is read at, before it is resolved. */
    private fun seedLiteralWidth(expr: Expr, width: IrType) {
        val integer = IrType.isInteger(width) && isLiteralArithmetic(expr)
        if (!integer && !(width in IrType.floatTypes && isRealLiteralArithmetic(expr))) return
        when (expr) {
            is Expr.Grouping -> seedLiteralWidth(expr.expr, width)
            is Expr.Unary -> seedLiteralWidth(expr.operand, width)
            else -> literalWidths[LiteralSite(expr)] = width
        }
    }

    /**
     * The variable a write ultimately lands on, if the target is rooted in one.
     *
     * `p.pos.x = 1` and `xs[0] = 1` both write through `p` / `xs`, so a write is
     * checked against the binding at the root of the access chain. An expression
     * with no such root (a call result, a literal) yields null and is left alone.
     */
    private fun writeRoot(target: Expr): VariableSymbol? = when (target) {
        is Expr.Identifier -> table.lookupVariable(target.name)
        // A borrow points at its operand, so a write through one lands there.
        is Expr.Isolated if target.op.isBorrow -> writeRoot(target.value)
        is Expr.Member -> writeRoot(target.target)
        is Expr.SafeMember -> writeRoot(target.target)
        is Expr.Index -> writeRoot(target.target)
        is Expr.Grouping -> writeRoot(target.expr)
        else -> null
    }

    /** Validate both storage locations without desugaring ownership into assignments. */
    private fun resolveExchange(stmt: Stmt.Exchange) {
        fun root(expr: Expr): String? = when (expr) {
            is Expr.Identifier -> expr.name
            is Expr.Member -> root(expr.target)
            is Expr.Index -> root(expr.target)
            else -> null
        }
        // Calls can invalidate an earlier resolved address by resizing/rebinding
        // its owner. Admit them only once location loans span header evaluation.
        fun stable(expr: Expr): Boolean = when (expr) {
            is Expr.Identifier -> table.lookupVariable(expr.name)?.hasStorageEffects != true
            is Expr.IntLiteral -> true
            is Expr.Grouping -> stable(expr.expr)
            // A named-type operator is a call too, even without call syntax.
            // Same-type integer operators lower directly to built-in IR.
            is Expr.Binary -> stable(expr.left) && stable(expr.right) &&
                resolveExpr(expr.left).let { IrType.isInteger(it) && it == resolveExpr(expr.right) }
            is Expr.Unary -> stable(expr.operand) && IrType.isInteger(resolveExpr(expr.operand))
            is Expr.IncDec -> expr.target is Expr.Identifier && stable(expr.target)
            is Expr.Index -> stable(expr.target) && stable(expr.index) && resolveExpr(expr.target) is IrType.Array
            is Expr.Member -> stable(expr.target) && (resolveExpr(expr.target) as? IrType.Named)
                ?.let { table.lookupStruct(it.name)?.field(expr.name) } != null
            else -> false
        }
        fun location(expr: Expr): IrType? {
            if (!stable(expr)) {
                errors.add("line ${stmt.line}: exchange requires stable variable, field, or array-element locations; calls, lazy/reactive storage, and raw dereferences need location-loan support")
                return null
            }
            val type = resolveExpr(expr) ?: return null
            val owner = root(expr)
            if (owner != null) {
                checkBorrowConflict(owner, exclusive = true, stmt.line)
                if (owner in sharedBorrowedNames || activeBorrows[owner]?.exclusive == false) {
                    errors.add("line ${stmt.line}: cannot exchange through shared borrow '$owner'")
                }
            }
            when (expr) {
                is Expr.Identifier -> {
                    if (table.lookupVariable(expr.name)?.mutable != true) {
                        errors.add("line ${stmt.line}: exchange requires mutable binding '${expr.name}'")
                    }
                    if (expr.name in borrowedNames || expr.name in activeBorrows) {
                        errors.add("line ${stmt.line}: exchanging a borrowed binding requires address-preserving borrow lowering")
                    }
                }
                is Expr.Member -> {
                    checkValueMutable(expr.target, stmt.line, "exchange a field")
                    val base = resolveExpr(expr.target)
                    val field = (base as? IrType.Named)?.let { table.lookupStruct(it.name)?.field(expr.name) }
                    if (field == null || !field.mutable || table.lookupStruct((base as? IrType.Named)?.name ?: "")?.isUnion == true) {
                        errors.add("line ${stmt.line}: exchange requires a mutable stored pack field '${expr.name}'")
                    }
                }
                is Expr.Index -> {
                    checkValueMutable(expr.target, stmt.line, "exchange an array element")
                    if (resolveExpr(expr.target) !is IrType.Array) {
                        errors.add("line ${stmt.line}: exchange indexing requires built-in array storage; accessor calls and raw pointers are not exchange locations")
                    }
                }
                else -> errors.add("line ${stmt.line}: invalid exchange location")
            }
            return type
        }
        val left = location(stmt.left)
        val right = location(stmt.right)
        if (left != null && right != null && left != right) {
            errors.add("line ${stmt.line}: exchange locations must have the same type, got $left and $right")
        }
        // An owner and one of its projections cannot both participate.
        fun path(expr: Expr): List<String>? = when (expr) {
            is Expr.Identifier -> listOf(expr.name)
            is Expr.Member -> path(expr.target)?.plus(".${expr.name}")
            is Expr.Index -> path(expr.target)?.plus("[]")
            else -> null
        }
        val a = path(stmt.left)
        val c = path(stmt.right)
        if (a != null && c != null && a.size != c.size &&
            a.take(minOf(a.size, c.size)) == c.take(minOf(a.size, c.size))) {
            errors.add("line ${stmt.line}: exchange locations partially overlap an owner and its projection")
        }
    }

    /**
     * Rejects a write through a binding whose *value* is immutable (`val`/`fin`).
     * Reassigning the name is checked separately where the assignment is resolved.
     */
    /**
     * A write to a `for` loop's own binding. Every backend binds it afresh on
     * each iteration, so `i += 2` or `index++` never stepped the loop: it was
     * accepted and did nothing, which is how the standard library's merge
     * passes came to visit every index.
     */
    private fun loopVariableWrite(name: String, line: Int): String =
        "line $line: '$name' is the loop's variable, bound afresh on every iteration - " +
            "writing it would not change what the loop visits; step a 'while' loop by hand, " +
            "or copy it into a 'var'"

    private fun checkValueMutable(target: Expr, line: Int, what: String): Boolean {
        val rootName = pathRoot(target)?.name
        if (rootName != null) checkCapture(rootName, line)
        readonlyPointerOnWritePath(target)?.let { pointer ->
            errors.add("line $line: cannot write through '$pointer' - use a mutable '^' pointer")
            return false
        }
        // A write that lands behind a pointer changes the memory pointed at, not
        // the value holding the pointer; the pointer's own type decides it.
        if (writesThroughPointer(target)) return true
        val root = writeRoot(target) ?: return true
        sharedBorrowOf(root)?.let { reason ->
            errors.add("line $line: cannot $what through '${root.name}' - $reason")
            return false
        }
        // A narrowed read of a pack or an array is the pointer the optional
        // holds, so a write through it reaches the optional's value; any other
        // narrowed read is a copy, and a write to it would be lost.
        if (narrowed[root.name] === root) {
            val inner = (root.type as IrType.Nullable).inner
            val heldByPointer = (inner is IrType.Named && table.lookupStruct(inner.name)?.isBridge == false) || inner is IrType.Array
            if (!heldByPointer) {
                errors.add(
                    "line $line: cannot $what through '${root.name}' - it reads as '${inner.shown()}' here because " +
                        "a test proved it non-null, and that reading is a copy; write through it where it is " +
                        "still '${root.type.shown()}'",
                )
                return false
            }
        }
        if (root.valueMutable) return true
        errors.add(
            "line $line: cannot $what through '${root.name}' - its value is immutable; " +
                "declare it 'var' (or 'let' to fix only the name)",
        )
        return false
    }

    /**
     * Why a write through [root] would change a value it only shares, or null.
     *
     * A shared borrow is a promise to whoever lent the value that it will look
     * the same afterwards, which holds only if nothing changes it through any
     * path the borrow reaches.
     */
    private fun sharedBorrowOf(root: VariableSymbol): String? {
        val fix = if (root.receiver) {
            "declare the member with a '!.' receiver to change it"
        } else {
            "borrow it exclusively ('!') to change it"
        }
        val what = if (root.receiver) "a shared receiver ('${root.name}&')" else "a shared borrow"
        return when {
            root.sharedBorrow -> "'${root.name}' is $what, which may not be changed; $fix"
            activeBorrows[root.name]?.exclusive == false ->
                "'${root.name}' is a shared borrow of '${activeBorrows.getValue(root.name).owner}', which may not be changed"
            else -> null
        }
    }

    /** A readonly pointer crossed on the way to a mutated value. */
    private fun readonlyPointerOnWritePath(target: Expr): IrType.Pointer? {
        val owner = when (target) {
            is Expr.Deref -> target.target
            is Expr.Member -> target.target
            is Expr.Index -> target.target
            is Expr.Grouping -> return readonlyPointerOnWritePath(target.expr)
            else -> return null
        }
        val pointer = pathType(owner) as? IrType.Pointer
        return pointer?.takeIf { !it.mutable } ?: readonlyPointerOnWritePath(owner)
    }

    /** Whether a write to [target] lands in memory a pointer on its path points at. */
    private fun writesThroughPointer(target: Expr): Boolean = when (target) {
        is Expr.Index -> pathType(target.target) is IrType.Pointer || writesThroughPointer(target.target)
        is Expr.Member -> pathType(target.target) is IrType.Pointer || writesThroughPointer(target.target)
        is Expr.Grouping -> writesThroughPointer(target.expr)
        else -> false
    }

    /** The declared type of a binding, field or element path, read without resolving anything. */
    private fun pathType(expr: Expr): IrType? = when (expr) {
        is Expr.Identifier -> table.lookupVariable(expr.name)?.type
        is Expr.Member -> (pathType(expr.target) as? IrType.Named)
            ?.let { table.lookupStruct(it.name)?.field(expr.name)?.type }
        is Expr.Index -> when (val owner = pathType(expr.target)) {
            is IrType.Array -> owner.element
            is IrType.Pointer -> owner.inner
            else -> null
        }
        is Expr.Grouping -> pathType(expr.expr)
        is Expr.Deref -> (pathType(expr.target) as? IrType.Pointer)?.inner
        else -> null
    }

    /**
     * Rejects touching a union outside an `unsafe` block.
     *
     * Reading a union member the program did not last write reinterprets bytes,
     * and nothing in the type records which member is live - so no check can
     * establish that a read is meaningful. `unsafe` is where the author takes
     * that on, which is why both the declaration and every use ask for it.
     */
    private fun requireUnsafeForUnion(name: String, line: Int) {
        if (unsafeContext) return
        errors.add(
            "line $line: union '$name' can only be used inside an 'unsafe { … }' block - " +
                "reading a member the program did not last write reinterprets its bytes",
        )
    }

    /**
     * `Value(i: 42)` - a union is built by naming exactly one of its members.
     *
     * Only one member can be live at a time, so initializing more than one would
     * be a contradiction and initializing none would leave the storage
     * undefined. Naming the member also says which one the author means to be
     * live, which is the only record of that anywhere.
     */
    private fun resolveUnionCtor(expr: Expr.Call, union: StructType): IrType? {
        val result = IrType.Named(expr.callee)
        if (expr.args.size != 1) {
            errors.add(
                "line ${expr.line}: union '${expr.callee}' is built from exactly one member, " +
                    "e.g. '${expr.callee}(${union.fields.first().name}: …)' - got ${expr.args.size} arguments",
            )
            return result
        }
        val argument = expr.args[0]
        val member = when (argument) {
            is Expr.NamedArg -> union.fields.firstOrNull { it.name == argument.name } ?: run {
                errors.add("line ${expr.line}: union '${expr.callee}' has no member '${argument.name}'")
                return result
            }
            // A single positional argument initializes the first member, matching
            // how C initializes a union from a bare initializer.
            else -> union.fields.first()
        }
        val value = (argument as? Expr.NamedArg)?.value ?: argument
        val valueType = resolveExpr(value) ?: return result
        if (!isCompatible(member.type, adoptLiteralType(value, valueType, member.type))) {
            errors.add(
                "line ${expr.line}: member '${member.name}' of union '${expr.callee}': " +
                    "expected ${member.type.shown()}, got ${valueType.shown()}",
            )
        }
        return result
    }

    /**
     * A borrow that is still live: which binding it points at, and how.
     *
     * @property owner the binding borrowed from
     * @property exclusive true for `x.!`, false for `x.&`
     * @property line where the borrow was created, for diagnostics
     */
    private data class ActiveBorrow(val owner: String, val exclusive: Boolean, val line: Int)

    /**
     * Borrows held by a *binding*, keyed by the binding's name.
     *
     * Only a borrow bound to a name (`let m: User! = user.!`) outlives the
     * expression it appears in; one passed straight to a call
     * (`rename(user.!)`) ends when the call returns, so it is checked against
     * what is already live and then dropped. That is the whole of the borrow's
     * "active lifetime" the model asks about, without a region analysis the rest
     * of the pass has no use for.
     */
    private val activeBorrows = mutableMapOf<String, ActiveBorrow>()

    /** Borrows created while resolving the current expression, dropped after it. */
    private var pendingBorrows = mutableListOf<ActiveBorrow>()

    /**
     * Every borrow live right now - bound ones plus those in this expression.
     *
     * A bound borrow ends when its holder does, so one whose holder is no longer
     * in scope is dropped here rather than at every `popScope`.
     */
    private fun liveBorrowsOf(owner: String): List<ActiveBorrow> {
        activeBorrows.keys.filter { table.lookupVariable(it) == null }.forEach(activeBorrows::remove)
        return activeBorrows.values.filter { it.owner == owner } +
            pendingBorrows.filter { it.owner == owner }
    }

    /**
     * Checks a new borrow of [owner] against the ones already live.
     *
     * A mutable borrow must be exclusive for its lifetime, so it conflicts with
     * every other borrow; shared borrows coexist freely and only conflict with a
     * mutable one.
     */
    private fun checkBorrowConflict(owner: String, exclusive: Boolean, line: Int) {
        val conflict = liveBorrowsOf(owner).firstOrNull { exclusive || it.exclusive } ?: return
        val existing = if (conflict.exclusive) "a mutable borrow" else "a shared borrow"
        val attempted = if (exclusive) "mutably" else "immutably"
        errors.add(
            "line $line: cannot borrow '$owner' $attempted - $existing of it is still active " +
                "from line ${conflict.line}; a mutable borrow must be exclusive for its lifetime",
        )
    }

    /**
     * Rejects using the owner itself while a mutable borrow of it is live.
     *
     * The borrow is exclusive, so for as long as it lasts it is the only way to
     * reach the value - reading through the owner would be a second path to it.
     */
    private fun checkNotMutablyBorrowed(name: String, line: Int) {
        val exclusive = liveBorrowsOf(name).firstOrNull { it.exclusive } ?: return
        errors.add(
            "line $line: cannot use '$name' while a mutable borrow of it is active " +
                "from line ${exclusive.line}; the borrow is exclusive for its lifetime",
        )
    }

    /**
     * Bindings whose value has been given away by `take`, and where.
     *
     * Tracking is per-function and flows in statement order. A branch is checked
     * with its own copy, and the moves it makes are *not* merged back: a value
     * taken on only one path is still taken on that path, but reporting it
     * afterwards would blame code that may never run. That keeps the check
     * sound for the straight-line case, which is where `take` is actually
     * written, without inventing a phi-merge the rest of the pass has no use for.
     */
    private val movedBindings = mutableMapOf<String, Int>()

    /**
     * Checks a conditionally executed body without letting its moves escape.
     *
     * A `take` on one path really does move the value on that path, so the body
     * is checked with the moves it makes; but blaming the code *after* the
     * branch would fault a program for something that may never run. Moves made
     * before the branch still apply inside it.
     */
    private fun inBranch(body: () -> Unit): Map<String, Int> {
        val before = movedBindings.toMap()
        body()
        val made = movedBindings.filterKeys { it !in before }
        movedBindings.clear()
        movedBindings.putAll(before)
        return made
    }

    /**
     * Checks a loop body, where every move happens again on the next iteration.
     *
     * A binding the loop did not declare is moved once and read again on the
     * second pass, which is a use-after-move the branch rule would let through:
     * one iteration looks exactly like one conditional path.
     */
    private fun inLoop(body: () -> Unit) {
        val enclosing = table.enclosingVariableNames()
        for ((name, line) in inBranch(body)) {
            if (name !in enclosing) continue
            errors.add(
                "line $line: '$name' is moved inside a loop, so the next iteration would use a value that is " +
                    "gone; move it after the loop, or create an independent value with '$name.clone()'",
            )
        }
    }

    /** Records that [target]'s value was taken at [line], if it names a binding. */
    /**
     * Reports handing ownership to a parameter that only borrows.
     *
     * `look(take h)` where `look` takes `H&` costs the caller the value and buys
     * the callee nothing - it wanted to look. Left unchecked the move is still
     * recorded, so the failure surfaces at the next innocent use of `h` rather
     * than here.
     */
    private fun checkNotGivenToBorrow(arg: Expr, index: Int, func: FunctionSymbol, callee: String, line: Int) {
        val op = (arg as? Expr.Isolated)?.op?.takeIf { it == OwnershipOp.TAKE || it == OwnershipOp.LEND } ?: return
        val name = func.paramNames.getOrNull(index) ?: (index + 1).toString()
        val sigil = if (index in func.exclusiveParams) "!" else "&"
        val operand = (arg.value as? Expr.Identifier)?.name
        val fix = operand?.let { "'$it.$sigil'" } ?: "it with '.$sigil'"
        errors.add(
            "line $line: cannot ${op.spelling} ${operand?.let { "'$it'" } ?: "a value"} to parameter '$name' " +
                "of '$callee' - the parameter borrows, so it never takes ownership and the value would be " +
                "given away for nothing; write $fix to borrow it for the call",
        )
    }

    /** Whether an argument was written `lend x`. */
    private fun isLend(arg: Expr): Boolean =
        arg is Expr.Isolated && arg.op == OwnershipOp.LEND

    /**
     * Pairs `lend` at the call with `return` at the declaration.
     *
     * The two are one contract seen from its two ends, so neither reads
     * correctly alone: a `lend` the callee never gives back is a move written
     * as a loan, and a `return` parameter fed by anything else never got
     * ownership to return.
     */
    private fun checkLend(arg: Expr, index: Int, func: FunctionSymbol, callee: String, line: Int) {
        val name = func.paramNames.getOrNull(index) ?: (index + 1).toString()
        val returns = index in func.returnedParams
        if (isLend(arg) && !returns) {
            errors.add(
                "line $line: cannot lend to parameter '$name' of '$callee' - it does not give ownership back; " +
                    "declare it '$name: return …' to lend to it, or write 'take' to give the value away",
            )
        } else if (returns && !isLend(arg)) {
            errors.add(
                "line $line: parameter '$name' of '$callee' gives ownership back, so its argument is lent; " +
                    "write 'lend' before it",
            )
        }
    }

    private fun recordMove(target: Expr, line: Int) {
        val name = movableRootName(target) ?: return
        movedBindings[name] = line
    }

    /** The binding a `take` moves out of, or null when the operand owns nothing named. */
    /**
     * The dotted path a `take` moves out of - `a.db`, `self.buffer` - or null
     * when the operand is not a field of a named binding.
     *
     * A field is moved independently of the value holding it, so it needs a name
     * of its own: `take a.db` spends `a.db` and leaves the rest of `a` alone.
     */
    private fun movablePath(target: Expr): String? = when (target) {
        is Expr.Identifier -> target.name.takeIf { table.lookupVariable(it) != null }
        is Expr.Member -> movablePath(target.target)?.let { "$it.${target.name}" }
        is Expr.Grouping -> movablePath(target.expr)
        else -> null
    }

    /** The binding at the root of a field path, for reporting who owns it. */
    private fun pathRoot(target: Expr): Expr.Identifier? = when (target) {
        is Expr.Identifier -> target
        is Expr.Member -> pathRoot(target.target)
        is Expr.Grouping -> pathRoot(target.expr)
        else -> null
    }

    /**
     * Reports moving a field out through something that only borrows its owner.
     *
     * Taking a field away changes the value it belonged to, so it asks the same
     * access a write does. A shared borrow does not grant that, and an owner
     * that is itself only borrowed never had the field to give.
     */
    private fun checkFieldMoveAccess(target: Expr, op: OwnershipOp, line: Int) {
        if (target !is Expr.Member) return
        val root = pathRoot(target) ?: return
        val owner = root.name
        val reason = when {
            owner in sharedBorrowedNames -> "'$owner' is a shared borrow, which may not be changed"
            owner in borrowedNames -> null
            activeBorrows[owner]?.exclusive == false -> "'$owner' is a shared borrow of " +
                "'${activeBorrows.getValue(owner).owner}', which may not be changed"
            else -> null
        } ?: return
        errors.add(
            "line $line: cannot ${op.spelling} '${movablePath(target)}' - $reason; " +
                "take an exclusive borrow of '$owner' to move a field out of it",
        )
    }

    private fun movableRootName(target: Expr): String? = when (target) {
        is Expr.Identifier -> target.name.takeIf { table.lookupVariable(it) != null }
        // `take self.database` moves the field, not the owner; the owner stays
        // usable, so nothing is recorded against it (see the ownership model's
        // "moving out of fields" - the field's own state is left to a later pass).
        is Expr.Grouping -> movableRootName(target.expr)
        else -> null
    }

    /**
     * Reports a read of a binding whose value was taken.
     *
     * Reassigning re-establishes a value, which is why `var`/`val` may be used
     * again after a move and `let`/`fin` may not - the difference falls out of
     * the binding keyword rather than being a separate rule.
     */
    /**
     * Checks one capture against the mode it wrote.
     *
     * Each mode asks something different of the value (§4.2): a copy needs
     * `Copy`, a clone needs `Clone`, and a move needs nothing but takes the
     * binding with it - so `take` records the move and the existing
     * use-after-take machinery reports the rest. A borrow asks nothing.
     */
    /** True when [name] resolves to a binding the innermost open lambda owns. */
    private fun isBoundInsideCurrentLambda(name: String): Boolean {
        val frame = lambdaFrames.lastOrNull() ?: return false
        if (name in frame.inferred) return true
        val index = table.variableScopeIndex(name) ?: return false
        return index >= frame.floor
    }

    /**
     * A closure that escapes must own everything it captures (§4.6).
     *
     * A borrow may not outlive its owner, so a closure that outlives the scope it
     * was made in cannot hold one - which is the same rule as "a borrow may not
     * survive a suspension", and offers the same three fixes.
     */
    private fun checkCaptureMode(capture: Capture, type: IrType) {
        when (capture.mode) {
            CaptureMode.SHARED, CaptureMode.MUTABLE -> {}
            CaptureMode.MOVE -> movedBindings[capture.source] = capture.line
            CaptureMode.COPY -> {
                // Only meaningful once the capability lattice is in scope - see
                // checkByValueTransfer for why.
                if (!table.conformsTo("Int", "Copy")) return
                val name = conformanceName(type) ?: return
                if (currentFuncTypeParams.contains(name)) return
                if (table.conformsTo(name, "Copy")) return
                val fixes = buildList {
                    add("'[${capture.source}.&]'")
                    if (table.conformsTo(name, "Clone")) add("'[${capture.source}.clone()]'")
                    add("'[take ${capture.source}]'")
                }
                errors.add(
                    "line ${capture.line}: '${capture.source}' cannot be captured by copy - " +
                        "'$name' is not Copy; write one of ${fixes.joinToString(", ")}",
                )
            }
            CaptureMode.CLONE -> {
                if (!table.conformsTo("Int", "Copy")) return
                val name = cloneConformanceName(type) ?: return
                if (currentFuncTypeParams.contains(name)) return
                if (table.conformsTo(name, "Clone")) return
                errors.add(
                    "line ${capture.line}: '${capture.source}' cannot be captured by clone - " +
                        "'$name' is not Clone; write '[${capture.source}.&]' to reference it, " +
                        "or '[take ${capture.source}]' to move it",
                )
            }
        }
    }

    private fun checkNotMoved(name: String, line: Int) {
        val movedAt = movedBindings[name] ?: return
        // `[take s] { … s … }` - inside the closure, `s` is the closure's own
        // binding, not the one the move emptied. Only the outer name is stale.
        if (isBoundInsideCurrentLambda(name)) return
        errors.add(
            "line $line: use of taken value '$name' - its ownership transferred at line $movedAt; " +
                "use '$name.clone()' instead when both owners need a value",
        )
    }

    /**
     * How [value] is written when it names a place someone owns: a binding,
     * one of its fields or one of its elements. Null for anything else - a
     * temporary (a literal, a construction, a call result) has no other owner,
     * so passing it transfers nothing anyone could observe.
     */
    private fun ownedPlaceSpelling(value: Expr): String? = when (value) {
        is Expr.Identifier -> value.name.takeIf { table.lookupVariable(it) != null }
        // A member the target's pack does not store is a computed property:
        // each read makes a new value, which is a temporary, not a place.
        is Expr.Member -> if (isComputedMember(value)) null else ownedPlaceSpelling(value.target)?.let { "$it.${value.name}" }
        is Expr.Index -> ownedPlaceSpelling(value.target)?.let { "$it[…]" }
        is Expr.Grouping -> ownedPlaceSpelling(value.expr)
        else -> null
    }

    /**
     * The declared type of the place [value] names, read from bindings and
     * pack fields only; null where that takes more than a lookup.
     */
    private fun storedPlaceType(value: Expr): IrType? = when (value) {
        is Expr.Identifier -> table.lookupVariable(value.name)?.type
        is Expr.Member -> (storedPlaceType(value.target) as? IrType.Named)
            ?.let { table.lookupStruct(it.name) }
            ?.fields?.firstOrNull { it.name == value.name }?.type
        is Expr.Index -> (storedPlaceType(value.target) as? IrType.Array)?.element
        is Expr.Grouping -> storedPlaceType(value.expr)
        else -> null
    }

    /**
     * True when [member] reads a computed property: its target is a known pack
     * that stores no field of that name, or a spec, which stores nothing.
     */
    private fun isComputedMember(member: Expr.Member): Boolean {
        val target = storedPlaceType(member.target) as? IrType.Named ?: return false
        val pack = table.lookupStruct(target.name) ?: return table.lookupSpec(target.name) != null
        return pack.fields.none { it.name == member.name }
    }

    /**
     * [value] as it is borrowed: the place as written, an index included -
     * `h.items[i].&` rather than [ownedPlaceSpelling]'s `h.items[…]`, which
     * names the place but is no expression.
     */
    private fun borrowSpelling(value: Expr): String = when (value) {
        is Expr.Identifier -> value.name
        is Expr.Member -> "${borrowSpelling(value.target)}.${value.name}"
        is Expr.Index -> "${borrowSpelling(value.target)}[${(value.index as? Expr.Identifier)?.name ?: (value.index as? Expr.IntLiteral)?.value?.toString() ?: "…"}]"
        is Expr.Grouping -> borrowSpelling(value.expr)
        else -> "…"
    }

    /** Locals declared with a borrow type (`var x: T& = …`), by identity: assigning one re-points it. */
    private val borrowBindings = mutableListOf<VariableSymbol>()

    /** True when [spelling]'s root binding is itself a borrow, which can give nothing away. */
    private fun rootIsBorrowed(spelling: String): Boolean {
        val root = spelling.substringBefore('.').substringBefore('[')
        val variable = table.lookupVariable(root) ?: return false
        return root in borrowedNames || variable.sharedBorrow
    }

    /**
     * Rejects handing a non-`Copy` value that a place owns to something that
     * takes it by value (OWNERSHIP_BORROWING_DIP §8, §10, §11).
     *
     * Passing by value transfers ownership: the receiver owns what it gets and
     * destroys it. A `Copy` type duplicates implicitly, so the caller keeps its
     * value. Anything else has to be written: `take` to transfer, `.clone()`
     * for a second independent value - or the receiver declares `T&` and only
     * borrows it.
     *
     * Packs need the capability lattice to answer "is it `Copy`"; arrays, sets
     * and maps never are. A temporary is not a place, so it is never reported.
     * A type parameter of the enclosing function is left alone: it may be
     * instantiated with a `Copy` type. (OWNERSHIP_BORROWING_DIP §20 says it
     * should be `Copy` only when declared so; enforcing that waits on std's
     * ownership sweep, roadmap §1.1, R-8 and R-11.)
     */
    private fun checkByValueTransfer(
        arg: Expr,
        argType: IrType,
        line: Int,
        construction: Boolean = false,
        /** The storage an assignment writes, for `h.items = xs`; null for an argument. */
        storeInto: String? = null,
        /** The binding a declaration initialises, for `fin v = h.items` (D-7); null otherwise. */
        bindTo: String? = null,
    ) {
        val aggregate = argType is IrType.Array || argType is IrType.Set || argType is IrType.Map
        val pack = (argType as? IrType.Named)?.let { table.lookupStruct(it.name) }
        val stores = construction || storeInto != null || bindTo != null
        // Only meaningful once the capability lattice is actually in scope. A
        // program that declares its own bare `Copy` - or never imports
        // `std.traits` - has no conformances to judge against, and rejecting
        // every by-value argument on that basis would be nonsense.
        if (!aggregate && !table.conformsTo("Int", "Copy") && !(stores && pack != null && !pack.isBridge)) return
        val value = when (arg) {
            is Expr.NamedArg -> arg.value
            is Expr.Grouping -> arg.expr
            else -> arg
        }
        val spelling = ownedPlaceSpelling(value) ?: return
        val shown: String
        val clonable: Boolean
        if (aggregate) {
            shown = argType.shown()
            clonable = table.isClonable(argType)
        } else {
            val typeName = conformanceName(argType) ?: return
            if (currentFuncTypeParams.contains(typeName)) return
            if (table.conformsTo(typeName, "Copy")) return
            shown = typeName
            clonable = table.conformsTo(typeName, "Clone")
        }
        // Every owned value can be given away, so `take` is an answer unless the
        // place is itself only a borrow; an independent copy is one when the
        // type can produce it.
        val fixes = buildList {
            if (!rootIsBorrowed(spelling)) add("transfer ownership with 'take $spelling'")
            if (clonable) add("create an independent value with '$spelling.clone()'")
            if (bindTo != null) add("borrow it with '${borrowSpelling(value)}.&'")
            else if (!construction && storeInto == null) add("declare the parameter '$shown&' to borrow it")
        }
        val action = when {
            bindTo != null -> "cannot initialise '$bindTo' from '$spelling'"
            storeInto != null -> "cannot store '$spelling' in '$storeInto'"
            construction && aggregate -> "cannot store '$spelling' in a constructed value"
            else -> "cannot pass '$spelling' by ownership"
        }
        errors.add("line $line: $action - '$shown' is not Copy; ${fixes.joinToString(", or ")}")
    }

    /**
     * `x.clone()` where the compiler supplies the member.
     *
     * Returns null when this is not that call - the receiver is not `Clone`,
     * or the type writes its own `clone`, in which case the ordinary method
     * lookup takes it from here. Reporting a missing `Clone` is left to that
     * path too, so the diagnostic stays the usual "no method" one.
     */
    private fun resolveDefaultClone(expr: Expr.MethodCall): IrType? {
        val receiver = resolveExpr(expr.target) ?: return null
        val name = cloneConformanceName(receiver) ?: return null
        if (table.lookupMethod(name, "clone") != null) return null
        // An aggregate builtin is clonable by what it holds; see isClonable.
        if (!table.conformsTo(name, "Clone") && (receiver is IrType.Named || !table.isClonable(receiver))) return null
        return receiver
    }


    /**
     * The name a conformance is registered under for [type].
     *
     * A pack is a `Named`; a primitive lowers to its own IrType, whose spelling
     * is the name `impl Clone for Int` used.
     */
    private fun conformanceName(type: IrType): String? = when (type) {
        is IrType.Named -> type.name
        IrType.Int, IrType.UInt, IrType.Long, IrType.ULong, IrType.Byte, IrType.UByte,
        IrType.Short, IrType.UShort, IrType.Float, IrType.Double, IrType.Quad,
        IrType.String, IrType.Char, IrType.Bool, IrType.Unit -> type.toString()
        else -> null
    }

    /**
     * The name a `Clone` conformance is registered under for [type].
     *
     * Wider than [conformanceName]: the aggregate builtins have no nominal
     * declaration, but a conformance can still be written against their type
     * constructor - `impl Clone for Array` lives in `std.container.array`.
     * Element types are erased on purpose; the conformance is on the container.
     *
     * This is deliberately separate from [conformanceName], which also feeds
     * the `Copy` and ownership checks. Naming the aggregates there would make
     * passing an array by value an error everywhere.
     */
    /**
     * The return type of a member declared in an `impl` on an aggregate builtin.
     *
     * `impl<T, N: Int> Array<T, N> { prop isEmpty … }` registers under the type
     * constructor, so a receiver of `IrType.Array` finds it by that name. This is
     * what lets the aggregates declare their members in the standard library
     * instead of the compiler hardcoding them.
     */
    /** True when the aggregate declares [name] as a property rather than a method. */
    private fun declaredAggregateProperty(type: IrType, name: String): Boolean {
        if (type is IrType.Named) return false
        val owner = cloneConformanceName(type) ?: return false
        val mangled = table.lookupMethod(owner, name) ?: return false
        return table.lookupFunction(mangled)?.memberCallStyle == MemberCallStyle.PROPERTY
    }

    /** True when the aggregate's declaration marks [name] `unsafe`. */
    private fun aggregateFieldIsUnsafe(type: IrType, name: String): Boolean {
        val owner = cloneConformanceName(type) ?: return false
        return table.lookupStruct(owner)?.field(name)?.isUnsafe == true
    }

    private fun declaredAggregateMember(type: IrType, name: String): IrType? {
        // A type-scoped constant answers for every value of the type, so it is
        // reachable from a receiver of any shape - `Array` inside its own `impl`
        // is a Named receiver, and `self.size` must find it there too.
        if (type is IrType.Named) return table.lookupTypeStatic(type.name, name)?.returnType
        val owner = (type as? IrType.Tuple)?.let(::tupleMemberOwner) ?: cloneConformanceName(type) ?: return null
        // A field the declaration carries (`fin size: Int` on the Array pack) is a
        // member as much as an `impl` prop is; the receiver just happens to lower
        // to a builtin type rather than a Named one.
        table.lookupStruct(owner)?.field(name)?.let { return it.type }
        // A receiver-free constant declared on the type - `impl Array { bridge fin size }` -
        // answers for every value of it, so a value reaches it too. The member is
        // scope-mangled with the type that owns it, so the scope is asked for.
        table.lookupTypeStatic(owner, name)?.let { return it.returnType }
        val mangled = table.lookupMethod(owner, name) ?: return null
        return table.lookupFunction(mangled)?.returnType
    }

    /**
     * Why a value of [type] cannot be shown, or null when it can.
     *
     * One rule for `"${value}"` and `println(value)` alike: a primitive, a string,
     * an enum and the compiler's own aggregates show themselves, the aggregates
     * by showing what they hold; a pack shows what its `Display` writes, and one
     * with none is refused rather than having its private layout printed.
     */
    private fun undisplayable(type: IrType?): String? = when (type) {
        // A range is written out as its bounds are, like an array's elements.
        is IrType.Named if type.name.substringAfterLast("__") == Intrinsics.RANGE && type.args.size == 1 ->
            undisplayable(type.args[0])
        is IrType.Named -> {
            val struct = table.lookupStruct(type.name)
            if (struct != null && !struct.isBridge && !table.conformsTo(type.name, "Display")) {
                val name = sourcePackTypeName(type.name)
                "a '$name' - $name does not implement Display; add " +
                    "'impl Display for $name { func &.display(formatter: Formatter!) { … } }'"
            } else {
                null
            }
        }
        is IrType.Array -> undisplayable(type.element)
        is IrType.Tuple -> type.elements.firstNotNullOfOrNull(::undisplayable)
        // A function value has no text: each backend would show its own
        // representation (an object, an address, a table index).
        is IrType.Function -> "a function value - a function has no text; call it and show what it returns"
        else -> null
    }

    /**
     * Why [expr] - of a type parameter, or an array, tuple, optional or range
     * of one - cannot be shown, or null when it can. An erased value carries
     * no type when the program runs; only its `Display` bound says how to
     * show it.
     */
    private fun unshownParameter(expr: Expr): String? {
        fun unbounded(ref: TypeRef?): String? = when (val type = unborrowed(ref)) {
            is TypeRef.Named -> when {
                type.args.isEmpty() && type.name in currentFuncTypeParams -> type.name.takeIf { param ->
                    currentTypeParamBounds[param].orEmpty().none { it.spec.substringAfterLast("__") == "Display" }
                }
                type.name == Intrinsics.ARRAY || type.name.substringAfterLast("__") == Intrinsics.RANGE ->
                    type.args.firstNotNullOfOrNull(::unbounded)
                else -> null
            }
            is TypeRef.Array -> unbounded(type.element)
            is TypeRef.Tuple -> type.elements.firstNotNullOfOrNull(::unbounded)
            is TypeRef.Nullable -> unbounded(type.inner)
            else -> null
        }
        val param = unbounded(declaredRefOf(expr)) ?: return null
        return "a '$param' - '$param' is not bounded by 'Display'; write 'where $param: Display'"
    }

    /** Where a tuple's members are registered: per shape (`VariadicMonomorphizer.specializeTuples`). */
    private fun tupleMemberOwner(type: IrType.Tuple): String =
        VariadicMonomorphizer.tupleMemberOwner(type.elements.map(::typeRefOf))

    /**
     * Tuple shapes a member was asked of that an `impl … for Tuple<...T>`
     * provides, but that are not specialized yet. The compiler specializes them
     * and resolves the program again.
     */
    val tupleDemands = linkedSetOf<List<TypeRef>>()

    /** The members `impl … for Tuple<...T>` declare; filled in when [resolve] starts. */
    private var tupleTemplateMembers: Set<String> = emptySet()

    /** Records [tuple] as needing its `Tuple` impls when one of them declares [name]. */
    private fun demandTupleMember(tuple: IrType.Tuple, name: String): Boolean {
        if (name !in tupleTemplateMembers) return false
        tupleDemands.add(tuple.elements.map(::typeRefOf))
        return true
    }

    private fun cloneConformanceName(type: IrType): String? = when (type) {
        is IrType.Array -> "Array"
        is IrType.Map -> "Map"
        is IrType.Set -> "Set"
        is IrType.Tuple -> "Tuple"
        else -> conformanceName(type)
    }

    /**
     * `take v` / `lend v` / a borrow - records the move.
     *
     * None of these duplicates the operand, so none asks a capability of its
     * type: every value can be given away or lent. What is checked here is the
     * caller's claim on it afterwards.
     */
    private fun resolveOwnershipOp(expr: Expr.Isolated): IrType? {
        val type = resolveExpr(expr.value) ?: return null
        if (expr.op == OwnershipOp.TAKE || expr.op == OwnershipOp.LEND) {
            checkFieldMoveAccess(expr.value, expr.op, expr.line)
            // A borrow owns nothing, so it has nothing to give away. Without
            // this, `take h` inside `func f(h: H&)` hands the caller's value to
            // someone else permanently and never tells the owner.
            movableRootName(expr.value)?.let { name ->
                val borrowed = when {
                    name in borrowedNames ->
                        "'$name' is borrowed, so this function does not own it"
                    activeBorrows.containsKey(name) ->
                        "'$name' is a borrow of '${activeBorrows.getValue(name).owner}', which owns nothing"
                    else -> null
                }
                if (borrowed != null) {
                    errors.add(
                        "line ${expr.line}: cannot ${expr.op.spelling} '$name' - $borrowed; " +
                            "${expr.op.spelling} the owner instead, or declare '$name' by ownership so " +
                            "there is something to give away",
                    )
                    return type
                }
            }
            // The owner may not be moved while borrowed: a borrow points at
            // storage the move would take away.
            movableRootName(expr.value)?.let { owner ->
                liveBorrowsOf(owner).firstOrNull()?.let { borrow ->
                    errors.add(
                        "line ${expr.line}: cannot take '$owner' while it is borrowed " +
                            "from line ${borrow.line}; the borrow would outlive the value",
                    )
                }
            }
            // `lend` hands ownership over for the length of the call and gets it
            // back, so the binding is never left without a value to name.
            if (expr.op == OwnershipOp.TAKE) {
                recordMove(expr.value, expr.line)
                // A field is spent on its own: `take a.db` leaves the rest of
                // `a` usable, and only `a.db` unreadable.
                if (expr.value is Expr.Member) {
                    movablePath(expr.value)?.let { path ->
                        checkNotMoved(path, expr.line)
                        movedBindings[path] = expr.line
                    }
                }
            }
        }
        if (expr.op.isBorrow) {
            val exclusive = expr.op == OwnershipOp.BORROW
            // `val`/`fin` fix the value, so it cannot be lent out for writing.
            if (exclusive) checkValueMutable(expr.value, expr.line, "borrow mutably")
            movableRootName(expr.value)?.let { owner ->
                checkBorrowConflict(owner, exclusive, expr.line)
                pendingBorrows.add(ActiveBorrow(owner, exclusive, expr.line))
            }
        }
        return type
    }

    /**
     * The type a loop's row is bound at, checking what was declared for it.
     *
     * `for i: Int in 0..mid` states what the walk already knows, which is the
     * point: the reader is told rather than asked to work it out. A statement
     * that disagrees with what is being walked is the one thing an annotation
     * can do that inference cannot, and it is an error rather than a silent
     * conversion - `for c: Char in words` is a mistake about `words`, and
     * binding `c` to whatever `words` holds would hide it.
     */
    private fun loopRowType(stmt: Stmt.For, walked: IrType): IrType {
        val ref = stmt.declaredType ?: return walked
        val declared = tryResolveType(ref, stmt.line) ?: return walked
        if (!isCompatible(declared, walked)) {
            errors.add(
                "line ${stmt.line}: '${stmt.name}' is declared $declared but the loop walks $walked",
            )
            return walked
        }
        return declared
    }

    private fun resolveBinding(
        name: String,
        typeAnn: TypeAnnotation,
        initializer: Expr,
        line: Int,
        mutable: Boolean,
        valueMutable: Boolean = true,
        hasStorageEffects: Boolean = false,
        /** Made by the parser (a contract's result, a destructured row), not written. */
        synthesized: Boolean = false,
    ) {
        // A fresh binding owns a value, whatever happened to an earlier one of
        // the same name. Cleared after the initializer, so `var x = take x`
        // still reports the read.
        if (table.lookupVariableInCurrentScope(name) != null) {
            errors.add("line $line: '$name' is already declared in this scope")
            return
        }
        val declaredType = if (typeAnn is TypeAnnotation.Explicit) {
            tryResolveType(typeAnn.ref, line) ?: return
        } else {
            null
        }
        val savedParams = expectedLambdaParamTypes
        val savedReceivers = expectedLambdaReceiverTypes
        val savedCallable = expectedLambdaCallable
        if (initializer is Expr.Lambda && declaredType is IrType.Function) {
            expectedLambdaParamTypes = declaredType.params
            expectedLambdaReceiverTypes = declaredType.receivers
            expectedLambdaCallable = declaredType
        }
        // `fin c: Color = .Red` - the annotation states what the dot means, and
        // it is written right there on the binding.
        seedExpectedValue(initializer, declaredType)
        val initType = resolveExpr(initializer) ?: return
        checkIntegerLiteral(initializer, declaredType ?: initType)
        // D-7: a binding owns what it is initialised with. From a place someone
        // else owns, that takes `take`, `.clone()` or a borrow; a binding
        // declared with a borrow type (`let r: T& = x.&`) is the borrow.
        if (!synthesized && (typeAnn as? TypeAnnotation.Explicit)?.ref !is TypeRef.Reference) {
            checkByValueTransfer(initializer, initType, line, bindTo = name)
        }
        expectedLambdaParamTypes = savedParams
        expectedLambdaReceiverTypes = savedReceivers
        expectedLambdaCallable = savedCallable
        when (typeAnn) {
            is TypeAnnotation.Explicit -> {
                val wanted = declaredType!!
                if ((isNonNullGenericPosition(typeAnn.ref) && initType is IrType.Nullable) ||
                    !isCompatible(wanted, adoptLiteralType(initializer, initType, wanted))) {
                    errors.add("line $line: type mismatch in '$name': declared ${wanted.shown()} but initializer is ${initType.shown()}")
                }
                table.defineVariable(VariableSymbol(name, wanted, mutable, valueMutable = valueMutable,
                    hasStorageEffects = hasStorageEffects, nonNullGeneric = isNonNullGenericPosition(typeAnn.ref),
                    declaredRef = typeAnn.ref))
            }
            is TypeAnnotation.Inferred -> {
                table.defineVariable(VariableSymbol(name, initType, mutable, valueMutable = valueMutable, hasStorageEffects = hasStorageEffects,
                    declaredRef = declaredRefOf(initializer)))
            }
        }
        if (initType is IrType.Array) {
            table.lookupVariable(name)?.let { rememberArraySize(it, initializer, initType) }
        }
        rememberClosureBorrows(table.lookupVariable(name), initializer)
        table.lookupVariable(name)?.let { table.semanticFacts.declaration(it, line) }
        if ((typeAnn as? TypeAnnotation.Explicit)?.ref is TypeRef.Reference) {
            table.lookupVariable(name)?.let(borrowBindings::add)
        }
        movedBindings.remove(name)
        // `let m: User! = user.!` - the borrow now lives as long as `m` does,
        // rather than ending with the expression that made it.
        bindPendingBorrow(name)
    }

    /**
     * Attaches a borrow made by an initializer to the binding that holds it.
     *
     * Only one borrow can be the value of a binding, so the last one made while
     * resolving the initializer is the one that outlives it; any others were
     * intermediate and end there.
     */
    private fun bindPendingBorrow(name: String) {
        pendingBorrows.lastOrNull()?.let { activeBorrows[name] = it }
        pendingBorrows.clear()
    }

    private fun tryResolveType(ref: TypeRef, line: Int): IrType? {
        return try {
            // Type params (e.g. `T`) erase to `Any` - those of the enclosing function
            // and, inside an impl method, those of the receiver struct.
            val tpSet = currentFuncTypeParams +
                (currentReceiverType?.let { table.lookupStruct(it)?.typeParams?.toSet() } ?: emptySet())
            resolveDeclaredType(ref, tpSet)
        } catch (e: Exception) {
            errors.add("line $line: ${e.message}")
            null
        }
    }

    private fun resolveDeclaredType(ref: TypeRef, typeParams: Set<String> = currentFuncTypeParams): IrType {
        return IrType.resolve(
            TypeFunctionEvaluator.resolve(
                ref,
                program?.typeFunctions.orEmpty(),
                unresolvedParams = typeParams,
            ),
            typeParams,
        )
    }



    /** One specializer per resolver, so its cache spans the whole resolution. */
    internal val packSpecializer by lazy { PackSpecializer(table) }

    /**
     * Whether [name] belongs to this application's specialized layout.
     *
     * Returns true for anything not governed by a condition - an ordinary struct, a
     * not-yet-concrete application, or an unconditional field - so this only ever
     * removes members a concrete layout genuinely excludes.
     */
    private fun specializedLayoutHasField(targetType: IrType.Named, name: String): Boolean {
        val declaration = genericDeclarations[targetType.name] ?: return true
        if (declaration.fields.none { it.condition != null }) return true
        if (declaration.fields.none { it.name == name }) return true
        val key = packSpecializer.keyFor(declaration, targetType) ?: return true
        return packSpecializer.specializeFor(key, declaration, targetType).fields.any { it.name == name }
    }

    /** Generic declarations by name, for reading their `where` clauses. */
    private val genericDeclarations: Map<String, TopLevel.Pack> by lazy {
        program?.items.orEmpty().filterIsInstance<TopLevel.Pack>().associateBy { it.name }
    }

    /** Combinations already validated, so a repeated use costs one set lookup. */
    private val validatedSpecializations = mutableSetOf<String>()

    /**
     * Rejects a generic type application whose `where` clause does not hold.
     *
     * This is the ordinary-generic counterpart of variadic specialization
     * validation, and shares its evaluator. It runs where a declared type is
     * resolved - after parsing, and never during overload filtering - and only once
     * per unique combination of arguments.
     *
     * A type application stays unvalidated while any argument is still a parameter
     * of the enclosing declaration: `Vec<T, N>` inside a generic says nothing until
     * `T` and `N` are concrete, and rejecting it there would reject every generic
     * that mentions a constrained type.
     */
    private fun validateGenericInstantiation(ref: TypeRef, typeParams: Set<String>, line: Int = 0) {
        val named = ref as? TypeRef.Named ?: return
        if (named.args.isEmpty()) return
        named.args.forEach { validateGenericInstantiation(it, typeParams, line) }
        val declaration = genericDeclarations[named.name] ?: return
        val clause = declaration.whereClause ?: return
        if (declaration.typeParams.size != named.args.size) return

        val bindings = mutableMapOf<String, ConstraintEvaluator.Binding>()
        for ((index, param) in declaration.typeParams.withIndex()) {
            val arg = named.args[index]
            // Still abstract - the combination is not known yet. An erased
            // argument (`Any`) is a type parameter the enclosing code holds.
            if (arg is TypeRef.Named && (arg.name in typeParams || arg.name in declaration.typeParams || arg.name == "Any")) return
            bindings[param] = ConstraintEvaluator.bindingOf(arg) ?: return
        }

        val key = "${named.name}<${named.args.joinToString(",")}>"
        if (!validatedSpecializations.add(key)) return
        val outcome = ConstraintEvaluator.evaluate(clause, bindings, table)
        if (outcome is ConstraintEvaluator.Outcome.Violated) {
            errors.add("line $line: '$key' does not satisfy its 'where' clause: ${outcome.reason}")
        }
    }
    /**
     * Checks `enum Key: Int { W(87) }`: the value type is one a literal is
     * written in, every case writes exactly its value (one per tuple element),
     * each value is a literal of its type that fits it, and no two cases share
     * a value - so a value names one case, which `raw as? Key` relies on.
     */
    private fun checkEnumValues(item: TopLevel.Enum) {
        val values = table.lookupEnumValues(item.name) ?: return
        val shownType = values.type.shown()
        val elements = (values.type as? IrType.Tuple)?.elements ?: listOf(values.type)
        if (!elements.all(::writtenAsLiteral)) {
            errors.add(
                "line ${item.line}: enum '${item.name}' cannot carry '$shownType' values - a case's value is " +
                    "written as a literal, so its type is a number, Bool, Char, String or a tuple of them",
            )
            return
        }
        val seen = mutableMapOf<List<String>, String>()
        for ((case, written) in values.cases) {
            if (written.isEmpty()) {
                errors.add("line ${item.line}: case '$case' of enum '${item.name}' has no value - write '$case(…)' with its '$shownType'")
                continue
            }
            if (written.size != elements.size) {
                errors.add(
                    "line ${written.first().line}: case '$case' of enum '${item.name}' has ${written.size} " +
                        "value${if (written.size == 1) "" else "s"}; '$shownType' takes ${elements.size}",
                )
                continue
            }
            val key = written.zip(elements).map { (value, type) ->
                val text = enumValueKey(value, type)
                if (text == null) {
                    errors.add(
                        "line ${value.line}: the value of case '$case' of enum '${item.name}' must be " +
                            "a '${type.shown()}' literal",
                    )
                    null
                } else {
                    checkIntegerLiteral(value, type)
                    text
                }
            }
            if (null in key) continue
            val same = seen[key.filterNotNull()]
            if (same != null) {
                errors.add(
                    "line ${written.first().line}: cases '$same' and '$case' of enum '${item.name}' have the same " +
                        "value ${key.joinToString(", ")} - each case's value must be distinct",
                )
            } else {
                seen[key.filterNotNull()] = case
            }
        }
    }

    /** A type whose values a case can be given as a literal. */
    private fun writtenAsLiteral(type: IrType): Boolean =
        IrType.isNumeric(type) || type == IrType.Bool || type == IrType.Char || type == IrType.String

    /**
     * [value] as a comparable key when it is a literal of [type], or null.
     * Two spellings of one number (`87`, `0x57`; `1`, `1.0`) give one key.
     */
    private fun enumValueKey(value: Expr, type: IrType): String? = when {
        // A literal past `Long` carries its decimal digits (`magnitude`); the
        // `Long` beside them is only the low bits.
        IrType.isInteger(type) -> if ((unsignedNumber(value) as? Expr.IntLiteral)?.magnitude != null)
            integerLiteralText(value) else untypedIntLiteral(value)?.toString()
        type in IrType.floatTypes -> when (val number = unsignedNumber(value)) {
            is Expr.DoubleLiteral -> (number.value * numberSign(value)).toString()
            is Expr.IntLiteral -> (number.value.toDouble() * numberSign(value)).toString()
            else -> null
        }
        type == IrType.Bool -> (value as? Expr.BoolLiteral)?.value?.toString()
        type == IrType.Char -> (value as? Expr.CharLiteral)?.value?.let { "'$it'" }
        type == IrType.String -> (value as? Expr.StringLiteral)?.value?.let { "\"$it\"" }
        else -> null
    }

    /** The number literal under any `-`/`+` and grouping. */
    private fun unsignedNumber(value: Expr): Expr? = when (value) {
        is Expr.IntLiteral, is Expr.DoubleLiteral -> value
        is Expr.Grouping -> unsignedNumber(value.expr)
        is Expr.Unary -> if (value.op == TokenType.MINUS || value.op == TokenType.PLUS) unsignedNumber(value.operand) else null
        else -> null
    }

    private fun numberSign(value: Expr): Int = when (value) {
        is Expr.Grouping -> numberSign(value.expr)
        is Expr.Unary -> (if (value.op == TokenType.MINUS) -1 else 1) * numberSign(value.operand)
        else -> 1
    }

    /**
     * The casts an enum takes part in. `raw as? Key` looks a valued enum's case
     * up by its value and is `Key?`; a plain `as` (or `as*`) could find no case,
     * so it is refused. An enum case is not a number: `key as Int` is refused,
     * pointing at `.value` where the enum has one.
     */
    private fun enumCastAllowed(expr: Expr.Cast, source: IrType, target: IrType): Boolean {
        val targetEnum = (target as? IrType.Named)?.name?.takeIf { table.lookupEnum(it) != null }
        val sourceEnum = (source as? IrType.Named)?.name?.takeIf { table.lookupEnum(it) != null }
        if (targetEnum != null && targetEnum != sourceEnum) {
            val values = table.lookupEnumValues(targetEnum) ?: return true
            if (expr.kind != CastKind.DYNAMIC) {
                errors.add(
                    "line ${expr.line}: '${source.shown()}' cannot be cast to '$targetEnum' with 'as' - a value may " +
                        "name no case; write 'as? $targetEnum', which is '$targetEnum?'",
                )
                return false
            }
            if (!isCompatible(values.type, adoptLiteralType(expr.expr, source, values.type))) {
                errors.add(
                    "line ${expr.line}: 'as? $targetEnum' finds a case by its '${values.type.shown()}' value, " +
                        "got '${source.shown()}'",
                )
                return false
            }
            return true
        }
        if (sourceEnum != null && sourceEnum != targetEnum && IrType.isNumeric(target)) {
            val hint = if (table.lookupEnumValues(sourceEnum) != null) "; read its value with '.$ENUM_VALUE_MEMBER'"
                else "; give the enum values with 'enum $sourceEnum: ${target.shown()} { Case(value) }'"
            errors.add("line ${expr.line}: an enum case is not a number - '$sourceEnum' cannot be cast to '${target.shown()}'$hint")
            return false
        }
        return true
    }
}
