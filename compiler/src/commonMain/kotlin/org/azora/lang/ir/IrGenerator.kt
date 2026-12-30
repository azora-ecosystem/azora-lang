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

package org.azora.lang.ir

import org.azora.lang.frontend.asRepeatedConstruction
import org.azora.lang.frontend.Param
import org.azora.lang.frontend.OPTIONAL_UNWRAP
import org.azora.lang.frontend.OwnershipOp
import org.azora.lang.frontend.ParamModifier
import org.azora.lang.frontend.lambdaReceiverName
import org.azora.lang.frontend.CastKind
import org.azora.lang.frontend.BindingKind
import org.azora.lang.frontend.Expr
import org.azora.lang.frontend.arrayCallLiteral
import org.azora.lang.frontend.tupleCallLiteral
import org.azora.lang.frontend.Literals
import org.azora.lang.frontend.FuncDecl
import org.azora.lang.frontend.MemberCallStyle
import org.azora.lang.frontend.TypeRef
import org.azora.lang.frontend.TypeFunctionDecl
import org.azora.lang.frontend.CaptureMode
import org.azora.lang.frontend.Program
import org.azora.lang.frontend.ReactiveKind
import org.azora.lang.frontend.Stmt
import org.azora.lang.frontend.TestMethod
import org.azora.lang.frontend.TokenType
import org.azora.lang.frontend.TopLevel
import org.azora.lang.frontend.TypeAnnotation
import org.azora.lang.semantic.SlotPatterns
import org.azora.lang.semantic.OptionalNarrowing
import org.azora.lang.semantic.ComparisonPlan
import org.azora.lang.semantic.instantiateMember
import org.azora.lang.semantic.instantiateField
import org.azora.lang.semantic.allocatedConstruction
import org.azora.lang.semantic.indexedElementType
import org.azora.lang.semantic.typeRefOf
import org.azora.lang.semantic.VariadicMonomorphizer
import org.azora.lang.semantic.MonoNames
import org.azora.lang.semantic.stepText
import org.azora.lang.semantic.literalFactoryTypes
import org.azora.lang.semantic.instantiateSpecMember
import org.azora.lang.semantic.asAncestorSpec
import org.azora.lang.semantic.substituteMemberType
import org.azora.lang.semantic.StructType
import org.azora.lang.semantic.SymbolTable
import org.azora.lang.semantic.TypeFunctionEvaluator
import org.azora.lang.semantic.comparisonPlan
import org.azora.lang.semantic.literalOperandOf
import org.azora.lang.semantic.FunctionSymbol
import org.azora.lang.semantic.unaryOverloadName
import org.azora.lang.semantic.VariableSymbol
import org.azora.lang.semantic.Witnesses
import kotlin.collections.iterator

/**
 * Lowers a type-checked AST into typed IR.
 *
 * Assumes semantic analysis has already validated the program -- all types
 * are known, all symbols are resolved, and all constraints are satisfied.
 * Inline functions are skipped since they were already substituted by the
 * CTCE evaluator.
 *
 * @param table the fully populated symbol table from semantic analysis
 */

/**
 * A program whose generic code cannot be given the descriptor a `Hash` or
 * `Equal` bound asks for: a type parameter without the bound, or a type the
 * call does not say. Reported as a compile error, not an internal one.
 */
class WitnessError(message: String) : IllegalStateException(message)

/** Hashes an erased value by the concrete type its descriptor names; see [Witnesses]. */
private const val WITNESS_HASH = "__witness_hash"

/** Compares two erased values by the concrete type their descriptor names; see [Witnesses]. */
private const val WITNESS_EQUAL = "__witness_equal"

/** Orders two erased values (-1, 0, 1) by the concrete type their descriptor names; see [Witnesses]. */
private const val WITNESS_COMPARE = "__witness_compare"

/** Copies an erased value as the concrete type its descriptor names; see [Witnesses]. */
private const val WITNESS_CLONE = "__witness_clone"

/** Orders two erased values (-1, 0, 1, or 2 when unordered) by the concrete type's own `<`; see [Witnesses]. */
private const val WITNESS_PARTIAL_COMPARE = "__witness_partial_compare"

/** Renders an erased value as `"${'$'}x"` does for the concrete type its descriptor names; see [Witnesses]. */
private const val WITNESS_DISPLAY = "__witness_display"

/** An erased value's `unit` - its type's step - by the concrete type its descriptor names; see [Witnesses]. */
private const val WITNESS_STEP_UNIT = "__witness_step_unit"

/** An erased value's `offset(step, count)` by the concrete type its descriptor names; see [Witnesses]. */
private const val WITNESS_STEP_OFFSET = "__witness_step_offset"

/** An erased value's `reaches(step, count)`; see [Witnesses]. */
private const val WITNESS_STEP_REACHES = "__witness_step_reaches"

/** An erased value's `moved(step, count)`; see [Witnesses]. */
private const val WITNESS_STEP_MOVED = "__witness_step_moved"

/** The message a walk fails with when a type's `offset` does not move past its previous row, by the row's concrete type. */
private const val WITNESS_STEP_STUCK = "__witness_step_stuck"

/** Marks the call a lowered walk makes for that message; never a function of its own. */
private const val STEP_STUCK_TEXT = "__step_stuck_text"

class IrGenerator(
    private val table: SymbolTable,
    /**
     * The witness descriptors a package interface's code was compiled with, in
     * descriptor order, with what each is used for. Its code passes these
     * numbers to the dispatch functions this program writes, so they keep
     * their meaning here; the program's other types are numbered after them.
     */
    private val interfaceWitnesses: List<Pair<IrType, Set<String>>> = emptyList(),
    /** The dispatch functions (as lowered, before canonical naming) a package interface's code calls. */
    private val interfaceWitnessDispatchers: Set<String> = emptySet(),
    /** What a package interface's functions do with what they are given and return (see [OwnershipCleanup.Facts]). */
    private val interfaceOwnership: OwnershipCleanup.Facts = OwnershipCleanup.Facts(),
) {
    /** The ownership facts of the last [generate]'s functions. */
    var ownershipFacts = OwnershipCleanup.Facts()
        private set
    private var typeFunctions = emptyList<TypeFunctionDecl>()
    private var functionDecls = emptyMap<String, FuncDecl>()
    private val generatedTraceFunctions = mutableListOf<IrFunction>()

    /** The display helpers [rendered] wrote, by name - one per aggregate type printed. */
    private val generatedRenderFunctions = linkedMapOf<String, IrFunction>()
    private val traceLambdaIndices = mutableMapOf<String, Int>()
    private val knownEnumValues = mutableMapOf<String, IrExpr.EnumLiteral>()
    private var currentTraceOwner: String? = null
    /**
     * A value whose members are callable bare, and whether it was opened on purpose.
     *
     * [prefersMembers] mirrors what the resolver typed: a `with` block and a
     * receiver lambda name a receiver deliberately, so a member of it answers a
     * bare call before a pack of the same name. A method's own receiver is
     * implicit and never shadows, which is what leaves the pack's constructor
     * reachable from inside the member that shares its name.
     */
    private class ContextFrame(val values: List<IrExpr>, val prefersMembers: Boolean)

    private val contextualValues = ArrayDeque<ContextFrame>()
    private val reactiveNames = mutableSetOf<String>()
    private val lazyReactiveDependencies = mutableMapOf<String, Set<String>>()
    private var nextEffectId = 0
    private var currentGenericTypeParams = emptySet<String>()

    private fun resolveType(ref: TypeRef, typeParams: Set<String> = emptySet()): IrType =
        IrType.resolve(
            TypeFunctionEvaluator.resolve(selfToImplType(ref), typeFunctions, unresolvedParams = typeParams),
            typeParams,
        )

    /**
     * `Self` written inside an impl, replaced by the type that impl is on.
     *
     * A member's own body may name `Self` anywhere a type goes - `store<Self>(…)`
     * as readily as a return type - and a spec's provided body says `Self`
     * precisely so every implementation reads it as its own. By the time a type
     * is resolved the impl is known, so this is where the name is answered.
     */
    private fun selfToImplType(ref: TypeRef): TypeRef {
        val owner = currentReceiverType ?: return ref
        return when (ref) {
            is TypeRef.Named ->
                if (ref.name == "Self" && ref.args.isEmpty()) TypeRef.Named(owner)
                else ref.copy(args = ref.args.map(::selfToImplType))
            is TypeRef.Array -> ref.copy(element = selfToImplType(ref.element))
            is TypeRef.Nullable -> ref.copy(inner = selfToImplType(ref.inner))
            is TypeRef.Reference -> ref.copy(inner = selfToImplType(ref.inner))
            is TypeRef.Pointer -> ref.copy(inner = selfToImplType(ref.inner))
            else -> ref
        }
    }

    /** Scope stack mapping original variable names to their mangled IR names. */
    private val nameScopes = ArrayDeque<MutableMap<String, String>>()
    private var mangledCounter = 0

    private fun pushNameScope() { nameScopes.addLast(mutableMapOf()) }
    private fun popNameScope() { nameScopes.removeLast() }

    private fun lowerScopedBody(stmts: List<Stmt>): List<IrStmt> {
        table.pushScope()
        pushNameScope()
        val names = reactiveNames.toSet()
        val lazyDependencies = lazyReactiveDependencies.toMap()
        return try {
            lowerBody(stmts)
        } finally {
            reactiveNames.retainAll(names)
            lazyReactiveDependencies.clear()
            lazyReactiveDependencies.putAll(lazyDependencies)
            popNameScope()
            table.popScope()
        }
    }

    /** Register a variable name. If it shadows an outer one, mangle it. */
    private fun registerName(name: String): String {
        // Check if name already exists in any outer scope
        val shadows = nameScopes.any { name in it }
        // A shadowing binding needs a name of its own. There is one shape for a
        // generated symbol - `__` once at the front, then single `_` - and a
        // name that already carries the prefix has to keep it: prefixing again
        // puts a `__` mid-name, which canonicalization collapses back out
        // (`____ctx0_1_70` → `___ctx0_1_70`). The declaration keeps the long
        // spelling, the use site gets the collapsed one, and the receiver is
        // then read from a global that nothing defines. Same failure the
        // `lambdaReceiverName` doc records, reached from the other side.
        val mangled = when {
            !shadows -> name
            name.startsWith("__") -> "${name}_${mangledCounter++}"
            else -> "__${name}${mangledCounter++}"
        }
        nameScopes.last()[name] = mangled
        return mangled
    }

    /**
     * The type each local of the function being lowered was first declared at,
     * by its source name. See [registerLocal].
     */
    private var localTypes = mutableMapOf<String, IrType>()

    /**
     * Register a local binding of [type].
     *
     * A name may be declared again once its first binding's scope has ended -
     * `fin needed: Double` in one block, `fin needed = Vec3(…)` after it - and
     * nothing here mangled it, because nothing it shadows is still live. The
     * backends keep one local per name and function, though: WebAssembly gave
     * both one `i32` local, and LLVM, emitting every `defer` at every exit,
     * resolved the vector's `purge` to the `Double` slot ("cannot empty owned
     * storage of double", 2026-11-20). A name already declared in this function
     * at another type therefore gets a name of its own, as a shadowing one does.
     */
    private fun registerLocal(name: String, type: IrType): String {
        val earlier = localTypes.getOrPut(name) { type }
        if (earlier == type || nameScopes.any { name in it }) return registerName(name)
        val mangled = if (name.startsWith("__")) "${name}_${mangledCounter++}" else "__${name}${mangledCounter++}"
        nameScopes.last()[name] = mangled
        return mangled
    }

    /** Look up the mangled name for a variable in the current scope chain. */
    private fun resolveName(name: String): String {
        for (i in nameScopes.indices.reversed()) {
            nameScopes[i][name]?.let { return it }
        }
        return name // global - no mangling
    }

    /** Look up the mangled name skipping [depth] scopes. */
    private fun resolveUpperName(name: String, depth: Int): String {
        val startIndex = nameScopes.size - 1 - depth
        if (startIndex < 0) return name // global
        for (i in startIndex downTo 0) {
            nameScopes[i][name]?.let { return it }
        }
        return name // global
    }

    private fun contextualArguments(type: IrType.Function, explicitCount: Int): List<IrExpr> {
        val explicitReceivers = (explicitCount - type.params.size).coerceAtLeast(0)
        val missing = type.receivers.drop(explicitReceivers)
        if (missing.isEmpty()) return emptyList()
        val available = contextualValues.asReversed().flatMap { it.values }
        val used = mutableSetOf<Int>()
        return missing.map { expected ->
            val index = available.indices.firstOrNull {
                it !in used && (
                    available[it].type == expected ||
                        available[it].type == IrType.Any ||
                        expected == IrType.Any
                    )
            } ?: error("missing contextual receiver $expected after semantic validation")
            used.add(index)
            available[index]
        }
    }

    /**
     * Maps mixed named and positional arguments onto declared slot [names].
     *
     * A named argument takes its own slot; a positional one fills the leftmost slot
     * no name has claimed, so `Size(width: 2, 3)` and `Size(2, height: 3)` agree.
     * Returns null for a slot no argument supplied, leaving the default to the caller.
     */
    private fun mapNamedArguments(args: List<Expr>, names: List<String>): List<Expr?> {
        val slots = arrayOfNulls<Expr>(names.size)
        for (argument in args) {
            if (argument !is Expr.NamedArg) continue
            val index = names.indexOf(argument.name)
            if (index >= 0) slots[index] = argument.value
        }
        var next = 0
        for (argument in args) {
            if (argument is Expr.NamedArg) continue
            while (next < slots.size && slots[next] != null) next++
            if (next < slots.size) slots[next] = argument
        }
        return slots.toList()
    }

    /**
     * Positional arguments for [func], with every gap in [slots] replaced by
     * that parameter's default.
     *
     * [slots] is indexed by parameter, so a `null` means "not supplied here" -
     * which is only legal when the parameter has a default. Filling stops at
     * the first gap that has none, leaving the list short so the arity error
     * the caller already reports still fires.
     *
     * [selfOffset] is 1 for a method, whose `self` occupies parameter 0 and is
     * passed separately from the argument list.
     */
    private fun fillArgumentGaps(
        slots: List<Expr?>,
        func: org.azora.lang.semantic.FunctionSymbol,
        callee: String,
        selfOffset: Int = 0,
    ): List<IrExpr> {
        val filled = mutableListOf<IrExpr>()
        for (index in slots.indices) {
            val supplied = slots[index]
            if (supplied != null) {
                filled.add(lowerExpr(supplied))
                continue
            }
            val parameter = index + selfOffset
            // The symbol table's copy of a default was captured before
            // compile-time folding ran, so the declaration in the current AST
            // is the authority when both exist.
            val default = functionDecls[func.name]?.params?.getOrNull(parameter)?.defaultValue
                ?: functionDecls[callee]?.params?.getOrNull(parameter)?.defaultValue
                ?: func.defaults[parameter]
                ?: return filled
            filled.add(lowerDefaultArgument(default, func.params[parameter].second))
        }
        return filled
    }

    /**
     * A method call's arguments, in parameter order, with defaults supplied.
     *
     * `self` is parameter 0 and is passed separately, so the method's own
     * parameters start at 1 - that offset is the only thing separating this
     * from the free-function path.
     */
    private fun lowerMethodArguments(
        expr: Expr.MethodCall,
        func: org.azora.lang.semantic.FunctionSymbol,
        mangled: String,
    ): List<IrExpr> = lowerMethodArguments(expr.args, func, mangled)

    private fun lowerMethodArguments(
        rawArgs: List<Expr>,
        func: org.azora.lang.semantic.FunctionSymbol,
        mangled: String,
    ): List<IrExpr> {
        // A member may read receivers from the block the call sits in. They lead
        // the written arguments, so they are supplied here and the rest binds
        // against what is left - which is what the call site actually wrote.
        if (func.contextualParams > 0) {
            val cp = func.contextualParams
            val fromScope = func.params.subList(1, 1 + cp).map { (name, t) ->
                contextualValueOf(t) ?: error("no '$t' in scope for '$mangled' receiver '$name'")
            }
            val rest = func.copy(
                params = listOf(func.params[0]) + func.params.drop(1 + cp),
                paramNames = if (func.paramNames.isEmpty()) func.paramNames
                else listOf(func.paramNames[0]) + func.paramNames.drop(1 + cp),
                defaults = func.defaults.mapNotNull { (i, e) -> if (i > cp) (i - cp) to e else null }.toMap(),
                contextualParams = 0,
            )
            return fromScope + lowerMethodArguments(rawArgs, rest, mangled)
        }
        val declared = func.params.size - 1
        val supplied = bindTrailingLambda(rawArgs, func.params, offset = 1)
        val named = supplied.any { it is Expr.NamedArg }
        if (!named && (supplied.size == declared || func.defaults.isEmpty() || func.isVariadic)) {
            return supplied.mapIndexed { i, argument ->
                val value = lowerExpr(argument)
                func.params.getOrNull(i + 1)?.second?.let { coerceToFloat(value, it) } ?: value
            }
        }
        val slots = if (named) {
            mapNamedArguments(supplied, func.params.drop(1).map { it.first })
        } else {
            supplied + List((declared - supplied.size).coerceAtLeast(0)) { null }
        }
        return fillArgumentGaps(slots, func, mangled, selfOffset = 1).mapIndexed { i, value ->
            func.params.getOrNull(i + 1)?.second?.let { coerceToFloat(value, it) } ?: value
        }
    }

    /**
     * [args] with a trailing lambda moved onto the last parameter.
     *
     * The same rule the resolver applies: a block written after the parentheses
     * is the last parameter's argument, and any earlier parameters it appears
     * to skip are taking their defaults. Both stages must agree, or lowering
     * would build a call the checker never approved.
     */
    private fun bindTrailingLambda(
        args: List<Expr>,
        params: List<Pair<String, IrType>>,
        offset: Int,
    ): List<Expr> {
        val declared = params.size - offset
        if (args.size >= declared || args.isEmpty()) return args
        val lambda = args.last()
        if (lambda !is Expr.Lambda) return args
        // The name may already be taken by an explicit `body:` argument.
        if (args.any { it is Expr.NamedArg && it.name == params.last().first }) return args
        if (params.last().second !is IrType.Function) return args
        return args.dropLast(1) + Expr.NamedArg(params.last().first, lambda, lambda.line, lambda.column)
    }

    /** The method-table key a primitive receiver uses (`impl Int { … }`). */
    private fun primitiveOwnerName(type: IrType): String? = when (type) {
        IrType.Int, IrType.UInt, IrType.Long, IrType.ULong, IrType.Byte, IrType.UByte,
        IrType.Short, IrType.UShort, IrType.Cent, IrType.UCent, IrType.Half, IrType.Float, IrType.Double, IrType.Quad,
        IrType.String, IrType.Char, IrType.Bool -> type.toString()
        else -> null
    }

    private fun dependencyNames(expr: Expr): Set<String> = when (expr) {
        is Expr.Identifier -> setOf(expr.name)
        is Expr.Grouping -> dependencyNames(expr.expr)
        is Expr.Member -> dependencyNames(expr.target)
        is Expr.SafeMember -> dependencyNames(expr.target)
        is Expr.Index -> dependencyNames(expr.target)
        is Expr.TupleAccess -> dependencyNames(expr.target)
        else -> emptySet()
    }

    private fun referencedNames(body: List<IrStmt>): Set<String> = buildSet {
        body.forEach { collectReferencedNames(it, this) }
    }

    private fun registerLazyReactiveDependencies(name: String, initializer: IrExpr) {
        val referenced = linkedSetOf<String>()
        collectReferencedNames(initializer, referenced)
        val reactive = reactiveNames.map(::resolveName).toSet()
        lazyReactiveDependencies[name] = buildSet {
            addAll(referenced.intersect(reactive))
            referenced.forEach { addAll(lazyReactiveDependencies[it].orEmpty()) }
        }
    }

    private fun automaticEffectDependencies(body: List<IrStmt>): Set<String> {
        val referenced = referencedNames(body)
        val reactive = reactiveNames.map(::resolveName).toSet()
        return buildSet {
            addAll(referenced.intersect(reactive))
            referenced.forEach { addAll(lazyReactiveDependencies[it].orEmpty()) }
        }
    }

    private fun collectReferencedNames(stmt: IrStmt, names: MutableSet<String>) {
        when (stmt) {
            is IrStmt.VarDecl -> collectReferencedNames(stmt.initializer, names)
            is IrStmt.FinDecl -> collectReferencedNames(stmt.initializer, names)
            is IrStmt.LetDecl -> collectReferencedNames(stmt.initializer, names)
            is IrStmt.Assignment -> collectReferencedNames(stmt.value, names)
            is IrStmt.Exchange -> { collectReferencedNames(stmt.left, names); collectReferencedNames(stmt.right, names) }
            is IrStmt.IndexAssign -> {
                collectReferencedNames(stmt.target, names)
                collectReferencedNames(stmt.index, names)
                collectReferencedNames(stmt.value, names)
            }
            is IrStmt.MemberAssign -> {
                collectReferencedNames(stmt.target, names)
                collectReferencedNames(stmt.value, names)
            }
            is IrStmt.Return -> stmt.value?.let { collectReferencedNames(it, names) }
            is IrStmt.ExprStmt -> collectReferencedNames(stmt.expr, names)
            is IrStmt.If -> {
                collectReferencedNames(stmt.condition, names)
                stmt.thenBranch.forEach { collectReferencedNames(it, names) }
                stmt.elseBranch?.forEach { collectReferencedNames(it, names) }
            }
            is IrStmt.Scope -> stmt.body.forEach { collectReferencedNames(it, names) }
            is IrStmt.Assert -> {
                collectReferencedNames(stmt.condition, names)
                collectReferencedNames(stmt.message, names)
            }
            is IrStmt.Trace -> {
                collectReferencedNames(stmt.level, names)
                collectReferencedNames(stmt.message, names)
            }
            is IrStmt.While -> {
                collectReferencedNames(stmt.condition, names)
                stmt.body.forEach { collectReferencedNames(it, names) }
            }
            is IrStmt.For -> {
                collectReferencedNames(stmt.start, names)
                collectReferencedNames(stmt.end, names)
                stmt.step?.let { collectReferencedNames(it, names) }
                stmt.body.forEach { collectReferencedNames(it, names) }
            }
            is IrStmt.ForEach -> {
                collectReferencedNames(stmt.iterable, names)
                stmt.body.forEach { collectReferencedNames(it, names) }
            }
            is IrStmt.Loop -> stmt.body.forEach { collectReferencedNames(it, names) }
            is IrStmt.When -> {
                collectReferencedNames(stmt.scrutinee, names)
                stmt.branches.forEach { branch ->
                    branch.patterns.forEach { collectReferencedNames(it, names) }
                    branch.body.forEach { collectReferencedNames(it, names) }
                }
                stmt.elseBranch?.forEach { collectReferencedNames(it, names) }
            }
            is IrStmt.Throw -> collectReferencedNames(stmt.value, names)
            is IrStmt.Try -> {
                stmt.body.forEach { collectReferencedNames(it, names) }
                stmt.catchBody?.forEach { collectReferencedNames(it, names) }
            }
            is IrStmt.Defer -> stmt.body.forEach { collectReferencedNames(it, names) }
            is IrStmt.Effect -> stmt.body.forEach { collectReferencedNames(it, names) }
            is IrStmt.Yield -> collectReferencedNames(stmt.value, names)
            is IrStmt.Break, is IrStmt.Continue -> Unit
        }
    }

    private fun collectReferencedNames(expr: IrExpr, names: MutableSet<String>) {
        when (expr) {
            is IrExpr.Var -> names.add(expr.name)
            is IrExpr.Binary -> {
                collectReferencedNames(expr.left, names)
                collectReferencedNames(expr.right, names)
            }
            is IrExpr.Unary -> collectReferencedNames(expr.operand, names)
            is IrExpr.IncDec -> collectReferencedNames(expr.target, names)
            is IrExpr.Call -> {
                expr.receiver?.let { collectReferencedNames(it, names) }
                expr.args.forEach { collectReferencedNames(it, names) }
            }
            is IrExpr.ArrayLiteral -> expr.elements.forEach { collectReferencedNames(it, names) }
            is IrExpr.MapLit -> expr.entries.forEach { (key, value) ->
                collectReferencedNames(key, names)
                collectReferencedNames(value, names)
            }
            is IrExpr.SetLit -> expr.elements.forEach { collectReferencedNames(it, names) }
            is IrExpr.Index -> {
                collectReferencedNames(expr.target, names)
                collectReferencedNames(expr.index, names)
            }
            is IrExpr.Member -> collectReferencedNames(expr.target, names)
            is IrExpr.MethodCall -> {
                collectReferencedNames(expr.target, names)
                expr.args.forEach { collectReferencedNames(it, names) }
            }
            is IrExpr.StructCtor -> expr.args.forEach { collectReferencedNames(it, names) }
            is IrExpr.StringTemplate -> expr.parts.forEach { part ->
                if (part is IrExpr.IrTemplatePart.Expr) collectReferencedNames(part.expr, names)
            }
            is IrExpr.TupleLit -> expr.elements.forEach { collectReferencedNames(it, names) }
            is IrExpr.VariantLit -> expr.elements.forEach { collectReferencedNames(it, names) }
            is IrExpr.TupleAccess -> collectReferencedNames(expr.target, names)
            is IrExpr.CatchExpr -> {
                collectReferencedNames(expr.expr, names)
                collectReferencedNames(expr.fallback, names)
            }
            is IrExpr.IfExpr -> {
                collectReferencedNames(expr.condition, names)
                collectReferencedNames(expr.thenExpr, names)
                collectReferencedNames(expr.elseExpr, names)
            }
            is IrExpr.NumCast -> collectReferencedNames(expr.value, names)
            is IrExpr.EnumToString -> collectReferencedNames(expr.value, names)
            is IrExpr.Lambda -> Unit
            is IrExpr.Await -> collectReferencedNames(expr.value, names)
            is IrExpr.Spread -> collectReferencedNames(expr.array, names)
            is IrExpr.IntLiteral,
            is IrExpr.DoubleLiteral,
            is IrExpr.StringLiteral,
            is IrExpr.EnumLiteral,
            is IrExpr.BoolLiteral,
            is IrExpr.CharLiteral,
            IrExpr.UnitLiteral,
            is IrExpr.SlotPattern -> Unit
        }
    }

    private fun lowerEffectStatements(body: List<Stmt>): List<IrStmt> = lowerScopedBody(body)

    /**
     * Generates a typed [IrProgram] from the given AST.
     *
     * Inline functions are filtered out since they have already been
     * substituted at their call sites by the CTCE evaluator.
     *
     * @param program the CTCE-stabilized, type-checked AST
     * @return the lowered [IrProgram]
     */
    /**
     * Top-level constants whose initializer is a literal.
     *
     * A default argument is lowered in the *caller's* scope, so a default that
     * names a constant declared in another module resolves to nothing there and
     * degrades to an untyped global reference. Substituting the literal keeps a
     * default what it reads as - a compile-time constant - and avoids emitting a
     * cross-module global that the unit never defines.
     */
    private val constantLiterals = mutableMapOf<String, IrExpr>()

    /** Each function's name as lowered → its canonical IR name, from the last [generate]. */
    val functionNames = LinkedHashMap<String, String>()

    /** The last [generate]'s witness descriptors, in descriptor order, with what each is used for. */
    fun witnessTable(): List<Pair<IrType, Set<String>>> =
        witnessTypes.values.withIndex().map { (id, type) -> type to witnessNeeds[id].orEmpty().toSet() }

    /** The dispatch functions (as lowered) the last [generate]'s code calls. */
    fun witnessDispatcherNames(): Set<String> = LinkedHashSet(witnessDispatchers)

    fun generate(program: Program): IrProgram {
        ctorOverloadedTypes.clear()
        program.items.filterIsInstance<TopLevel.Impl>()
            .filter { ctorCount(it.methods.map { m -> m.name }) > 1 }
            .forEach { ctorOverloadedTypes.add(it.typeName) }
        typeFunctions = program.typeFunctions
        functionDecls = program.functions.associateBy { it.name }
        initWitnesses(program)
        generatedTraceFunctions.clear()
        generatedRenderFunctions.clear()
        traceLambdaIndices.clear()
        knownEnumValues.clear()
        currentTraceOwner = null
        contextualValues.clear()
        nameScopes.clear()
        localTypes = mutableMapOf()
        mangledCounter = 0
        pushNameScope() // global scope

        // Register global names
        constantLiterals.clear()
        for (item in program.items) {
            when (item) {
                is TopLevel.FinDecl -> if (item.threadlocal) nameScopes.last()[item.name] = "__tl__${item.name}" else registerName(item.name)
                is TopLevel.VarDecl -> if (item.threadlocal) nameScopes.last()[item.name] = "__tl__${item.name}" else registerName(item.name)
                is TopLevel.LetDecl -> registerName(item.name)
                is TopLevel.Bridge -> item.values.forEach { value ->
                    nameScopes.last()[value.name] = value.foreignName ?: value.name
                }
                else -> {}
            }
            literalConstant(item)?.let { (name, value) -> constantLiterals[name] = value }
        }

        // Register import aliases in the global name scope so `import Scope.Item` resolves.
        for ((alias, real) in table.aliasMap) {
            nameScopes.last()[alias] = real
        }

        val sourceTests = program.tests
        val hasAllTest = sourceTests.any { it.method == TestMethod.All }

        fun lowerTestBody(name: String, body: List<Stmt>): List<IrStmt> {
            val previousOwner = currentTraceOwner
            currentTraceOwner = "test_${name.replace(Regex("[^A-Za-z0-9_]"), "_")}"
            knownEnumValues.clear()
            table.pushScope()
            pushNameScope()
            return try {
                lowerBody(body)
            } finally {
                popNameScope()
                table.popScope()
                currentTraceOwner = previousOwner
            }
        }

        // A library's declarations are lowered like the program's own and marked,
        // so that what the program never reaches can be left out of it.
        fun fromLibrary(impl: TopLevel.Impl): Boolean =
            impl.declaringModule != null && impl.declaringModule != program.moduleName
        fun IrFunction.ownedBy(library: Boolean): IrFunction = if (library) copy(isLibrary = true) else this

        // Lower top-level items in source order to preserve interleaving
        val items = program.items.flatMap { item ->
            when (item) {
                is TopLevel.Func -> {
                    // Legacy runtime intrinsics with ordinary stdlib declarations
                    // have dead placeholder bodies and stay out of IR. Proper
                    // compiler intrinsics are represented by `bridge func` instead.
                    // Only the library's placeholder is dropped: a program's own
                    // `toString` is a function like any other.
                    val library = item.decl.name in program.injectedNames
                    val placeholder = library && item.decl.name in org.azora.lang.semantic.CtfeEvaluator.RUNTIME_INTRINSICS
                    if (item.decl.isInline || placeholder) emptyList()
                    else listOf(IrTopLevel.Func(lowerFunction(item.decl).ownedBy(library)))
                }
                is TopLevel.FinDecl -> {
                    val init = lowerGlobalInitializer(item.initializer, item.type)
                    val type = if (item.type != null) resolveType(item.type) else init.type
                    val irName = if (item.threadlocal) "__tl__${item.name}" else item.name
                    listOf(IrTopLevel.Global(IrStmt.FinDecl(irName, type, init)))
                }
                is TopLevel.LetDecl -> {
                    val init = lowerGlobalInitializer(item.initializer, item.type)
                    val type = if (item.type != null) resolveType(item.type) else init.type
                    listOf(IrTopLevel.Global(IrStmt.LetDecl(item.name, type, init)))
                }
                is TopLevel.VarDecl -> {
                    val init = lowerGlobalInitializer(item.initializer, item.type)
                    val type = if (item.type != null) resolveType(item.type) else init.type
                    val irName = if (item.threadlocal) "__tl__${item.name}" else item.name
                    listOf(IrTopLevel.Global(IrStmt.VarDecl(irName, type, init)))
                }
                is TopLevel.Test -> {
                    when {
                        hasAllTest && item.method == TestMethod.This -> emptyList()
                        item.method == TestMethod.All -> {
                            val ownBody = lowerTestBody(item.name, item.body)
                            // Each gathered body keeps the name of the test it
                            // came from: an `.All` test is every `This` test in
                            // the file, and which is which is the first thing a
                            // reader of the lowered form needs.
                            val children = sourceTests
                                .filter { it.method == TestMethod.This }
                                .map { IrStmt.Scope(lowerTestBody(it.name, it.body), it.name) }
                            listOf(IrTopLevel.Test(item.name, ownBody + children, item.method))
                        }
                        else -> listOf(
                            IrTopLevel.Test(item.name, lowerTestBody(item.name, item.body), item.method),
                        )
                    }
                }
                is TopLevel.Enum -> listOf(IrTopLevel.Enum(item.name, item.variants))
                is TopLevel.Pack -> {
                    // `bridge pack X` - a compiler-provided type (primitives, Reflected);
                    // no struct is emitted.
                    if (item.isBridge) emptyList()
                    else {
                        val tpSet = item.typeParams.toSet()
                        val fields = item.fields.map { IrField(it.name, resolveType(it.type, tpSet), it.mutable,
                            ownsValue = it.type !is TypeRef.Reference, ownershipType = IrType.resolve(it.type)) }
                        val slots = item.fields.map { field ->
                            item.typeParams.indexOf((field.type as? TypeRef.Named)?.name ?: "")
                        }
                        listOf(
                            IrTopLevel.Struct(
                                item.name,
                                fields,
                                program.scopeTypeNamespaces[item.name],
                                item.typeParams,
                                slots,
                                isUnion = item.isUnion,
                            )
                        )
                    }
                }
                is TopLevel.Solo -> {
                    val fields = item.fields.map { IrField(it.name, resolveType(it.type), it.mutable, ownsValue = it.type !is TypeRef.Reference) }
                    val result = mutableListOf<IrTopLevel>(
                        IrTopLevel.Struct(item.name, fields, program.scopeTypeNamespaces[item.name]),
                    )
                    // Lower methods as free functions Name_method (like impl).
                    // The receiver type has to be in scope for the same reason it
                    // does in an impl: a bare field name in the body reads the
                    // receiver's field.
                    for (method in item.methods) {
                        if (method.isInline) continue
                        val saved = currentReceiverType
                        currentReceiverType = item.name
                        try { result.add(IrTopLevel.Func(lowerMethod(item.name, method))) }
                        finally { currentReceiverType = saved }
                    }
                    // Emit a __singleton_Name factory that constructs the struct from field defaults.
                    val defaults = item.fields.map { f ->
                        if (f.default != null) coerceToFloat(lowerExpr(f.default), resolveType(f.type))
                        else defaultValueForType(resolveType(f.type))
                    }
                    val factory = IrFunction(
                        "__singleton_${item.name}",
                        emptyList(),
                        IrType.Named(item.name),
                        listOf(IrStmt.Return(IrExpr.StructCtor(item.name, item.fields.map { it.name }, defaults, IrType.Named(item.name))))
                    )
                    result.add(IrTopLevel.Func(factory))
                    result
                }
                is TopLevel.Impl -> if (item.isBridge) emptyList() else item.methods.mapNotNull { method ->
                    if (method.isInline) null
                    else {
                        val saved = currentReceiverType
                        currentReceiverType = item.typeName
                        try { IrTopLevel.Func(lowerMethod(item.typeName, method).ownedBy(fromLibrary(item))) }
                        finally { currentReceiverType = saved }
                    }
                }
                else -> emptyList() // Inline constructs already resolved by CTCE
            }
        } +
        // A declared `ctor` builds the value it is a member of, so calling
        // `Model(w, h)` must run it rather than filling fields positionally.
        // Each one gets a factory that allocates with field defaults, runs the
        // ctor against the fresh value, and hands it back - a plain function, so
        // every backend gets the behaviour without knowing about constructors.
        program.items.filterIsInstance<TopLevel.Impl>().flatMap { item ->
            val struct = table.lookupStruct(item.typeName)
            val ctorOverloaded = ctorCount(item.methods.map { it.name }) > 1
            item.methods.filter { it.name == "ctor" && it.params.isNotEmpty() }.flatMap { ctor ->
                if (struct == null) return@flatMap emptyList()
                val type = IrType.Named(item.typeName)
                val params = ctor.params.map { it.name to resolveType(it.type) }
                val fieldDefaults = struct.fields.map { f ->
                    f.default?.let { coerceToFloat(lowerExpr(it), f.type) } ?: defaultValueForType(f.type)
                }
                // One factory, taking every parameter. A default is filled at the
                // call site, where the parameter's type is known and an inferred
                // constructor - `modifier: Modifier& = .()` - can be read at all.
                val written = ctor.params.drop(ctor.contextualParams)
                listOf(written.size).map { arity ->
                    // A pack with a `Hash`/`Equal`/`Order` bound keeps its
                    // descriptors in hidden fields, which only a call site that
                    // names the type arguments can fill. Its factory takes the
                    // value that call site built and runs the ctor on it.
                    val bounded = item.typeName in packWitnessBounds
                    val taken = if (bounded) listOf("__self" to type) + params else params
                    // Each argument is handed on once. One the factory owns (by
                    // value, not a borrow) moves into the ctor, which owns it in
                    // turn; passing it as a plain name would leave both to free it.
                    // A variadic pack belongs to the call, so it is passed on as is.
                    val variadic = variadicIndex(ctor.params, params)
                    val filled = params.mapIndexed { i, (name, t) ->
                        val value = IrExpr.Var(name, t)
                        val owned = ctor.params[i].modifier == ParamModifier.NONE && i != variadic &&
                            (t is IrType.Array || (t is IrType.Named && table.lookupStruct(t.name)?.isBridge == false))
                        if (owned) IrExpr.Call("__take", listOf(value), t) else value
                    }
                    // A ctor that declared a return type yields that value; one
                    // that declared none has filled `__self`, which is the value.
                    // `ctor .(…) ?! E` declares only its errors: it still fills
                    // `__self`, and the factory fails when the ctor does.
                    val declaredRef = (ctor.returnType as? TypeAnnotation.Explicit)?.ref
                    val failsOnly = (declaredRef as? TypeRef.Failable)?.ok
                        ?.let { it is TypeRef.Named && it.name == "Unit" && it.synthesized } == true
                    val declared = if (failsOnly) null else declaredRef?.let { resolveType(it) }
                    val call = IrExpr.Call(
                        ctorSymbol(item.typeName, arity, ctor.isRepeated, ctorOverloaded),
                        listOf(IrExpr.Var("__self", type)) + filled,
                        declared ?: IrType.Unit,
                    )
                    val fresh = IrStmt.VarDecl(
                        "__self",
                        type,
                        IrExpr.StructCtor(item.typeName, struct.fields.map { it.name }, fieldDefaults, type),
                        ownsValue = true,
                    )
                    val self = IrExpr.Var("__self", type)
                    IrTopLevel.Func(IrFunction(
                        ctorFactorySymbol(item.typeName, arity, ctor.isRepeated),
                        taken,
                        declared ?: type,
                        when {
                            declared != null && bounded -> ctorResultBody(
                                IrStmt.VarDecl("__constructed", type, IrExpr.Call("__take", listOf(self), type), ownsValue = true),
                                IrExpr.Var("__constructed", type), call.copy(args = listOf(IrExpr.Var("__constructed", type)) + call.args.drop(1)), declared,
                            )
                            declared != null -> ctorResultBody(fresh, self, call, declared)
                            bounded -> listOf(IrStmt.ExprStmt(call), IrStmt.Return(IrExpr.Call("__take", listOf(self), type)))
                            else -> listOf(fresh, IrStmt.ExprStmt(call), IrStmt.Return(self))
                        },
                        isLibrary = fromLibrary(item),
                        isFailable = declaredRef is TypeRef.Failable,
                        // The factory hands each argument on in the mode the ctor
                        // declared it: a borrow there (`anchor: Anchor!`,
                        // `modifier: Modifier&`) is a borrow here, never a value
                        // the factory owns and destroys.
                        refParams = ctor.params.indices.filter { ctor.params[it].modifier != ParamModifier.NONE }
                            .mapTo(mutableSetOf()) { if (bounded) it + 1 else it },
                        variadicParam = variadic?.let { if (bounded) it + 1 else it },
                    ))
                }
            }
        } +
        // `ctor .()` takes no argument, so there is no factory to call.
        // `Type()` builds the value as any construction does and passes it
        // here, where the ctor runs on it before it is handed back.
        program.items.filterIsInstance<TopLevel.Impl>().mapNotNull { item ->
            if (item.isBridge || table.lookupStruct(item.typeName) == null) return@mapNotNull null
            if (item.methods.none { it.name == "ctor" && it.params.isEmpty() }) return@mapNotNull null
            val ctor = receiverOnlyCtorSymbol(item.typeName, table) ?: return@mapNotNull null
            val sourceCtor = item.methods.first { it.name == "ctor" && it.params.isEmpty() }
            val declared = (sourceCtor.returnType as? TypeAnnotation.Explicit)?.let { resolveType(it.ref) }
            val type = IrType.Named(item.typeName)
            val self = IrExpr.Var("__self", type)
            val run = IrExpr.Call(ctor, listOf(self), table.lookupFunction(ctor)!!.returnType)
            IrTopLevel.Func(IrFunction(
                ctorRunSymbol(item.typeName),
                listOf("__self" to type),
                declared ?: type,
                if (declared != null) ctorResultBody(
                    IrStmt.VarDecl("__constructed", type, self, ownsValue = true),
                    IrExpr.Var("__constructed", type), run, declared)
                else listOf(IrStmt.ExprStmt(run), IrStmt.Return(self)),
                isLibrary = fromLibrary(item),
            ))
        } +
        // Emit __singleton factories for `graph` registrations (DI wiring).
        program.items.filterIsInstance<TopLevel.Graph>().flatMap { graph ->
            graph.registrations.flatMap { reg ->
                val struct = table.lookupStruct(reg.typeName) ?: return@flatMap emptyList()
                // A field the registration leaves out takes its declared default,
                // as it would in `Name(args)`; only a field without one is zeroed.
                val fullArgs = loweredFieldValues(struct, reg.args).mapIndexed { i, value ->
                    if (i >= reg.args.size && struct.fields[i].default == null) defaultValueForType(struct.fields[i].type) else value
                }
                val type = IrType.Named(reg.typeName)
                val factory = IrFunction(
                    "__singleton_${reg.typeName}",
                    emptyList(),
                    type,
                    listOf(IrStmt.Return(IrExpr.StructCtor(reg.typeName, struct.fields.map { it.name }, fullArgs, type)))
                )
                // `binds Spec` lets `inject Spec` answer with this provider. The
                // spec's factory injects the type rather than building a second
                // one, so both names share the single instance.
                val bound = reg.bindSpecs.map { spec ->
                    IrFunction(
                        "__singleton_$spec",
                        emptyList(),
                        IrType.Named(spec),
                        listOf(IrStmt.Return(IrExpr.Call("__inject", listOf(IrExpr.StringLiteral(reg.typeName)), type)))
                    )
                }
                (listOf(factory) + bound).map { IrTopLevel.Func(it) }
            }
        } +
        // Emit extern declarations for `bridge` (FFI) function signatures.
        program.items.filterIsInstance<TopLevel.Bridge>().flatMap { bridge ->
            bridge.funcs.map { sig ->
                val params = sig.params.map { it.name to resolveType(it.type) }
                IrTopLevel.Extern(sig.name, params, resolveType(sig.returnType))
            } + bridge.values.map { value ->
                val irName = value.foreignName ?: value.name
                val init = lowerExpr(value.initializer)
                val type = resolveType(value.type)
                val declaration = when {
                    value.mutable -> IrStmt.VarDecl(irName, type, init)
                    value.isLet -> IrStmt.LetDecl(irName, type, init)
                    else -> IrStmt.FinDecl(irName, type, init)
                }
                IrTopLevel.Global(declaration, exportName = irName)
            }
        } +
        // Last, once every use has registered the types its descriptors name.
        witnessDispatchFunctions() +
        // A valued enum's helpers, which may compare tuples.
        enumValueFunctions() +
        // And after those, whose bodies may compare or hash a tuple too.
        structuralFunctions()
        // Source order, item for item. The IR is read as much as it is run -
        // a `pack`, the `func` under it and the `enum` between them come back in
        // the order they were written, because a reader comparing the two is
        // comparing them line by line. Nothing downstream depends on the shape
        // of this list: a backend that needs its own order sorts for itself.
        val lowered = IrProgram(
            program.moduleName,
            generatedTraceFunctions.map { IrTopLevel.Func(it) } +
                generatedRenderFunctions.values.map { IrTopLevel.Func(it) } + oneSingletonFactoryEach(items),
            buildSpecTables(),
            ownedSlots = program.items.filterIsInstance<TopLevel.Slot>().filterNot { it.isError }.map { it.name }.toSet(),
        )
        val copied: (IrType) -> Boolean = { type ->
            val name = (type as? IrType.Named)?.name
            name != null && table.lookupStruct(name)?.isBridge == false && table.lookupEnum(name) == null &&
                table.lookupFail(name) == null && table.conformsTo(name, "Copy")
        }
        // A value the checker made the caller give away (`take`, or a temporary)
        // when it was passed by value: an array always, a non-`Copy` pack once
        // the capability lattice is in scope to say it is not `Copy`.
        val lattice = table.conformsTo("Int", "Copy")
        val transferred: (IrType) -> Boolean = { type ->
            when (type) {
                is IrType.Array -> true
                is IrType.Named -> lattice && table.lookupStruct(type.name)?.isBridge == false && !copied(type)
                else -> false
            }
        }
        functionNames.clear()
        return OwnershipCleanup.lower(
            IrSymbolCanonicalizer.canonicalize(lowered, program.scopeTypeNamespaces, functionNames),
            returnsBorrow = { name -> borrowedRef(table.lookupFunction(name)?.returnTypeRef) },
            transferredByValue = transferred,
            copied = copied,
            variadic = { name -> table.lookupFunction(name)?.isVariadic == true },
            given = interfaceOwnership,
            report = { ownershipFacts = it },
        )
    }

    /**
     * Collects a dynamic-dispatch table for every spec that has at least one
     * concrete `pack` implementer whose `impl` methods all resolve to real
     * functions. Backends without native trait objects use this to emit a
     * type-id switch; the interpreter ignores it. Decorator contracts and
     * marker specs (no method signatures) are skipped.
     */
    private fun buildSpecTables(): List<IrSpecTable> {
        val bySpec = table.allConformances()
            .filterNot { it.isDecorator }
            .groupBy { it.contractName }
        val tables = mutableListOf<IrSpecTable>()
        for ((specName, confs) in bySpec) {
            val spec = table.lookupSpec(specName) ?: continue
            // A spec dispatches what it inherits as well as what it declares.
            // `MutableList<T> : List<T>` adds `add` and `removeAt`; `size` and
            // reading an element are `List`'s. A table built from the spec's own
            // signatures alone leaves a caller holding a `MutableList` unable to
            // ask its size - the backend finds no entry and emits nothing for it.
            // Nearest declaration wins, and `specAndAncestors` puts the spec
            // itself first, so an override is what an implementer is asked for.
            val callableByName = LinkedHashMap<String, IrSpecMethod>()
            val propertyByName = LinkedHashMap<String, IrSpecMethod>()
            for (ancestorName in table.specAndAncestors(specName)) {
                val ancestor = table.lookupSpec(ancestorName) ?: continue
                for ((methodName, sig) in ancestor.methodSigs) {
                    if (methodName in callableByName || methodName in propertyByName) continue
                    if (sig.isProperty) {
                        propertyByName[methodName] = IrSpecMethod(methodName, emptyList(), sig.returnType)
                    } else {
                        // Descriptors for the member's bounds on its spec's parameters
                        // follow the written arguments, as each implementation takes them.
                        val descriptors = specMemberWitnesses[sig.owner.ifEmpty { ancestorName } to methodName].orEmpty()
                        callableByName[methodName] = IrSpecMethod(methodName, sig.paramTypes + descriptors.map { IrType.Int }, sig.returnType)
                    }
                }
            }
            val callable = callableByName.values.toList()
            // A spec property (`prop size&.: Int`) dispatches exactly
            // like a nullary method - the backend reads `value.size` through the
            // same stub. An implementer that satisfies the property with a plain
            // field has no getter to point at; that one type drops out of the
            // property's switch rather than out of the table, so its ordinary
            // method dispatch is unaffected.
            val properties = propertyByName.values.toList()
            val methods = callable + properties
            if (methods.isEmpty()) continue
            val impls = mutableListOf<IrSpecImpl>()
            for (typeName in confs.map { it.typeName }.distinct()) {
                // Dynamic dispatch boxes a concrete value behind a fat pointer, which
                // needs a struct to cast to. A primitive conforming to a spec (`Int is
                // Number`) has no struct, so it takes part in constraint checking but
                // never in a vtable.
                if (table.lookupStruct(typeName)?.isBridge != false) continue
                val methodFuncs = mutableMapOf<String, String>()
                var complete = true
                for (m in callable) {
                    val fn = table.lookupMethod(typeName, m.name)
                    if (fn == null) { complete = false; break }
                    methodFuncs[m.name] = fn
                }
                if (!complete) continue
                for (p in properties) {
                    table.lookupMethod(typeName, p.name)?.let { methodFuncs[p.name] = it }
                }
                impls.add(IrSpecImpl(typeName, methodFuncs))
            }
            if (impls.isNotEmpty()) tables.add(IrSpecTable(specName, methods, impls))
        }
        return tables
    }

    private fun lowerFunction(func: FuncDecl): IrFunction {
        val symbol = table.lookupFunction(func.name)!!
        val previousOwner = currentTraceOwner
        val previousTypeParams = currentGenericTypeParams
        currentTraceOwner = func.name
        currentGenericTypeParams = func.typeParams.toSet()
        knownEnumValues.clear()
        val savedLocalTypes = localTypes
        localTypes = mutableMapOf()
        // Borrowed parameters are passed by reference.
        val refParams = func.params.indices.filter {
            func.params[it].modifier != ParamModifier.NONE
        }.toSet()
        table.pushScope()
        pushNameScope()
        val savedReactiveNames = reactiveNames.toSet()
        val savedLazyDependencies = lazyReactiveDependencies.toMap()
        reactiveNames.clear()
        lazyReactiveDependencies.clear()

        // Register parameters
        val mangledParams = symbol.params.map { (name, type) ->
            val mangled = registerName(name)
            table.defineVariable(VariableSymbol(name, type, mutable = true)) // all params mutable for simplicity; mut is enforced at type level
            mangled to type
        }
        // A bounded type parameter's descriptor follows the written parameters.
        val bounds = functionWitnessBounds[func.name].orEmpty()
        val witnessParams = bounds.keys.map { param ->
            val slot = Witnesses.slot(param)
            val mangled = registerName(slot)
            table.defineVariable(VariableSymbol(slot, IrType.Int, mutable = false))
            mangled to IrType.Int
        }
        val sources = bounds.keys.zip(witnessParams)
            .associateTo(LinkedHashMap<String, IrExpr>()) { (param, slot) -> param to IrExpr.Var(slot.first, IrType.Int) }
        val scopeBounds = LinkedHashMap(bounds)
        func.variadicParam?.let { pack ->
            Witnesses.bounds(func.whereClause, func.typeParams)[pack]?.let { scopeBounds[pack] = it }
        }
        // A parameter holding a bounded pack carries the descriptors of the type
        // arguments it was built at: `oper+ HashMap<K, V>&.(…)` knows its `K`.
        for (param in listOfNotNull(func.extensionReceiver) + func.params) {
            val named = stripRef(param.type) as? TypeRef.Named ?: continue
            val packBounds = packWitnessBounds[named.name] ?: continue
            val packParams = packTypeParams[named.name].orEmpty()
            for ((packParam, specs) in packBounds) {
                val arg = named.args.getOrNull(packParams.indexOf(packParam)) as? TypeRef.Named ?: continue
                if (arg.args.isNotEmpty() || arg.name !in func.typeParams || arg.name in scopeBounds) continue
                val holder = IrExpr.Var(resolveName(param.name), IrType.Named(named.name))
                sources[arg.name] = IrExpr.Member(holder, Witnesses.slot(packParam), IrType.Int)
                scopeBounds[arg.name] = specs
            }
        }

        val body = try {
            // A precompiled function keeps its signature and leaves its code
            // to the package interface it was compiled into.
            if (func.precompiled) emptyList() else inWitnessScope(
                scopeBounds,
                sources,
                func.typeParams.toSet(),
                func.params.associate { it.name to it.type },
                (func.returnType as? TypeAnnotation.Explicit)?.ref,
            ) { lowerBody(func.body) }
        } finally {
            reactiveNames.clear()
            reactiveNames.addAll(savedReactiveNames)
            lazyReactiveDependencies.clear()
            lazyReactiveDependencies.putAll(savedLazyDependencies)
            popNameScope()
            table.popScope()
            currentTraceOwner = previousOwner
            currentGenericTypeParams = previousTypeParams
            localTypes = savedLocalTypes
        }

        return IrFunction(
            func.name,
            mangledParams + witnessParams,
            symbol.returnType,
            body,
            refParams,
            func.isTask,
            func.isUnsafe,
            isFailable = declaredFailable(func),
            isReactive = func.isReactive,
            exclusiveParams = func.params.indices.filter { func.params[it].modifier == ParamModifier.EXCLUSIVE }.toSet(),
            variadicParam = variadicIndex(func.params, symbol.params),
            isPrecompiled = func.precompiled,
        )
    }

    /** Where [params]' trailing `...name` sits among the lowered [lowered] parameters. */
    private fun variadicIndex(params: List<Param>, lowered: List<Pair<String, IrType>>): Int? {
        val name = params.lastOrNull()?.takeIf { it.variadic }?.name ?: return null
        return lowered.indexOfFirst { it.first == name }.takeIf { it >= 0 }
    }

    /** True when [func] declares a `T ?! E` return type. */
    private fun declaredFailable(func: FuncDecl): Boolean {
        val ref = (func.returnType as? TypeAnnotation.Explicit)?.ref
        return ref is TypeRef.Failable
    }

    /** The current node type being lowered (for `base` resolution). Null outside a node method. */
    /**
     * Types whose impls declare more than one `ctor`, so their ctors are
     * overloads and must be emitted under distinct symbols. See [ctorSymbol].
     */
    private val ctorOverloadedTypes = mutableSetOf<String>()

    private var currentNodeType: String? = null
    /** The current impl receiver type (for implicit-self field access: bare `size` → `self.size`). */
    private var currentReceiverType: String? = null


    /** The member being lowered, so a bare call to it is not read as itself. */
    private var currentMemberName: String? = null

    /** Lowers an impl method into a free function `Type_method(self, ...)`. */
    private fun lowerMethod(typeName: String, method: FuncDecl): IrFunction {
        val savedNodeType = currentNodeType
        val savedMemberName = currentMemberName
        currentNodeType = typeName
        currentMemberName = method.name
        try {
            return lowerMethodInternal(typeName, method)
        } finally {
            currentNodeType = savedNodeType
            currentMemberName = savedMemberName
        }
    }

    private fun lowerMethodInternal(typeName: String, method: FuncDecl): IrFunction {
        val mangled = memberSymbol(typeName, method, overloadedCtors = ctorOverloadedTypes.contains(typeName))
        val symbol = table.lookupFunction(mangled)!!
        val previousOwner = currentTraceOwner
        currentTraceOwner = mangled
        knownEnumValues.clear()
        val savedLocalTypes = localTypes
        localTypes = mutableMapOf()
        table.pushScope()
        pushNameScope()
        val savedReactiveNames = reactiveNames.toSet()
        val savedLazyDependencies = lazyReactiveDependencies.toMap()
        reactiveNames.clear()
        lazyReactiveDependencies.clear()
        val mangledParams = symbol.params.map { (name, type) ->
            val m = registerName(name)
            val mutable = name != method.receiverName || method.receiverModifier != ParamModifier.SHARED
            table.defineVariable(VariableSymbol(name, type, mutable = mutable))
            m to type
        }
        val memberWitnessParams = mutableListOf<Pair<String, IrType>>()
        val unnamedReceiverTuple = method.contextualParams > 0 && method.receiverName == "__receiver0"
        val receiverTupleType = if (unnamedReceiverTuple) {
            IrType.Tuple(symbol.params.take(1 + method.contextualParams).map { it.second })
        } else null
        val receiverTuplePrelude = if (receiverTupleType != null) {
            val selfName = registerName("self")
            table.defineVariable(VariableSymbol("self", receiverTupleType, mutable = false))
            listOf(
                IrStmt.FinDecl(
                    selfName,
                    receiverTupleType,
                    IrExpr.TupleLit(
                        symbol.params.take(1 + method.contextualParams).map { (name, type) ->
                            IrExpr.Var(resolveName(name), type)
                        },
                        receiverTupleType,
                    ),
                ),
            )
        } else emptyList()
        contextualValues.addLast(
            ContextFrame(
                listOf(
                    if (receiverTupleType != null) IrExpr.Var(resolveName("self"), receiverTupleType)
                    else IrExpr.Var(resolveName(method.receiverName), IrType.Named(typeName)),
                ) + symbol.params.drop(1).take(method.contextualParams).map { (name, type) ->
                    IrExpr.Var(resolveName(name), type)
                },
                prefersMembers = false,
            ),
        )
        // A bounded pack's methods read its descriptors from the receiver. A
        // member's own clause about the pack's parameters (`where T: Step`)
        // asks more of the same descriptor, which names the concrete type.
        val packParams = packTypeParams[typeName].orEmpty()
        val memberBounds = Witnesses.bounds(method.whereClause, packParams)
        val bounds = LinkedHashMap(packWitnessBounds[typeName].orEmpty()
            .mapValues { (param, needs) -> needs + memberBounds[param].orEmpty() })
        val receiver = IrExpr.Var(resolveName(method.receiverName), IrType.Named(typeName))
        val sources = LinkedHashMap<String, IrExpr>(bounds.keys.associateWith { param -> IrExpr.Member(receiver, Witnesses.slot(param), IrType.Int) })
        // A bound on the type's parameter the pack carries no descriptor for
        // arrives after the written parameters, from the call site.
        for ((i, witness) in memberWitnesses[typeName to method.name].orEmpty().filter { it.passed }.withIndex()) {
            val slot = "__member_witness_$i"
            val mangled = registerName(slot)
            table.defineVariable(VariableSymbol(slot, IrType.Int, mutable = false))
            memberWitnessParams += mangled to IrType.Int
            val param = witness.param ?: continue
            sources[param] = IrExpr.Var(mangled, IrType.Int)
            bounds[param] = bounds[param].orEmpty() + witness.needs
        }
        val refs = method.params.associate { it.name to it.type } +
            (method.receiverName to TypeRef.Named(typeName, packParams.map { TypeRef.Named(it) }))
        val body = try {
            // A precompiled member keeps its signature - everything above - and
            // leaves its code to the package interface it was compiled into.
            if (method.precompiled) emptyList() else inWitnessScope(
                bounds,
                sources,
                packParams.toSet() + method.typeParams,
                refs,
                (method.returnType as? TypeAnnotation.Explicit)?.ref,
            ) { receiverTuplePrelude + lowerBody(method.body) }
        } finally {
            reactiveNames.clear()
            reactiveNames.addAll(savedReactiveNames)
            lazyReactiveDependencies.clear()
            lazyReactiveDependencies.putAll(savedLazyDependencies)
            contextualValues.removeLast()
            popNameScope()
            table.popScope()
            currentTraceOwner = previousOwner
            localTypes = savedLocalTypes
        }
        return IrFunction(
            mangled,
            mangledParams + memberWitnessParams,
            symbol.returnType,
            body,
            refParams = symbol.sharedParams + symbol.exclusiveParams + symbol.returnedParams + 0,
            isFailable = declaredFailable(method),
            exclusiveParams = symbol.exclusiveParams,
            variadicParam = variadicIndex(method.params, symbol.params),
            isPrecompiled = method.precompiled,
        )
    }

    /** A shared friend name scope, or null if no friend scopes encountered yet. */
    private var friendNameScope: MutableMap<String, String>? = null

    /** Guards a pending optional take needs in front of the statement holding it. */
    private val pendingBefore = mutableListOf<IrStmt>()

    /** Writes a pending optional take needs after that statement. */
    private val pendingAfter = mutableListOf<IrStmt>()

    /** Numbers the values a `return` holds while its pending writes run. */
    private var returnHoldCounter = 0

    /**
     * Records what moving out of an optional owes the optional (§17).
     *
     * `take opt.require()` and `opt.take()` hand the value to a new owner, so
     * the optional must not keep naming it. Emptying it rather than leaving it
     * pointing at a moved-from value is what keeps every optional either null
     * or valid. The guard goes in front because the read that follows is only
     * meaningful once the optional is known to hold something.
     */
    private fun emptyAfterTake(target: Expr, value: IrExpr) {
        if (value.type !is IrType.Nullable) return
        val owner = (target as? Expr.Identifier)?.name ?: return
        pendingBefore.add(
            IrStmt.Assert(
                IrExpr.Binary(value, IrBinaryOp.NEQ, IrExpr.Var("__null", IrType.Any), IrType.Bool),
                IrExpr.StringLiteral("took a value out of a null optional"),
            ),
        )
        pendingAfter.add(IrStmt.Assignment(resolveName(owner), intoNullable(IrExpr.Var("__null", IrType.Any), value.type)))
    }

    /**
     * The value `take opt.require()` or `opt.take()` moves out of [value], the
     * optional [target] names, typed as what it holds. An optional of a pack
     * or an array holds a pointer, and the backends' own move - `__take`,
     * which reads the place and leaves it null - empties it: emptying it
     * afterwards by assignment would free, as a replaced owner, the value
     * just handed on. Any other optional is emptied after the statement.
     */
    private fun takenFromOptional(target: Expr, value: IrExpr): IrExpr {
        val inner = (value.type as IrType.Nullable).inner
        val heldByPointer = value is IrExpr.Var && target is Expr.Identifier &&
            ((inner is IrType.Named && table.lookupStruct(inner.name)?.isBridge == false) || inner is IrType.Array)
        if (!heldByPointer) {
            emptyAfterTake(target, value)
            return IrExpr.NumCast(value, inner)
        }
        pendingBefore.add(
            IrStmt.Assert(
                IrExpr.Binary(value, IrBinaryOp.NEQ, IrExpr.Var("__null", IrType.Any), IrType.Bool),
                IrExpr.StringLiteral("took a value out of a null optional"),
            ),
        )
        return IrExpr.NumCast(IrExpr.Call("__take", listOf(value), value.type), inner)
    }

    /**
     * [value] stored into a place declared [declared]: a nullable place gets
     * an explicit conversion when the value is of another type (`x = 0`,
     * `x = null` for `x: Int?`). An assignment names only its target, so a
     * backend that represents `Int?` apart from `Int` learns the place's type
     * here.
     */
    private fun intoNullable(value: IrExpr, declared: IrType): IrExpr =
        if (declared is IrType.Nullable && value.type != declared) IrExpr.NumCast(value, declared) else value

    /**
     * Lowers a list of statements, handling friend scope blocks by sharing
     * a name scope across all friend scopes in the same body.
     */
    private fun lowerBody(stmts: List<Stmt>): List<IrStmt> {
        val hasScopes = stmts.any { it is Stmt.Scope && it.shared }
        val savedFriendScope = friendNameScope

        if (hasScopes) {
            friendNameScope = mutableMapOf()
        }

        // Bindings that persist from one scope block to the next.
        val friendSymbols = mutableMapOf<String, VariableSymbol>()

        val result = mutableListOf<IrStmt>()
        for (stmt in stmts) {
            if (stmt is Stmt.Scope && stmt.shared) {
                // Push the shared scope name scope + symbol table scope
                table.pushScope()
                nameScopes.addLast(friendNameScope!!)
                // Restore bindings left by an earlier scope in this body
                for ((_, sym) in friendSymbols) table.defineVariable(sym)
                val lowered = stmt.body.map { lowerStmt(it) }
                // Hand them on to the next scope in this body
                table.exportCurrentScope(friendSymbols)
                nameScopes.removeLast()
                table.popScope()
                result.addAll(lowered)
            } else {
                // A statement's own pending work must not fall into a block
                // nested inside it, so each body starts from an empty pair.
                val outerBefore = pendingBefore.toList()
                val outerAfter = pendingAfter.toList()
                pendingBefore.clear()
                pendingAfter.clear()
                val lowered = lowerStmt(stmt)
                result.addAll(pendingBefore)
                val returned = (lowered as? IrStmt.Return)?.value
                if (returned != null && pendingAfter.isNotEmpty()) {
                    // `return opt.take()` of a scalar: nothing runs after a
                    // return, so the value is held, the optional emptied, then
                    // the value returned - by the binding, which owns it.
                    val held = "__returned_${returnHoldCounter++}"
                    val owns = (stmt as? Stmt.Return)?.value?.let { ownsBinding(TypeAnnotation.Inferred, it, returned) } ?: false
                    result.add(IrStmt.FinDecl(held, returned.type, returned, ownsValue = owns))
                    result.addAll(pendingAfter)
                    result.add(IrStmt.Return(IrExpr.Var(held, returned.type)))
                } else {
                    result.add(lowered)
                    result.addAll(pendingAfter)
                }
                pendingBefore.clear()
                pendingBefore.addAll(outerBefore)
                pendingAfter.clear()
                pendingAfter.addAll(outerAfter)
            }
        }

        friendNameScope = savedFriendScope
        return result
    }

    /**
     * Applies the implicit copy a `Copy` value gets when it is used by value.
     *
     * `var b = a` on a `Copy` pack has to leave `a` and `b` independent - that
     * is what `Copy` means. A primitive already copies because it is passed by
     * value; an aggregate is a pointer, so it needs one made.
     *
     * Only a *named* value is copied. A temporary has no other owner, so there
     * is nothing to duplicate away from.
     */
    private fun ctorResultBody(fresh: IrStmt.VarDecl, self: IrExpr.Var, call: IrExpr, declared: IrType): List<IrStmt> {
        val result = IrExpr.Var("__constructor_result", declared)
        val body = mutableListOf<IrStmt>(fresh, IrStmt.FinDecl(result.name, declared, call))
        if (declared == self.type) body += IrStmt.If(
            IrExpr.Binary(self, IrBinaryOp.EQ, result, IrType.Bool),
            listOf(IrStmt.ExprStmt(IrExpr.Call("__take", listOf(self), self.type))), null)
        body += IrStmt.Return(result)
        return body
    }

    private fun ownsBinding(annotation: TypeAnnotation, source: Expr, lowered: IrExpr): Boolean {
        if ((annotation as? TypeAnnotation.Explicit)?.ref is TypeRef.Reference) return false
        if (source is Expr.Isolated && source.op.isBorrow) return false
        if ((source is Expr.Member || source is Expr.Index || source is Expr.Deref) &&
            !(lowered is IrExpr.Call && lowered.name == "__isolated")) return false
        if (lowered is IrExpr.Var || lowered is IrExpr.Member || lowered is IrExpr.Index) return false
        if (lowered is IrExpr.Call && lowered.name == "__deref") return false
        // `inject T` answers the program's one instance, which the container
        // keeps for the program's lifetime; a binding only names it.
        if (lowered is IrExpr.Call && lowered.name == "__inject") return false
        // A conditional owns its value only when every branch does: a branch
        // that names a place it did not copy hands back a value that place
        // still owns, and freeing it here would free it twice.
        if (lowered is IrExpr.IfExpr && (leavesPlace(lowered.thenExpr) || leavesPlace(lowered.elseExpr))) return false
        if (borrowsResult(lowered)) return false
        if (lowered is IrExpr.MethodCall && (lowered.target.type as? IrType.Named)?.let {
                borrowedRef(table.lookupSpecMethod(it.name, lowered.name)?.returnTypeRef)
            } == true) return false
        return when (lowered.type) {
            is IrType.Named -> {
                val name = (lowered.type as IrType.Named).name
                table.lookupStruct(name)?.isBridge == false || table.lookupSpec(name) != null || table.lookupSlot(name) != null
            }
            is IrType.Pointer -> lowered is IrExpr.Call && lowered.name in setOf("__alloc", "__allocBuffer", "__take")
            is IrType.Array -> true
            is IrType.Function -> true
            is IrType.Nullable -> ((lowered.type as IrType.Nullable).inner as? IrType.Named)?.let { table.lookupStruct(it.name)?.isBridge == false } == true
            else -> false
        }
    }

    /** Whether returning [value] would hand the caller something this function does not own. */
    private fun returnsUnownedPlace(value: Expr): Boolean = when (value) {
        is Expr.Grouping -> returnsUnownedPlace(value.expr)
        is Expr.Member, is Expr.Index, is Expr.Deref -> true
        is Expr.Identifier -> table.variableScopeIndex(value.name) == 0
        else -> false
    }

    /** Whether [expr] yields a value some place still owns (directly or through a branch). */
    private fun leavesPlace(expr: IrExpr): Boolean = when (expr) {
        is IrExpr.Var, is IrExpr.Member, is IrExpr.Index -> true
        is IrExpr.IfExpr -> leavesPlace(expr.thenExpr) || leavesPlace(expr.elseExpr)
        is IrExpr.Call -> expr.name == "__deref" || borrowsResult(expr)
        else -> false
    }

    private fun withBindingCopy(annotation: TypeAnnotation, source: Expr, lowered: IrExpr): IrExpr {
        if ((annotation as? TypeAnnotation.Explicit)?.ref is TypeRef.Reference ||
            (source is Expr.Isolated && source.op.isBorrow)) return lowered
        return withImplicitCopy(source, lowered)
    }

    private fun borrowsResult(expr: IrExpr): Boolean {
        return when (expr) {
            is IrExpr.Call -> borrowedRef(table.lookupFunction(expr.name)?.returnTypeRef)
            is IrExpr.CatchExpr -> borrowsResult(expr.expr)
            is IrExpr.NumCast -> borrowsResult(expr.value)
            else -> false
        }
    }

    /**
     * Whether a declared result type hands back a borrow rather than a value
     * the caller owns: `T&`, a failable `T& ?! E`, or an optional borrow
     * `V&|self|?` (R-11's accessors) - nothing of which the caller may free.
     */
    private fun borrowedRef(ref: TypeRef?): Boolean = when (ref) {
        is TypeRef.Reference -> true
        is TypeRef.Failable -> borrowedRef(ref.ok)
        is TypeRef.Nullable -> borrowedRef(ref.inner)
        else -> false
    }

    private fun withImplicitCopy(source: Expr, lowered: IrExpr): IrExpr {
        // A conditional binds whichever branch it took, so each branch is bound
        // as it would be on its own: a place of a copyable type is copied there.
        if (source is Expr.Grouping) return withImplicitCopy(source.expr, lowered)
        if (source is Expr.IfExpr && lowered is IrExpr.IfExpr) {
            return lowered.copy(
                thenExpr = withImplicitCopy(source.thenExpr, lowered.thenExpr),
                elseExpr = withImplicitCopy(source.elseExpr, lowered.elseExpr),
            )
        }
        if (source !is Expr.Identifier && source !is Expr.Member && source !is Expr.Index && source !is Expr.Deref) return lowered
        if (lowered.type is IrType.Function) return IrExpr.Call("__isolated", listOf(lowered), lowered.type)
        // A value of a type parameter is an erased slot that may point at a
        // pack. Where it is used by value, the checker has required `T: Copy`
        // (OWNERSHIP_BORROWING_DIP §20), or the place is one this code does not
        // own; either way the copy is the concrete type's clone, through the
        // descriptor, so the two owners never share one allocation.
        witnessParamOf(source)?.let { param ->
            if (Witnesses.CLONE in witnessBounds[param].orEmpty()) {
                return witnessCall(WITNESS_CLONE, listOf(witnessSources.getValue(param), lowered), lowered.type)
            }
        }
        val name = (lowered.type as? IrType.Named)?.name ?: return lowered
        if (table.lookupEnum(name) != null || table.lookupFail(name) != null) return lowered
        if (!table.conformsTo(name, "Copy")) return lowered
        return IrExpr.Call("__isolated", listOf(lowered), lowered.type)
    }

    /**
     * The in-place call a `op=` should become, or null to keep the desugaring.
     *
     * `a += b` reaches the lowerer as `a = a + b` (the parser has no types to
     * decide with), with the original operator kept on the statement. When the
     * receiver's type declares `oper+=` this rebuilds the call it asked for, so
     * an in-place operator is not silently replaced by build-and-assign.
     */
    private fun inPlaceCompound(
        compoundOp: TokenType?,
        desugared: Expr,
        targetType: IrType?,
    ): IrStmt? {
        val op = compoundOp ?: return null
        val named = targetType as? IrType.Named ?: return null
        val binary = desugared as? Expr.Binary ?: return null
        val member = compoundAssignName(op) ?: return null
        val receiver = lowerExpr(binary.left)
        val operand = lowerExpr(binary.right)
        val mangled = table.lookupOperator(named.name, member, operandKeyOf(operand.type), literalOperandOf(binary.right))
            ?: return null
        val func = table.lookupFunction(mangled) ?: return null
        return IrStmt.ExprStmt(IrExpr.Call(mangled, listOf(receiver, operandAt(func = func, operand = operand)), func.returnType))
    }

    /**
     * An operator's operand read at the type its member declares, when it is an
     * untyped literal still at its default width: `v * 0.5` on a vector of
     * `Double` passes a `Double`, which is the overload the lookup chose for it.
     * Any other operand is passed as it is.
     */
    private fun operandAt(operand: IrExpr, func: FunctionSymbol): IrExpr {
        val wanted = func.params.getOrNull(1)?.second ?: return operand
        if (wanted == operand.type || !IrType.isNumeric(wanted) || !IrType.isNumeric(operand.type)) return operand
        if (!isUntypedIntConstant(operand)) return operand
        return coerceToFloat(operand, wanted)
    }

    /** `PLUS` → `oper+=`, and the rest of the compound-assignment family. */
    private fun compoundAssignName(op: TokenType): String? = when (op) {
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
     * Iterator-backed `for … with index` loops are represented as a reset plus
     * `while`, so their ordinal must be advanced even when the body continues.
     * Rewrite only continues targeting this generated loop; nested loops own
     * their own continue statements.
     */
    /**
     * `for x in xs` over an `Indexed` collection: by position.
     *
     * The collection is evaluated once. `xs.size` is read before every row, so
     * a body that removes elements ends the walk rather than reading past the
     * end, and the row is `xs.get(i)`. Both are lowered from the calls a
     * program writing them out would make, so a collection seen through a spec
     * dispatches exactly as such a call does.
     */
    private fun lowerIndexedWalk(stmt: Stmt.For, iterable: IrExpr, element: IrType): IrStmt {
        val line = stmt.line
        val column = stmt.column
        table.pushScope()
        pushNameScope()
        // Named after the loop's position: a nested walk is written elsewhere,
        // so its names cannot collide with these.
        val collectionName = "__walked_${line}_$column"
        val positionName = "__walk_at_${line}_$column"
        val collection = registerName(collectionName)
        table.defineVariable(VariableSymbol(collectionName, iterable.type, mutable = false))
        val position = registerName(positionName)
        table.defineVariable(VariableSymbol(positionName, IrType.Int, mutable = true))
        val walked = Expr.Identifier(collectionName, line, column)
        val size = lowerExpr(Expr.Member(walked, "size", line, column))
        val read = lowerExpr(Expr.MethodCall(walked, "get", listOf(Expr.Identifier(positionName, line, column)), line, column))
        val row = registerName(stmt.name)
        table.defineVariable(VariableSymbol(stmt.name, element, mutable = false))
        val index = stmt.indexName?.let { name ->
            val registered = registerName(name)
            table.defineVariable(VariableSymbol(name, IrType.Int, mutable = false))
            registered
        }
        val body = rewriteContinuesForIndex(lowerBody(stmt.body), position, stmt.label)
        popNameScope()
        table.popScope()
        val at = IrExpr.Var(position, IrType.Int)
        val advance = IrStmt.Assignment(
            position,
            IrExpr.Binary(at, IrBinaryOp.ADD, IrExpr.IntLiteral(1), IrType.Int),
        )
        val rowBindings = listOfNotNull(
            IrStmt.FinDecl(row, element, read),
            index?.let { IrStmt.FinDecl(it, IrType.Int, at) },
        )
        return IrStmt.Scope(
            listOf(
                IrStmt.FinDecl(collection, iterable.type, iterable),
                IrStmt.VarDecl(position, IrType.Int, IrExpr.IntLiteral(0), valueMutable = true),
                IrStmt.While(
                    IrExpr.Binary(at, IrBinaryOp.LT, size, IrType.Bool),
                    rowBindings + body + advance,
                    stmt.label,
                ),
            ),
        )
    }

    /**
     * [stmts] with every `continue` of the loop labelled [label] advancing
     * [index] first, as falling off the end of the body does.
     *
     * Inside a nested loop a bare `continue` is that loop's own, but one naming
     * [label] still leaves for this loop's next row - and skipping the advance
     * there would repeat the row forever.
     */
    private fun rewriteContinuesForIndex(
        stmts: List<IrStmt>,
        index: String,
        label: String?,
        nested: Boolean = false,
    ): List<IrStmt> = stmts.map { stmt -> rewriteContinueForIndex(stmt, index, label, nested) }

    private fun rewriteContinueForIndex(stmt: IrStmt, index: String, label: String?, nested: Boolean): IrStmt {
        val increment = IrStmt.Assignment(
            index,
            IrExpr.Binary(
                IrExpr.Var(index, IrType.Int),
                IrBinaryOp.ADD,
                IrExpr.IntLiteral(1),
                IrType.Int,
            ),
        )
        fun inner(body: List<IrStmt>) =
            if (label == null) body else rewriteContinuesForIndex(body, index, label, nested = true)
        fun same(body: List<IrStmt>) = rewriteContinuesForIndex(body, index, label, nested)
        return when (stmt) {
            is IrStmt.Continue -> {
                val ours = if (stmt.label == null) !nested else stmt.label == label
                if (ours) IrStmt.Scope(listOf(increment, stmt)) else stmt
            }
            is IrStmt.While -> stmt.copy(body = inner(stmt.body))
            is IrStmt.For -> stmt.copy(body = inner(stmt.body))
            is IrStmt.ForEach -> stmt.copy(body = inner(stmt.body))
            is IrStmt.Loop -> stmt.copy(body = inner(stmt.body))
            is IrStmt.If -> stmt.copy(
                thenBranch = same(stmt.thenBranch),
                elseBranch = stmt.elseBranch?.let(::same),
            )
            is IrStmt.Scope -> stmt.copy(body = same(stmt.body))
            is IrStmt.When -> stmt.copy(
                branches = stmt.branches.map { branch -> branch.copy(body = same(branch.body)) },
                elseBranch = stmt.elseBranch?.let(::same),
            )
            is IrStmt.Try -> stmt.copy(
                body = same(stmt.body),
                catchBody = stmt.catchBody?.let(::same),
            )
            else -> stmt
        }
    }

    /**
     * The optional bindings a test has proven non-null here, each with the
     * binding it was proven for - kept exactly as `TypeResolver` keeps them
     * ([OptionalNarrowing], TYPE_DIP §2.1), so a read it typed as `T` is
     * lowered as one.
     */
    private var narrowed: Map<String, VariableSymbol> = emptyMap()

    private fun narrowedBy(condition: Expr, outcome: Boolean): Map<String, VariableSymbol> =
        OptionalNarrowing.proven(condition, outcome).mapNotNull { name ->
            table.lookupVariable(name)?.takeIf(OptionalNarrowing::narrowable)?.let { name to it }
        }.toMap()

    private inline fun <R> narrowing(condition: Expr, outcome: Boolean, block: () -> R): R {
        val saved = narrowed
        narrowed = saved + narrowedBy(condition, outcome)
        try {
            return block()
        } finally {
            narrowed = saved
        }
    }

    /** A lambda's body starts with nothing narrowed and proves nothing outside it. */
    private inline fun <R> unnarrowed(block: () -> R): R {
        val saved = narrowed
        narrowed = emptyMap()
        try {
            return block()
        } finally {
            narrowed = saved
        }
    }

    /** The optional `.require()` / `.take()` asks: its receiver, read without narrowing. */
    private fun lowerUnwrapReceiver(target: Expr): IrExpr {
        val name = (target as? Expr.Identifier)?.name ?: return lowerExpr(target)
        val saved = narrowed
        narrowed = saved - name
        try {
            return lowerExpr(target)
        } finally {
            narrowed = saved
        }
    }

    /** The binding [name] names, if a test proved it non-null here. */
    private fun narrowedBinding(name: String): VariableSymbol? =
        narrowed[name]?.takeIf { it === table.lookupVariable(name) }

    private fun lowerStmt(stmt: Stmt): IrStmt {
        val saved = narrowed
        val lowered = lowerStmtInner(stmt)
        // Only an `if` that cannot fall through one way proves something for
        // the rest of the block.
        narrowed = saved + ((stmt as? Stmt.If)?.let { narrowedAfter(it) } ?: emptyMap())
        return lowered
    }

    private fun narrowedAfter(stmt: Stmt.If): Map<String, VariableSymbol> {
        val thenExits = OptionalNarrowing.exits(stmt.thenBranch)
        val elseExits = stmt.elseBranch?.let(OptionalNarrowing::exits) ?: false
        return when {
            thenExits && !elseExits -> narrowedBy(stmt.condition, false)
            elseExits && !thenExits -> narrowedBy(stmt.condition, true)
            else -> emptyMap()
        }
    }

    private fun lowerStmtInner(stmt: Stmt): IrStmt {
        return when (stmt) {
            // Injection removes every body import; the validator rejects any left.
            is Stmt.Import -> IrStmt.Scope(emptyList())
            is Stmt.VarDecl -> {
                val init = expecting((stmt.type as? TypeAnnotation.Explicit)?.ref) {
                    withBindingCopy(
                        stmt.type,
                        stmt.initializer,
                        literalAtDeclaredType(stmt.initializer, typeAnnotationOrNull(stmt.type))
                            ?: coerceToFloat(lowerExpr(stmt.initializer), typeAnnotationOrNull(stmt.type)),
                    )
                }
                declareRef(stmt.name, stmt.type, stmt.initializer)
                val type = resolveTypeAnnotation(stmt.type, init)
                val mangled = registerLocal(stmt.name, type)
                table.defineVariable(VariableSymbol(stmt.name, type, mutable = true))
                if (init is IrExpr.EnumLiteral) knownEnumValues[mangled] = init else knownEnumValues.remove(mangled)
                IrStmt.VarDecl(mangled, type, init, valueMutable = stmt.valueMutable, lazy = stmt.lazy, ownsValue = ownsBinding(stmt.type, stmt.initializer, init))
            }
            is Stmt.FinDecl -> {
                val init = expecting((stmt.type as? TypeAnnotation.Explicit)?.ref) {
                    withBindingCopy(
                        stmt.type,
                        stmt.initializer,
                        literalAtDeclaredType(stmt.initializer, typeAnnotationOrNull(stmt.type))
                            ?: coerceToFloat(lowerExpr(stmt.initializer), typeAnnotationOrNull(stmt.type)),
                    )
                }
                declareRef(stmt.name, stmt.type, stmt.initializer)
                val type = resolveTypeAnnotation(stmt.type, init)
                val mangled = registerLocal(stmt.name, type)
                table.defineVariable(VariableSymbol(stmt.name, type, mutable = false))
                if (init is IrExpr.EnumLiteral) knownEnumValues[mangled] = init else knownEnumValues.remove(mangled)
                if (stmt.lazy) registerLazyReactiveDependencies(mangled, init)
                IrStmt.FinDecl(mangled, type, init, lazy = stmt.lazy, ownsValue = ownsBinding(stmt.type, stmt.initializer, init))
            }
            is Stmt.LetDecl -> {
                val init = expecting((stmt.type as? TypeAnnotation.Explicit)?.ref) {
                    withBindingCopy(
                        stmt.type,
                        stmt.initializer,
                        literalAtDeclaredType(stmt.initializer, typeAnnotationOrNull(stmt.type))
                            ?: coerceToFloat(lowerExpr(stmt.initializer), typeAnnotationOrNull(stmt.type)),
                    )
                }
                declareRef(stmt.name, stmt.type, stmt.initializer)
                val type = resolveTypeAnnotation(stmt.type, init)
                val mangled = registerLocal(stmt.name, type)
                table.defineVariable(VariableSymbol(stmt.name, type, mutable = false))
                if (init is IrExpr.EnumLiteral) knownEnumValues[mangled] = init else knownEnumValues.remove(mangled)
                if (stmt.lazy) registerLazyReactiveDependencies(mangled, init)
                IrStmt.LetDecl(mangled, type, init, lazy = stmt.lazy, ownsValue = ownsBinding(stmt.type, stmt.initializer, init))
            }
            is Stmt.DeepInlineBlock -> error("DeepInlineBlock should have been resolved by CTCE before IR generation")
            is Stmt.NoInline -> lowerStmt(stmt.stmt)
            is Stmt.InlineBlock -> error("InlineBlock should have been resolved by CTCE before IR generation")
            is Stmt.InlineFor -> error("InlineFor should have been resolved by CTCE before IR generation")
            is Stmt.InlineFin -> error("InlineFin should have been resolved by CTCE before IR generation")
            is Stmt.InlineLet -> error("InlineLet should have been resolved by CTCE before IR generation")
            is Stmt.InlineVar -> error("InlineVar should have been resolved by CTCE before IR generation")
            is Stmt.InlineAssignment -> error("InlineAssignment should have been resolved by CTCE before IR generation")
            is Stmt.Assignment -> {
                val name = resolveName(stmt.name)
                // `v += x` where `v`'s type declares an in-place `oper+=`: call it
                // instead of the `v = v + x` the parser desugared to. A `Matrix`
                // that adds into itself allocates nothing; without this its
                // declared operator would never run.
                inPlaceCompound(stmt.compoundOp, stmt.value, table.lookupVariable(stmt.name)?.type)
                    ?.let { return it }
                val declared = table.lookupVariable(stmt.name)?.type ?: IrType.Any
                val value = intoNullable(coerceToFloat(lowerExpr(stmt.value), declared), declared)
                knownEnumValues.remove(name)
                IrStmt.Assignment(name, value)
            }
            is Stmt.Exchange -> {
                val left = lowerExpr(stmt.left)
                val right = lowerExpr(stmt.right)
                for (place in listOf(left, right)) if (place is IrExpr.Var) knownEnumValues.remove(place.name)
                IrStmt.Exchange(left, right)
            }
            is Stmt.IndexAssign -> {
                // `p.*[i] = v` writes the i-th slot; see [bufferPointerTarget].
                val target = lowerExpr(bufferPointerTarget(stmt.target) ?: stmt.target)
                val tt = target.type
                // User-defined index-assign operator (`oper[]=`) on a struct → Type_indexSet(self, i, v).
                if (tt is IrType.Named) {
                    val mangled = table.lookupMethod(tt.name, "indexSet")
                    if (mangled != null) {
                        // The operator's parameters read the receiver's arguments,
                        // so `m[3] = 3.5` on a `HashMap<Int, Double>` passes a
                        // Double, not the literal's own width.
                        val typed = instantiateMember(table, tt, table.lookupFunction(mangled)!!)
                        val index = coerceToFloat(lowerExpr(stmt.index), typed.params.getOrNull(1)?.second ?: IrType.Any)
                        val value = coerceToFloat(lowerExpr(stmt.value), typed.params.getOrNull(2)?.second ?: IrType.Any)
                        return IrStmt.ExprStmt(IrExpr.Call(mangled, listOf(target, index, value), IrType.Unit))
                    }
                    val required = table.lookupSpecMethod(tt.name, "indexSet")?.let { instantiateSpecMember(table, tt, it) }
                    if (required != null) {
                        val index = coerceToFloat(lowerExpr(stmt.index), required.paramTypes.getOrNull(0) ?: IrType.Any)
                        val value = coerceToFloat(lowerExpr(stmt.value), required.paramTypes.getOrNull(1) ?: IrType.Any)
                        return IrStmt.ExprStmt(IrExpr.MethodCall(target, "indexSet", listOf(index, value), IrType.Unit))
                    }
                }
                val index = lowerExpr(stmt.index)
                val element = when (tt) {
                    is IrType.Array -> tt.element
                    is IrType.Pointer -> tt.inner
                    is IrType.Map -> tt.value
                    else -> IrType.Any
                }
                // Storing a place of a `Copy` type stores a copy of it, as binding
                // one does: otherwise the slot and the place share one value, and
                // whichever is freed first leaves the other dangling.
                val value = withImplicitCopy(stmt.value, coerceToFloat(lowerExpr(stmt.value), element))
                IrStmt.IndexAssign(target, index, value)
            }
            is Stmt.DerefAssign -> {
                val target = lowerExpr(stmt.target)
                val value = lowerExpr(stmt.value)
                IrStmt.ExprStmt(IrExpr.Call("__derefAssign", listOf(target, value), IrType.Unit))
            }
            is Stmt.MemberAssign -> {
                val target = autoDerefMemberTarget(lowerExpr(stmt.target), stmt.name, method = false)
                val owner = target.type as? IrType.Named
                val struct = owner?.let { table.lookupStruct(it.name) }
                val field = struct?.field(stmt.name)
                // A field declared as a type parameter holds the target's argument
                // for it, as the matching member read is typed.
                val fieldType = field?.let { instantiateField(struct, owner, it) }
                // As for an element: a field given a place of a `Copy` type gets
                // a copy. The checker inserts it in the entry file; a sibling
                // module compiles as a library, and relied on it in vain.
                val value = withImplicitCopy(stmt.value, coerceToFloat(lowerExpr(stmt.value), fieldType ?: IrType.Any))
                IrStmt.MemberAssign(target, stmt.name, value)
            }
            is Stmt.Return -> IrStmt.Return(
                stmt.value?.let { value ->
                    val lowered = expecting(currentReturnRef) { coerceToFloat(lowerExpr(value), currentReturnType) }
                    // A returned value belongs to the caller. A place the function
                    // does not own - a global like `Entity::invalid`, a field, an
                    // element - is handed over as a copy when its type copies, or
                    // the caller would free the original.
                    if (returnsUnownedPlace(value) && currentReturnRef !is TypeRef.Reference) withImplicitCopy(value, lowered) else lowered
                },
            )
            is Stmt.ExprStmt -> IrStmt.ExprStmt(lowerExpr(stmt.expr))
            is Stmt.If -> {
                val cond = lowerExpr(stmt.condition)
                val thenBranch = narrowing(stmt.condition, true) { lowerScopedBody(stmt.thenBranch) }
                val elseBranch = stmt.elseBranch?.let { narrowing(stmt.condition, false) { lowerScopedBody(it) } }
                IrStmt.If(cond, thenBranch, elseBranch)
            }
            is Stmt.InlineIf -> error(
                "line ${stmt.line}: 'inline if' condition was not decidable at compile time" +
                    (currentTraceOwner?.let { " in '$it'" } ?: ""),
            )
            is Stmt.DeepInlineIf -> error("DeepInlineIf should have been resolved by CTCE before IR generation")
            is Stmt.Scope -> {
                table.pushScope()
                pushNameScope()
                val stmts = lowerBody(stmt.body)
                popNameScope()
                table.popScope()
                IrStmt.Scope(stmts)
            }
            is Stmt.Assert -> {
                val cond = lowerExpr(stmt.condition)
                val msg = lowerExpr(stmt.message)
                IrStmt.Assert(cond, msg)
            }
            is Stmt.Trace -> {
                val level = lowerExpr(stmt.level ?: defaultTraceLevel(stmt.line))
                val displayLevel = (level as? IrExpr.Var)?.let { knownEnumValues[it.name] } ?: level
                val msg = lowerExpr(stmt.message)
                if (stmt.liftBody) {
                    liftTrace(level, displayLevel, msg, table.lookupEnum("LogLevel").orEmpty())
                } else {
                    IrStmt.Trace(
                        level,
                        msg,
                        table.lookupEnum("LogLevel").orEmpty(),
                        direct = true,
                        showLevel = stmt.explicitLevel,
                        displayLevel = displayLevel,
                    )
                }
            }
            is Stmt.While -> {
                val cond = lowerExpr(stmt.condition)
                table.pushScope()
                pushNameScope()
                val body = narrowing(stmt.condition, true) { lowerBody(stmt.body) }
                popNameScope()
                table.popScope()
                IrStmt.While(cond, body, stmt.label)
            }
            is Stmt.For -> {
                val range = stmt.iterable as? Expr.Range
                // A range of any other `Step` type walks by row index (RANGE_DIP §6),
                // and so does a `Range<T>` value.
                val walked = table.lookupRangeBounds(stmt.iterable)?.let { resolveType(it, scopeTypeParams) }
                if (range != null && walked != null && walked != IrType.Int) return lowerWalk(stmt, range)
                if (range == null && walked != null) return lowerWalk(stmt, null)
                if (range != null) {
                    val start = lowerExpr(range.from)
                    val end = lowerExpr(range.to)
                    val writtenStep = stmt.step?.let { lowerExpr(it) }
                    // The bounds and the step are evaluated once, in that order,
                    // and the step must move forward even for an empty range.
                    val prelude = mutableListOf<IrStmt>()
                    val step = writtenStep?.let { lowered ->
                        fun held(source: String, value: IrExpr): IrExpr {
                            val name = registerName(source)
                            table.defineVariable(VariableSymbol(source, value.type, mutable = false))
                            prelude += IrStmt.FinDecl(name, value.type, value)
                            return IrExpr.Var(name, value.type)
                        }
                        val n = walkCounter++
                        val heldStart = held("__for${n}_start", start)
                        val heldEnd = held("__for${n}_end", end)
                        val heldStep = held("__for${n}_step", lowered)
                        prelude += IrStmt.If(
                            IrExpr.Binary(heldStep, IrBinaryOp.LTE, IrExpr.IntLiteral(0), IrType.Bool),
                            listOf(
                                IrStmt.ExprStmt(
                                    IrExpr.Call(
                                        "__panic",
                                        listOf(IrExpr.StringLiteral("the step 'by ${stepText(stmt.step)}' does not move the range forward")),
                                        IrType.Nothing,
                                    ),
                                ),
                            ),
                            null,
                        )
                        Triple(heldStart, heldEnd, heldStep)
                    }
                    table.pushScope()
                    pushNameScope()
                    val counter = registerName(stmt.name)
                    table.defineVariable(VariableSymbol(stmt.name, IrType.Int, mutable = true))
                    val index = stmt.indexName?.let { name ->
                        val registered = registerName(name)
                        table.defineVariable(VariableSymbol(name, IrType.Int, mutable = false))
                        registered
                    }
                    val body = lowerBody(stmt.body)
                    popNameScope()
                    table.popScope()
                    val loop = IrStmt.For(
                        counter,
                        step?.first ?: start,
                        step?.second ?: end,
                        range.inclusive,
                        body,
                        step = step?.third,
                        descending = range.descending,
                        label = stmt.label,
                        indexName = index,
                    )
                    if (prelude.isEmpty()) loop else IrStmt.Scope(prelude + loop)
                } else {
                    // For-in over a non-range iterable (array, flow, channel): for-each.
                    val iterable = lowerExpr(stmt.iterable)
                    // An iterator walks itself: `for row in query` positions it,
                    // asks whether there is a row, and binds the one there is.
                    // This is how anything implementing `Iterator` is walked -
                    // `loop` is for repeating, not for iterating.
                    val iteratorElement = (iterable.type as? IrType.Named)?.name?.let { owner ->
                        table.lookupMethod(owner, "next")
                            ?.let { table.lookupFunction(it) }
                            ?.takeIf { table.lookupMethod(owner, "hasNext") != null }
                            ?.returnType
                    }
                    if (iteratorElement != null) {
                        // Walked here rather than as a `ForEach`, whose element
                        // comes from a collection this is not one of.
                        table.pushScope()
                        pushNameScope()
                        val row = registerName(stmt.name)
                        table.defineVariable(VariableSymbol(stmt.name, iteratorElement, mutable = false))
                        val index = stmt.indexName?.let { name ->
                            val registered = registerName(name)
                            table.defineVariable(VariableSymbol(name, IrType.Int, mutable = false))
                            registered
                        }
                        val bind = IrStmt.VarDecl(
                            row,
                            iteratorElement,
                            iteratorCall(iterable, "next", iteratorElement),
                        )
                        val body = lowerBody(stmt.body).let { lowered ->
                            if (index == null) lowered else rewriteContinuesForIndex(lowered, index, stmt.label)
                        }
                        popNameScope()
                        table.popScope()
                        val reset = IrStmt.ExprStmt(iteratorCall(iterable, "reset", IrType.Unit))
                        val cond = iteratorCall(iterable, "hasNext", IrType.Bool)
                        val indexDecl = index?.let {
                            IrStmt.VarDecl(it, IrType.Int, IrExpr.IntLiteral(0), valueMutable = true)
                        }
                        val indexIncrement = index?.let {
                            IrStmt.Assignment(
                                it,
                                IrExpr.Binary(
                                    IrExpr.Var(it, IrType.Int),
                                    IrBinaryOp.ADD,
                                    IrExpr.IntLiteral(1),
                                    IrType.Int,
                                ),
                            )
                        }
                        IrStmt.Scope(listOfNotNull(reset, indexDecl, IrStmt.While(cond, listOf(bind) + body + listOfNotNull(indexIncrement), stmt.label)))
                    } else if (indexedElementType(table, iterable.type) != null) {
                        lowerIndexedWalk(stmt, iterable, indexedElementType(table, iterable.type)!!)
                    } else {
                    val elemType = when (val type = iterable.type) {
                        is IrType.Array -> type.element
                        is IrType.Set -> type.element
                        else -> IrType.Any
                    }
                    table.pushScope()
                    pushNameScope()
                    val elem = registerName(stmt.name)
                    table.defineVariable(VariableSymbol(stmt.name, elemType, mutable = false))
                    val savedElementRef = declaredRefs[stmt.name]
                    val elementRef = elementRefOf(declaredRefOf(stmt.iterable))
                    if (elementRef == null) declaredRefs.remove(stmt.name) else declaredRefs[stmt.name] = elementRef
                    val index = stmt.indexName?.let { name ->
                        val registered = registerName(name)
                        table.defineVariable(VariableSymbol(name, IrType.Int, mutable = false))
                        registered
                    }
                    val body = lowerBody(stmt.body)
                    if (savedElementRef == null) declaredRefs.remove(stmt.name) else declaredRefs[stmt.name] = savedElementRef
                    popNameScope()
                    table.popScope()
                    IrStmt.ForEach(elem, iterable, body, indexName = index, label = stmt.label)
                    }
                }
            }
            is Stmt.Loop -> {
                table.pushScope()
                pushNameScope()
                val body = lowerBody(stmt.body)
                popNameScope()
                table.popScope()
                if (stmt.iterable != null) {
                    // `loop iterable { body }` → iterable.reset(); while iterable.hasNext() { body }
                    val iter = lowerExpr(stmt.iterable)
                    val reset = IrStmt.ExprStmt(iteratorCall(iter, "reset", IrType.Unit))
                    val cond = iteratorCall(iter, "hasNext", IrType.Bool)
                    IrStmt.Scope(listOf(reset, IrStmt.While(cond, body, stmt.label)))
                } else {
                    IrStmt.Loop(body, stmt.label)
                }
            }
            is Stmt.Break -> IrStmt.Break(stmt.label)
            is Stmt.Continue -> IrStmt.Continue(stmt.label)
            is Stmt.Defer -> IrStmt.Defer(lowerScopedBody(stmt.body), stmt.onFail, stmt.suppress)
            is Stmt.RemDecl -> {
                val init = lowerExpr(stmt.initializer)
                val type = resolveTypeAnnotation(stmt.type, init)
                val mangled = registerLocal(stmt.name, type)
                table.defineVariable(
                    VariableSymbol(
                        stmt.name,
                        type,
                        mutable = stmt.binding.nameRebindable,
                        valueMutable = stmt.binding.valueMutable,
                    ),
                )
                reactiveNames.add(stmt.name)
                val lifetime = when (stmt.kind) {
                    ReactiveKind.REMEMBER -> IrStmt.ReactiveLifetime.REMEMBER
                    ReactiveKind.RETAIN -> IrStmt.ReactiveLifetime.RETAIN
                    ReactiveKind.PRESERVE -> IrStmt.ReactiveLifetime.PRESERVE
                }
                when (stmt.binding) {
                    BindingKind.VAR -> IrStmt.VarDecl(mangled, type, init, lifetime, valueMutable = true)
                    BindingKind.VAL -> IrStmt.VarDecl(mangled, type, init, lifetime, valueMutable = false)
                    BindingKind.LET -> IrStmt.LetDecl(mangled, type, init, lifetime)
                    BindingKind.FIN -> IrStmt.FinDecl(mangled, type, init, lifetime)
                }
            }
            is Stmt.Effect -> {
                if (stmt.deferred) {
                    IrStmt.Defer(lowerEffectStatements(stmt.body))
                } else {
                    val loweredBody = lowerEffectStatements(stmt.body)
                    val automatic = stmt.dependencies == null
                    val dependencies = stmt.dependencies
                        ?.flatMap(::dependencyNames)
                        ?.toSet()
                        ?: automaticEffectDependencies(loweredBody)
                    IrStmt.Effect(
                        id = nextEffectId++,
                        dependencies = dependencies.map(::resolveName),
                        body = loweredBody,
                        automatic = automatic,
                        // A condition's dependencies are the names it reads, which
                        // `dependencies` above already collected from the same
                        // expression - so a conditional effect subscribes to what
                        // it asks about, not to what its body happens to touch.
                        condition = stmt.condition?.let(::lowerExpr),
                    )
                }
            }
            is Stmt.UsingContext -> {
                val values = stmt.values.map(::lowerExpr)
                contextualValues.addLast(ContextFrame(values, prefersMembers = true))
                val body = try {
                    lowerScopedBody(stmt.body)
                } finally {
                    contextualValues.removeLast()
                }
                IrStmt.Scope(body)
            }
            is Stmt.Yield -> IrStmt.Yield(lowerExpr(stmt.value))
            is Stmt.When -> {
                val scrutinee = lowerExpr(stmt.scrutinee)
                val scrutineeSlot = (scrutinee.type as? IrType.Named)?.name?.takeIf { table.lookupSlot(it) != null }
                val branches = stmt.branches.map { b ->
                    var slotBindings: List<Pair<String, IrType>>? = null
                    val irPatterns = b.patterns.map { pat ->
                        val parts = SlotPatterns.parts(pat, scrutineeSlot)
                        val slotVariants = parts?.let { table.lookupSlot(it.slot) }
                        if (parts != null && slotVariants != null) {
                            val variant = slotVariants.find { it.first == parts.variant }
                            val bindNames = parts.bindings.map { (it as Expr.Identifier).name }
                            if (variant != null) slotBindings = bindNames.zip(variant.second)
                            IrExpr.SlotPattern(parts.slot, parts.variant, bindNames, variant?.second ?: emptyList())
                        } else {
                            lowerExpr(pat)
                        }
                    }
                    val body = if (slotBindings != null) {
                        table.pushScope()
                        pushNameScope()
                        for ((name, type) in slotBindings) {
                            val mangled = registerName(name)
                            table.defineVariable(VariableSymbol(name, type))
                        }
                        try {
                            lowerBody(b.body)
                        } finally {
                            popNameScope()
                            table.popScope()
                        }
                    } else {
                        lowerScopedBody(b.body)
                    }
                    IrWhenBranch(irPatterns, body)
                }
                val elseBranch = stmt.elseBranch?.let { lowerScopedBody(it) }
                IrStmt.When(scrutinee, branches, elseBranch)
            }
            is Stmt.Throw -> IrStmt.Throw(lowerExpr(stmt.value))
            is Stmt.Panic -> {
                if (stmt.inlinePanic) error("inline panic should have been resolved by CTCE before IR generation")
                // Panic has no successful result. Marking it Nothing (rather
                // than Unit) preserves bottom-type flow through the backends.
                IrStmt.ExprStmt(IrExpr.Call("__panic", listOf(lowerExpr(stmt.message)), IrType.Nothing))
            }
            is Stmt.Try -> {
                table.pushScope()
                pushNameScope()
                val body = lowerBody(stmt.body)
                popNameScope()
                table.popScope()
                var catchIrName: String? = null
                val catchBody = if (stmt.catchBody != null) {
                    table.pushScope()
                    pushNameScope()
                    if (stmt.catchName != null) {
                        catchIrName = registerName(stmt.catchName)
                        table.defineVariable(VariableSymbol(stmt.catchName, IrType.Any, mutable = false))
                    }
                    val cb = lowerBody(stmt.catchBody)
                    popNameScope()
                    table.popScope()
                    cb
                } else null
                IrStmt.Try(body, catchIrName, catchBody)
            }
            is Stmt.InlineAssert -> error("InlineAssert should have been resolved by CTCE before IR generation")
            is Stmt.InlineTrace -> error("InlineTrace should have been resolved by CTCE before IR generation")
        }
    }

    /**
     * `Byte(4)` and `Double(2.5)` - the literal, at the width the type names.
     *
     * The named type has to be one written as a literal (`bridge pack
     * Byte(IntLiteral)`) and the single argument has to be that literal.
     * Anything else is an ordinary call and is lowered as one.
     */
    private fun literalAtWidth(expr: Expr.Call): IrExpr? {
        if (expr.receiver != null || expr.args.size != 1) return null
        // The name may be an alias: `Long` is `Int<64>`, and what says it is
        // written as a literal is the type the alias names.
        val named = IrType.aliases[expr.callee] as? TypeRef.Named
        val kind = table.lookupStruct(named?.name ?: expr.callee)?.literalKind ?: return null
        val type = IrType.aliases[expr.callee]?.let { IrType.resolve(it) }
            ?: if (IrType.isPrimitiveName(expr.callee)) IrType.fromName(expr.callee) else return null
        return when (val argument = expr.args.single()) {
            is Expr.IntLiteral ->
                if (kind == Literals.INT || kind == Literals.UINT) {
                    IrExpr.IntLiteral(argument.value, type, argument.magnitude ?: argument.text)
                } else {
                    null
                }
            is Expr.DoubleLiteral -> if (kind == Literals.REAL) IrExpr.DoubleLiteral(argument.value, type, argument.text) else null
            else -> null
        }
    }

    private fun defaultTraceLevel(line: Int): Expr {
        val first = table.lookupEnum("LogLevel")?.firstOrNull() ?: "Debug"
        return Expr.Member(Expr.Identifier("LogLevel", line), first, line)
    }

    /**
     * Routes an interpolated pack through its `Display`.
     *
     * A pack says how it prints by implementing `Display`, and this is where
     * that implementation is reached - not the backend's own idea of what the
     * value looks like: `format` builds the
     * `Formatter`, hands it to `display`, and returns what was written.
     *
     * Everything else formats as it always did.
     */
    private fun displayed(value: IrExpr): IrExpr {
        val named = value.type as? IrType.Named ?: return value
        if (table.lookupStruct(named.name) == null) return value
        if (!table.conformsTo(named.name, "Display")) return value
        // The generated member (`DisplayDeriver`) that builds the `Formatter`,
        // hands it to `display` and returns what was written. Generated rather
        // than made an intrinsic so it is an ordinary call every backend
        // already knows how to lower.
        val render = table.lookupMethod(named.name, "__displayString") ?: return value
        return IrExpr.Call(render, listOf(value), IrType.String)
    }

    /**
     * [value] as the text a program shows for it, built here in IR so that what
     * gets printed is decided once rather than by each backend.
     *
     * A string is itself and a number, flag or character is written natively by
     * every backend. An enum shows its qualified case, and a pack what its
     * `Display` writes. The compiler's own aggregates format themselves: an
     * array as `[a, b]`, a tuple as `Tuple<A, B>(a, b)` with its text elements
     * quoted, so `("1, 2", 3)` cannot read as three values. Natively an array
     * used to print as its address and a tuple as `<value>`.
     */
    private fun rendered(value: IrExpr): IrExpr = when (val type = value.type) {
        is IrType.Named -> renderRangeFunction(type)?.let { IrExpr.Call(it, listOf(value), IrType.String) }
            ?: stringifyEnum(displayed(value))
        is IrType.Array -> IrExpr.Call(renderArrayFunction(type), listOf(value), IrType.String)
        is IrType.Tuple -> renderTuple(value, type)
        else -> value
    }

    /** One element of an aggregate: text in quotes, a character in single quotes. */
    private fun renderedElement(value: IrExpr): IrExpr.IrTemplatePart.Expr = IrExpr.IrTemplatePart.Expr(
        when (value.type) {
            IrType.String -> IrExpr.StringTemplate(
                listOf(
                    IrExpr.IrTemplatePart.Literal("\""),
                    IrExpr.IrTemplatePart.Expr(value),
                    IrExpr.IrTemplatePart.Literal("\""),
                ),
            )
            IrType.Char -> IrExpr.StringTemplate(
                listOf(
                    IrExpr.IrTemplatePart.Literal("'"),
                    IrExpr.IrTemplatePart.Expr(value),
                    IrExpr.IrTemplatePart.Literal("'"),
                ),
            )
            else -> rendered(value)
        },
    )

    /** How a tuple's type reads in its display: `Tuple<Int, Tuple<Int, Int>>`. */
    private fun displayTypeName(type: IrType): String = when (type) {
        is IrType.Tuple -> "Tuple<${type.elements.joinToString(", ") { displayTypeName(it) }}>"
        else -> type.shown()
    }

    private fun renderTuple(value: IrExpr, type: IrType.Tuple): IrExpr {
        val parts = mutableListOf<IrExpr.IrTemplatePart>(IrExpr.IrTemplatePart.Literal("${displayTypeName(type)}("))
        type.elements.forEachIndexed { index, element ->
            if (index > 0) parts += IrExpr.IrTemplatePart.Literal(", ")
            parts += renderedElement(IrExpr.TupleAccess(value, index, element))
        }
        parts += IrExpr.IrTemplatePart.Literal(")")
        return IrExpr.StringTemplate(parts)
    }

    /**
     * The function that writes an `Array` of [type]'s element type: `[a, b]`.
     * One per element type, since what an element writes depends on it.
     */
    private fun renderArrayFunction(type: IrType.Array): String {
        val unsized = IrType.Array(type.element)
        val name = "__render_" + MonoNames.mangleType(typeRefOf(unsized)).replace(Regex("[^A-Za-z0-9_]"), "_")
        if (name in generatedRenderFunctions) return name
        // Registered before its body is built, so an array of arrays reaches it.
        // The array is borrowed: writing it out must not give it away.
        generatedRenderFunctions[name] = IrFunction(name, listOf("values" to unsized), IrType.String, emptyList(), refParams = setOf(0))
        val values = IrExpr.Var("values", unsized)
        val out = IrExpr.Var("out", IrType.String)
        val index = IrExpr.Var("index", IrType.Int)
        fun appended(vararg parts: IrExpr.IrTemplatePart) =
            IrStmt.Assignment("out", IrExpr.StringTemplate(listOf(IrExpr.IrTemplatePart.Expr(out)) + parts))
        val body = listOf(
            IrStmt.VarDecl("out", IrType.String, IrExpr.StringLiteral("[")),
            IrStmt.VarDecl("index", IrType.Int, IrExpr.IntLiteral(0)),
            IrStmt.While(
                IrExpr.Binary(index, IrBinaryOp.LT, IrExpr.Member(values, "size", IrType.Int), IrType.Bool),
                listOf(
                    IrStmt.If(
                        IrExpr.Binary(index, IrBinaryOp.GT, IrExpr.IntLiteral(0), IrType.Bool),
                        listOf(appended(IrExpr.IrTemplatePart.Literal(", "))),
                        null,
                    ),
                    appended(renderedElement(IrExpr.Index(values, index, type.element))),
                    IrStmt.Assignment("index", IrExpr.Binary(index, IrBinaryOp.ADD, IrExpr.IntLiteral(1), IrType.Int)),
                ),
            ),
            IrStmt.Return(IrExpr.StringTemplate(listOf(IrExpr.IrTemplatePart.Expr(out), IrExpr.IrTemplatePart.Literal("]")))),
        )
        generatedRenderFunctions[name] = IrFunction(name, listOf("values" to unsized), IrType.String, body, refParams = setOf(0))
        return name
    }

    /** Numbers the names a lowered walk declares, so nested walks do not share them. */
    private var walkCounter = 0

    /**
     * `for x in a..b [by s]` over a `Step` type other than `Int`, or `for x in
     * r [by s]` over a `Range<T>` value [range] is null for (RANGE_DIP §6),
     * lowered as the loop it stands for:
     *
     *     fin start = a; fin end = b; fin step = s ?? start.unit
     *     assert lower is NaN || !lower.reaches(step, 1) || lower.moved(step, 1) > lower
     *     first = start, or start moved down one unit when it is left out (`a>..b`)
     *     k = -1
     *     loop {
     *         k += 1
     *         if !first.reaches(step, ±k) { break }
     *         row = first.moved(step, ±k); if row is past the end { break }
     *         assert k == 0 || row moved past the row before
     *         x = row; body
     *     }
     *
     * Row `k` is computed from the first, not from the row before, so a float
     * walk carries two roundings however long it is, and `reaches` ends it at
     * the type's limit instead of wrapping. A literal's direction is known
     * here; a value's is read from it. An `offset` that does not move a row
     * past the one before fails the walk instead of looping forever.
     * `continue` comes back to the top, where `k` moves on.
     */
    private fun lowerWalk(stmt: Stmt.For, range: Expr.Range?): IrStmt {
        val w = "__walk${walkCounter++}"
        val line = stmt.line
        val rowRef = table.lookupRangeBounds(stmt.iterable) ?: error("line $line: this walk was not typed")
        val strideAnnotation = table.lookupWalkStride(stmt.iterable)
            ?.let { TypeAnnotation.Explicit(it) } ?: TypeAnnotation.Inferred
        val rowAnnotation = TypeAnnotation.Explicit(rowRef)
        val boolAnnotation = TypeAnnotation.Explicit(TypeRef.Named("Bool"))
        val longAnnotation = TypeAnnotation.Explicit(TypeRef.Named("Long"))
        fun id(name: String) = Expr.Identifier(name, line)
        fun member(target: Expr, name: String) = Expr.Member(target, name, line)
        fun call(target: Expr, name: String, vararg args: Expr) = Expr.MethodCall(target, name, args.toList(), line)
        fun long(value: Long) = Expr.Cast(Expr.IntLiteral(value, line), TypeRef.Named("Long"), line = line)
        fun bool(value: Boolean) = Expr.BoolLiteral(value, line)
        fun binary(left: Expr, op: TokenType, right: Expr) = Expr.Binary(left, op, right, line)
        // A literal's direction is a constant here, and folds away.
        fun not(expr: Expr): Expr = if (expr is Expr.BoolLiteral) bool(!expr.value) else Expr.Unary(TokenType.BANG, expr, line)
        fun and(a: Expr, b: Expr): Expr = when {
            a is Expr.BoolLiteral -> if (a.value) b else a
            b is Expr.BoolLiteral -> if (b.value) a else b
            else -> binary(a, TokenType.AND_AND, b)
        }
        fun pick(flag: Expr, ifSet: Expr, otherwise: Expr): Expr =
            if (flag is Expr.BoolLiteral) (if (flag.value) ifSet else otherwise) else Expr.IfExpr(flag, ifSet, otherwise, line)
        fun breakUnless(condition: Expr) = Stmt.If(not(condition), listOf(Stmt.Break(line = line)), null, line)
        val start = "${w}_start"
        val end = "${w}_end"
        val step = "${w}_step"
        val first = "${w}_first"
        val go = "${w}_go"
        val k = "${w}_k"
        val previous = "${w}_previous"
        val current = "${w}_row"
        val stmts = mutableListOf<Stmt>()
        val descending: Expr
        val upperIncluded: Expr
        val lower: Expr
        if (range != null) {
            stmts += Stmt.FinDecl(start, rowAnnotation, range.from, line)
            stmts += Stmt.FinDecl(end, rowAnnotation, range.to, line)
            descending = bool(range.descending)
            // `a>..b` leaves `a` out; `a..b` keeps `b`, `a..<b` does not.
            upperIncluded = bool(!range.descending && range.inclusive)
            lower = id(if (range.descending) end else start)
        } else {
            val held = "${w}_range"
            stmts += Stmt.FinDecl(held, TypeAnnotation.Inferred, stmt.iterable, line)
            stmts += Stmt.FinDecl(start, rowAnnotation, member(id(held), "start"), line)
            stmts += Stmt.FinDecl(end, rowAnnotation, member(id(held), "end"), line)
            stmts += Stmt.FinDecl("${w}_descending", boolAnnotation, member(id(held), "descending"), line)
            stmts += Stmt.FinDecl("${w}_upperIncluded", boolAnnotation, member(id(held), "upperIncluded"), line)
            stmts += Stmt.FinDecl("${w}_lower", rowAnnotation, member(id(held), "lower"), line)
            descending = id("${w}_descending")
            upperIncluded = id("${w}_upperIncluded")
            lower = id("${w}_lower")
        }
        val stepWord = stmt.step?.let { stepText(it) } ?: "unit"
        stmts += Stmt.FinDecl(step, strideAnnotation, stmt.step ?: member(id(start), "unit"), line)
        // The step must move forward, checked before any row. A NaN bound
        // is ordered with nothing, the walk is empty, and there is nothing
        // to check it against.
        stmts += Stmt.Assert(
            binary(
                binary(not(binary(lower, TokenType.LESS_EQUAL, lower)), TokenType.OR_OR, not(call(lower, "reaches", id(step), long(1)))),
                TokenType.OR_OR,
                binary(call(lower, "moved", id(step), long(1)), TokenType.GREATER, lower),
            ),
            Expr.StringLiteral("the step 'by $stepWord' does not move the range forward", line),
            line,
        )
        stmts += Stmt.VarDecl(first, rowAnnotation, id(start), line)
        stmts += Stmt.VarDecl(go, boolAnnotation, bool(true), line)
        // A range that leaves its start out - `a>..b` - begins one unit below it.
        val startLeftOut = and(descending, not(upperIncluded))
        if (!(startLeftOut is Expr.BoolLiteral && !startLeftOut.value)) {
            val unit = "${w}_unit"
            val moveDown = listOf(
                Stmt.FinDecl(unit, strideAnnotation, member(id(start), "unit"), line),
                Stmt.Assignment(go, call(id(start), "reaches", id(unit), long(-1)), line),
                Stmt.If(id(go), listOf(Stmt.Assignment(first, call(id(start), "moved", id(unit), long(-1)), line)), null, line),
            )
            stmts += if (startLeftOut is Expr.BoolLiteral) moveDown else listOf(Stmt.If(startLeftOut, moveDown, null, line))
        }
        val direction = if (descending is Expr.BoolLiteral) {
            long(if (descending.value) -1 else 1)
        } else {
            stmts += Stmt.FinDecl("${w}_direction", longAnnotation, pick(descending, long(-1), long(1)), line)
            id("${w}_direction")
        }
        stmts += Stmt.VarDecl(k, longAnnotation, long(-1), line)
        stmts += Stmt.VarDecl(previous, rowAnnotation, id(first), line)
        val moves = binary(direction, TokenType.STAR, id(k))
        // Descending, the end is the lower bound and always in; ascending, it
        // is the upper one, in when the range keeps it.
        val within = pick(
            descending,
            binary(id(current), TokenType.GREATER_EQUAL, id(end)),
            pick(upperIncluded, binary(id(current), TokenType.LESS_EQUAL, id(end)), binary(id(current), TokenType.LESS, id(end))),
        )
        val advanced = pick(
            descending,
            binary(id(current), TokenType.LESS, id(previous)),
            binary(id(current), TokenType.GREATER, id(previous)),
        )
        val loopBody = mutableListOf<Stmt>(
            Stmt.Assignment(k, binary(id(k), TokenType.PLUS, long(1)), line),
            breakUnless(call(id(first), "reaches", id(step), moves)),
            Stmt.FinDecl(current, rowAnnotation, call(id(first), "moved", id(step), moves), line),
            breakUnless(within),
            // A row that does not move past the one before would be visited
            // forever: the type's `offset` is wrong, and the walk says so.
            Stmt.Assert(
                binary(binary(id(k), TokenType.EQUAL_EQUAL, long(0)), TokenType.OR_OR, advanced),
                Expr.Call(STEP_STUCK_TEXT, listOf(id(previous)), line),
                line,
            ),
            Stmt.Assignment(previous, id(current), line),
            Stmt.FinDecl(stmt.name, TypeAnnotation.Explicit(stmt.declaredType ?: rowRef), id(current), line),
        )
        stmt.indexName?.let { index ->
            loopBody += Stmt.FinDecl(index, TypeAnnotation.Explicit(TypeRef.Named("Int")), Expr.Cast(id(k), TypeRef.Named("Int"), line = line), line)
        }
        loopBody += stmt.body
        stmts += Stmt.If(id(go), listOf(Stmt.Loop(loopBody, line, label = stmt.label)), null, line)
        return lowerStmt(Stmt.Scope(stmts, line))
    }

    /**
     * `'offset' of 'Day' did not move past Day(n: 1)`: what a walk fails with
     * when a type's `offset` hands back a row that is not past [previous] -
     * through the witness in generic code, where the type is known only when
     * the walk runs.
     */
    private fun stepStuckText(previous: Expr): IrExpr {
        val param = witnessParamOf(previous)
        if (param != null) {
            return witnessCall(WITNESS_STEP_STUCK, listOf(witnessSources.getValue(param), lowerExpr(previous)), IrType.String)
        }
        val value = lowerExpr(previous)
        val typeName = when (val type = value.type) {
            is IrType.Named -> type.name.substringAfterLast("__")
            else -> type.toString()
        }
        return lowerExpr(
            Expr.StringTemplate(
                listOf(
                    Expr.StringTemplatePart.Literal("'offset' of '$typeName' did not move past "),
                    Expr.StringTemplatePart.Expr(previous),
                ),
                previous.line,
            ),
        )
    }

    /**
     * `a..b` as the `Range<T>` value the resolver typed it as (RANGE_DIP §3.1):
     * `Range<T>(a, b, upperIncluded, descending)`, the bounds as written and so
     * evaluated left to right. An unsuffixed literal bound is read at `T`.
     */
    private fun lowerRangeValue(expr: Expr.Range): IrExpr {
        val bounds = table.lookupRangeBounds(expr)
            ?: error("line ${expr.line}: this range was not typed as a value")
        fun typed(bound: Expr): Expr = when {
            bound is Expr.IntLiteral || bound is Expr.DoubleLiteral -> Expr.Cast(bound, bounds, line = bound.line)
            bound is Expr.Unary && bound.op == TokenType.MINUS &&
                (bound.operand is Expr.IntLiteral || bound.operand is Expr.DoubleLiteral) -> Expr.Cast(bound, bounds, line = bound.line)
            else -> bound
        }
        val upperIncluded = !expr.descending && expr.inclusive
        val call = Expr.Call(
            Intrinsics.RANGE,
            listOf(
                typed(expr.from),
                typed(expr.to),
                Expr.BoolLiteral(upperIncluded, expr.line),
                Expr.BoolLiteral(expr.descending, expr.line),
            ),
            expr.line,
            expr.column,
            typeArgs = listOf(bounds),
        )
        return lowerExpr(call)
    }

    /**
     * The generated function writing a `Range<T>` out as it is written -
     * `0..<10`, `'a'..'z'`, `10>..0` - or null for any other type. The bounds
     * render as an aggregate's elements do (text quoted), read once from the
     * range it is handed; std's `_text` puts the operator between them.
     */
    private fun renderRangeFunction(type: IrType.Named): String? {
        if (type.name.substringAfterLast("__") != Intrinsics.RANGE || type.args.size != 1) return null
        val text = table.lookupMethod(type.name, "_text") ?: return null
        // Named by its element type: `IrType.Named` equality ignores arguments,
        // and a `Range<Char>` and a `Range<String>` quote their bounds differently.
        val name = "__render_range_" + MonoNames.mangleType(typeRefOf(type.args[0])).replace(Regex("[^A-Za-z0-9_]"), "_")
        if (name in generatedRenderFunctions) return name
        generatedRenderFunctions[name] = IrFunction(name, listOf("range" to type), IrType.String, emptyList(), refParams = setOf(0))
        table.pushScope()
        pushNameScope()
        try {
            val param = registerName("__range")
            table.defineVariable(VariableSymbol("__range", type, mutable = false))
            val self = Expr.Identifier("__range", 0)
            val start = lowerExpr(Expr.Member(self, "start", 0))
            val end = lowerExpr(Expr.Member(self, "end", 0))
            val call = IrExpr.Call(
                text,
                listOf(
                    IrExpr.Var(param, type),
                    IrExpr.StringTemplate(listOf(renderedElement(start))),
                    IrExpr.StringTemplate(listOf(renderedElement(end))),
                ),
                IrType.String,
            )
            generatedRenderFunctions[name] = IrFunction(
                name, listOf(param to type), IrType.String, listOf(IrStmt.Return(call)), refParams = setOf(0),
            )
        } finally {
            popNameScope()
            table.popScope()
        }
        return name
    }

    /** Converts an enum value to its source-level qualified spelling. */
    private fun stringifyEnum(expr: IrExpr): IrExpr {
        val enumName = (expr.type as? IrType.Named)?.name
            ?.takeIf { table.lookupEnum(it) != null }
            ?: return expr
        return IrExpr.StringTemplate(
            listOf(
                IrExpr.IrTemplatePart.Literal("$enumName."),
                IrExpr.IrTemplatePart.Expr(IrExpr.EnumToString(expr)),
            ),
        )
    }

    /** Rewrites an expression tree, replacing one value with another. */
    private fun replaceExpr(expr: IrExpr, from: IrExpr, to: IrExpr): IrExpr {
        if (expr == from) return to
        return when (expr) {
            is IrExpr.Unary -> expr.copy(operand = replaceExpr(expr.operand, from, to))
            is IrExpr.IncDec -> expr.copy(target = replaceExpr(expr.target, from, to) as IrExpr.Var)
            is IrExpr.Binary -> expr.copy(left = replaceExpr(expr.left, from, to), right = replaceExpr(expr.right, from, to))
            is IrExpr.Call -> expr.copy(args = expr.args.map { replaceExpr(it, from, to) })
            is IrExpr.ArrayLiteral -> expr.copy(elements = expr.elements.map { replaceExpr(it, from, to) })
            is IrExpr.MapLit -> expr.copy(entries = expr.entries.map { replaceExpr(it.first, from, to) to replaceExpr(it.second, from, to) })
            is IrExpr.SetLit -> expr.copy(elements = expr.elements.map { replaceExpr(it, from, to) })
            is IrExpr.Index -> expr.copy(target = replaceExpr(expr.target, from, to), index = replaceExpr(expr.index, from, to))
            is IrExpr.Member -> expr.copy(target = replaceExpr(expr.target, from, to))
            is IrExpr.MethodCall -> expr.copy(
                target = replaceExpr(expr.target, from, to),
                args = expr.args.map { replaceExpr(it, from, to) },
            )
            is IrExpr.StructCtor -> expr.copy(args = expr.args.map { replaceExpr(it, from, to) })
            is IrExpr.StringTemplate -> expr.copy(parts = expr.parts.map { part ->
                if (part is IrExpr.IrTemplatePart.Expr) part.copy(expr = replaceExpr(part.expr, from, to)) else part
            })
            is IrExpr.TupleLit -> expr.copy(elements = expr.elements.map { replaceExpr(it, from, to) })
            is IrExpr.VariantLit -> expr.copy(elements = expr.elements.map { replaceExpr(it, from, to) })
            is IrExpr.TupleAccess -> expr.copy(target = replaceExpr(expr.target, from, to))
            is IrExpr.CatchExpr -> expr.copy(
                expr = replaceExpr(expr.expr, from, to),
                fallback = replaceExpr(expr.fallback, from, to),
            )
            is IrExpr.IfExpr -> expr.copy(
                condition = replaceExpr(expr.condition, from, to),
                thenExpr = replaceExpr(expr.thenExpr, from, to),
                elseExpr = replaceExpr(expr.elseExpr, from, to),
            )
            is IrExpr.NumCast -> expr.copy(value = replaceExpr(expr.value, from, to))
            is IrExpr.EnumToString -> expr.copy(value = replaceExpr(expr.value, from, to))
            is IrExpr.Await -> expr.copy(value = replaceExpr(expr.value, from, to))
            is IrExpr.Spread -> expr.copy(array = replaceExpr(expr.array, from, to))
            is IrExpr.Lambda,
            is IrExpr.IntLiteral, is IrExpr.DoubleLiteral, is IrExpr.StringLiteral,
            is IrExpr.EnumLiteral, is IrExpr.BoolLiteral, is IrExpr.CharLiteral,
            IrExpr.UnitLiteral,
            is IrExpr.Var, is IrExpr.SlotPattern -> expr
        }
    }

    /** Collects free runtime values captured by a lifted trace body. */
    private fun collectTraceCaptures(expr: IrExpr, captures: LinkedHashMap<String, IrType>) {
        when (expr) {
            is IrExpr.Var -> if (expr.name !in captures) {
                captures[expr.name] = expr.type
            }
            is IrExpr.Unary -> collectTraceCaptures(expr.operand, captures)
            is IrExpr.IncDec -> collectTraceCaptures(expr.target, captures)
            is IrExpr.Binary -> {
                collectTraceCaptures(expr.left, captures)
                collectTraceCaptures(expr.right, captures)
            }
            is IrExpr.Call -> expr.args.forEach { collectTraceCaptures(it, captures) }
            is IrExpr.ArrayLiteral -> expr.elements.forEach { collectTraceCaptures(it, captures) }
            is IrExpr.MapLit -> expr.entries.forEach {
                collectTraceCaptures(it.first, captures)
                collectTraceCaptures(it.second, captures)
            }
            is IrExpr.SetLit -> expr.elements.forEach { collectTraceCaptures(it, captures) }
            is IrExpr.Index -> {
                collectTraceCaptures(expr.target, captures)
                collectTraceCaptures(expr.index, captures)
            }
            is IrExpr.Member -> collectTraceCaptures(expr.target, captures)
            is IrExpr.MethodCall -> {
                collectTraceCaptures(expr.target, captures)
                expr.args.forEach { collectTraceCaptures(it, captures) }
            }
            is IrExpr.StructCtor -> expr.args.forEach { collectTraceCaptures(it, captures) }
            is IrExpr.StringTemplate -> expr.parts.forEach {
                if (it is IrExpr.IrTemplatePart.Expr) collectTraceCaptures(it.expr, captures)
            }
            is IrExpr.TupleLit -> expr.elements.forEach { collectTraceCaptures(it, captures) }
            is IrExpr.VariantLit -> expr.elements.forEach { collectTraceCaptures(it, captures) }
            is IrExpr.TupleAccess -> collectTraceCaptures(expr.target, captures)
            is IrExpr.CatchExpr -> {
                collectTraceCaptures(expr.expr, captures)
                collectTraceCaptures(expr.fallback, captures)
            }
            is IrExpr.IfExpr -> {
                collectTraceCaptures(expr.condition, captures)
                collectTraceCaptures(expr.thenExpr, captures)
                collectTraceCaptures(expr.elseExpr, captures)
            }
            is IrExpr.NumCast -> collectTraceCaptures(expr.value, captures)
            is IrExpr.EnumToString -> collectTraceCaptures(expr.value, captures)
            is IrExpr.Await -> collectTraceCaptures(expr.value, captures)
            is IrExpr.Spread -> collectTraceCaptures(expr.array, captures)
            is IrExpr.Lambda,
            is IrExpr.IntLiteral, is IrExpr.DoubleLiteral, is IrExpr.StringLiteral,
            is IrExpr.EnumLiteral, is IrExpr.BoolLiteral, is IrExpr.CharLiteral,
            IrExpr.UnitLiteral,
            is IrExpr.SlotPattern -> Unit
        }
    }

    /** Lifts a trace body into a named function and leaves a typed call at the trace site. */
    private fun liftTrace(
        level: IrExpr,
        displayLevel: IrExpr,
        message: IrExpr,
        variants: List<String>,
    ): IrStmt.Trace {
        val owner = currentTraceOwner ?: "module"
        val index = traceLambdaIndices.getOrPut(owner) { 0 }
        traceLambdaIndices[owner] = index + 1
        val functionName = "__${owner}_lambda$index"
        val levelParam = IrExpr.Var("level", IrType.Named("LogLevel"))

        var bodyExpr = replaceExpr(message, level, levelParam)
        if (bodyExpr.type != IrType.String) {
            bodyExpr = IrExpr.StringTemplate(listOf(IrExpr.IrTemplatePart.Expr(stringifyEnum(bodyExpr))))
        }

        val captures = linkedMapOf<String, IrType>()
        collectTraceCaptures(bodyExpr, captures)
        captures.remove("level")
        val captureParams = mutableListOf<Pair<String, IrType>>()
        val captureArgs = mutableListOf<IrExpr>()
        for ((name, type) in captures) {
            val paramName = "__capture_$name"
            bodyExpr = replaceExpr(bodyExpr, IrExpr.Var(name, type), IrExpr.Var(paramName, type))
            captureParams += paramName to type
            captureArgs += IrExpr.Var(name, type)
        }

        // The captured values are only read to format the message: borrowed.
        generatedTraceFunctions += IrFunction(
            functionName,
            listOf("level" to IrType.Named("LogLevel")) + captureParams,
            IrType.String,
            listOf(IrStmt.Return(bodyExpr)),
            refParams = (1..captureParams.size).toSet(),
        )
        val call = IrExpr.Call(functionName, listOf(level) + captureArgs, IrType.String)
        return IrStmt.Trace(level, call, variants, displayLevel = displayLevel)
    }

    // -- Witnesses -------------------------------------------------------------
    //
    // A type parameter bounded by `Hash` or `Equal` carries a descriptor: an
    // `Int` naming the concrete type, held in a hidden field of a bounded pack
    // and passed as a hidden parameter of a bounded function. `key.hash` and
    // `a == b` on such a parameter call a dispatch function that switches on it
    // and applies the concrete type's own operation. See [Witnesses].

    /** Pack name → the witness bounds on its type parameters. */
    private val packWitnessBounds = HashMap<String, Map<String, Set<String>>>()

    /** Pack name → its type parameters, in order. */
    private val packTypeParams = HashMap<String, List<String>>()

    /** Pack name → field name → the field's declared type. */
    private val packFieldRefs = HashMap<String, Map<String, TypeRef>>()

    /** Function name → the witness bounds it takes a descriptor for, in parameter order. */
    private val functionWitnessBounds = HashMap<String, Map<String, Set<String>>>()

    /**
     * One descriptor a member takes for a bound on its type's parameter
     * (`func &.keys(): List<K> where K: Clone` in `impl Map<K, V> for
     * HashMap<K, V>`): [param] is the pack parameter it describes - null for
     * one a call through the spec passes that this member does not read -
     * and [needs] what is asked of it. When [passed] is false the pack's own
     * descriptor field already carries [param]; the call site only records
     * [needs] for the concrete type, so the dispatch has its operation.
     */
    private data class MemberWitness(val param: String?, val needs: Set<String>, val passed: Boolean = true)

    /** (pack, member) → the descriptors the member takes after its written parameters, or records. */
    private val memberWitnesses = HashMap<Pair<String, String>, List<MemberWitness>>()

    /**
     * (spec, member) → what a call through that spec passes for the member's
     * bounds on the spec's own parameters (R-10), in the spec's parameter order.
     */
    private val specMemberWitnesses = HashMap<Pair<String, String>, List<Pair<String, Set<String>>>>()

    /** The concrete type each descriptor names, in descriptor order. */
    private val witnessTypes = LinkedHashMap<String, IrType>()

    /** Descriptor → the operations some use of it needs, so each dispatch covers only types that have its operation. */
    private val witnessNeeds = HashMap<Int, MutableSet<String>>()

    /** The dispatch functions lowered code calls, emitted even when no type reaches them. */
    private val witnessDispatchers = linkedSetOf<String>()

    /** What a generated structural helper does to its tuple or array. */
    private enum class StructuralKind { EQUAL, HASH }

    /** A generated `==` or `hash` for one tuple or array type. */
    private class StructuralHelper(val name: String, val kind: StructuralKind, val type: IrType)

    /** Generated helpers by kind and type, in the order first asked for. */
    private val structuralHelpers = LinkedHashMap<String, StructuralHelper>()

    /**
     * A generated helper for a valued enum (`enum Key: Int { W(87) }`): the
     * value of a case ([toCase] false, for `key.value`) or the case a value
     * names ([toCase] true, for `raw as? Key`).
     */
    private class EnumValueHelper(val name: String, val enumName: String, val toCase: Boolean)

    /** Generated valued-enum helpers by direction and enum, in the order first asked for. */
    private val enumValueHelpers = LinkedHashMap<String, EnumValueHelper>()

    /**
     * `key.value`. A case named in place (`Key.W.value`) is its value, written
     * out; any other reads it through the enum's generated helper.
     */
    private fun enumCaseValue(target: IrExpr, values: SymbolTable.EnumValues): IrExpr {
        if (target is IrExpr.EnumLiteral) {
            values.cases.firstOrNull { it.first == target.variant }?.let { return enumValueIr(it.second, values.type) }
        }
        val enumName = (target.type as IrType.Named).name
        val helper = enumValueHelpers.getOrPut("value:$enumName") {
            EnumValueHelper("__enum_value_${enumValueHelpers.size}", enumName, toCase = false)
        }
        return IrExpr.Call(helper.name, listOf(target), values.type)
    }

    /** `raw as? Key` - the case whose value is [raw], or null. */
    private fun enumCaseOf(raw: IrExpr, enumType: IrType.Named): IrExpr {
        val helper = enumValueHelpers.getOrPut("case:${enumType.name}") {
            EnumValueHelper("__enum_case_${enumValueHelpers.size}", enumType.name, toCase = true)
        }
        return IrExpr.Call(helper.name, listOf(raw), IrType.Nullable(enumType))
    }

    /** A case's [written] value built at the enum's value [type]; a tuple takes one written value per element. */
    private fun enumValueIr(written: List<Expr>, type: IrType): IrExpr {
        fun at(expr: Expr, slot: IrType) = literalAtDeclaredType(expr, slot) ?: coerceToFloat(lowerExpr(expr), slot)
        return if (type is IrType.Tuple) IrExpr.TupleLit(written.zip(type.elements).map { (expr, slot) -> at(expr, slot) }, type)
        else at(written.single(), type)
    }

    /**
     * The helpers [enumCaseValue] and [enumCaseOf] asked for: a test per case,
     * each built from the same comparison ordinary code would write, so every
     * backend runs the same thing. Emitted before the structural helpers,
     * which a tuple-valued enum's comparisons ask for.
     */
    private fun enumValueFunctions(): List<IrTopLevel> = enumValueHelpers.values.toList().map { helper ->
        val values = table.lookupEnumValues(helper.enumName) ?: error("'${helper.enumName}' carries no values")
        val enumType = IrType.Named(helper.enumName)
        table.pushScope()
        pushNameScope()
        try {
            if (!helper.toCase) {
                val case = registerName("__case")
                table.defineVariable(VariableSymbol("__case", enumType, mutable = false))
                val tests = values.cases.dropLast(1).map { (name, written) ->
                    val same = lowerExpr(
                        Expr.Binary(Expr.Identifier("__case", 0), TokenType.EQUAL_EQUAL, Expr.Member(Expr.Identifier(helper.enumName, 0), name, 0), 0),
                    )
                    IrStmt.If(same, listOf(IrStmt.Return(enumValueIr(written, values.type))), null)
                }
                // The last case is what is left: the enum has no other.
                val last = values.cases.lastOrNull()?.let { IrStmt.Return(enumValueIr(it.second, values.type)) }
                IrTopLevel.Func(IrFunction(helper.name, listOf(case to enumType), values.type, tests + listOfNotNull(last)))
            } else {
                val raw = registerName("__raw")
                table.defineVariable(VariableSymbol("__raw", values.type, mutable = false))
                val rawValue = IrExpr.Var(raw, values.type)
                val tests = values.cases.map { (name, written) ->
                    val value = enumValueIr(written, values.type)
                    val same = if (values.type is IrType.Tuple) structuralCall(StructuralKind.EQUAL, values.type, listOf(rawValue, value), IrType.Bool)
                        else IrExpr.Binary(rawValue, IrBinaryOp.EQ, value, IrType.Bool)
                    IrStmt.If(same, listOf(IrStmt.Return(IrExpr.EnumLiteral(helper.enumName, name))), null)
                }
                val none = IrStmt.Return(lowerExpr(Expr.NullLiteral))
                IrTopLevel.Func(IrFunction(helper.name, listOf(raw to values.type), IrType.Nullable(enumType), tests + none))
            }
        } finally {
            popNameScope()
            table.popScope()
        }
    }

    private fun isStructural(type: IrType): Boolean = type is IrType.Tuple || type is IrType.Array

    /**
     * A call to the helper that applies [kind] to a value of [type] part by
     * part, registering it to be emitted ([structuralFunctions]).
     */
    private fun structuralCall(kind: StructuralKind, type: IrType, args: List<IrExpr>, result: IrType): IrExpr {
        val helper = structuralHelpers.getOrPut("$kind:$type") {
            StructuralHelper("__structural_${kind.name.lowercase()}_${structuralHelpers.size}", kind, type)
        }
        return IrExpr.Call(helper.name, args, result)
    }

    /** A call to dispatch function [name], which is then emitted. */
    private fun witnessCall(name: String, args: List<IrExpr>, type: IrType): IrExpr.Call {
        witnessDispatchers.add(name)
        return IrExpr.Call(name, args, type)
    }

    /** In the code being lowered: bounded type parameter → its bounds. */
    private var witnessBounds: Map<String, Set<String>> = emptyMap()

    /** In the code being lowered: bounded type parameter → the expression holding its descriptor. */
    private var witnessSources: Map<String, IrExpr> = emptyMap()

    /** The type parameters in scope, bounded or not. */
    private var scopeTypeParams: Set<String> = emptySet()

    /** In the code being lowered: a parameter's or local's declared type, by source name. */
    private var declaredRefs: MutableMap<String, TypeRef> = mutableMapOf()

    /** The declared type an initializer or returned value is lowered against. */
    private var expectedRef: TypeRef? = null

    /** The declared return type of the function being lowered. */
    private var currentReturnRef: TypeRef? = null

    private fun initWitnesses(program: Program) {
        packWitnessBounds.clear(); packTypeParams.clear(); packFieldRefs.clear()
        functionWitnessBounds.clear(); witnessTypes.clear(); witnessNeeds.clear(); witnessDispatchers.clear()
        memberWitnesses.clear(); specMemberWitnesses.clear()
        structuralHelpers.clear()
        for ((id, entry) in interfaceWitnesses.withIndex()) {
            witnessTypes[entry.first.toString()] = entry.first
            if (entry.second.isNotEmpty()) witnessNeeds[id] = entry.second.toMutableSet()
        }
        witnessDispatchers.addAll(interfaceWitnessDispatchers)
        witnessBounds = emptyMap(); witnessSources = emptyMap(); scopeTypeParams = emptySet()
        declaredRefs = mutableMapOf(); expectedRef = null; currentReturnRef = null
        for (item in program.items) {
            if (item !is TopLevel.Pack || item.isBridge) continue
            packTypeParams[item.name] = item.typeParams
            packFieldRefs[item.name] = item.fields.associate { it.name to it.type }
            Witnesses.bounds(item).takeIf { it.isNotEmpty() }?.let { packWitnessBounds[item.name] = it }
        }
        for (decl in program.functions) {
            // A heterogeneous pack has one descriptor per element, rather
            // than the single descriptor used for a homogeneous parameter.
            // Pack-wide predicates are checked by the resolver; they do not
            // request a singular descriptor for the whole pack.
            val own = Witnesses.bounds(decl.whereClause, decl.typeParams)
                .filterKeys { it != decl.variadicParam }
            // A pack's type-scoped members (`literal`, lifted as `Pack__member`)
            // take its parameters as their own, and its bounds with them.
            val owner = packWitnessBounds[decl.name.substringBeforeLast("__", "")].orEmpty()
                .filterKeys { it in decl.typeParams }
            val merged = LinkedHashMap<String, Set<String>>()
            for (param in decl.typeParams) {
                val specs = own[param].orEmpty() + owner[param].orEmpty()
                if (specs.isNotEmpty()) merged[param] = specs
            }
            if (merged.isNotEmpty()) functionWitnessBounds[decl.name] = merged
        }
        initMemberWitnesses(program)
    }

    /**
     * The descriptors members take for bounds on their type's parameters,
     * which the pack's own descriptor fields do not carry: a `HashMap` holds
     * any `V`, and only `getOrDefault` needs to clone one. A member that
     * implements a spec member with such bounds takes exactly what a call
     * through the spec passes, in the spec's parameter order, whether or not
     * it restates them; any other member takes its own, in its pack's order.
     */
    private fun initMemberWitnesses(program: Program) {
        for (item in program.items) {
            if (item !is TopLevel.Spec) continue
            for (member in item.methods) {
                val bounds = Witnesses.bounds(member.whereClause, item.typeParams - member.typeParams.toSet())
                val list = item.typeParams.mapNotNull { param -> bounds[param]?.let { param to it } }
                if (list.isNotEmpty()) specMemberWitnesses[item.name to member.name] = list
            }
        }
        for (item in program.items) {
            if (item !is TopLevel.Impl) continue
            val packParams = packTypeParams[item.typeName] ?: continue
            val implParams = item.typeParams.ifEmpty { packParams }
            fun packParamOf(name: String): String? = packParams.getOrNull(implParams.indexOf(name))
            val fields = packWitnessBounds[item.typeName].orEmpty()
            val specParams = item.traitName?.let { table.lookupSpec(it)?.typeParams }.orEmpty()
            for (member in item.methods) {
                val own = Witnesses.bounds(member.whereClause, implParams - member.typeParams.toSet())
                val throughSpec = item.traitName?.let { specMemberWitnesses[it to member.name] }
                val list = if (throughSpec != null) {
                    throughSpec.map { (specParam, needs) ->
                        val implParam = (item.traitArgs.getOrNull(specParams.indexOf(specParam)) as? TypeRef.Named)
                            ?.takeIf { it.args.isEmpty() && it.name in implParams }?.name
                        MemberWitness(implParam?.let(::packParamOf), needs + own[implParam].orEmpty())
                    }
                } else {
                    implParams.mapNotNull { implParam ->
                        val needs = own[implParam] ?: return@mapNotNull null
                        val param = packParamOf(implParam) ?: return@mapNotNull null
                        MemberWitness(param, needs, passed = param !in fields)
                    }
                }
                if (list.isNotEmpty()) memberWitnesses[item.typeName to member.name] = list
            }
        }
    }

    /**
     * The descriptors a call to [member] of [receiver] passes for the member's
     * bounds on the type's parameters, read from the receiver's declared type
     * (generic code passes its own descriptors) or its resolved one; and, for
     * a bound the pack's field already carries, the record that the concrete
     * type is asked for it.
     */
    private fun memberDescriptorArgs(receiver: IrType.Named, member: String, target: Expr, line: Int): List<IrExpr> {
        val entries = memberWitnesses[receiver.name to member] ?: return emptyList()
        val packParams = packTypeParams[receiver.name].orEmpty()
        val declared = (stripRef(declaredRefOf(target)) as? TypeRef.Named)?.takeIf { it.args.size == packParams.size }
        return entries.mapNotNull { witness ->
            val param = witness.param
            val descriptor = if (param == null) {
                IrExpr.IntLiteral(-1, IrType.Int)
            } else {
                val index = packParams.indexOf(param)
                val what = "'$param' of '${receiver.name}.$member'"
                declared?.args?.getOrNull(index)?.let { descriptorOf(it, witness.needs, what, line) }
                    ?: descriptorOf(receiver.args.getOrNull(index) ?: IrType.Any, witness.needs, what, line)
            }
            descriptor.takeIf { witness.passed }
        }
    }

    /**
     * What a call through a spec-typed value passes for the member's bounds
     * on the declaring spec's parameters, read through the receiver's spec
     * (`MutableMap<String, Pt>` is `Map<String, Pt>` to `Map`'s `keys`).
     */
    private fun specDescriptorArgs(receiver: IrType.Named, owner: String, member: String, target: Expr, line: Int): List<IrExpr> {
        val entries = specMemberWitnesses[owner to member] ?: return emptyList()
        val ownerParams = table.lookupSpec(owner)?.typeParams.orEmpty()
        val declared = (stripRef(declaredRefOf(target)) as? TypeRef.Named)?.let { specArgsAs(it, owner, mutableSetOf()) }
        val resolved = asAncestorSpec(table, receiver, owner, mutableSetOf())?.args
        return entries.map { (param, needs) ->
            val index = ownerParams.indexOf(param)
            val what = "'$param' of '$owner.$member'"
            declared?.getOrNull(index)?.let { descriptorOf(it, needs, what, line) }
                ?: descriptorOf(resolved?.getOrNull(index) ?: IrType.Any, needs, what, line)
        }
    }

    /** [ref]'s arguments seen as its ancestor spec [owner]'s, or null when it is not one. */
    private fun specArgsAs(ref: TypeRef.Named, owner: String, seen: MutableSet<String>): List<TypeRef>? {
        if (ref.name == owner) return ref.args
        if (!seen.add(ref.name)) return null
        val spec = table.lookupSpec(ref.name) ?: return null
        if (ref.args.size != spec.typeParams.size) return null
        val bindings = spec.typeParams.zip(ref.args).toMap()
        for (parent in spec.parents) {
            val passed = substituteMemberType(parent, bindings) as? TypeRef.Named ?: continue
            specArgsAs(passed, owner, seen)?.let { return it }
        }
        return null
    }

    /** Runs [lower] with the witness scope of one function or method, restoring the enclosing one. */
    private fun <T> inWitnessScope(
        bounds: Map<String, Set<String>>,
        sources: Map<String, IrExpr>,
        typeParams: Set<String>,
        refs: Map<String, TypeRef>,
        returnRef: TypeRef?,
        lower: () -> T,
    ): T {
        val saved = listOf(witnessBounds, witnessSources, scopeTypeParams, declaredRefs, expectedRef, currentReturnRef)
        witnessBounds = bounds
        witnessSources = sources
        scopeTypeParams = typeParams
        declaredRefs = refs.toMutableMap()
        expectedRef = null
        currentReturnRef = returnRef
        try {
            return lower()
        } finally {
            @Suppress("UNCHECKED_CAST")
            witnessBounds = saved[0] as Map<String, Set<String>>
            @Suppress("UNCHECKED_CAST")
            witnessSources = saved[1] as Map<String, IrExpr>
            @Suppress("UNCHECKED_CAST")
            scopeTypeParams = saved[2] as Set<String>
            @Suppress("UNCHECKED_CAST")
            declaredRefs = saved[3] as MutableMap<String, TypeRef>
            expectedRef = saved[4] as TypeRef?
            currentReturnRef = saved[5] as TypeRef?
        }
    }

    /** Records what a local was declared as, or what its initializer says it holds. */
    private fun declareRef(name: String, type: TypeAnnotation, initializer: Expr) {
        val ref = (type as? TypeAnnotation.Explicit)?.ref ?: declaredRefOf(initializer)
        if (ref != null) declaredRefs[name] = ref else declaredRefs.remove(name)
    }

    /** Runs [lower] with [ref] as the type a construction without written arguments builds. */
    private fun <T> expecting(ref: TypeRef?, lower: () -> T): T {
        val saved = expectedRef
        expectedRef = ref
        try {
            return lower()
        } finally {
            expectedRef = saved
        }
    }

    private fun stripRef(ref: TypeRef?): TypeRef? = when (ref) {
        is TypeRef.Reference -> stripRef(ref.inner)
        else -> ref
    }

    /** What a pointer, array or `Array<T>` holds. */
    private fun elementRefOf(ref: TypeRef?): TypeRef? = when (val r = stripRef(ref)) {
        is TypeRef.Pointer -> r.inner
        is TypeRef.Array -> r.element
        is TypeRef.Named -> r.args.singleOrNull()?.takeIf { r.name == Intrinsics.ARRAY }
        else -> null
    }

    /**
     * The type [expr] was declared with, as far as declarations say: a
     * parameter or local, a field of a pack value, an element of either. Enough
     * to tell a value of a bounded type parameter, which lowers to an erased
     * slot and so cannot be told from its IR type.
     */
    private fun declaredRefOf(expr: Expr): TypeRef? = when (expr) {
        is Expr.Identifier -> declaredRefs[expr.name]
        is Expr.Grouping -> declaredRefOf(expr.expr)
        // `take x`, `lend x`, `x.&`: the value is still `x`'s, of `x`'s type.
        is Expr.Isolated -> declaredRefOf(expr.value)
        is Expr.Member -> fieldRefOf(expr.target, expr.name)
        is Expr.Index -> elementRefOf(declaredRefOf(expr.target))
        is Expr.Call -> returnedRefOf(expr)
        // `r.lower.offset(…)`: what a member declares it returns, read in its
        // owner's arguments, as the resolver reads it.
        is Expr.MethodCall -> memberRefOf(expr.target, expr.name)
        else -> null
    }

    /**
     * The declared result of member [name] - a computed property or a method -
     * of [target]'s declared type, in that type's arguments: `lower` of a
     * `Range<T>` is a `T`.
     */
    private fun memberRefOf(target: Expr, name: String): TypeRef? {
        val owner = stripRef(declaredRefOf(target)) as? TypeRef.Named ?: return null
        val mangled = table.lookupMethod(owner.name, name) ?: return null
        val returned = table.lookupFunction(mangled)?.returnTypeRef ?: return null
        val params = packTypeParams[owner.name].orEmpty()
        if (owner.args.size != params.size) return returned
        return substituteTypeParams(returned, params.zip(owner.args).toMap())
    }

    /** What a call returns when it returns a value of one of its written type arguments: `get<T>(…)` holds a `T`. */
    private fun returnedRefOf(call: Expr.Call): TypeRef? {
        if (call.receiver != null || call.typeArgs.isEmpty()) return null
        val decl = functionDecls[call.callee]
            ?: table.lookupFunction(call.callee)?.let { functionDecls[it.name] }
            ?: return null
        val returned = stripRef((decl.returnType as? TypeAnnotation.Explicit)?.ref) as? TypeRef.Named ?: return null
        if (returned.args.isNotEmpty()) return null
        val index = decl.typeParams.indexOf(returned.name)
        return call.typeArgs.getOrNull(index)?.takeUnless { it.isHole }
    }

    private fun fieldRefOf(target: Expr, field: String): TypeRef? {
        val owner = stripRef(declaredRefOf(target)) as? TypeRef.Named ?: return null
        val ref = packFieldRefs[owner.name]?.get(field) ?: return memberRefOf(target, field)
        val params = packTypeParams[owner.name].orEmpty()
        if (owner.args.size != params.size) return ref
        return substituteTypeParams(ref, params.zip(owner.args).toMap())
    }

    private fun substituteTypeParams(ref: TypeRef, by: Map<String, TypeRef>): TypeRef = when (ref) {
        is TypeRef.Named -> if (ref.args.isEmpty() && ref.name in by) by.getValue(ref.name)
            else ref.copy(args = ref.args.map { substituteTypeParams(it, by) })
        is TypeRef.Pointer -> ref.copy(inner = substituteTypeParams(ref.inner, by))
        is TypeRef.Reference -> ref.copy(inner = substituteTypeParams(ref.inner, by))
        is TypeRef.Array -> ref.copy(element = substituteTypeParams(ref.element, by))
        is TypeRef.Tuple -> ref.copy(elements = ref.elements.map { substituteTypeParams(it, by) })
        else -> ref
    }

    /** `Array<T>` written as a named type, in the form a variadic parameter has. */
    private fun arrayForm(ref: TypeRef): TypeRef =
        if (ref is TypeRef.Named && ref.name == Intrinsics.ARRAY && ref.args.size == 1) TypeRef.Array(ref.args.single()) else ref

    /** The bounded type parameter [expr] holds a value of, if it holds one. */
    private fun witnessParamOf(expr: Expr): String? {
        val ref = (stripRef(declaredRefOf(expr)) as? TypeRef.Named)?.takeIf { it.args.isEmpty() } ?: return null
        if (ref.name in witnessBounds && ref.name !in witnessSources) {
            throw WitnessError(
                "line ${expr.line}: element-wise witness dispatch for heterogeneous pack '${ref.name}' " +
                    "is not supported yet",
            )
        }
        return ref.name.takeIf { it in witnessSources }
    }

    /**
     * Where [param] is bound to in [pattern], matched against [actual]:
     * `Array<(K, V)>` against `Array<(String, Int)>` binds `K` to `String`.
     */
    private fun bindingIn(pattern: TypeRef, actual: TypeRef, param: String): TypeRef? {
        val p = arrayForm(stripRef(pattern) ?: return null)
        val a = arrayForm(stripRef(actual) ?: return null)
        if (p is TypeRef.Named && p.args.isEmpty() && p.name == param) return a
        return when {
            p is TypeRef.Named && a is TypeRef.Named && p.args.size == a.args.size ->
                p.args.zip(a.args).firstNotNullOfOrNull { (x, y) -> bindingIn(x, y, param) }
            p is TypeRef.Array && a is TypeRef.Array -> bindingIn(p.element, a.element, param)
            p is TypeRef.Pointer && a is TypeRef.Pointer -> bindingIn(p.inner, a.inner, param)
            p is TypeRef.Tuple && a is TypeRef.Tuple && p.elements.size == a.elements.size ->
                p.elements.zip(a.elements).firstNotNullOfOrNull { (x, y) -> bindingIn(x, y, param) }
            else -> null
        }
    }

    /** The descriptor for [type], registering it on first use. */
    private fun descriptorOf(type: IrType, needs: Set<String>, what: String, line: Int): IrExpr {
        if (type == IrType.Any) throw WitnessError("line $line: cannot tell which type $what is here; write it")
        val key = type.toString()
        var id = witnessTypes.keys.indexOf(key)
        if (id < 0) {
            witnessTypes[key] = type
            id = witnessTypes.size - 1
        }
        witnessNeeds.getOrPut(id) { linkedSetOf() }.addAll(needs)
        return IrExpr.IntLiteral(id.toLong(), IrType.Int)
    }

    /**
     * The descriptor for a type argument written as [arg]: the enclosing
     * code's own descriptor when it names one of its type parameters, else the
     * concrete type's.
     */
    private fun descriptorOf(arg: TypeRef?, needs: Set<String>, what: String, line: Int): IrExpr {
        val ref = stripRef(arg) ?: throw WitnessError("line $line: cannot tell which type $what is here; write it")
        if (ref is TypeRef.Named && ref.args.isEmpty() && ref.name in scopeTypeParams) {
            val source = witnessSources[ref.name]
            val has = witnessBounds[ref.name].orEmpty()
            val spec = Witnesses.named(needs)
            if (source == null || !has.containsAll(needs)) {
                throw WitnessError(
                    "line $line: $what must be $spec, and '${ref.name}' is not declared to be; " +
                        "add 'where ${ref.name}: $spec'",
                )
            }
            return source
        }
        return descriptorOf(resolveType(ref, scopeTypeParams), needs, what, line)
    }

    /**
     * Fills a bounded pack's descriptor fields from the type arguments it is
     * built with: written (`HashSet<T>()`) or those of the declared type it is
     * built for (`var m: HashMap<K, V> = .()`).
     */
    private fun withDescriptors(pack: String, fieldNames: List<String>, values: List<IrExpr>, written: List<TypeRef>, line: Int): List<IrExpr> {
        val bounds = packWitnessBounds[pack] ?: return values
        val params = packTypeParams[pack].orEmpty()
        val args = written.ifEmpty {
            (stripRef(expectedRef) as? TypeRef.Named)?.takeIf { it.name == pack }?.args.orEmpty()
        }
        val filled = values.toMutableList()
        for ((param, needs) in bounds) {
            val index = fieldNames.indexOf(Witnesses.slot(param))
            if (index < 0) continue
            val arg = args.getOrNull(params.indexOf(param))
                ?: throw WitnessError("line $line: cannot tell which type '$param' of '$pack' is here; write the type arguments")
            filled[index] = descriptorOf(arg, needs, "'$param' of '$pack'", line)
        }
        return filled
    }

    /**
     * The descriptors a call to bounded [callee] passes, in its parameters'
     * order: from the written type arguments, else from what its arguments
     * were declared as, else from what the resolver inferred.
     */
    private fun descriptorArgs(callee: String, call: Expr.Call, typeParams: List<String>, arguments: List<IrExpr>): List<IrExpr> {
        val bounds = functionWitnessBounds[callee] ?: return emptyList()
        val decl = functionDecls[callee]
        return bounds.map { (param, needs) ->
            val index = typeParams.indexOf(param)
            val written = call.typeArgs.getOrNull(index)?.takeUnless { it.isHole }
            // A variadic parameter's element type is matched against each argument it takes.
            val fromArguments = decl?.params?.withIndex()?.firstNotNullOfOrNull { (i, p) ->
                val element = if (p.variadic) (arrayForm(p.type) as? TypeRef.Array)?.element ?: p.type else p.type
                val taken = if (p.variadic) call.args.drop(i) else listOfNotNull(call.args.getOrNull(i))
                taken.firstNotNullOfOrNull { arg -> declaredRefOf(arg)?.let { bindingIn(element, it, param) } }
            }
            val inferred = call.inferredTypeArgs?.getOrNull(index)
            val ref = written ?: fromArguments ?: inferred
            if (ref != null) descriptorOf(ref, needs, "'$param' of '$callee'", call.line)
            else {
                // A heterogeneous tail prevents a single inferredTypeArgs
                // list, but its fixed prefix still has ordinary concrete
                // types. Reuse those lowered arguments, without evaluating
                // or lowering their expressions again.
                val fixedIndex = decl?.params?.indexOfFirst { parameter ->
                    !parameter.variadic && (stripRef(parameter.type) as? TypeRef.Named)
                        ?.let { it.name == param && it.args.isEmpty() } == true
                } ?: -1
                val type = arguments.getOrNull(fixedIndex)?.type ?: IrType.Any
                descriptorOf(type, needs, "'$param' of '$callee'", call.line)
            }
        }
    }

    /** The descriptors a literal built for [target] passes to its bounded factory. */
    private fun factoryDescriptorArgs(factory: String, target: IrType.Named, line: Int): List<IrExpr> {
        val bounds = functionWitnessBounds[factory] ?: return emptyList()
        val params = functionDecls[factory]?.typeParams.orEmpty()
        val expected = (stripRef(expectedRef) as? TypeRef.Named)?.args.orEmpty()
        return bounds.map { (param, needs) ->
            val index = params.indexOf(param)
            val concrete = target.args.getOrNull(index)?.takeUnless { it == IrType.Any }
            if (concrete != null) descriptorOf(concrete, needs, "'$param' of this literal", line)
            else descriptorOf(expected.getOrNull(index), needs, "'$param' of this literal", line)
        }
    }

    /**
     * `__witness_hash(d, v)` and `__witness_equal(d, a, b)`: one branch per
     * type a descriptor names, each binding the erased slot at that type and
     * applying its own `hash` or `==`, as ordinary code on it would. A
     * descriptor nothing set (`-1`) panics rather than guessing.
     */
    /**
     * A `solo pack` gets a `__singleton_Name` factory from its field defaults,
     * and a `graph` registration of the same type (`solo Counter(…)`) another,
     * from its arguments. The program has one instance, so it has one factory:
     * the registration's, which comes later and says how to build it. Two
     * definitions of one function were a redefinition error on LLVM and
     * WebAssembly (the interpreter already kept the last).
     */
    private fun oneSingletonFactoryEach(items: List<IrTopLevel>): List<IrTopLevel> {
        val lastIndex = HashMap<String, Int>()
        items.forEachIndexed { index, item ->
            val name = (item as? IrTopLevel.Func)?.function?.name ?: return@forEachIndexed
            if (name.startsWith("__singleton_")) lastIndex[name] = index
        }
        return items.filterIndexed { index, item ->
            val name = (item as? IrTopLevel.Func)?.function?.name
            name == null || !name.startsWith("__singleton_") || lastIndex[name] == index
        }
    }

    private fun witnessDispatchFunctions(): List<IrTopLevel> {
        if (witnessDispatchers.isEmpty()) return emptyList()
        fun dispatch(name: String, need: String, operands: Int, result: IrType, apply: (List<Expr>) -> List<IrStmt>): IrTopLevel.Func {
            table.pushScope()
            pushNameScope()
            try {
                val descriptor = registerName("__descriptor")
                table.defineVariable(VariableSymbol("__descriptor", IrType.Int, mutable = false))
                val slots = (0 until operands).map { i ->
                    val mangled = registerName("__slot$i")
                    table.defineVariable(VariableSymbol("__slot$i", IrType.Any, mutable = false))
                    mangled
                }
                // A range's descriptor is made for its order where it is built;
                // a walk asks the same descriptor for a step later, so `Step`
                // covers every described type that steps.
                val branches = witnessTypes.values.withIndex().filter { (id, type) ->
                    need in witnessNeeds[id].orEmpty() || (need == Witnesses.STEP && strideOf(type) != null)
                }.map { (id, type) ->
                    val locals = (0 until operands).map { i ->
                        val source = "__typed${id}_$i"
                        val mangled = registerName(source)
                        table.defineVariable(VariableSymbol(source, type, mutable = false))
                        source to mangled
                    }
                    val bind = locals.mapIndexed { i, (_, mangled) ->
                        IrStmt.FinDecl(mangled, type, IrExpr.Var(slots[i], IrType.Any))
                    }
                    IrStmt.If(
                        IrExpr.Binary(IrExpr.Var(descriptor, IrType.Int), IrBinaryOp.EQ, IrExpr.IntLiteral(id.toLong()), IrType.Bool),
                        bind + apply(locals.map { (source, _) -> Expr.Identifier(source, 0) }),
                        null,
                    )
                }
                val missing = IrStmt.ExprStmt(
                    IrExpr.Call("__panic", listOf(IrExpr.StringLiteral("no $need witness for this generic value")), IrType.Nothing),
                )
                return IrTopLevel.Func(IrFunction(
                    name,
                    listOf(descriptor to IrType.Int) + slots.map { it to IrType.Any },
                    result,
                    branches + missing + IrStmt.Return(defaultValueForType(result)),
                ))
            } finally {
                popNameScope()
                table.popScope()
            }
        }
        fun returning(expr: Expr) = listOf(IrStmt.Return(lowerExpr(expr)))
        return listOf(
            dispatch(WITNESS_HASH, Witnesses.HASH, 1, IrType.ULong) { (v) -> returning(Expr.Member(v, "hash", 0)) },
            dispatch(WITNESS_EQUAL, Witnesses.EQUAL, 2, IrType.Bool) { (a, b) -> returning(Expr.Binary(a, TokenType.EQUAL_EQUAL, b, 0)) },
            dispatch(WITNESS_CLONE, Witnesses.CLONE, 1, IrType.Any) { (v) -> returning(Expr.MethodCall(v, "clone", emptyList(), 0)) },
            // -1, 0 or 1 from the type's own `<`, asked both ways.
            dispatch(WITNESS_COMPARE, Witnesses.ORDER, 2, IrType.Int) { (a, b) ->
                listOf(
                    IrStmt.If(lowerExpr(Expr.Binary(a, TokenType.LESS, b, 0)), listOf(IrStmt.Return(IrExpr.IntLiteral(-1))), null),
                    IrStmt.If(lowerExpr(Expr.Binary(b, TokenType.LESS, a, 0)), listOf(IrStmt.Return(IrExpr.IntLiteral(1))), null),
                    IrStmt.Return(IrExpr.IntLiteral(0)),
                )
            },
            // -1, 0 or 1 from the type's own `<` and `<=`, and 2 when neither
            // way holds (a NaN).
            dispatch(WITNESS_PARTIAL_COMPARE, Witnesses.PARTIAL_ORDER, 2, IrType.Int) { (a, b) ->
                listOf(
                    IrStmt.If(lowerExpr(Expr.Binary(a, TokenType.LESS, b, 0)), listOf(IrStmt.Return(IrExpr.IntLiteral(-1))), null),
                    IrStmt.If(lowerExpr(Expr.Binary(b, TokenType.LESS, a, 0)), listOf(IrStmt.Return(IrExpr.IntLiteral(1))), null),
                    IrStmt.If(lowerExpr(Expr.Binary(a, TokenType.LESS_EQUAL, b, 0)), listOf(IrStmt.Return(IrExpr.IntLiteral(0))), null),
                    IrStmt.Return(IrExpr.IntLiteral(2)),
                )
            },
            dispatch(WITNESS_DISPLAY, Witnesses.DISPLAY, 1, IrType.String) { (v) ->
                returning(Expr.StringTemplate(listOf(Expr.StringTemplatePart.Expr(v)), 0))
            },
            dispatch(WITNESS_STEP_UNIT, Witnesses.STEP, 1, IrType.Any) { (v) ->
                returning(Expr.Member(v, "unit", 0))
            },
            stepMoveDispatch(WITNESS_STEP_OFFSET, "offset", IrType.Nullable(IrType.Any)),
            stepMoveDispatch(WITNESS_STEP_REACHES, "reaches", IrType.Bool),
            stepMoveDispatch(WITNESS_STEP_MOVED, "moved", IrType.Any),
            dispatch(WITNESS_STEP_STUCK, Witnesses.STEP, 1, IrType.String) { (v) ->
                returning(Expr.Call(STEP_STUCK_TEXT, listOf(v), 0))
            },
        ).filter { it.function.name in witnessDispatchers }
    }

    /**
     * `offset(step, count)` for an erased value, by the concrete type its
     * descriptor names. Unlike the other dispatchers its operands have three
     * types: the value's, the step's - the `S` of the type's `Step<S>` - and
     * `Long`. Every type with a descriptor that implements `Step` gets a
     * branch: a range's descriptor is made where it is built, for its order,
     * before any walk asks it for a step.
     */
    private fun stepMoveDispatch(name: String, member: String, result: IrType): IrTopLevel.Func {
        table.pushScope()
        pushNameScope()
        try {
            val descriptor = registerName("__descriptor")
            table.defineVariable(VariableSymbol("__descriptor", IrType.Int, mutable = false))
            val value = registerName("__value")
            table.defineVariable(VariableSymbol("__value", IrType.Any, mutable = false))
            val step = registerName("__step")
            table.defineVariable(VariableSymbol("__step", IrType.Any, mutable = false))
            val count = registerName("__count")
            table.defineVariable(VariableSymbol("__count", IrType.Long, mutable = false))
            val branches = witnessTypes.values.withIndex().mapNotNull { (id, type) ->
                val stride = strideOf(type) ?: return@mapNotNull null
                val typedValue = registerName("__typed${id}_value")
                table.defineVariable(VariableSymbol("__typed${id}_value", type, mutable = false))
                val typedStep = registerName("__typed${id}_step")
                table.defineVariable(VariableSymbol("__typed${id}_step", stride, mutable = false))
                val call = lowerExpr(
                    Expr.MethodCall(
                        Expr.Identifier("__typed${id}_value", 0),
                        member,
                        listOf(Expr.Identifier("__typed${id}_step", 0), Expr.Identifier("__count", 0)),
                        0,
                    ),
                )
                IrStmt.If(
                    IrExpr.Binary(IrExpr.Var(descriptor, IrType.Int), IrBinaryOp.EQ, IrExpr.IntLiteral(id.toLong()), IrType.Bool),
                    listOf(
                        IrStmt.FinDecl(typedValue, type, IrExpr.Var(value, IrType.Any)),
                        IrStmt.FinDecl(typedStep, stride, IrExpr.Var(step, IrType.Any)),
                        IrStmt.Return(call),
                    ),
                    null,
                )
            }
            val missing = IrStmt.ExprStmt(
                IrExpr.Call("__panic", listOf(IrExpr.StringLiteral("no Step witness for this generic value")), IrType.Nothing),
            )
            return IrTopLevel.Func(IrFunction(
                name,
                listOf(descriptor to IrType.Int, value to IrType.Any, step to IrType.Any, count to IrType.Long),
                result,
                branches + missing + IrStmt.Return(defaultValueForType(result)),
            ))
        } finally {
            popNameScope()
            table.popScope()
        }
    }

    /** The `S` of [type]'s `Step<S>`, or null when it does not step. */
    private fun strideOf(type: IrType): IrType? {
        val name = type.toString()
        val conformance = table.allConformances().firstOrNull {
            it.typeName == name && it.contractName.substringAfterLast("__") == Witnesses.STEP
        } ?: return null
        val stride = conformance.typeArgs.firstOrNull() ?: return type
        return resolveType(stride, emptySet())
    }

    /**
     * `==` and `hash` for each tuple and array type a program compares or
     * hashes. A tuple or an array has no member of its own; it compares and
     * hashes part by part, and each part by its *own* `==` and `hash`, so a
     * pack with a declared `oper==` is compared by it inside a tuple as
     * outside one. Built from the same expressions ordinary code would write
     * and lowered as that code is, so every backend runs the same thing.
     *
     * A helper's body may ask for another (a tuple of tuples), so this runs
     * until none is new.
     */
    private fun structuralFunctions(): List<IrTopLevel> {
        val emitted = mutableListOf<IrTopLevel>()
        var next = 0
        while (next < structuralHelpers.size) {
            val helper = structuralHelpers.values.elementAt(next++)
            emitted.add(structuralFunction(helper))
        }
        return emitted
    }

    private fun structuralFunction(helper: StructuralHelper): IrTopLevel {
        table.pushScope()
        pushNameScope()
        try {
            fun local(source: String, type: IrType, mutable: Boolean = false): String {
                val mangled = registerName(source)
                table.defineVariable(VariableSymbol(source, type, mutable = mutable))
                return mangled
            }
            fun ref(source: String) = Expr.Identifier(source, 0)
            fun part(source: String, at: Expr): Expr = when (helper.type) {
                is IrType.Tuple -> Expr.Member(ref(source), (at as Expr.IntLiteral).value.toString(), 0)
                else -> Expr.Index(ref(source), at, 0, 0)
            }
            val type = helper.type
            return when (helper.kind) {
                StructuralKind.EQUAL -> {
                    val left = local("__left", type)
                    val right = local("__right", type)
                    val equal = { at: Expr -> lowerExpr(Expr.Binary(part("__left", at), TokenType.EQUAL_EQUAL, part("__right", at), 0)) }
                    val body = when (type) {
                        is IrType.Tuple -> listOf(IrStmt.Return(
                            type.elements.indices.map { equal(Expr.IntLiteral(it.toLong(), 0)) }
                                .reduceOrNull { all, next -> IrExpr.Binary(all, IrBinaryOp.AND, next, IrType.Bool) }
                                ?: IrExpr.BoolLiteral(true),
                        ))
                        else -> {
                            val index = local("__index", IrType.Int, mutable = true)
                            val size = { name: String -> IrExpr.Member(IrExpr.Var(name, type), "size", IrType.Int) }
                            listOf(
                                IrStmt.If(
                                    IrExpr.Binary(size(left), IrBinaryOp.NEQ, size(right), IrType.Bool),
                                    listOf(IrStmt.Return(IrExpr.BoolLiteral(false))), null,
                                ),
                                IrStmt.VarDecl(index, IrType.Int, IrExpr.IntLiteral(0)),
                                IrStmt.While(
                                    IrExpr.Binary(IrExpr.Var(index, IrType.Int), IrBinaryOp.LT, size(left), IrType.Bool),
                                    listOf(
                                        IrStmt.If(
                                            IrExpr.Unary(IrUnaryOp.NOT, equal(ref("__index")), IrType.Bool),
                                            listOf(IrStmt.Return(IrExpr.BoolLiteral(false))), null,
                                        ),
                                        IrStmt.Assignment(
                                            index,
                                            IrExpr.Binary(IrExpr.Var(index, IrType.Int), IrBinaryOp.ADD, IrExpr.IntLiteral(1), IrType.Int),
                                        ),
                                    ),
                                ),
                                IrStmt.Return(IrExpr.BoolLiteral(true)),
                            )
                        }
                    }
                    // Both are borrowed: comparing reads, it never takes.
                    IrTopLevel.Func(IrFunction(helper.name, listOf(left to type, right to type), IrType.Bool, body, refParams = setOf(0, 1)))
                }
                StructuralKind.HASH -> {
                    // The mix a derived `hash` uses for a pack's fields: order
                    // matters, so `(1, 2)` and `(2, 1)` differ.
                    val value = local("__value", type)
                    val mixed = { acc: IrExpr, at: Expr ->
                        val hashed = lowerExpr(Expr.Member(part("__value", at), "hash", 0))
                        IrExpr.Binary(
                            IrExpr.Binary(acc, IrBinaryOp.MUL, IrExpr.IntLiteral(31, IrType.ULong), IrType.ULong),
                            IrBinaryOp.ADD, hashed, IrType.ULong,
                        )
                    }
                    val seed = IrExpr.IntLiteral(17, IrType.ULong)
                    val body = when (type) {
                        is IrType.Tuple -> listOf(IrStmt.Return(
                            type.elements.indices.fold(seed as IrExpr) { acc, i -> mixed(acc, Expr.IntLiteral(i.toLong(), 0)) },
                        ))
                        else -> {
                            val hash = local("__hash", IrType.ULong, mutable = true)
                            val index = local("__index", IrType.Int, mutable = true)
                            listOf(
                                IrStmt.VarDecl(hash, IrType.ULong, seed),
                                IrStmt.VarDecl(index, IrType.Int, IrExpr.IntLiteral(0)),
                                IrStmt.While(
                                    IrExpr.Binary(
                                        IrExpr.Var(index, IrType.Int), IrBinaryOp.LT,
                                        IrExpr.Member(IrExpr.Var(value, type), "size", IrType.Int), IrType.Bool,
                                    ),
                                    listOf(
                                        IrStmt.Assignment(hash, mixed(IrExpr.Var(hash, IrType.ULong), ref("__index"))),
                                        IrStmt.Assignment(
                                            index,
                                            IrExpr.Binary(IrExpr.Var(index, IrType.Int), IrBinaryOp.ADD, IrExpr.IntLiteral(1), IrType.Int),
                                        ),
                                    ),
                                ),
                                IrStmt.Return(IrExpr.Var(hash, IrType.ULong)),
                            )
                        }
                    }
                    IrTopLevel.Func(IrFunction(helper.name, listOf(value to type), IrType.ULong, body, refParams = setOf(0)))
                }
            }
        } finally {
            popNameScope()
            table.popScope()
        }
    }

    /** The factory that runs a declared `ctor` of the given arity. */
    private fun ctorFactoryName(typeName: String, arity: Int): String = ctorFactorySymbol(typeName, arity)

    /**
     * A literal the resolver matched to its target's factory: one direct call,
     * the elements evaluated left to right into the factory's variadic slots at
     * their physical width - erased for a generic factory.
     */
    /**
     * An associative literal matched to its target's factory: one direct call
     * receiving a `(key, value)` entry per pair, each key evaluated before its
     * value and each entry before the next. Entries are built at the factory's
     * physical entry layout, erased for a generic factory.
     */
    private fun lowerEntriesFactoryLiteral(expr: Expr.MapLit, factoryName: String): IrExpr {
        val target = resolveType(expr.contextualType!!) as IrType.Named
        val factory = table.lookupFunction(factoryName) ?: error("bracket constructor '$factoryName' is not registered")
        val slots = factory.params.single().second as IrType.Array
        val (keyType, valueType) = (literalFactoryTypes(table, target, factory).first as IrType.Tuple).elements
        val entries = expr.entries.map { (key, value) ->
            IrExpr.TupleLit(
                listOf(coerceToFloat(lowerExpr(key), keyType), coerceToFloat(lowerExpr(value), valueType)),
                slots.element,
            )
        }
        return IrExpr.Call(
            factoryName,
            listOf(IrExpr.ArrayLiteral(entries, IrType.Array(slots.element, entries.size.toLong()))) +
                factoryDescriptorArgs(factoryName, target, expr.line),
            target,
        )
    }

    private fun lowerFactoryLiteral(expr: Expr.ArrayLiteral, factoryName: String): IrExpr {
        val target = resolveType(expr.contextualType!!) as IrType.Named
        val factory = table.lookupFunction(factoryName) ?: error("bracket constructor '$factoryName' is not registered")
        val slots = factory.params.single().second as IrType.Array
        val (element, _) = literalFactoryTypes(table, target, factory)
        val elements = expr.elements.map { coerceToFloat(lowerExpr(it), element) }
        return IrExpr.Call(
            factoryName,
            listOf(IrExpr.ArrayLiteral(elements, IrType.Array(slots.element, elements.size.toLong()))) +
                factoryDescriptorArgs(factoryName, target, expr.line),
            target,
        )
    }

    /**
     * The pointer behind `p.*` when what it points at cannot itself be indexed.
     *
     * Indexing that deref means reading a slot of the buffer, so the pointer is
     * what gets indexed. A pointer to something indexable in its own right - an
     * `Array<T>*` - is dereferenced and then indexed, as written.
     */
    private fun bufferPointerTarget(target: Expr): Expr? {
        val deref = target as? Expr.Deref ?: return null
        val pointer = lowerExpr(deref.target).type as? IrType.Pointer ?: return null
        return if (isIndexableType(pointer.inner)) null else deref.target
    }

    /** Whether `x[i]` means something for a value of this type on its own. */
    private fun isIndexableType(type: IrType): Boolean = when (type) {
        is IrType.Array, is IrType.Map, is IrType.Set, is IrType.Pointer -> true
        IrType.String -> true
        is IrType.Named -> table.lookupMethod(type.name, "index") != null
        else -> false
    }

    /** What one slot of an allocated repetition holds; see the resolver's twin. */
    private fun repeatedElementType(construct: Expr): IrType? {
        val name = when (construct) {
            is Expr.InferredMember -> table.lookupInferredMember(construct)
            is Expr.Call -> construct.callee
            else -> null
        } ?: return null
        // A type parameter names no type of its own; see the resolver's twin.
        return when {
            IrType.isPrimitiveName(name) -> IrType.fromName(name)
            table.lookupStruct(name) != null -> IrType.Named(name)
            else -> IrType.Any
        }
    }

    /**
     * `.[args; count]` - `count` values built by the same construction.
     *
     * An array is *filled*: `count` slots holding the element default, which is
     * what the `Array_fill` intrinsic every backend already implements does.
     * Anything else runs the `ctor` that declared it takes a repetition, with
     * the count arriving as its last argument - the same shape the declaration
     * put it in.
     *
     * Returns null when the left side names no type, leaving `f() * 2` to be the
     * multiplication it has always been.
     */
    private fun lowerRepeatedConstruction(construct: Expr, count: Expr): IrExpr? {
        val alloc = construct as? Expr.Alloc
        val head = alloc?.value ?: construct
        val call = when (head) {
            is Expr.Call -> head
            is Expr.InferredMember -> table.inferredConstructionCall(head)
                ?: if (alloc != null) Expr.Call("Any", head.ctorArgs.orEmpty(), head.line) else return null
            else -> return null
        }
        val length = lowerExpr(count)
        val owner = IrType.Named(call.callee, call.typeArgs.map { resolveType(it) })
        val ctor = ctorFactorySymbol(call.callee, call.args.size + 1, repeated = true)
        if (alloc == null && table.lookupFunction(ctor) != null) {
            val args = listOfNotNull(boundedSelf(call.callee, call.typeArgs, call.line)) + call.args.map { lowerExpr(it) } + length
            return IrExpr.Call(ctor, args, owner)
        }
        val factory = if (alloc == null && owner.name != "Array")
            table.lookupTypeStatic(owner.name, org.azora.lang.frontend.BRACKET_CONSTRUCTOR) else null
        val element = when {
            alloc != null -> repeatedElementType(head) ?: IrType.Any
            factory != null -> literalFactoryTypes(table, owner, factory).first
            else -> owner.args.firstOrNull() ?: IrType.Any
        }
        val storage = if (alloc != null) IrType.Pointer(element, mutable = alloc.mutable)
            else factory?.params?.single()?.second ?: IrType.Array(element)
        fun allocate(n: IrExpr) = IrExpr.Call(if (alloc == null) Intrinsics.ARRAY_FILL else "__allocBuffer", listOf(n), storage)
        if (factory == null && call.args.isEmpty()) return allocate(length)
        val value = when (call.args.size) {
            0 -> defaultValueForType(element)
            1 -> coerceToFloat(lowerExpr(call.args.first()), element)
            else -> {
                val type = typeRefOf(element) as TypeRef.Named
                lowerExpr(Expr.Call(type.name, call.args, head.line, typeArgs = type.args))
            }
        }
        val name = "__repeat_" + generatedTraceFunctions.size
        val n = IrExpr.Var("__repeat_count", IrType.Int)
        val index = IrExpr.Var("__repeat_at", IrType.Int)
        val slots = IrExpr.Var("__repeat_slots", storage)
        val captures = linkedMapOf<String, IrType>()
        collectTraceCaptures(value, captures)
        captures.remove("__null")
        val loop = listOf(IrStmt.IndexAssign(slots, index, value),
            IrStmt.Assignment(index.name, IrExpr.Binary(index, IrBinaryOp.ADD, IrExpr.IntLiteral(1), IrType.Int)))
        generatedTraceFunctions += IrFunction(name, listOf(n.name to IrType.Int) + captures.toList(), storage,
            listOf(IrStmt.VarDecl(slots.name, storage, allocate(n)), IrStmt.VarDecl(index.name, IrType.Int, IrExpr.IntLiteral(0)),
                IrStmt.While(IrExpr.Binary(index, IrBinaryOp.LT, n, IrType.Bool), loop), IrStmt.Return(slots)),
            refParams = (1..captures.size).toSet())
        val result = IrExpr.Call(name, listOf(length) + captures.map { IrExpr.Var(it.key, it.value) }, storage)
        return if (factory == null) result else IrExpr.Call(factory.name,
            listOf(result) + factoryDescriptorArgs(factory.name, owner, call.line), owner)
    }

    /**
     * The value a bounded pack's ctor factory runs on, built where the type
     * arguments are known: field defaults, and the `Hash`/`Equal`/`Order`
     * descriptors those arguments give. Null for a pack without such a bound,
     * whose factory builds the value itself.
     */
    private fun boundedSelf(pack: String, typeArgs: List<TypeRef>, line: Int): IrExpr? {
        if (pack !in packWitnessBounds) return null
        val struct = table.lookupStruct(pack) ?: return null
        val names = struct.fields.map { it.name }
        val resolved = typeArgs.map { resolveType(it, currentGenericTypeParams) }
        return IrExpr.StructCtor(
            pack,
            names,
            withDescriptors(pack, names, loweredFieldValues(struct, emptyList(), resolved), typeArgs, line),
            IrType.Named(pack, resolved),
        )
    }

    /**
     * The answer to `value is Type` where the value's own type already gives
     * it, or null where only the running program can.
     *
     * A runtime check reads a tag the value carries, which only a dynamic value
     * has - `Any`, a `Var<…>`, an optional, a spec-typed box, a variant. An
     * `Int` carries none: asking the runtime about one read the integer as a
     * pointer and crashed natively. Only a value read from a binding or a field
     * is decided here, so no evaluation is dropped.
     */
    private fun staticIsCheck(value: IrExpr, typeName: String): Boolean? {
        fun pure(expr: IrExpr): Boolean = when (expr) {
            is IrExpr.Var -> true
            is IrExpr.Member -> pure(expr.target)
            is IrExpr.TupleAccess -> pure(expr.target)
            is IrExpr.IntLiteral, is IrExpr.DoubleLiteral, is IrExpr.StringLiteral,
            is IrExpr.BoolLiteral, is IrExpr.CharLiteral -> true
            else -> false
        }
        if (!pure(value)) return null
        val own = value.type
        val dynamic = own == IrType.Any || own is IrType.Variant || own is IrType.Nullable ||
            (own is IrType.Named && (table.lookupSpec(own.name) != null || table.lookupSlot(own.name) != null ||
                table.lookupStruct(own.name) == null))
        if (dynamic) return null
        val asked = resolveType(TypeRef.Named(typeName))
        if (own == asked) return true
        if (own is IrType.Named && table.lookupSpec(typeName) != null) return table.conformsTo(own.name, typeName)
        return false
    }

    /**
     * The symbol of a member declared in an `impl` on an aggregate builtin, or
     * null when [type] is not an aggregate or declares no such member.
     */
    private fun aggregateMemberSymbol(type: IrType, name: String): String? {
        val owner = when (type) {
            is IrType.Array -> "Array"
            is IrType.Map -> "Map"
            is IrType.Set -> "Set"
            // A tuple's members are specialized per shape (`specializeTuples`).
            is IrType.Tuple -> VariadicMonomorphizer.tupleMemberOwner(type.elements.map(::typeRefOf))
            else -> return null
        }
        // A type-level constant (`impl Array { bridge fin size }`) is bodyless
        // too: the backend reads it from the value, so it stays a member access.
        if (table.lookupTypeStatic(owner, name) != null) return null
        val mangled = table.lookupMethod(owner, name) ?: return null
        // A bodyless member (`bridge prop size`) has no function to call - the
        // backend reads it from the value's own representation - so it stays a
        // member access and only its *declaration* is what makes it legal.
        if (table.lookupFunction(mangled)?.isBodyless != false) return null
        return mangled
    }

    /**
     * One step of an iterator walk, bound to the function that implements it.
     *
     * `for row in query` and `loop query { … }` are lowered here rather than
     * parsed, so nothing downstream resolves what they produce. An
     * `IrExpr.MethodCall` left standing is a name looked up at runtime, which
     * the interpreter can do and a native backend cannot - it reached
     * LlvmCodegen as `; method .hasNext - not lowered` and a default value, so
     * the loop never advanced and the query silently yielded nothing.
     *
     * Falls back to the unresolved form when the receiver's type has no such
     * method, which leaves the previous behaviour exactly where it was.
     */
    private fun iteratorCall(receiver: IrExpr, method: String, fallbackType: IrType): IrExpr {
        val owner = (receiver.type as? IrType.Named)?.name
        val mangled = owner?.let { table.lookupMethod(it, method) }
            ?: return IrExpr.MethodCall(receiver, method, emptyList(), fallbackType)
        val returnType = table.lookupFunction(mangled)?.returnType ?: fallbackType
        return IrExpr.Call(mangled, listOf(receiver), returnType)
    }

    /**
     * The call `expr` reads as a member of a value a `with` block opened, or null.
     *
     * `using c { bump() }` is `c.bump()`, and a scope-qualified call reaches its
     * contextual receiver the same way: `yield(1)` names the member `yield`,
     * and the scope only says where it was declared, not what it is called on.
     *
     * This is tried before construction, so a member and a pack may share a name:
     * the `with` block names a receiver on purpose, and inside it that member is
     * what was meant.
     */
    /** The nearest contextual value of [type], or null when none is in scope. */
    private fun contextualValueOf(type: IrType): IrExpr? =
        contextualValues.asReversed().flatMap { it.values }.firstOrNull { it.type == type }

    private fun contextualCall(expr: Expr.Call, deliberateOnly: Boolean = false): IrExpr? {
        val name = expr.callee.substringAfterLast("__")
        val frames = contextualValues.asReversed().filter { !deliberateOnly || it.prefersMembers }
        for (frame in frames) {
        for (ctx in frame.values) {
            val ct = ctx.type
            if (ct !is IrType.Named) continue
            // Mirrors what the resolver typed: a member answers before a free
            // function only when it is the call's own type or a `with` receiver.
            if (!frame.prefersMembers && ct.name != currentReceiverType) continue
            // The member the call is written inside must not shadow itself.
            if (ct.name == currentReceiverType && name == currentMemberName) continue
            val mangled = table.lookupMethod(ct.name, name) ?: continue
            val func = table.lookupFunction(mangled) ?: continue
            if (func.isBodyless || func.memberCallStyle == MemberCallStyle.PROPERTY) continue
            // Reached as a member, so its arguments bind as a member's do -
            // defaults, named arguments and a trailing block all apply, exactly
            // as they would had the receiver been written out.
            return IrExpr.Call(mangled, listOf(ctx) + lowerMethodArguments(expr.args, func, mangled), func.returnType)
        }
        }
        return null
    }

    private fun lowerExpr(expr: Expr): IrExpr {
        return when (expr) {
            // The resolver already decided which type the dot meant; lowering
            // reads that answer rather than deriving it again from a context it
            // no longer has.
            is Expr.InferredMember -> lowerInferredMember(expr, table.lookupInferredMember(expr))
            // Only a macro arm taking `[...${key: value}]` can consume one, and the
            // expander does so before lowering. Reaching here means no arm matched.
            is Expr.MapEntryArg -> error(
                "line ${expr.line}: 'key: value' is only an argument of a macro that takes " +
                    "'[...\${key: value}]' - no macro arm matched this invocation",
            )
            is Expr.IntLiteral -> IrExpr.IntLiteral(expr.value, IrType.defaultInt, expr.magnitude ?: expr.text)
            is Expr.DoubleLiteral -> IrExpr.DoubleLiteral(expr.value, IrType.defaultFloat, expr.text)
            is Expr.StringLiteral -> IrExpr.StringLiteral(expr.value)
            is Expr.BoolLiteral -> IrExpr.BoolLiteral(expr.value)
            is Expr.NullLiteral -> IrExpr.Var("__null", IrType.Any)
            is Expr.NamedArg -> lowerExpr(expr.value)
            is Expr.Cast -> {
                val target = resolveType(expr.targetType)
                val inner = literalAtDeclaredType(expr.expr, target) ?: lowerExpr(expr.expr)
                // Numeric casts convert the value. Pointer-carrying values
                // (String, arrays, packs, Any, pointers) cast to/from integer
                // types for FFI (`window as Long`); native backends lower these
                // to ptrtoint/inttoptr. All other casts (interface upcasts,
                // Any) are representation-preserving no-ops.
                fun isNumericish(t: IrType) = IrType.isNumeric(t) || t == IrType.Char
                fun isPointerish(t: IrType) =
                    t == IrType.String || t == IrType.Any || t is IrType.Array || t is IrType.Map || t is IrType.Set ||
                        t is IrType.Named || t is IrType.Pointer || t is IrType.Nullable || t is IrType.Tuple ||
                        (t is IrType.Function && t.isForeign)
                val innerType = inner.type
                // A user-declared `oper as<U> T&.(): U` takes precedence over the
                // built-in conversions: a type that says how it converts should be
                // asked, rather than reinterpreted. Each cast form asks its own
                // member, so `as`, `as?` and `as*` never stand in for one another.
                val castMember = when (expr.kind) {
                    CastKind.STATIC -> "operas"
                    CastKind.DYNAMIC -> "operas?"
                    CastKind.REINTERPRET -> "operas*"
                }
                // `impl Cast<Fahrenheit> for Celsius` registers its member under
                // the target, so a type may convert to more than one thing; the
                // bare name is the older target-agnostic `oper as<U>`.
                val targetKey = (target as? IrType.Named)?.name ?: target.toString()
                val userCast = (innerType as? IrType.Named)?.let {
                    table.lookupMethod(it.name, "$castMember@$targetKey")
                        ?: table.lookupMethod(it.name, castMember)
                }
                // `raw as? Key` - the case of a valued enum whose value is `raw`.
                if (expr.kind == CastKind.DYNAMIC && target is IrType.Named && innerType != target) {
                    table.lookupEnumValues(target.name)?.let { return enumCaseOf(coerceToFloat(inner, it.type), target) }
                }
                if (userCast != null) {
                    val declared = table.lookupFunction(userCast)?.returnType
                    // The operator states what it returns; a checked cast that did not
                    // say so still yields `T?`, which is what `as?` means.
                    val result = declared?.takeUnless { it == IrType.Any || it == IrType.Unit }
                        ?: if (expr.kind == CastKind.DYNAMIC) IrType.Nullable(target) else target
                    return IrExpr.Call(userCast, listOf(inner), result)
                }
                when {
                    // `x as? T` / `dyncast<T>(x)` - runtime-checked downcast to `T?`:
                    // the value if it is a `T`, otherwise null.
                    expr.kind == CastKind.DYNAMIC ->
                        IrExpr.Call(
                            "__dynCast",
                            listOf(inner, IrExpr.StringLiteral((expr.targetType as? TypeRef.Named)?.name ?: expr.targetType.displayName())),
                            IrType.Nullable(target),
                        )
                    // A custom `impl as String` conversion takes priority over the
                    // default stringify (so `label as String` calls the user method).
                    target == IrType.String && innerType is IrType.Named &&
                        table.lookupMethod(innerType.name, "asString") != null -> {
                        val mangled = table.lookupMethod(innerType.name, "asString")!!
                        IrExpr.Call(mangled, listOf(inner), IrType.String)
                    }
                    expr.kind == CastKind.STATIC && target == IrType.String &&
                        innerType is IrType.Named && table.lookupEnum(innerType.name) != null ->
                        stringifyEnum(inner)
                    // `x as String` / `cast<String>(x)` - converting cast: stringify
                    // the value via the single-part string-template machinery (equivalent
                    // to "${x}"), which every backend already supports. `as*` (reinterpret)
                    // never stringifies.
                    expr.kind == CastKind.STATIC && target == IrType.String ->
                        IrExpr.StringTemplate(listOf(IrExpr.IrTemplatePart.Expr(rendered(inner))))
                    target == innerType -> inner
                    // Upcast a concrete `pack` to a spec it implements: mark it as a
                    // representation coercion so native backends can box it into a fat
                    // pointer for dynamic dispatch. The interpreter treats a NumCast
                    // of a non-numeric as identity (the value keeps its `__type`).
                    expr.kind != CastKind.DYNAMIC && target is IrType.Named && innerType is IrType.Named &&
                        table.lookupSpec(target.name)?.isDecorator == false &&
                        table.conformsTo(innerType.name, target.name) ->
                        IrExpr.NumCast(inner, target)
                    isNumericish(target) && isNumericish(innerType) -> IrExpr.NumCast(inner, target)
                    // pointer → integer / integer → pointer (FFI)
                    isNumericish(target) && isPointerish(innerType) -> IrExpr.NumCast(inner, target)
                    isPointerish(target) && isNumericish(innerType) -> IrExpr.NumCast(inner, target)
                    else -> inner
                }
            }
            is Expr.IsCheck -> {
                val inner = lowerExpr(expr.expr)
                // `x is Int` carries the scope-qualified name; the runtime
                // compares against the type's own name, which is what a
                // declaration is registered under.
                val typeName = table.canonicalTypeName(expr.typeName)
                staticIsCheck(inner, typeName)?.let { return IrExpr.BoolLiteral(it) }
                IrExpr.Call("__isCheck", listOf(inner, IrExpr.StringLiteral(typeName)), IrType.Bool)
            }
            is Expr.InlineForArgs ->
                error("'inline for' argument reached IR generation at line ${expr.line}")
            is Expr.InCheck -> {
                // `x in xs` is `xs.contains(x)`, lowered as that call is: a
                // pack's own `contains` (a `Range`'s) is called as its member,
                // a built-in collection's natively.
                val call = lowerExpr(Expr.MethodCall(expr.collection, "contains", listOf(expr.value), expr.line, expr.column))
                if (expr.negated) IrExpr.Unary(IrUnaryOp.NOT, call, IrType.Bool) else call
            }
            is Expr.NullCoalesce -> {
                val left = lowerExpr(expr.left)
                // `b ?? 0` with `b: Cent?` - a literal fallback is read at what
                // `b` holds, as the resolver reads it; lowered as an `Int`, the
                // whole coalesce was an `Int` and LLVM answered `0`.
                val held = (left.type as? IrType.Nullable)?.inner
                val right = lowerExpr(expr.right).let { if (held != null) coerceToFloat(it, held) else it }
                IrExpr.Call(Intrinsics.NULL_COALESCE, listOf(left, right), right.type)
            }
            is Expr.SafeMember -> {
                val target = lowerExpr(expr.target)
                IrExpr.Call("__safeMember", listOf(target, IrExpr.StringLiteral(expr.name)), IrType.Any)
            }
            is Expr.CharLiteral -> IrExpr.CharLiteral(expr.value)
            is Expr.Identifier -> {
                // A field default written in terms of an earlier field. What
                // that field holds is decided by the construction, not by the
                // declaration, so the value was bound just before this default
                // was lowered.
                constructionBindings?.get(expr.name)?.let { return it }
                // A member a `using` block opened stands closer than a global of
                // the same name, as the resolver typed it: inside
                // `using self { purge (keys, values) }`, `values` is the field.
                if (table.isGlobalOnly(expr.name)) {
                    contextualValues.asReversed().filter { it.prefersMembers }.forEach { frame ->
                        frame.values.forEach { value ->
                            val owner = (value.type as? IrType.Named)?.let { table.lookupStruct(it.name) }
                            owner?.field(expr.name)?.let { field ->
                                return IrExpr.Member(value, expr.name, field.type)
                            }
                        }
                    }
                }
                val sym = table.lookupVariable(expr.name)
                // `Vec3f::zero` names a member of whatever `Vec3f` aliases, as it did
                // when the resolver typed it.
                val aliased = if (sym == null) throughTypeAlias(expr.name) else null
                val aliasedSym = aliased?.let { table.lookupVariable(it) }
                if (sym != null) {
                    val read = IrExpr.Var(resolveName(expr.name), sym.type)
                    // Proven non-null here: the read is the value the optional
                    // holds, as `.require()` lowers, with the test as its guard.
                    if (narrowedBinding(expr.name) === sym) IrExpr.NumCast(read, (sym.type as IrType.Nullable).inner) else read
                } else if (aliasedSym != null) {
                    IrExpr.Var(resolveName(aliased), aliasedSym.type)
                } else if (expr.name == "Unit") {
                    IrExpr.UnitLiteral
                } else {
                    // Implicit self: bare field name in a method reads the
                    // receiver's field.
                    val field = currentReceiverType?.let { table.lookupStruct(it)?.field(expr.name) }
                    if (field != null) {
                        val selfSym = table.lookupVariable("self")
                        if (selfSym != null) {
                            IrExpr.Member(IrExpr.Var(resolveName("self"), selfSym.type), expr.name, field.type)
                        } else {
                            IrExpr.Var(expr.name, IrType.Any)
                        }
                    } else {
                        IrExpr.Var(expr.name, IrType.Any)
                    }
                }
            }
            is Expr.UpperScopeAccess -> {
                val sym = table.lookupVariableInUpperScope(expr.name, expr.depth)!!
                IrExpr.Var(resolveUpperName(expr.name, expr.depth), sym.type)
            }
            is Expr.Unary -> {
                val operand = lowerExpr(expr.operand)
                // The declared operator, if the operand's type has one. Same
                // decision the resolver made, from the same table.
                (operand.type as? IrType.Named)?.let { named ->
                    unaryOverloadName(expr.op)?.let { operName ->
                        table.lookupUnaryOperator(named.name, operName)?.let { mangled ->
                            val func = table.lookupFunction(mangled)!!
                            return IrExpr.Call(mangled, listOf(operand), func.returnType)
                        }
                    }
                }
                val op = when (expr.op) {
                    TokenType.MINUS -> IrUnaryOp.NEG
                    TokenType.BANG -> IrUnaryOp.NOT
                    TokenType.TILDE -> IrUnaryOp.BIT_NOT
                    else -> error("Unknown unary op: ${expr.op}")
                }
                IrExpr.Unary(op, operand, operand.type)
            }
            is Expr.IncDec -> {
                val target = lowerExpr(expr.target)
                val variable = target as? IrExpr.Var
                    ?: error("increment expression target must lower to a variable")
                IrExpr.IncDec(
                    variable,
                    if (expr.op == TokenType.PLUS_PLUS) 1 else -1,
                    expr.prefix,
                )
            }
            is Expr.Binary -> {
                // `.[args; count]` - `count` values built the same way, not a
                // product. The resolver has already said this is a construction.
                asRepeatedConstruction(expr)?.let { (construct, count) ->
                    lowerRepeatedConstruction(construct, count)?.let { return it }
                }
                // Two values of a type parameter bounded by `Equal` compare as
                // the concrete type its descriptor names.
                if (expr.op == TokenType.EQUAL_EQUAL || expr.op == TokenType.BANG_EQUAL) {
                    val param = witnessParamOf(expr.left) ?: witnessParamOf(expr.right)
                    if (param != null && Witnesses.EQUAL in witnessBounds[param].orEmpty()) {
                        val equal = witnessCall(
                            WITNESS_EQUAL,
                            listOf(witnessSources.getValue(param), lowerExpr(expr.left), lowerExpr(expr.right)),
                            IrType.Bool,
                        )
                        return if (expr.op == TokenType.EQUAL_EQUAL) equal
                        else IrExpr.Unary(IrUnaryOp.NOT, equal, IrType.Bool)
                    }
                }
                // Values of a type parameter bounded by `Order` order as the
                // concrete type does: `a < b` is `compare(a, b) < 0`.
                val ordering = when (expr.op) {
                    TokenType.LESS -> IrBinaryOp.LT
                    TokenType.LESS_EQUAL -> IrBinaryOp.LTE
                    TokenType.GREATER -> IrBinaryOp.GT
                    TokenType.GREATER_EQUAL -> IrBinaryOp.GTE
                    else -> null
                }
                if (ordering != null) {
                    val param = witnessParamOf(expr.left) ?: witnessParamOf(expr.right)
                    if (param != null && Witnesses.ORDER in witnessBounds[param].orEmpty()) {
                        val compare = witnessCall(
                            WITNESS_COMPARE,
                            listOf(witnessSources.getValue(param), lowerExpr(expr.left), lowerExpr(expr.right)),
                            IrType.Int,
                        )
                        return IrExpr.Binary(compare, ordering, IrExpr.IntLiteral(0), IrType.Bool)
                    }
                    // A partial order answers 2 for "unordered" (a NaN), which
                    // none of the four relations holds for.
                    if (param != null && Witnesses.PARTIAL_ORDER in witnessBounds[param].orEmpty()) {
                        val compare = witnessCall(
                            WITNESS_PARTIAL_COMPARE,
                            listOf(witnessSources.getValue(param), lowerExpr(expr.left), lowerExpr(expr.right)),
                            IrType.Int,
                        )
                        fun holds(op: IrBinaryOp, value: Long) =
                            IrExpr.Binary(compare, op, IrExpr.IntLiteral(value), IrType.Bool)
                        return when (ordering) {
                            IrBinaryOp.LT -> holds(IrBinaryOp.EQ, -1)
                            IrBinaryOp.LTE -> holds(IrBinaryOp.LTE, 0)
                            IrBinaryOp.GT -> holds(IrBinaryOp.EQ, 1)
                            else -> IrExpr.Binary(holds(IrBinaryOp.GTE, 0), IrBinaryOp.AND, holds(IrBinaryOp.LT, 2), IrType.Bool)
                        }
                    }
                }
                var left = lowerExpr(expr.left)
                // `x != null && use(x)` - as the resolver typed it (TYPE_DIP §2.1).
                val outcome = OptionalNarrowing.rightOperandOutcome(expr)
                var right = if (outcome == null) lowerExpr(expr.right)
                    else narrowing(expr.left, outcome) { lowerExpr(expr.right) }
                // A tuple or an array compares part by part, by each part's own `==`.
                if ((expr.op == TokenType.EQUAL_EQUAL || expr.op == TokenType.BANG_EQUAL) &&
                    isStructural(left.type) && isStructural(right.type)
                ) {
                    val equal = structuralCall(StructuralKind.EQUAL, left.type, listOf(left, right), IrType.Bool)
                    return if (expr.op == TokenType.EQUAL_EQUAL) equal else IrExpr.Unary(IrUnaryOp.NOT, equal, IrType.Bool)
                }
                // Pointer arithmetic: ptr + n, ptr - n, ptr - ptr
                if (left.type is IrType.Pointer && IrType.isInteger(right.type) &&
                    (expr.op == TokenType.PLUS || expr.op == TokenType.MINUS)) {
                    val fn = if (expr.op == TokenType.PLUS) "__ptrAdd" else "__ptrSub"
                    return IrExpr.Call(fn, listOf(left, right), left.type)
                }
                if (IrType.isInteger(left.type) && right.type is IrType.Pointer && expr.op == TokenType.PLUS) {
                    return IrExpr.Call("__ptrAdd", listOf(right, left), right.type)
                }
                if (left.type is IrType.Pointer && right.type is IrType.Pointer && expr.op == TokenType.MINUS) {
                    return IrExpr.Call("__ptrDiff", listOf(left, right), IrType.Int)
                }
                // A primitive left operand may still have a declared operator, but only
                // one that names its operand - see the resolver for why.
                if (left.type !is IrType.Named && IrType.isNumeric(left.type)) {
                    operOverloadName(expr.op)?.let { operName ->
                        val key = operandKeyOf(right.type)
                        if (key != null && key != left.type.toString()) {
                            table.lookupMethod(left.type.toString(), "$operName@$key")?.let { mangled ->
                                // A `bridge` operator registers its name and no
                                // function: the backend's own arithmetic answers.
                                val func = table.lookupFunction(mangled) ?: return@let
                                return IrExpr.Call(mangled, listOf(left, right), func.returnType)
                            }
                            // `2.0 * v`: the literal is read at the primitive that
                            // declares the operator - the resolver's choice.
                            literalOperandOf(expr.left)?.let { literal ->
                                table.lookupLiteralReceiverOperator(operName, key, literal)?.let { (owner, mangled) ->
                                    val func = table.lookupFunction(mangled) ?: return@let
                                    val receiver = coerceToFloat(left, IrType.fromName(owner))
                                    return IrExpr.Call(mangled, listOf(receiver, right), func.returnType)
                                }
                            }
                        }
                    }
                }
                // Operator overloading on user types
                if (left.type is IrType.Named) {
                    val lt = left.type as IrType.Named
                    // A declared operator wins; otherwise the comparison family
                    // rewrites (the DIP, §5.4/§5.5). The same decision the
                    // resolver made, from the same routine.
                    when (val plan = comparisonPlan(expr.op, lt.name, operandKeyOf(right.type), table, literalOperandOf(expr.right))) {
                        is ComparisonPlan.Direct -> {
                            val func = table.lookupFunction(plan.mangled)!!
                            return IrExpr.Call(plan.mangled, listOf(left, operandAt(right, func)), func.returnType)
                        }
                        // `a < b` → `(a <=> b).isLess`. The `<=>` call is the
                        // receiver, so it happens once, and which of `Compare` or
                        // `PartialCompare` answers decides what the predicate
                        // means - `NaN` makes all four false without the compiler
                        // knowing anything about NaN.
                        //
                        // The predicate is reached as a direct call rather than a
                        // method call: a fieldless enum has no runtime object to
                        // dispatch on, so its members are ordinary functions over
                        // the value, and the result type of `<=>` is what names
                        // the enum they belong to.
                        is ComparisonPlan.Spaceship -> {
                            val cmp = table.lookupFunction(plan.mangled)!!
                            val threeWay = IrExpr.Call(plan.mangled, listOf(left, right), cmp.returnType)
                            val resultName = (cmp.returnType as? IrType.Named)?.name
                            val predicate = resultName?.let { table.lookupMethod(it, plan.predicate) }
                            if (predicate != null) {
                                return IrExpr.Call(predicate, listOf(threeWay), IrType.Bool)
                            }
                            return IrExpr.MethodCall(threeWay, plan.predicate, emptyList(), IrType.Bool)
                        }
                        is ComparisonPlan.NegatedEquals -> {
                            val func = table.lookupFunction(plan.mangled)!!
                            return IrExpr.Unary(
                                IrUnaryOp.NOT,
                                IrExpr.Call(plan.mangled, listOf(left, right), func.returnType),
                                IrType.Bool,
                            )
                        }
                        null -> Unit
                    }
                    // Legacy same-type named-method overloads.
                    if (left.type == right.type) {
                        val methodName = operatorMethodName(expr.op)
                        if (methodName != null) {
                            val mangled = table.lookupMethod(lt.name, methodName)
                            if (mangled != null) {
                                val func = table.lookupFunction(mangled)!!
                                return IrExpr.Call(mangled, listOf(left, right), func.returnType)
                            }
                        }
                        if (expr.op == TokenType.BANG_EQUAL) {
                            val eqMangled = table.lookupMethod(lt.name, "equals")
                            if (eqMangled != null) {
                                val func = table.lookupFunction(eqMangled)!!
                                return IrExpr.Unary(IrUnaryOp.NOT,
                                    IrExpr.Call(eqMangled, listOf(left, right), func.returnType), IrType.Bool)
                            }
                        }
                    }
                }
                // `a <=> b` on a built-in. There is no three-way machine
                // instruction and no let-binding in the IR, so it lowers to the
                // two tests a hand-written comparison makes. The floating-point
                // form needs the third: a NaN is not less, not greater and not
                // equal, and `Unordered` is the only honest answer.
                if (expr.op == TokenType.SPACESHIP) {
                    val partial = left.type in IrType.floatTypes || right.type in IrType.floatTypes ||
                        left.type == IrType.Any || right.type == IrType.Any
                    val enumName = if (partial) "PartialCompare" else "Compare"
                    val resultType = IrType.Named(enumName)
                    val less = IrExpr.Binary(left, IrBinaryOp.LT, right, IrType.Bool)
                    val greater = IrExpr.Binary(left, IrBinaryOp.GT, right, IrType.Bool)
                    val equal = IrExpr.Binary(left, IrBinaryOp.EQ, right, IrType.Bool)
                    val tail = if (partial) {
                        IrExpr.IfExpr(
                            equal,
                            IrExpr.EnumLiteral(enumName, "Equal"),
                            IrExpr.EnumLiteral(enumName, "Unordered"),
                            resultType,
                        )
                    } else {
                        IrExpr.EnumLiteral(enumName, "Equal")
                    }
                    return IrExpr.IfExpr(
                        less,
                        IrExpr.EnumLiteral(enumName, "Less"),
                        IrExpr.IfExpr(greater, IrExpr.EnumLiteral(enumName, "Greater"), tail, resultType),
                        resultType,
                    )
                }
                val op = lowerBinaryOp(expr.op)
                // `small - 2` with `small: Byte` is a `Byte`: an unsuffixed
                // integer literal is read at the other operand's width, as the
                // resolver reads it. Widening it to `Int` instead left the
                // result labelled `Int` while LLVM computed it in eight bits.
                val leftType = left.type
                val rightType = right.type
                if (leftType is IrType.Integer && rightType is IrType.Integer && leftType != rightType) {
                    if (isUntypedIntegerLiteral(expr.right)) integerConstantAt(right, leftType)?.let { right = it }
                    else if (isUntypedIntegerLiteral(expr.left)) integerConstantAt(left, rightType)?.let { left = it }
                }
                val type = when (op) {
                    IrBinaryOp.EQ, IrBinaryOp.NEQ,
                    IrBinaryOp.LT, IrBinaryOp.LTE,
                    IrBinaryOp.GT, IrBinaryOp.GTE,
                    IrBinaryOp.AND, IrBinaryOp.OR -> IrType.Bool
                    // Arithmetic widens to the common numeric type (`Int / Double` → Double,
                    // `Byte + Long` → Long) so backends emit one machine type; `*` also
                    // doubles as string repetition.
                    IrBinaryOp.ADD, IrBinaryOp.SUB, IrBinaryOp.MUL, IrBinaryOp.DIV, IrBinaryOp.MOD -> {
                        if (left.type == IrType.String || right.type == IrType.String) IrType.String
                        else numericResultType(left.type, right.type)
                    }
                    else -> left.type // bitwise / shift - keep the left operand type
                }
                if (type == IrType.String) {
                    left = stringifyEnum(left)
                    right = stringifyEnum(right)
                }
                if (op in ARITHMETIC_OPS && type in IrType.floatTypes) {
                    // `Int * Double` is a `Double` (the resolver's promotion):
                    // the integer is converted, and a float literal is read
                    // at the promoted type - never cast down to the integer's.
                    left = promotedOperand(left, type)
                    right = promotedOperand(right, type)
                } else {
                    left = coerceToFloat(left, right.type)
                    right = coerceToFloat(right, left.type)
                }
                IrExpr.Binary(left, op, right, type)
            }
            is Expr.Call -> {
                if (expr.callee == STEP_STUCK_TEXT && expr.receiver == null) return stepStuckText(expr.args.single())
                // `Array(a, b, c)` - the compiler's own aggregate; see the
                // resolver, which types it the same way and just as early.
                if (expr.callee == Intrinsics.ARRAY && expr.receiver == null) {
                    return lowerExpr(arrayCallLiteral(expr))
                }
                if (expr.callee == Intrinsics.TUPLE && expr.receiver == null) {
                    tupleCallLiteral(expr)?.let { return lowerExpr(it) }
                }
                // `Byte(4)` - a literal read at a width. The type says it is
                // written as a literal, so what comes out is that literal, at
                // that width, and no call is made at all.
                literalAtWidth(expr)?.let { return it }
                // Value call `receiver(args)` - lower the receiver (a function value)
                // and emit an indirect call carrying it.
                expr.receiver?.let { recv ->
                    val target = lowerExpr(recv)
                    val callable = target.type as? IrType.Function
                    val ret = callable?.ret ?: IrType.Any
                    val args = expr.args.map { lowerExpr(it) } +
                        (callable?.let { contextualArguments(it, expr.args.size) } ?: emptyList())
                    return IrExpr.Call("", args, ret, receiver = target)
                }
                if (expr.callee == "__defaultLogLevel") {
                    val first = table.lookupEnum("LogLevel")?.firstOrNull()
                        ?: error("LogLevel must declare at least one variant")
                    return IrExpr.EnumLiteral("LogLevel", first)
                }
                // Resolve import aliases (`import Scope.Item` maps Item to Scope__Item).
                // `Self(…)` inside an impl builds the type the impl is on.
                val calleeName = if (expr.callee == "Self") currentReceiverType ?: expr.callee else expr.callee
                val actualCallee = table.aliasMap[calleeName] ?: calleeName
                // A pack and a member may share a name, and inside `with` the
                // member is what was meant - the same order the resolver typed.
                contextualCall(expr)?.let { return it }
                val struct = table.lookupStruct(actualCallee) ?: table.lookupStruct(calleeName)
                if (struct != null && struct.isUnion) {
                    // `Value(f: 1.5)` - exactly one member is named, and it is the
                    // one that initializes the shared slot. The checker has already
                    // rejected anything else.
                    val named = expr.args.filterIsInstance<Expr.NamedArg>().firstOrNull()
                    val member = named?.let { arg -> struct.fields.first { it.name == arg.name } }
                        ?: struct.fields.first()
                    val value = named?.value ?: expr.args.firstOrNull()
                    return IrExpr.StructCtor(
                        actualCallee,
                        listOf(member.name),
                        listOf(coerceToFloat(lowerExpr(value ?: Expr.NullLiteral), member.type)),
                        IrType.Named(actualCallee),
                    )
                }
                if (struct != null) {
                    // Named arguments are reordered to field order first; a
                    // positional list already is one. Either way every field
                    // ends up with either what was supplied or its own default.
                    val supplied = if (expr.args.any { it is Expr.NamedArg }) {
                        mapNamedArguments(expr.args, struct.fields.map { it.name })
                    } else {
                        expr.args
                    }
                    val args = withDescriptors(
                        actualCallee,
                        struct.fields.map { it.name },
                        loweredFieldValues(
                            struct,
                            supplied,
                            expr.typeArgs.map { resolveType(it, currentGenericTypeParams) },
                        ),
                        expr.typeArgs,
                        expr.line,
                    )
                    // `ctor .()` is the constructor of a call that writes no
                    // arguments, ahead of one whose parameters all have defaults.
                    // The value is built as any other construction builds it,
                    // then the ctor runs on it.
                    val zeroCtor = if (expr.args.isEmpty()) receiverOnlyCtorSymbol(actualCallee, table) else null
                    if (zeroCtor != null) {
                        val built = IrExpr.StructCtor(
                            actualCallee,
                            struct.fields.map { it.name },
                            args,
                            IrType.Named(actualCallee, expr.typeArgs.map { resolveType(it, currentGenericTypeParams) }),
                        )
                        val ctorReturn = table.lookupFunction(zeroCtor)!!.returnType
                        return IrExpr.Call(ctorRunSymbol(actualCallee), listOf(built), if (ctorReturn == IrType.Unit) built.type else ctorReturn)
                    }
                    // A declared `ctor` of the same arity takes precedence over
                    // filling fields positionally - it is the constructor the
                    // author wrote, and skipping it would leave its work undone.
                    // A named argument may name a later parameter, so binding one
                    // needs every slot - the factory that takes them all.
                    // Mirrors the resolver: any factory found says how many
                    // parameters there are, and the one taking them all binds a
                    // call whose named arguments or trailing block reach past a
                    // parameter left to its default.
                    val probeCtor = (expr.args.size..expr.args.size + 8).firstNotNullOfOrNull {
                        table.lookupFunction(ctorFactoryName(actualCallee, it))
                    // A variadic ctor answers a call wider than its own arity; see
                    // the resolver, which selects the same one.
                    } ?: (expr.args.size downTo 1).firstNotNullOfOrNull { arity ->
                        table.lookupFunction(ctorFactoryName(actualCallee, arity))?.takeIf { it.isVariadic }
                    }
                    val declaredCtor = probeCtor?.let {
                        table.lookupFunction(
                            ctorFactoryName(actualCallee, it.paramNames.size - it.contextualParams),
                        ) ?: it
                    }
                    val ownerType = IrType.Named(actualCallee,
                        expr.typeArgs.map { resolveType(it, currentGenericTypeParams) },
                        expr.typeArgs.map { (it as? TypeRef.Const)?.value })
                    val typedCtor = declaredCtor?.let { instantiateMember(table, ownerType, it) }
                    // A bounded pack's descriptors come from the type arguments
                    // this call names: build the value here, with them, and let
                    // the factory run the ctor on it.
                    val builtSelf = if (typedCtor != null) listOfNotNull(boundedSelf(actualCallee, expr.typeArgs, expr.line)) else emptyList()
                    if (typedCtor != null) {
                        val physicalCtor = declaredCtor!!
                        val declaredCtor = typedCtor
                        // A ctor that names receivers beyond its own takes them
                        // ahead of the written arguments, read from the scope the
                        // call sits in.
                        // Without one in scope the ctor does not apply, and the
                        // fields are filled as they would be for any other pack -
                        // which is what keeps such a ctor from taking over every
                        // construction of its own type.
                        val scopeArgs = declaredCtor.params.take(declaredCtor.contextualParams)
                            .map { (_, t) -> contextualValueOf(t) }
                        if (scopeArgs.none { it == null }) {
                            // Named and positional arguments bind as they do at any
                            // other call, and a parameter nobody wrote takes the
                            // default the ctor declared for it.
                            val written = declaredCtor.paramNames.drop(declaredCtor.contextualParams)
                            val slots = arrayOfNulls<Expr>(maxOf(written.size, expr.args.size))
                            var ctorArgs = expr.args
                            val trailing = written.size - 1
                            if (ctorArgs.isNotEmpty() && ctorArgs.last() is Expr.Lambda && trailing >= 0 &&
                                declaredCtor.params.getOrNull(
                                    declaredCtor.contextualParams + trailing,
                                )?.second is IrType.Function
                            ) {
                                slots[trailing] = ctorArgs.last()
                                ctorArgs = ctorArgs.dropLast(1)
                            }
                            for (argument in ctorArgs) {
                                if (argument !is Expr.NamedArg) continue
                                slots[written.indexOf(argument.name)] = argument.value
                            }
                            var next = 0
                            for (argument in ctorArgs) {
                                if (argument is Expr.NamedArg) continue
                                while (next < slots.size && slots[next] != null) next++
                                slots[next] = argument
                            }
                            // `.(1, 2, 3)` into `ctor .(...args: T)`: the fixed
                            // parameters take theirs and the rest become the one
                            // array the variadic slot holds, exactly as a variadic
                            // function call packs its own.
                            if (declaredCtor.isVariadic) {
                                val fixed = slots.take(written.size - 1).mapIndexed { i, argument ->
                                    val parameterIndex = declaredCtor.contextualParams + i
                                    val slot = declaredCtor.params[parameterIndex].second
                                    val value = argument ?: declaredCtor.defaults[parameterIndex]
                                        ?: error("'$actualCallee' has no value for a fixed parameter")
                                    coerceToFloat(lowerExpr(value), slot)
                                }
                                val logicalElement = (declaredCtor.params.last().second as IrType.Array).element
                                val rest = slots.drop(written.size - 1).filterNotNull().map {
                                    coerceToFloat(lowerExpr(it), logicalElement)
                                }
                                // Pack the callee's physical slots. A generic ctor
                                // reads erased elements even when the caller knows T.
                                val element = (physicalCtor.params.last().second as IrType.Array).element
                                // `Type(...items)` handing on an array already laid
                                // out as the callee's slots passes that array: a copy
                                // would hold the same elements as a second owner.
                                val whole = (rest.singleOrNull() as? IrExpr.Spread)?.array
                                    ?.takeIf { (it.type as? IrType.Array)?.element == element }
                                val packed = whole ?: IrExpr.ArrayLiteral(rest.map { tupleAtSlot(it, element) }, IrType.Array(element, rest.size.toLong()))
                                return IrExpr.Call(
                                    declaredCtor.name,
                                    builtSelf + scopeArgs.filterNotNull() + fixed + packed,
                                    declaredCtor.returnType,
                                )
                            }
                            val bound = slots.take(written.size).mapIndexedNotNull { i, argument ->
                                val slot = declaredCtor.params.getOrNull(declaredCtor.contextualParams + i)?.second
                                val value = argument ?: declaredCtor.defaults[declaredCtor.contextualParams + i]
                                if (value == null) {
                                    error("'$actualCallee' has no value for '${written[i]}'")
                                }
                                slot?.let { coerceToFloat(lowerExpr(value), it) } ?: lowerExpr(value)
                            }
                            return IrExpr.Call(
                                declaredCtor.name,
                                builtSelf + scopeArgs.filterNotNull() + bound,
                                declaredCtor.returnType,
                            )
                        }
                    }
                    // Keep the explicit type arguments (`Box<Double>(…)`) on the
                    // result type: a generic pack erases its fields to pointer
                    // slots, and this is what later tells a read that the slot
                    // holds a Double.
                    val ctorArgs = expr.typeArgs.map { resolveType(it, currentGenericTypeParams) }
                    return IrExpr.StructCtor(
                        actualCallee,
                        struct.fields.map { it.name },
                        args,
                        IrType.Named(actualCallee, ctorArgs),
                    )
                }
                val func = table.lookupFunction(expr.callee)
                if (func != null) {
                    // Lower args, flattening any Spread expressions.
                    val loweredArgs = expr.args.flatMap { arg ->
                        if (arg is Expr.Spread) listOf(IrExpr.Spread(lowerExpr(arg.array)))
                        else listOf(lowerExpr(arg))
                    }
                    // Handle named arguments - reorder to param order (pre-spread only)
                    val callArgs = if (func.isVariadic) expr.args
                        else bindTrailingLambda(expr.args, func.params, offset = 0)
                    val args = if (callArgs.any { it is Expr.NamedArg } && func.paramNames.isNotEmpty()) {
                        val slots = mapNamedArguments(callArgs, func.paramNames)
                        if (func.isVariadic || callArgs.any { it is Expr.Spread }) {
                            func.paramNames.indices.mapNotNull { slots[it]?.let(::lowerExpr) }
                        } else {
                            // A named argument can leave an *earlier* parameter
                            // unfilled: `f(b: 5)` says nothing about `a`. That gap
                            // is `a`'s default - dropping it and closing up would
                            // slide `5` into `a` and silently call a different
                            // function than the one written.
                            fillArgumentGaps(slots, func, expr.callee)
                        }
                    } else {
                        loweredArgs
                    }
                    val funcDecl = functionDecls[func.name] ?: functionDecls[expr.callee]
                    val homogeneousVariadicType = funcDecl
                        ?.takeIf { it.variadicParam == null && it.params.lastOrNull()?.variadic == true }
                        ?.params
                        ?.lastOrNull()
                        ?.type
                        ?.let { it as? TypeRef.Array }
                        ?.element
                        ?.let { it as? TypeRef.Named }
                        ?.takeIf { it.name in func.typeParams }
                        ?.let { element ->
                            val typeParamIndex = func.typeParams.indexOf(element.name)
                            expr.typeArgs.getOrNull(typeParamIndex)?.takeUnless { it.isHole }?.let(::resolveType)
                                ?: args.getOrNull(func.params.size - 1)?.type
                        }
                    // Variadic: pack extra args into an array for the last param.
                    val hasSpread = args.any { it is IrExpr.Spread }
                    val effectiveArgs = if (func.isVariadic && args.size >= func.params.size - 1) {
                        val fixed = args.take(func.params.size - 1)
                        val rest = args.drop(func.params.size - 1)
                        // Pack physical slots, even when inference knows the
                        // logical T. A generic callee reads erased elements.
                        val elemType = (func.params.last().second as? IrType.Array)?.element
                            ?: homogeneousVariadicType
                            ?: IrType.Any
                        val restSize: kotlin.Long? = if (hasSpread) null else rest.size.toLong()
                        fixed + listOf(IrExpr.ArrayLiteral(rest.map { tupleAtSlot(it, elemType) }, IrType.Array(elemType, restSize)))
                    } else if (hasSpread) {
                        // Non-variadic with spread: keep spread args for evalCall to splice.
                        args
                    } else if (args.size < func.params.size && func.defaults.isNotEmpty()) {
                        val result = args.toMutableList()
                        for (i in args.size until func.params.size) {
                            // The symbol table's copy of a default was captured
                            // before compile-time folding ran, so it can still
                            // name an `inline` constant that no longer exists.
                            // The declaration in the current AST is the folded
                            // one, and is the authority here.
                            val default = functionDecls[expr.callee]?.params?.getOrNull(i)?.defaultValue
                                ?: func.defaults[i]
                            result.add(
                                if (default != null) lowerDefaultArgument(default, func.params[i].second)
                                else error("Missing arg ${func.params[i].first} of '${expr.callee}'")
                            )
                        }
                        result
                    } else args
                    // What the call wrote, or what the resolver inferred when it
                    // wrote nothing: `wrap(4)` builds a `Box<Int>` as `wrap<Int>(4)` does.
                    val typeArgs = expr.typeArgs.ifEmpty { expr.inferredTypeArgs.orEmpty() }
                    val callType = when {
                        expr.callee == "async" -> {
                            val result = (effectiveArgs.firstOrNull()?.type as? IrType.Function)?.ret ?: IrType.Any
                            IrType.Task(result)
                        }
                        func.isTask -> IrType.Task(func.returnType)
                        homogeneousVariadicType != null && func.returnType is IrType.Array ->
                            IrType.Array(homogeneousVariadicType)
                        // A hole was never a type argument: `add<Short, _, Long>`
                        // said two of three, and the return type follows only
                        // when every one of them was said.
                        funcDecl != null && typeArgs.isNotEmpty() &&
                            typeArgs.none { it.isHole } &&
                            typeArgs.none { typeRefMentionsAny(it, currentGenericTypeParams) } -> {
                            val returnRef = (funcDecl.returnType as? TypeAnnotation.Explicit)?.ref
                            if (returnRef == null) {
                                func.returnType
                            } else {
                                val substitutions = func.typeParams
                                    .zip(typeArgs)
                                    .associate { (name, argument) -> name to listOf(argument) }
                                resolveType(
                                    TypeFunctionEvaluator.resolve(
                                        returnRef,
                                        typeFunctions,
                                        substitutions = substitutions,
                                    ),
                                )
                            }
                        }
                        else -> func.returnType
                    }
                    val displayArgs = if (func.isBridge && (symbolDenotes(func.name, Intrinsics.PRINTLN) || symbolDenotes(func.name, Intrinsics.PRINT))) {
                        // What is printed is what `"${value}"` would read.
                        effectiveArgs.map(::rendered)
                    } else {
                        // An integer literal passed where a float is declared becomes
                        // one here, so the callee never receives the wrong machine type.
                        effectiveArgs.mapIndexed { i, arg ->
                            func.params.getOrNull(i)?.let { coerceToFloat(tupleAtSlot(arg, it.second), it.second) } ?: arg
                        }
                    }
                    // A bounded type parameter's descriptor follows the written arguments.
                    val descriptors = descriptorArgs(func.name, expr, funcDecl?.typeParams ?: func.typeParams, args)
                    return IrExpr.Call(func.name, displayArgs + descriptors, callType)
                }
                // Calling a lambda stored in a variable.
                val v = table.lookupVariable(expr.callee)
                // A function value whose type erased to `Any` (e.g. a loop variable
                // over `Array<(Int) -> Int>`): emit an indirect call by variable name.
                if (v != null && v.type !is IrType.Function && v.type == IrType.Any) {
                    val args = expr.args.map { lowerExpr(it) }
                    return IrExpr.Call(resolveName(expr.callee), args, IrType.Any)
                }
                if (v != null && v.type is IrType.Function) {
                    // Variadic lambda (`<...T>{ … }`): pack all args into the single `it` array.
                    val args = if (v.type.variadic) {
                        val elems = expr.args.map { lowerExpr(it) }
                        val elemType = if (elems.isEmpty()) IrType.Any else elems.first().type
                        listOf(IrExpr.ArrayLiteral(elems, IrType.Array(elemType)))
                    } else {
                        // The lambda states its parameter widths, so a literal
                        // written at the call takes them - the same adoption a
                        // named function's arguments get just above.
                        expr.args.mapIndexed { i, arg ->
                            v.type.params.getOrNull(i)?.let { coerceToFloat(lowerExpr(arg), it) } ?: lowerExpr(arg)
                        } + contextualArguments(v.type, expr.args.size)
                    }
                    return IrExpr.Call(
                        "",
                        args,
                        v.type.ret,
                        receiver = IrExpr.Var(resolveName(expr.callee), v.type),
                    )
                }
                // Compiler builtin: `convert::toString(x)` stringifies any
                // value (implemented natively by CTCE and every backend).
                if (symbolDenotes(expr.callee, Intrinsics.TO_STRING)) {
                    val args = expr.args.map { rendered(lowerExpr(it)) }
                    // Keep the name the source used; only the behaviour is the
                    // compiler's, not the spelling.
                    return IrExpr.Call(expr.callee, args, IrType.String)
                }
                error("undefined function or variable '${expr.callee}'")
            }
            is Expr.Grouping -> lowerExpr(expr.expr)
            is Expr.Range -> lowerRangeValue(expr)
            is Expr.ArrayLiteral -> {
                val factory = expr.literalFactory
                if (factory != null) {
                    lowerFactoryLiteral(expr, factory)
                } else {
                    val target = expr.contextualType?.let(::resolveType) as? IrType.Array
                    val elems = expr.elements.map { value ->
                        val lowered = lowerExpr(value)
                        target?.let { coerceToFloat(lowered, it.element) } ?: lowered
                    }
                    val elemType = target?.element ?: if (elems.isEmpty()) IrType.Any else elems.first().type
                    // A literal carries its compile-time element count as the array's size.
                    val size = elems.size.toLong()
                    IrExpr.ArrayLiteral(elems, IrType.Array(elemType, size))
                }
            }
            is Expr.SetLiteral -> {
                val elems = expr.elements.map { lowerExpr(it) }
                val elemType = if (elems.isEmpty()) IrType.Any else elems.first().type
                IrExpr.SetLit(elems, IrType.Set(elemType))
            }
            is Expr.MapLit -> {
                val factory = expr.literalFactory
                if (factory != null) {
                    lowerEntriesFactoryLiteral(expr, factory)
                } else {
                    val target = expr.contextualType?.let(::resolveType) as? IrType.Map
                    val entries = expr.entries.map { (key, value) ->
                        val k = lowerExpr(key)
                        val v = lowerExpr(value)
                        (target?.let { coerceToFloat(k, it.key) } ?: k) to
                            (target?.let { coerceToFloat(v, it.value) } ?: v)
                    }
                    val keyType = target?.key ?: entries.firstOrNull()?.first?.type ?: IrType.Any
                    val valType = target?.value ?: entries.firstOrNull()?.second?.type ?: IrType.Any
                    IrExpr.MapLit(entries, IrType.Map(keyType, valType))
                }
            }
            is Expr.Alloc -> {
                val value = lowerExpr(allocatedConstruction(table, expr.value))
                // alloc [a, b, c] → pointer to element type (buffer for arithmetic).
                val pointee = (value.type as? IrType.Array)?.element ?: value.type
                IrExpr.Call("__alloc", listOf(value), IrType.Pointer(pointee))
            }
            is Expr.Deref -> {
                val target = lowerExpr(expr.target)
                val targetType = target.type
                if (targetType is IrType.Named) {
                    val mangled = table.lookupMethod(targetType.name, "operDeref")
                    if (mangled != null) {
                        val func = table.lookupFunction(mangled)!!
                        return IrExpr.Call(mangled, listOf(target), func.returnType)
                    }
                }
                val inner = (targetType as? IrType.Pointer)?.inner ?: IrType.Any
                IrExpr.Call("__deref", listOf(target), inner)
            }
            is Expr.Isolated -> {
                // `take opt.require()` - the primitive that moves a value out of
                // an optional. The optional is emptied; see [emptyAfterTake].
                val unwrapped = expr.value
                if (expr.op == OwnershipOp.TAKE && unwrapped is Expr.MethodCall &&
                    unwrapped.name == "require" && unwrapped.args.isEmpty()
                ) {
                    val optional = lowerUnwrapReceiver(unwrapped.target)
                    if (optional.type is IrType.Nullable) {
                        val taken = takenFromOptional(unwrapped.target, optional)
                        return IrExpr.Call("__take", listOf(taken), taken.type)
                    }
                }
                // `take x` where a test proved `x` non-null moves the value out
                // of the optional, as `take x.require()` does, emptying it.
                if (expr.op == OwnershipOp.TAKE && unwrapped is Expr.Identifier) {
                    narrowedBinding(unwrapped.name)?.let { binding ->
                        val taken = takenFromOptional(unwrapped, IrExpr.Var(resolveName(unwrapped.name), binding.type))
                        return IrExpr.Call("__take", listOf(taken), taken.type)
                    }
                }
                // Every ownership operation moves or borrows; none duplicates,
                // so the value passes through unchanged. Duplication is
                // `v.clone()`, an ordinary method call.
                val value = lowerExpr(expr.value)
                if (expr.op == OwnershipOp.TAKE && (value.type is IrType.Named || value.type is IrType.Pointer || value.type is IrType.Nullable || value.type is IrType.Array || value.type is IrType.Function || value.type == IrType.Any))
                    IrExpr.Call("__take", listOf(value), value.type)
                else value
            }
            is Expr.Await -> {
                val task = lowerExpr(expr.value)
                val resultType = when (val type = task.type) {
                    is IrType.Task -> type.result
                    is IrType.Function -> type.ret
                    else -> IrType.Any
                }
                IrExpr.Await(task, resultType)
            }
            is Expr.Inject -> {
                IrExpr.Call("__inject", listOf(IrExpr.StringLiteral(expr.typeName)), IrType.Named(expr.typeName))
            }
            is Expr.Spread -> {
                IrExpr.Spread(lowerExpr(expr.array))
            }
            is Expr.Index -> {
                // `p.*[i]` on a `T*` reads the i-th slot of the buffer, so the
                // pointer is indexed directly - dereferencing first would read
                // slot zero and index *that*. The resolver types it the same way.
                val target = lowerExpr(bufferPointerTarget(expr.target) ?: expr.target)
                val tt = target.type
                // User-defined index operator (`oper[]`) on a struct → Type_index(self, i).
                if (tt is IrType.Named) {
                    val mangled = table.lookupMethod(tt.name, "index")
                    if (mangled != null) {
                        val func = instantiateMember(table, tt, table.lookupFunction(mangled)!!)
                        val index = lowerExpr(expr.index)
                        return IrExpr.Call(mangled, listOf(target, index), func.returnType)
                    }
                    // A spec's own `oper[]` (`xs[i]` where `xs: List<Int>`) is one of
                    // its members, dispatched on the value like any other.
                    val required = table.lookupSpecMethod(tt.name, "index")?.let { instantiateSpecMember(table, tt, it) }
                    if (required != null) {
                        val index = coerceToFloat(lowerExpr(expr.index), required.paramTypes.firstOrNull() ?: IrType.Any)
                        return IrExpr.MethodCall(target, "index", listOf(index), required.returnType)
                    }
                }
                val index = lowerExpr(expr.index)
                val elemType = when (tt) {
                    is IrType.Array -> tt.element
                    is IrType.Set -> tt.element
                    is IrType.Map -> tt.value
                    is IrType.Pointer -> tt.inner
                    IrType.String -> IrType.Char
                    else -> IrType.Any
                }
                IrExpr.Index(target, index, elemType)
            }
            is Expr.Member -> {
                // `Step`'s unit, for a value of a type parameter bounded by it.
                if (expr.name == "unit") {
                    val param = witnessParamOf(expr.target)
                    if (param != null && Witnesses.STEP in witnessBounds[param].orEmpty()) {
                        return witnessCall(
                            WITNESS_STEP_UNIT,
                            listOf(witnessSources.getValue(param), lowerExpr(expr.target)),
                            IrType.Any,
                        )
                    }
                }
                // `Hash`'s member on a value of a type parameter bounded by it
                // hashes as the concrete type its descriptor names.
                if (expr.name == "hash") {
                    val param = witnessParamOf(expr.target)
                    if (param != null && Witnesses.HASH in witnessBounds[param].orEmpty()) {
                        return witnessCall(
                            WITNESS_HASH,
                            listOf(witnessSources.getValue(param), lowerExpr(expr.target)),
                            IrType.ULong,
                        )
                    }
                }
                // NOTE: `.size`/`.length` are left as runtime intrinsics (handled by
                // each backend) even for compile-time-sized arrays - existing dynamic
                // arrays (`var a = [1,2,3]; a.add(4); a.length`) rely on the runtime
                // length. The const `N` drives type identity (`Array<T,3>` ≠
                // `Array<T,5>`) and future bound checks, not the live element count.
                // Slot no-payload construction: SlotName.Variant (no parens)
                if (expr.target is Expr.Identifier) {
                    val slotVariants = table.lookupSlot(expr.target.name)
                    if (slotVariants != null && slotVariants.any { it.first == expr.name && it.second.isEmpty() }) {
                        return IrExpr.StructCtor(expr.target.name, listOf("__tag"), listOf(IrExpr.StringLiteral(expr.name)), IrType.Named(expr.target.name))
                    }
                }
                // Enum variants retain their nominal identity in IR while backends
                // keep the compact variant-only runtime representation.
                if (expr.target is Expr.Identifier && table.lookupEnum(expr.target.name) != null) {
                    return IrExpr.EnumLiteral(expr.target.name, expr.name)
                }
                // Error-set variant `ErrSet.Variant` → string literal "Variant"
                if (expr.target is Expr.Identifier && table.lookupFail(expr.target.name) != null) {
                    return IrExpr.StringLiteral(expr.name)
                }
                val target = autoDerefMemberTarget(lowerExpr(expr.target), expr.name, method = false)
                // `key.value` - a valued enum's case value.
                if (expr.name == "value") {
                    (target.type as? IrType.Named)?.let { named -> table.lookupEnumValues(named.name)?.let { return enumCaseValue(target, it) } }
                }
                val tt2 = target.type
                // ...and hashes part by part, by each part's own `hash`.
                if (expr.name == "hash" && isStructural(tt2)) {
                    return structuralCall(StructuralKind.HASH, tt2, listOf(target), IrType.ULong)
                }
                val position = expr.name.toIntOrNull()
                if (tt2 is IrType.Tuple && position != null && position in tt2.elements.indices) {
                    return IrExpr.TupleAccess(target, position, tt2.elements[position])
                }
                // `5.seconds` - a member declared on a primitive by an `impl Int`.
                // The receiver lowers to a builtin rather than a Named pack, so
                // there is no struct to take a field from: the member is the
                // function the impl declared, called with the value.
                if (tt2 !is IrType.Named) {
                    val owner = primitiveOwnerName(tt2)
                    if (owner != null) {
                        val mangled = table.lookupMethod(owner, expr.name)
                        if (mangled != null) {
                            val func = table.lookupFunction(mangled)!!
                            return IrExpr.Call(mangled, listOf(target), func.returnType)
                        }
                    }
                }
                if (tt2 is IrType.Named) {
                    // Concrete pack fields win over property-style callbacks. This matters
                    // for stdlib containers that expose field-backed storage and also define
                    // methods such as keys()/values().
                    val owner = table.lookupStruct(tt2.name)
                    val field = owner?.field(expr.name)
                    if (field != null) {
                        // A field declared as a type parameter resolves to `Any`;
                        // the referring type still carries the argument, which is
                        // what the value really is.
                        val concrete = instantiateField(owner, tt2, field)
                        return IrExpr.Member(target, expr.name, concrete)
                    }
                    // Check for a computed property (prop): `Type_name` zero-arg method.
                    val mangled = table.lookupMethod(tt2.name, expr.name)
                    if (mangled != null) {
                        val func = table.lookupFunction(mangled)
                        if (func != null && func.params.size == 1 && func.memberCallStyle != MemberCallStyle.METHOD) {
                            // A generic prop reads its owner's concrete arguments.
                            val typed = instantiateMember(table, tt2, func)
                            return IrExpr.Call(mangled, listOf(target), typed.returnType)
                        }
                    }
                    // A property required by a spec (`list.size` where `list: List<T>`)
                    // has neither a field nor a single impl to name here - the backend
                    // dispatches it. Carry the spec's declared type so arithmetic and
                    // comparisons on the result still lower.
                    val specProp = table.lookupSpecProp(tt2.name, expr.name)
                    if (specProp != null) {
                        val typed = table.lookupSpecMethod(tt2.name, expr.name)
                            ?.let { instantiateSpecMember(table, tt2, it).returnType } ?: specProp
                        return IrExpr.Member(target, expr.name, typed)
                    }
                }
                // A member declared in an `impl` on an aggregate builtin -
                // `impl<T, N: Int> Array<T, N> { prop isEmpty … }` - is an ordinary
                // method registered under the type constructor, so it lowers to a
                // call rather than to a field read.
                aggregateMemberSymbol(target.type, expr.name)?.let { mangled ->
                    val func = table.lookupFunction(mangled)
                    return IrExpr.Call(mangled, listOf(target), func?.returnType ?: IrType.Any)
                }
                // A type-scoped constant (`impl Array { bridge fin size }`) is
                // typed by its declaration wherever the receiver came from.
                val typeOwner = (target.type as? IrType.Named)?.name
                    ?: when (val owned = target.type) {
                        is IrType.Array -> "Array"
                        is IrType.Map -> "Map"
                        is IrType.Set -> "Set"
                        is IrType.Tuple -> VariadicMonomorphizer.tupleMemberOwner(owned.elements.map(::typeRefOf))
                        else -> null
                    }
                val typeStatic = typeOwner?.let { table.lookupTypeStatic(it, expr.name) }
                val memberType = when {
                    typeStatic != null -> typeStatic.returnType
                    expr.name in setOf("length", "size") &&
                        (
                            target.type is IrType.Array || target.type is IrType.Map ||
                                target.type is IrType.Set || target.type == IrType.String
                            ) -> IrType.Int
                    expr.name == "data" && tt2 is IrType.Array -> IrType.Pointer(tt2.element)
                    // `Hash`'s member answers a ULong whatever it is read on. A
                    // pack with its own `hash` resolves to that member and never
                    // reaches here, so this is the built-in one - and typing it
                    // is what lets an expression mixing it with an Int widen.
                    expr.name == "hash" && target.type !is IrType.Named -> IrType.ULong
                    else -> {
                        val tt = target.type
                        if (tt is IrType.Named) table.lookupStruct(tt.name)?.field(expr.name)?.type ?: IrType.Any
                        else IrType.Any
                    }
                }
                IrExpr.Member(target, expr.name, memberType)
            }
            is Expr.MethodCall -> {
                // `Step`'s moves, for a value of a type parameter bounded by it.
                val stepMove = when (expr.name) {
                    "offset" -> WITNESS_STEP_OFFSET to IrType.Nullable(IrType.Any)
                    "reaches" -> WITNESS_STEP_REACHES to IrType.Bool
                    "moved" -> WITNESS_STEP_MOVED to IrType.Any
                    else -> null
                }
                if (stepMove != null && expr.args.size == 2) {
                    val param = witnessParamOf(expr.target)
                    if (param != null && Witnesses.STEP in witnessBounds[param].orEmpty()) {
                        val count = lowerExpr(expr.args[1]).let { if (it.type == IrType.Long) it else IrExpr.NumCast(it, IrType.Long) }
                        return witnessCall(
                            stepMove.first,
                            listOf(witnessSources.getValue(param), lowerExpr(expr.target), lowerExpr(expr.args[0]), count),
                            stepMove.second,
                        )
                    }
                }
                // `x.clone()` with no written member - the compiler-provided
                // `Clone` default is an independent deep copy.
                if (expr.name == "clone" && expr.args.isEmpty()) {
                    // A value of a type parameter bounded by `Clone` is an
                    // erased pointer; the descriptor names the type whose
                    // copy it needs, so the copy is independent of the slot.
                    val param = witnessParamOf(expr.target)
                    if (param != null && Witnesses.CLONE in witnessBounds[param].orEmpty()) {
                        val value = lowerExpr(expr.target)
                        return witnessCall(WITNESS_CLONE, listOf(witnessSources.getValue(param), value), value.type)
                    }
                    val target = lowerExpr(expr.target)
                    // A pack registers its conformance under its name, a
                    // primitive under the spelling of its own type, and an
                    // aggregate builtin under its type constructor - matching
                    // TypeResolver.cloneConformanceName.
                    val name = when (val t = target.type) {
                        is IrType.Named -> t.name
                        is IrType.Array -> "Array"
                        is IrType.Map -> "Map"
                        is IrType.Set -> "Set"
                        is IrType.Tuple -> "Tuple"
                        else -> t.toString()
                    }
                    val conforms = table.conformsTo(name, "Clone") ||
                        (target.type !is IrType.Named && table.isClonable(target.type))
                    if (table.lookupMethod(name, "clone") == null && conforms) {
                        return IrExpr.Call("__isolated", listOf(target), target.type)
                    }
                }
                // `opt.require()` / `opt.take()` - dropping the optional off a
                // value is a change of type, not of representation, so it lowers
                // to the value itself. What makes the read safe is the guard the
                // parser puts in front of it.
                if (expr.name in OPTIONAL_UNWRAP && expr.args.isEmpty()) {
                    val target = lowerUnwrapReceiver(expr.target)
                    val inner = (target.type as? IrType.Nullable)?.inner
                    if (inner != null) {
                        // The shorthand moves as well as reads, so it owes the
                        // optional the same emptying the keyword form does.
                        if (expr.name == "take") return takenFromOptional(expr.target, target)
                        return IrExpr.NumCast(target, inner)
                    }
                }
                // Slot construction: SlotName.Variant(args)
                if (expr.target is Expr.Identifier && table.lookupSlot(expr.target.name) != null) {
                    // An unsuffixed literal takes its payload's width, as the
                    // resolver typed it: `Shape.Circle(2.0)` stores a Double.
                    val payloads = table.lookupSlot(expr.target.name)!!.find { it.first == expr.name }?.second.orEmpty()
                    val args = expr.args.mapIndexed { i, arg ->
                        val value = lowerExpr(arg)
                        payloads.getOrNull(i)?.let { asPayload(value, it) } ?: value
                    }
                    val fieldNames = listOf("__tag") + args.indices.map { "__$it" }
                    val allArgs = listOf(IrExpr.StringLiteral(expr.name)) + args
                    return IrExpr.StructCtor(expr.target.name, fieldNames, allArgs, IrType.Named(expr.target.name))
                }
                val target = autoDerefMemberTarget(lowerExpr(expr.target), expr.name, method = true)
                val tt = target.type
                // User method on a struct: obj.method(args) -> Type_method(obj, args)
                if (tt is IrType.Named) {
                    val mangled = table.lookupMethod(tt.name, expr.name)
                    if (mangled != null) {
                        val func = instantiateMember(table, tt, table.lookupFunction(mangled)!!)
                        if (func.memberCallStyle == MemberCallStyle.PROPERTY) {
                            error("property '${expr.name}' must be accessed without parentheses")
                        }
                        val args = lowerMethodArguments(expr, func, mangled)
                        val descriptors = memberDescriptorArgs(tt, expr.name, expr.target, expr.line)
                        return IrExpr.Call(mangled, listOf(target) + args + descriptors, func.returnType)
                    }
                    val callableField = table.lookupStruct(tt.name)?.field(expr.name)?.type as? IrType.Function
                    if (callableField != null) {
                        val member = IrExpr.Member(target, expr.name, callableField)
                        val args = expr.args.map(::lowerExpr) +
                            contextualArguments(callableField, expr.args.size)
                        return IrExpr.Call("", args, callableField.ret, receiver = member)
                    }
                }
                if (tt !is IrType.Named) {
                    val mangled = (tt as? IrType.Tuple)
                        ?.let { table.lookupMethod(VariadicMonomorphizer.tupleMemberOwner(it.elements.map(::typeRefOf)), expr.name) }
                        ?: table.lookupMethod(tt.toString(), expr.name)
                    if (mangled != null) {
                        val func = table.lookupFunction(mangled)!!
                        val args = lowerMethodArguments(expr, func, mangled)
                        return IrExpr.Call(mangled, listOf(target) + args, func.returnType)
                    }
                }
                // Call on a spec-typed value (`p.build()` where `p: Plugin`): no
                // concrete method exists on the spec name, so keep it as a
                // `MethodCall` for dynamic dispatch. The interpreter resolves it via
                // the receiver's `__type`; native backends via the spec table. We
                // still stamp the erased return type from the spec signature.
                if (tt is IrType.Named) {
                    val sig = table.lookupSpecMethod(tt.name, expr.name)?.let { instantiateSpecMember(table, tt, it) }
                    if (sig != null && !sig.isProperty) {
                        val args = expr.args.mapIndexed { i, arg ->
                            sig.paramTypes.getOrNull(i)?.let { coerceToFloat(lowerExpr(arg), it) } ?: lowerExpr(arg)
                        }
                        val descriptors = specDescriptorArgs(tt, sig.owner.ifEmpty { tt.name }, expr.name, expr.target, expr.line)
                        return IrExpr.MethodCall(target, expr.name, args + descriptors, sig.returnType)
                    }
                }
                // `2.scale(7)` - the receiver call. `scale` is a callable whose one
                // contextual receiver the target supplies, so it lowers like any
                // other callable-value call with the receiver appended: the closure's
                // convention is parameters first, receivers after.
                val receiverCallable = table.lookupVariable(expr.name)?.type as? IrType.Function
                if (receiverCallable != null && receiverCallable.receivers.size == 1) {
                    val args = expr.args.map { lowerExpr(it) } + target
                    return IrExpr.Call(
                        "",
                        args,
                        receiverCallable.ret,
                        receiver = IrExpr.Var(resolveName(expr.name), receiverCallable),
                    )
                }
                // Universal infix (`a to b`) → call the generic free function.
                val infixMangled = table.lookupUniversalInfix(expr.name)
                if (infixMangled != null) {
                    val func = table.lookupFunction(infixMangled)!!
                    val args = expr.args.map { lowerExpr(it) }
                    return IrExpr.Call(infixMangled, listOf(target) + args, func.returnType)
                }
                val args = expr.args.map { lowerExpr(it) }
                IrExpr.MethodCall(target, expr.name, args, builtinMethodReturnType(target.type, expr.name))
            }
            is Expr.StringTemplate -> {
                val parts = expr.parts.map { p ->
                    when (p) {
                        is Expr.StringTemplatePart.Literal -> IrExpr.IrTemplatePart.Literal(p.text)
                        is Expr.StringTemplatePart.Expr -> {
                            // A value of a parameter bounded by `Display` renders
                            // as the concrete type its descriptor names would.
                            val param = witnessParamOf(p.expr)
                            if (param != null && Witnesses.DISPLAY in witnessBounds[param].orEmpty()) {
                                IrExpr.IrTemplatePart.Expr(
                                    witnessCall(
                                        WITNESS_DISPLAY,
                                        listOf(witnessSources.getValue(param), lowerExpr(p.expr)),
                                        IrType.String,
                                    ),
                                )
                            } else {
                                IrExpr.IrTemplatePart.Expr(rendered(lowerExpr(p.expr)))
                            }
                        }
                    }
                }
                IrExpr.StringTemplate(parts)
            }
            is Expr.TupleLit -> {
                val expectedElements = (expr.contextualType?.let { resolveType(it) } as? IrType.Tuple)
                    ?.elements?.takeIf { it.size == expr.elements.size }
                val elems = expr.elements.mapIndexed { i, element ->
                    val lowered = lowerExpr(element)
                    expectedElements?.get(i)?.let { coerceToFloat(lowered, it) } ?: lowered
                }
                IrExpr.TupleLit(elems, IrType.Tuple(elems.map { it.type }))
            }
            is Expr.VariantLit -> {
                val elems = expr.elements.map { lowerExpr(it) }
                IrExpr.VariantLit(elems, IrType.Variant(elems.map { it.type }))
            }
            is Expr.TupleAccess -> {
                val target = lowerExpr(expr.target)
                val tt = target.type
                when {
                    // Structural tuple `(a, b).0` → positional list/array access.
                    tt is IrType.Tuple && expr.index in tt.elements.indices ->
                        IrExpr.TupleAccess(target, expr.index, tt.elements[expr.index])
                    // Nominal tuple pack `__Tuple_<types>` → numeric-named field read.
                    tt is IrType.Named -> {
                        val fieldType = table.lookupStruct(tt.name)?.field(expr.index.toString())?.type ?: IrType.Any
                        IrExpr.Member(target, expr.index.toString(), fieldType)
                    }
                    else -> IrExpr.TupleAccess(target, expr.index, IrType.Any)
                }
            }
            // A seal is a rule about decorator applications, checked before
            // lowering; what runs is the value it wraps.
            is Expr.Seal -> lowerExpr(expr.value)
            is Expr.IfExpr -> {
                val condition = lowerExpr(expr.condition)
                val thenExpr = narrowing(expr.condition, true) { lowerExpr(expr.thenExpr) }
                val elseExpr = narrowing(expr.condition, false) { lowerExpr(expr.elseExpr) }
                IrExpr.IfExpr(condition, thenExpr, elseExpr, branchJoin(thenExpr, elseExpr))
            }
            is Expr.CatchExpr -> {
                val e = lowerExpr(expr.expr)
                val f = lowerExpr(expr.fallback)
                val type = when {
                    e.type == IrType.Nothing -> f.type
                    f.type == IrType.Nothing -> e.type
                    else -> e.type
                }
                IrExpr.CatchExpr(e, f, type)
            }
            // Runtime failure transport already propagates when uncaught.
            is Expr.TryPropagate -> lowerExpr(expr.expr)
            is Expr.Lambda -> {
                val callableType = table.lookupLambdaType(expr.line, expr.column)
                    ?: IrType.Function(
                        expr.params.map { resolveType(it.type) },
                        IrType.Unit,
                        variadic = expr.variadic,
                        receivers = expr.receivers.map { resolveType(it.type) },
                        kind = expr.kind,
                    )
                // Clone capture is an operation, not a bitwise environment copy.
                // Lower it while the source binding still resolves in the creation
                // scope; every backend evaluates this expression exactly once.
                val captureInitializers = expr.captures.mapNotNull { capture ->
                    val source = table.lookupVariable(capture.source) ?: return@mapNotNull null
                    val value = IrExpr.Var(resolveName(capture.source), source.type)
                    val initializer = when (capture.mode) {
                        CaptureMode.CLONE -> lowerExpr(Expr.MethodCall(
                            Expr.Identifier(capture.source, capture.line, capture.column),
                            "clone", emptyList(), capture.line, capture.column,
                        ))
                        CaptureMode.MOVE -> if (value.type is IrType.Named || value.type is IrType.Pointer || value.type is IrType.Nullable || value.type is IrType.Array || value.type is IrType.Function)
                            IrExpr.Call("__take", listOf(value), value.type) else null
                        CaptureMode.COPY -> if (value.type is IrType.Function || (value.type is IrType.Named && table.lookupStruct((value.type as IrType.Named).name)?.isBridge == false))
                            IrExpr.Call("__isolated", listOf(value), value.type) else null
                        else -> null
                    }
                    initializer?.let { resolveName(capture.source) to it }
                }.toMap()
                table.pushScope()
                pushNameScope()
                // An alias is a real lambda-local binding backed by the captured
                // source. Register it in both name and symbol scopes so every use
                // lowers with the source's IR name and concrete type.
                for (capture in expr.captures) {
                    val source = table.lookupVariable(capture.source) ?: continue
                    val sourceIrName = resolveName(capture.source)
                    nameScopes.last()[capture.name] = sourceIrName
                    val valueMutable = when (capture.mode) {
                        CaptureMode.SHARED -> false
                        CaptureMode.MUTABLE -> source.valueMutable
                        CaptureMode.COPY, CaptureMode.CLONE, CaptureMode.MOVE -> true
                    }
                    val nameMutable = when (capture.mode) {
                        CaptureMode.SHARED -> false
                        CaptureMode.MUTABLE -> source.mutable
                        CaptureMode.COPY, CaptureMode.CLONE, CaptureMode.MOVE -> true
                    }
                    table.defineVariable(
                        VariableSymbol(
                            capture.name,
                            source.type,
                            mutable = nameMutable,
                            valueMutable = valueMutable,
                        ),
                    )
                }
                // `{ body }` carries the parser's implicit `it`. When the callable
                // type has no ordinary parameters there is nothing for it to stand
                // for, and keeping it would shift every contextual receiver by one
                // argument at the call site. The resolver drops it from the type;
                // the closure has to drop it from its parameter list to match.
                val ordinarySources = when {
                    callableType.params.isEmpty() &&
                        expr.params.size == 1 &&
                        expr.params[0].name == "it" -> emptyList()
                    // A bare lambda that reads no `it` declares no parameters; the
                    // expected callable's are supplied so the closure's arity still
                    // matches what the call site passes. The resolver decides the
                    // same thing - this keeps the lowering in step with it.
                    !expr.paramsWritten && expr.params.isEmpty() && callableType.params.isNotEmpty() ->
                        callableType.params.indices.map { i ->
                            Param(
                                if (callableType.params.size == 1) "it" else "__arg$i",
                                TypeRef.Named("Any", synthesized = true),
                            )
                        }
                    else -> expr.params
                }
                val ordinaryParams = ordinarySources.mapIndexed { index, p ->
                    val t = callableType.params.getOrNull(index) ?: resolveType(p.type)
                    val m = registerName(p.name)
                    table.defineVariable(VariableSymbol(p.name, t))
                    m to t
                }
                // A lambda that inherits its receivers (`sequence { yield(1) }`)
                // declares none, so the bindings are synthesized here under the name the
                // resolver already used, and made available to calls in the body exactly
                // as a `with` block would.
                val bracketReceivers = expr.receivers
                val inheritsReceivers = bracketReceivers.isEmpty() && callableType.receivers.isNotEmpty()
                val receiverSources = if (inheritsReceivers) {
                    callableType.receivers.indices.map {
                        Param(
                            if (callableType.receivers.size == 1) "self"
                            else lambdaReceiverName(expr.line, expr.column, it),
                            TypeRef.Named("Any", synthesized = true),
                        )
                    }
                } else {
                    bracketReceivers
                }
                val receiverParams = receiverSources.mapIndexed { index, p ->
                    val t = callableType.receivers.getOrNull(index) ?: resolveType(p.type)
                    val m = registerName(p.name)
                    table.defineVariable(
                        VariableSymbol(
                            p.name,
                            t,
                            mutable = false,
                            valueMutable = p.modifier != ParamModifier.SHARED,
                        ),
                    )
                    m to t
                }
                val positionalSelf = if (inheritsReceivers && receiverParams.size > 1) {
                    val selfType = IrType.Tuple(receiverParams.map { it.second })
                    val selfName = registerName("self")
                    table.defineVariable(VariableSymbol("self", selfType, mutable = false, valueMutable = false))
                    IrStmt.FinDecl(
                        selfName,
                        selfType,
                        IrExpr.TupleLit(receiverParams.map { (name, type) -> IrExpr.Var(name, type) }, selfType),
                    )
                } else null
                // A lambda's receivers are contextual values for its body whether it
                // named them or inherited them, matching how the resolver typed it -
                // otherwise a bare call that type-checked would fail to lower.
                if (receiverParams.isNotEmpty()) {
                    contextualValues.addLast(
                        ContextFrame(receiverParams.map { (name, t) -> IrExpr.Var(name, t) }, prefersMembers = true),
                    )
                }
                val sourceBody = if (callableType.ret == IrType.Unit) expr.body.map { stmt ->
                    if (stmt is Stmt.Return && stmt.implicit && stmt.value != null)
                        Stmt.ExprStmt(stmt.value, stmt.line, stmt.column, stmt.length) else stmt
                } else expr.body
                val loweredBody = unnarrowed { lowerBody(sourceBody) }
                val body = if (positionalSelf == null) loweredBody else listOf(positionalSelf) + loweredBody
                if (receiverParams.isNotEmpty()) contextualValues.removeLast()
                popNameScope()
                table.popScope()
                val retType = body.mapNotNull { (it as? IrStmt.Return)?.value?.type }.firstOrNull() ?: IrType.Unit
                val irParams = ordinaryParams + receiverParams
                // A referenced capture (`[n.&]`, `[n.!]`) is the original binding,
                // so the backends put its address in the environment rather than a
                // copy. Defaults have already been expanded to the exact free
                // variables they cover by the resolver; lowering never guesses.
                val resolvedCaptures = table.lookupLambdaCaptures(expr.line, expr.column)
                val byRef = resolvedCaptures
                    .filterValues { it == CaptureMode.SHARED || it == CaptureMode.MUTABLE }
                    .keys.mapTo(mutableSetOf(), ::resolveName)
                val byValue = resolvedCaptures
                    .filterValues { it != CaptureMode.SHARED && it != CaptureMode.MUTABLE }
                    .keys.mapTo(mutableSetOf(), ::resolveName)
                val cloned = resolvedCaptures
                    .filterValues { it == CaptureMode.CLONE }
                    .keys.mapTo(mutableSetOf(), ::resolveName)
                IrExpr.Lambda(
                    irParams,
                    body,
                    callableType.copy(ret = retType),
                    byRefCaptures = byRef,
                    valueCaptures = byValue,
                    cloneCaptures = cloned,
                    captureInitializers = captureInitializers,
                )
            }
            // Macros are expanded before IR generation; a MetaInvoke here is a bug.
            is Expr.Slice -> {
                // `a[start:stop:step]` → `a.slice(start, stop, step)`; null bounds use
                // 0 / -1 (to-end sentinel) / 1 defaults the slice method interprets.
                val target = lowerExpr(expr.target)
                val start = expr.start?.let { lowerExpr(it) } ?: IrExpr.IntLiteral(0)
                val stop = expr.stop?.let { lowerExpr(it) } ?: IrExpr.IntLiteral(-1)
                val step = expr.step?.let { lowerExpr(it) } ?: IrExpr.IntLiteral(1)
                IrExpr.MethodCall(target, "slice", listOf(start, stop, step), IrType.Any)
            }
            is Expr.MetaInvoke -> error("MetaInvoke reached IR generation at line ${expr.line}")
        }
    }

    private fun typeRefMentionsAny(ref: TypeRef, names: Set<String>): Boolean = when (ref) {
        is TypeRef.Named -> ref.name in names || ref.args.any { typeRefMentionsAny(it, names) }
        is TypeRef.Array -> typeRefMentionsAny(ref.element, names)
        is TypeRef.Map -> typeRefMentionsAny(ref.key, names) || typeRefMentionsAny(ref.value, names)
        is TypeRef.Set -> typeRefMentionsAny(ref.element, names)
        is TypeRef.Function ->
            ref.params.any { typeRefMentionsAny(it, names) } ||
                typeRefMentionsAny(ref.ret, names) ||
                ref.receivers.any { typeRefMentionsAny(it, names) }
        is TypeRef.Tuple -> ref.elements.any { typeRefMentionsAny(it, names) }
        is TypeRef.Nullable -> typeRefMentionsAny(ref.inner, names)
        is TypeRef.Pointer -> typeRefMentionsAny(ref.inner, names)
        is TypeRef.Reference -> typeRefMentionsAny(ref.inner, names)
        is TypeRef.Failable -> typeRefMentionsAny(ref.ok, names)
        is TypeRef.Const -> false
    }

    /**
     * Applies one user-defined `impl deref` when the wrapper does not own the
     * requested member but its dereference target does.
     */
    private fun autoDerefMemberTarget(target: IrExpr, name: String, method: Boolean): IrExpr {
        val wrapper = target.type as? IrType.Named ?: return target
        val wrapperStruct = table.lookupStruct(wrapper.name)
        val direct = if (method) {
            table.lookupMethod(wrapper.name, name) != null ||
                wrapperStruct?.field(name)?.type is IrType.Function
        } else {
            wrapperStruct?.field(name) != null || table.lookupMethod(wrapper.name, name) != null
        }
        if (direct) return target

        val derefName = table.lookupMethod(wrapper.name, "operDeref") ?: return target
        val deref = table.lookupFunction(derefName) ?: return target
        val inner = deref.returnType as? IrType.Named ?: return target
        if (inner.name == wrapper.name) return target
        val innerStruct = table.lookupStruct(inner.name)
        val exists = if (method) {
            table.lookupMethod(inner.name, name) != null ||
                innerStruct?.field(name)?.type is IrType.Function
        } else {
            innerStruct?.field(name) != null || table.lookupMethod(inner.name, name) != null
        }
        return if (exists) IrExpr.Call(derefName, listOf(target), inner) else target
    }

    /** Resolves the return type of a builtin method on a receiver of [receiverType]. */
    private fun builtinMethodReturnType(receiverType: IrType, name: String): IrType {
        // `Hash`'s member answers a ULong whatever the receiver is.
        if (name == "hash") return IrType.ULong
        return when (receiverType) {
        is IrType.Array -> when (name) {
            "add", "insert", "remove", "clear" -> IrType.Unit
            "removeAt", "removeFirst", "removeLast", "pop" -> receiverType.element
            "contains" -> IrType.Bool
            "indexOf" -> IrType.Int
            "fill" -> receiverType
            else -> IrType.Any
        }
        is IrType.Set -> when (name) {
            "add", "remove", "contains" -> IrType.Bool
            "clear" -> IrType.Unit
            else -> IrType.Any
        }
        is IrType.Map -> when (name) {
            "get" -> receiverType.value
            "put", "clear" -> IrType.Unit
            "containsKey" -> IrType.Bool
            else -> IrType.Any
        }
        IrType.String -> when (name) {
            "toUpperCase", "toLowerCase", "trim", "replace" -> IrType.String
            "contains", "startsWith", "endsWith" -> IrType.Bool
            "split" -> IrType.Array(IrType.String)
            "indexOf" -> IrType.Int
            else -> IrType.Any
        }
        else -> IrType.Any
        }
    }

    /** Maps an operator token to the impl method name for operator overloading. */
    /** The operand-type key an operator overload is registered under. */
    private fun operandKeyOf(type: IrType): String? = when (type) {
        is IrType.Named -> type.name
        is IrType.Pointer -> operandKeyOf(type.inner)
        is IrType.Nullable -> operandKeyOf(type.inner)
        else -> type.toString()
    }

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

    /** The common type of two numeric operands (wider float wins, else wider int). */
    /**
     * Emits [expr] as [target] when it is an integer that a float position wants.
     *
     * The resolver lets an untyped integer literal stand for a floating-point value;
     * this is where that becomes a real float, so backends never see a comparison or
     * a store mixing an integer with a float.
     */
    /** `Alias__member` under the type the alias names, or null. See the resolver. */
    private fun throughTypeAlias(name: String): String? {
        val separator = name.indexOf("__")
        if (separator <= 0) return null
        val owner = name.substring(0, separator)
        val target = (table.lookupAlias(owner) as? TypeRef.Named)?.name ?: return null
        if (target == owner) return null
        return target + name.substring(separator)
    }

    /** The return type of the function being lowered; [IrType.Any] outside one. */
    private val currentReturnType: IrType
        get() = currentTraceOwner?.let { table.lookupFunction(it)?.returnType } ?: IrType.Any

    /** The annotated type, or [IrType.Any] when the declaration infers it. */
    private fun typeAnnotationOrNull(ann: TypeAnnotation): IrType =
        (ann as? TypeAnnotation.Explicit)?.let { runCatching { resolveType(it.ref) }.getOrNull() } ?: IrType.Any

    /**
     * [value] as the payload a variant declares for it.
     *
     * A payload slot is an erased word, so nothing downstream knows what was
     * declared for it. A concrete pack stored where the variant declares a
     * spec is converted to the spec here - natively, boxed with its type id -
     * because the slot is read back as the spec and dispatched through it. An
     * untyped literal takes the payload's width.
     */
    private fun asPayload(value: IrExpr, declared: IrType): IrExpr {
        val widened = coerceToFloat(value, declared)
        val spec = declared as? IrType.Named ?: return widened
        val actual = widened.type as? IrType.Named ?: return widened
        if (actual.name == spec.name || table.lookupSpec(spec.name) == null) return widened
        return IrExpr.NumCast(widened, declared)
    }

    /**
     * The type an `if` expression's two branches meet at. A branch that cannot
     * finish leaves the other's type; a `null` literal against a value makes
     * the value's type nullable (`if b then v else null` is an `Int?` when `v`
     * is an `Int`), as a nullable against its own plain type does. A backend
     * that represents `Int?` apart from `Int` would otherwise convert the null
     * into an `Int`.
     */
    private fun branchJoin(thenExpr: IrExpr, elseExpr: IrExpr): IrType {
        fun isNull(e: IrExpr) = e is IrExpr.Var && e.name == "__null"
        fun nullable(type: IrType) = type as? IrType.Nullable ?: IrType.Nullable(type)
        val a = thenExpr.type
        val b = elseExpr.type
        return when {
            a == IrType.Nothing -> b
            b == IrType.Nothing -> a
            isNull(thenExpr) && !isNull(elseExpr) -> nullable(b)
            isNull(elseExpr) && !isNull(thenExpr) -> nullable(a)
            a !is IrType.Nullable && b is IrType.Nullable && b.inner == a -> b
            // A literal has no width of its own to insist on: `if c then 0 else
            // address` is the address's `Long`, not the `Int` a bare `0` reads
            // as - joining at the literal's type would truncate the other branch.
            isNumberLiteral(thenExpr) && !isNumberLiteral(elseExpr) && IrType.isNumeric(b) -> b
            isNumberLiteral(elseExpr) && !isNumberLiteral(thenExpr) && IrType.isNumeric(a) -> a
            else -> a
        }
    }

    private fun isNumberLiteral(e: IrExpr): Boolean = e is IrExpr.IntLiteral || e is IrExpr.DoubleLiteral

    /**
     * A tuple written in place, built at the type of the [slot] it is passed
     * to, so each component is converted to the type the callee reads. Every
     * backend lays a tuple out in erased slots, so `(Int, Int)` and `(K, V)`
     * already share their layout; what this keeps is a literal's own width
     * (`1` filling a `Long` component). A bracket literal builds its entries
     * the same way.
     */
    private fun tupleAtSlot(value: IrExpr, slot: IrType): IrExpr =
        if (value is IrExpr.TupleLit && slot is IrType.Tuple && value.type != slot && value.elements.size == slot.elements.size)
            IrExpr.TupleLit(value.elements, slot)
        else value

    private val ARITHMETIC_OPS = setOf(IrBinaryOp.ADD, IrBinaryOp.SUB, IrBinaryOp.MUL, IrBinaryOp.DIV, IrBinaryOp.MOD)

    /** [expr] as an operand of float arithmetic of type [target]: a literal read at it, any other number converted. */
    private fun promotedOperand(expr: IrExpr, target: IrType): IrExpr = when {
        expr.type == target || !IrType.isNumeric(expr.type) -> expr
        expr is IrExpr.DoubleLiteral -> expr.copy(type = target)
        expr is IrExpr.Unary && expr.op == IrUnaryOp.NEG && expr.operand is IrExpr.DoubleLiteral ->
            expr.copy(operand = promotedOperand(expr.operand, target), type = target)
        else -> realConstantAt(expr, target) ?: IrExpr.NumCast(expr, target)
    }

    private fun coerceToFloat(expr: IrExpr, target: IrType): IrExpr {
        if (target == expr.type) return expr
        // `2 * 3` landing in a `Cent` is computed in a `Cent`, as `6` would be read
        // as one: converting the `Int` result instead loses what did not fit. The
        // same for reals: `0.1 * 3` landing in a `Double` is not computed in a `Float`.
        if (expr is IrExpr.Binary || expr is IrExpr.Unary || expr is IrExpr.IfExpr) {
            (integerConstantAt(expr, target) ?: realConstantAt(expr, target))?.let { return it }
        }
        return if (IrType.isNumeric(target) &&
            (IrType.isInteger(expr.type) || expr.type in IrType.floatTypes) &&
            isUntypedIntConstant(expr)
        ) {
            when {
                // Context selects the literal's representation before emission.
                // Casting an i32 constant afterwards would already truncate a
                // value such as 4294967296 intended for a Long element.
                expr is IrExpr.IntLiteral && IrType.isInteger(target) -> expr.copy(type = target)
                expr is IrExpr.DoubleLiteral && target in IrType.floatTypes -> expr.copy(type = target)
                expr is IrExpr.Unary && expr.op == IrUnaryOp.NEG ->
                    expr.copy(operand = coerceToFloat(expr.operand, target), type = target)
                else -> IrExpr.NumCast(expr, target)
            }
        } else {
            expr
        }
    }

    /**
     * [expr] read at the integer type [target] when it is integer literals
     * alone still at the default width - `2`, `-2`, `2 * 3`, `(1 << 70) - 1` -
     * and null otherwise. Every literal takes the width, and so does every
     * operation on them, as the resolver typed them. Never a float's: `7 / 2`
     * stays an integer division.
     */
    private fun integerConstantAt(expr: IrExpr, target: IrType): IrExpr? {
        if (!IrType.isInteger(target)) return null
        return when (expr) {
            is IrExpr.IntLiteral -> if (expr.type == IrType.defaultInt) expr.copy(type = target) else null
            is IrExpr.Unary -> if (expr.op != IrUnaryOp.NEG) null
                else integerConstantAt(expr.operand, target)?.let { expr.copy(operand = it, type = target) }
            is IrExpr.Binary -> if (expr.op !in INTEGER_CONSTANT_OPS || expr.type != IrType.defaultInt) null else {
                val left = integerConstantAt(expr.left, target) ?: return null
                val right = integerConstantAt(expr.right, target) ?: return null
                expr.copy(left = left, right = right, type = target)
            }
            else -> null
        }
    }

    /**
     * [expr] read at the floating-point type [target] when it is real literals
     * still at the default real type - a choice between them
     * (`if a then 0.1 else 0.2`), or arithmetic on them (`0.5 * 3`,
     * `(if a then 1.0 else 0.0) - 1.0`) - and null otherwise, as the resolver
     * typed it. An integer literal beside a real one is read at [target] too;
     * integer arithmetic never is (`7 / 2` divides integers).
     */
    private fun realConstantAt(expr: IrExpr, target: IrType): IrExpr? {
        if (target !in IrType.floatTypes) return null
        fun choice(e: IrExpr): IrExpr? = when {
            e is IrExpr.DoubleLiteral && e.type == IrType.defaultFloat -> e.copy(type = target)
            e is IrExpr.Unary && e.op == IrUnaryOp.NEG -> choice(e.operand)?.let { e.copy(operand = it, type = target) }
            e is IrExpr.IfExpr && e.type == IrType.defaultFloat -> {
                val chosen = choice(e.thenExpr)
                val otherwise = choice(e.elseExpr)
                if (chosen != null && otherwise != null) e.copy(thenExpr = chosen, elseExpr = otherwise, type = target) else null
            }
            else -> null
        }
        fun arithmetic(e: IrExpr): IrExpr? = choice(e) ?: when {
            // `3` beside a real is already promoted to the default real type.
            e is IrExpr.NumCast && e.type == IrType.defaultFloat &&
                (e.value as? IrExpr.IntLiteral)?.type == IrType.defaultInt -> e.copy(type = target)
            e is IrExpr.Unary && e.op == IrUnaryOp.NEG -> arithmetic(e.operand)?.let { e.copy(operand = it, type = target) }
            e is IrExpr.Binary && e.op in ARITHMETIC_OPS && e.type == IrType.defaultFloat -> {
                val left = arithmetic(e.left)
                val right = arithmetic(e.right)
                if (left != null && right != null) e.copy(left = left, right = right, type = target) else null
            }
            else -> null
        }
        return arithmetic(expr)
    }

    /**
     * True for a numeric constant the resolver would have let adopt another type.
     *
     * A literal still sitting at the default is one nothing has said a width
     * for; one that carries any other width was told what it is, and coercing
     * it would be discarding what the source said.
     */
    private fun isUntypedIntConstant(expr: IrExpr): Boolean = when (expr) {
        is IrExpr.DoubleLiteral -> expr.type == IrType.defaultFloat
        is IrExpr.IntLiteral -> expr.type == IrType.defaultInt
        is IrExpr.Unary -> expr.op == IrUnaryOp.NEG && isUntypedIntConstant(expr.operand)
        else -> false
    }

    /**
     * An integer literal written without a width (`2`, `-2`, `(2)`), or
     * arithmetic on such literals alone (`2 * 3`), which takes one from where it lands.
     */
    private fun isUntypedIntegerLiteral(expr: Expr): Boolean = when (expr) {
        is Expr.IntLiteral -> true
        is Expr.Grouping -> isUntypedIntegerLiteral(expr.expr)
        is Expr.Unary -> expr.op == TokenType.MINUS && isUntypedIntegerLiteral(expr.operand)
        is Expr.Binary -> expr.op in LITERAL_ARITHMETIC && isUntypedIntegerLiteral(expr.left) && isUntypedIntegerLiteral(expr.right)
        else -> false
    }

    /** The source operators of literal arithmetic, and what they lower to. */
    private val LITERAL_ARITHMETIC = setOf(
        TokenType.PLUS, TokenType.MINUS, TokenType.STAR, TokenType.SLASH, TokenType.PERCENT,
        TokenType.AMP, TokenType.PIPE, TokenType.CARET, TokenType.SHIFT_LEFT, TokenType.SHIFT_RIGHT,
    )
    private val INTEGER_CONSTANT_OPS = LITERAL_ARITHMETIC.map(::lowerBinaryOp).toSet()

    private fun numericResultType(a: IrType, b: IrType): IrType {
        if (a == b) return a
        if (!IrType.isNumeric(a) || !IrType.isNumeric(b)) return a
        if (a in IrType.floatTypes || b in IrType.floatTypes) {
            if (a == IrType.Quad || b == IrType.Quad) return IrType.Quad
            if (a == IrType.Double || b == IrType.Double) return IrType.Double
            return IrType.Float
        }
        val aBits = (a as? IrType.Integer)?.bits ?: 64
        val bBits = (b as? IrType.Integer)?.bits ?: 64
        return if (aBits >= bBits) a else b
    }

    private fun lowerBinaryOp(op: TokenType): IrBinaryOp = when (op) {
        TokenType.PLUS -> IrBinaryOp.ADD
        TokenType.MINUS -> IrBinaryOp.SUB
        TokenType.STAR -> IrBinaryOp.MUL
        TokenType.SLASH -> IrBinaryOp.DIV
        TokenType.PERCENT -> IrBinaryOp.MOD
        TokenType.EQUAL_EQUAL -> IrBinaryOp.EQ
        TokenType.BANG_EQUAL -> IrBinaryOp.NEQ
        TokenType.LESS -> IrBinaryOp.LT
        TokenType.LESS_EQUAL -> IrBinaryOp.LTE
        TokenType.GREATER -> IrBinaryOp.GT
        TokenType.GREATER_EQUAL -> IrBinaryOp.GTE
        TokenType.AND_AND -> IrBinaryOp.AND
        TokenType.OR_OR -> IrBinaryOp.OR
        TokenType.AMP -> IrBinaryOp.BIT_AND
        TokenType.PIPE -> IrBinaryOp.BIT_OR
        TokenType.CARET -> IrBinaryOp.BIT_XOR
        TokenType.SHIFT_LEFT -> IrBinaryOp.SHL
        TokenType.SHIFT_RIGHT -> IrBinaryOp.SHR
        else -> error("Unknown binary op: $op")
    }

    private fun resolveTypeAnnotation(ann: TypeAnnotation, init: IrExpr): IrType = when (ann) {
        // A binding declared as a type parameter (`fin a: T = …`) is an erased
        // eight-byte slot, as a parameter of that type is - not a pointer to
        // a type named `T`, which WebAssembly holds in 32 bits and so cut a
        // `Double` it was handed in half.
        is TypeAnnotation.Explicit -> resolveType(ann.ref, scopeTypeParams)
        is TypeAnnotation.Inferred -> init.type
    }

    /**
     * The fields of the construction being lowered, bound to their values.
     *
     * Non-null only while a field *default* is being lowered, so an ordinary
     * name is never shadowed by a field of some struct being built nearby.
     */
    private var constructionBindings: Map<String, IrExpr>? = null

    /**
     * The value of every field of [struct], in field order.
     *
     * Each field takes what [supplied] gave it, or its own default when that
     * position is empty. A default is lowered with the fields before it bound
     * to the values just computed, which is what lets one be written in terms
     * of another:
     *
     *     pack Pen {
     *         color: Color = .Black
     *         width: Width = when color { .Black -> .Thin  else -> .Thick }
     *     }
     *
     * `Pen(.Red)` gets `.Thick` - the `color` the construction chose, not the
     * one the declaration wrote. Only defaults see these bindings; a supplied
     * argument is lowered in the caller's own scope.
     *
     * A supplied value read by a later default is emitted again where the
     * default reads it, so an argument with side effects would run once per
     * reader. Defaults referring to earlier fields are declarations of shape
     * rather than of work, which is what makes that acceptable here.
     */
    private fun loweredFieldValues(
        struct: StructType,
        supplied: List<Expr?>,
        typeArgs: List<IrType> = emptyList(),
    ): List<IrExpr> {
        val saved = constructionBindings
        val bindings = mutableMapOf<String, IrExpr>()
        val values = mutableListOf<IrExpr>()
        try {
            for (i in struct.fields.indices) {
                val field = struct.fields[i]
                val given = supplied.getOrNull(i)
                constructionBindings = if (given != null) saved else bindings
                // A field declared as a type parameter takes the call's argument
                // for it, so `Box<Long>(5000000000)` is a Long literal rather than
                // an Int one that no longer fits once it reaches the erased slot.
                val type = typeArgs.getOrNull(field.typeParamIndex) ?: field.type
                val source = given ?: field.default ?: Expr.NullLiteral
                val lowered = coerceToFloat(lowerExpr(source), type)
                val value = if (field.typeRef is TypeRef.Reference) lowered else withImplicitCopy(source, lowered)
                values.add(value)
                bindings[field.name] = value
            }
        } finally {
            constructionBindings = saved
        }
        return values
    }

    /**
     * `.Name`, `.name(…)` or `.(…)` once [owner] is known to be the type the dot
     * meant: a member of it, a call of that member, or a construction of it.
     */
    private fun lowerInferredMember(expr: Expr.InferredMember, owner: String?): IrExpr {
        // `::name(args)`: the static the resolver found, or the call as written.
        expr.scopeCall?.let { written ->
            val static = owner?.let { table.inferredStatic(it, expr.name) } ?: return lowerExpr(written)
            return lowerExpr(Expr.Call(static, expr.ctorArgs.orEmpty(), expr.line, expr.column, expr.length))
        }
        // `::name`: the static value the resolver found, or the access as written.
        expr.scopeRead?.let { written ->
            val static = owner?.let { table.inferredStaticValue(it, expr.name) } ?: return lowerExpr(written)
            return lowerExpr(Expr.Identifier(static, expr.line, expr.column, expr.length))
        }
        owner ?: error("line ${expr.line}: '.${expr.name}' was never resolved to a type")
        val ownerRef = Expr.Identifier(owner, expr.line, expr.column, owner.length)
        val args = expr.ctorArgs
        return when {
            args == null -> lowerExpr(Expr.Member(ownerRef, expr.name, expr.line, expr.column, expr.length))
            expr.name.isEmpty() -> lowerExpr(
                table.inferredConstructionCall(expr) ?: Expr.Call(owner, args, expr.line, expr.column, owner.length),
            )
            else -> lowerExpr(Expr.MethodCall(ownerRef, expr.name, args, expr.line, expr.column))
        }
    }

    /** Provides a default (zero) value for solo fields without explicit defaults. */
    /**
     * Lowers a default-argument expression at a call site.
     *
     * A bare name that resolves to a literal constant becomes that literal, so
     * the value travels with the call rather than as a reference the caller's
     * module may not be able to see.
     */
    private fun lowerDefaultArgument(default: Expr, paramType: IrType): IrExpr {
        // `phase: Phase = .Render` - the parameter's own type is what the dot
        // meant, and it is right here. Defaults are lowered on this path rather
        // than resolved with the rest of the body, so the answer is derived
        // here instead of read back from the resolver.
        if (default is Expr.InferredMember) {
            val owner = when (paramType) {
                is IrType.Named -> paramType.name
                is IrType.Nullable -> (paramType.inner as? IrType.Named)?.name
                else -> null
            }
            if (owner != null) return lowerInferredMember(default, owner)
        }
        if (default is Expr.Identifier) {
            constantLiterals[default.name]?.let { return it }
        }
        val lowered = lowerExpr(default)
        // A default that still came out untyped would be emitted as an opaque
        // pointer; the parameter's own type is the authority here.
        if (lowered is IrExpr.Var && lowered.type == IrType.Any && paramType != IrType.Any) {
            constantLiterals[lowered.name]?.let { return it }
        }
        return lowered
    }

    /** A top-level `fin`/`let`/`inline fin` bound directly to a literal. */
    private fun literalConstant(item: TopLevel): Pair<String, IrExpr>? {
        val (name, initializer) = when (item) {
            is TopLevel.FinDecl -> if (item.threadlocal) return null else item.name to item.initializer
            is TopLevel.LetDecl -> item.name to item.initializer
            is TopLevel.InlineFin -> item.name to item.initializer
            else -> return null
        }
        val value = when (initializer) {
            is Expr.IntLiteral -> IrExpr.IntLiteral(initializer.value)
            is Expr.DoubleLiteral -> IrExpr.DoubleLiteral(initializer.value, text = initializer.text)
            is Expr.BoolLiteral -> IrExpr.BoolLiteral(initializer.value)
            is Expr.CharLiteral -> IrExpr.CharLiteral(initializer.value)
            is Expr.StringLiteral -> IrExpr.StringLiteral(initializer.value)
            // `fin X = -1` parses as a negation of a literal, which is still a
            // constant and is by far the most common non-trivial default.
            is Expr.Unary -> negatedLiteral(initializer)
            else -> null
        } ?: return null
        return name to value
    }

    /**
     * A literal lowered at the width its declaration states, or null.
     *
     * `var x: Cent = 170…727` is an `IntLiteral` read as a `Cent`. Lowering it
     * as an `Int` and widening afterwards is a different program - and for a
     * value wider than 64 bits it is not even the same number, because the
     * `Int` it went through cannot hold one.
     */
    /**
     * A global's initializer, read at the integer width the global declares
     * as a local's is: `fin big: Long = 3_000_000_000` holds a `Long`, and
     * `fin wide: Cent = 1 << 100` is computed in a `Cent`. Lowered as an `Int`,
     * the interpreter wrapped the first to 32 bits and the optimizer folded the
     * second to zero.
     */
    private fun lowerGlobalInitializer(initializer: Expr, declared: TypeRef?): IrExpr {
        val width = declared?.let(::resolveType)?.takeIf { IrType.isInteger(it) }
            ?: return lowerExpr(initializer)
        return literalAtDeclaredType(initializer, width) ?: coerceToFloat(lowerExpr(initializer), width)
    }

    private fun literalAtDeclaredType(expr: Expr, declared: IrType?): IrExpr? {
        val type = declared ?: return null
        return when {
            expr is Expr.Grouping -> literalAtDeclaredType(expr.expr, type)
            expr is Expr.IntLiteral && IrType.isInteger(type) ->
                IrExpr.IntLiteral(expr.value, type, expr.magnitude ?: expr.text)
            expr is Expr.DoubleLiteral && type in IrType.floatTypes ->
                IrExpr.DoubleLiteral(expr.value, type, expr.text)
            expr is Expr.Unary && expr.op == TokenType.MINUS ->
                when (val inner = literalAtDeclaredType(expr.operand, type)) {
                    is IrExpr.IntLiteral -> IrExpr.IntLiteral(-inner.value, type, inner.text?.let { "-$it" })
                    is IrExpr.DoubleLiteral -> IrExpr.DoubleLiteral(-inner.value, type, inner.text?.let { "-$it" })
                    else -> null
                }
            else -> null
        }
    }

    /** `-<literal>` folded to a literal, or null when it is anything else. */
    private fun negatedLiteral(expr: Expr.Unary): IrExpr? {
        if (expr.op != TokenType.MINUS) return null
        return when (val operand = expr.operand) {
            // A 128-bit literal is negated on its digits: the value beside them
            // is only the low 64 bits, and negating that would fold `Cent`'s
            // minimum into a different number entirely.
            is Expr.IntLiteral -> IrExpr.IntLiteral(
                -operand.value,
                text = (operand.magnitude ?: operand.text)?.let { "-$it" },
            )
            is Expr.DoubleLiteral -> IrExpr.DoubleLiteral(-operand.value, text = operand.text?.let { "-$it" })
            else -> null
        }
    }

    private fun defaultValueForType(type: IrType): IrExpr = when (type) {
        // Every integer starts at zero, whatever its width.
        is IrType.Integer -> IrExpr.IntLiteral(0, type)
        is IrType.ISize, is IrType.USize -> IrExpr.IntLiteral(0, type)
        is IrType.Double -> IrExpr.DoubleLiteral(0.0, type)
        is IrType.Float -> IrExpr.DoubleLiteral(0.0, type)
        is IrType.String -> IrExpr.StringLiteral("")
        is IrType.Bool -> IrExpr.BoolLiteral(false)
        is IrType.Char -> IrExpr.CharLiteral(0)
        else -> IrExpr.Var("__null", IrType.Any)
    }
}
