// See ir_interpreter.h.
#include "backend/ir_interpreter.h"

#include "backend/bit_ops.h"
#include "backend/hot_reload.h"
#include "backend/interp_vectors.h"

#include "backend/os_access.h"
#include "backend/rounded_math.h"
#include "base/failure.h"
#include "base/numbers.h"
#include "base/stack_guard.h"
#include "base/text.h"
#include "ir/ir_optimizer.h"
#include "ir/ownership_cleanup.h"
#include "frontend/operators.h"
#include "ir/mangling.h"

#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace azora {

namespace interp {

/** A task's progress and result: what `await` waits for. */
struct Job {
    std::mutex lock;
    std::condition_variable finished;
    bool done = false;
    Value result;
    std::optional<InterpError> failure;
    std::atomic<bool> cancelled{false};
    /** The task this one waits for, while it does. */
    std::atomic<const Job*> waitsFor{nullptr};
    pthread_t thread{};
    bool joined = false;
};

/** A structured child task. */
struct TaskHandle {
    std::shared_ptr<Job> job;
};

}  // namespace interp

using namespace interp;

namespace {

/** The single storage slot every member of a `union` instance shares. */
const char* const UNION_SLOT = "__union";

/** 64-bit FNV-1a, the string hash every backend computes. */
constexpr uint64_t FNV_OFFSET = 0xcbf29ce484222325ULL;
constexpr uint64_t FNV_PRIME = 1099511628211ULL;

/** The stack each thread that runs a program gets. */
constexpr size_t RUN_STACK = 256u << 20;
constexpr size_t TASK_STACK = 32u << 20;

/** A deferred block, optionally restricted to run only on error (`fail defer`). */
struct DeferredBlock {
    const std::vector<IrStmt>* body = nullptr;
    bool onFail = false;
    bool suppress = false;
    /** See IrStmtDefer::ended. */
    bool ended = false;
    std::vector<ScopeRef> scopes;
    CodeOwner code;
};

/** One task's execution state: its scopes, deferred blocks and thread-local variables. */
struct ExecState {
    CodeOwner code;
    /** A reload has already cancelled this task. Its deferred cleanup may itself loop or wait. */
    bool unwindingForReload = false;
    std::vector<ScopeRef> scopes;
    std::vector<DeferredBlock> deferStack;
    ScopeRef threadLocals = std::make_shared<Scope>();
    /** Values made only to be lent or read from, which go once that is done; [second]: not if they are what comes of it. */
    std::vector<std::pair<Value, bool>> temporaries;
    std::vector<std::string> reactiveOwners;
    std::vector<CellRef>* lazyDependencyCollector = nullptr;
    std::vector<CellRef>* effectDependencyCollector = nullptr;
    std::vector<std::vector<std::shared_ptr<RuntimeEffect>>> activeReactiveEffects;
    /** The job this state's task runs as; the run's own for the main body. */
    std::shared_ptr<Job> job;
};

thread_local ExecState* currentState = nullptr;

ExecState& state() { return *currentState; }

// Code reached indirectly (a closure, lazy initializer, effect or defer) can
// itself create escaping code. Inherit its owner, even across task boundaries.
struct UsingCode {
    CodeOwner previous;
    explicit UsingCode(CodeOwner code) : previous(std::exchange(state().code, std::move(code))) {}
    ~UsingCode() { state().code = std::move(previous); }
};

/** How a statement ended: normally, or by `return`, `break` or `continue`. */
enum class SignalKind : uint8_t { None, Return, Break, Continue };

struct Signal {
    SignalKind kind = SignalKind::None;
    Value value;
    std::optional<std::string> label;

    bool isControl() const { return kind != SignalKind::None; }
};

/** What executeFunction runs: a function, a test body or a closure. */
struct Callable {
    const std::string& name;
    const std::vector<IrParam>& params;
    IrType returnType;
    const std::vector<IrStmt>& body;
    bool isReactive = false;
    /** Whether its failures are its caller's to handle; one of a function that does not say it can fail ends the program. */
    bool isFailable = true;
};

const std::vector<IrParam>& noParams() {
    static const std::vector<IrParam> none;
    return none;
}

using ReactiveSlotKey = std::pair<std::string, std::string>;

const Value& arg(const std::vector<Value>& args, size_t index) {
    if (index >= args.size()) {
        raise(Throwable::IndexOutOfBounds,
              "Index " + str((long long)index) + " out of bounds for length " + str((long long)args.size()));
    }
    return args[index];
}

Value firstOrNull(const std::vector<Value>& args) { return args.empty() ? Value{} : args.front(); }

bool isType(const IrType& type, const IrType& expected) { return irEquals(type, expected); }

/** A number as its own kind, for the conversions between kinds. */
struct Number {
    enum Kind : uint8_t { Int, Long, Float, Double } kind = Int;
    int64_t integer = 0;
    double real = 0;
    float single = 0;

    int32_t toInt() const {
        switch (kind) {
            case Int:
            case Long: return (int32_t)integer;
            case Float: return doubleToInt(single);
            case Double: return doubleToInt(real);
        }
        return 0;
    }
    int64_t toLong() const {
        switch (kind) {
            case Int:
            case Long: return integer;
            case Float: return doubleToLong(single);
            case Double: return doubleToLong(real);
        }
        return 0;
    }
    int8_t toByte() const { return kind == Int || kind == Long ? (int8_t)integer : (int8_t)toInt(); }
    int16_t toShort() const { return kind == Int || kind == Long ? (int16_t)integer : (int16_t)toInt(); }
    float toFloat() const {
        switch (kind) {
            case Int:
            case Long: return (float)integer;
            case Float: return single;
            case Double: return (float)real;
        }
        return 0;
    }
    double toDouble() const {
        switch (kind) {
            case Int:
            case Long: return (double)integer;
            case Float: return (double)single;
            case Double: return real;
        }
        return 0;
    }
};

std::optional<Number> numberOf(const Value& value) {
    switch (value.kind()) {
        case ValueKind::Long: return Number{Number::Long, value.asLong(), 0, 0};
        case ValueKind::Double: return Number{Number::Double, 0, value.asDouble(), 0};
        case ValueKind::Float: return Number{Number::Float, 0, 0, value.asFloat()};
        default: return std::nullopt;
    }
}

Number expectNumber(const Value& value) {
    std::optional<Number> number = numberOf(value);
    if (!number) raiseCast(value, Expected::Number);
    return *number;
}

/** A number read as a Double: a Float widens exactly, as the compiled targets widen it. */
double toNum(const Value& x) {
    switch (x.kind()) {
        case ValueKind::Long: return (double)x.asLong();
        case ValueKind::Double: return x.asDouble();
        case ValueKind::Float: return (double)x.asFloat();
        default: {
            std::string text = valueText(x);
            raise(Throwable::NumberFormat, "For input string: \"" + text + "\"");
        }
    }
}

/**
 * Whether arithmetic on [left] and [right] is in single precision: a Float with
 * a Float or an integer, as the compiled targets compute it.
 */
bool singlePrecision(const Value& left, const Value& right) {
    bool single = left.kind() == ValueKind::Float || right.kind() == ValueKind::Float;
    return single && left.kind() != ValueKind::Double && right.kind() != ValueKind::Double;
}

/** A Float or an integer read as a Float. */
float toSingle(const Value& x) { return x.kind() == ValueKind::Float ? x.asFloat() : (float)x.asLong(); }

/** Double.compareTo: -0.0 below 0.0, NaN above everything and equal to itself. */
int compareDoubles(double a, double b) {
    if (a < b) return -1;
    if (a > b) return 1;
    uint64_t x = std::isnan(a) ? 0x7ff8000000000000ULL : doubleBits(a);
    uint64_t y = std::isnan(b) ? 0x7ff8000000000000ULL : doubleBits(b);
    int64_t sx = (int64_t)x;
    int64_t sy = (int64_t)y;
    return sx == sy ? 0 : (sx < sy ? -1 : 1);
}

int64_t divide(int64_t a, int64_t b) {
    if (b == 0) raise(Throwable::Arithmetic, "/ by zero");
    if (a == std::numeric_limits<int64_t>::min() && b == -1) return a;
    return a / b;
}

int64_t remainder(int64_t a, int64_t b) {
    if (b == 0) raise(Throwable::Arithmetic, "/ by zero");
    if (b == -1) return 0;
    return a % b;
}

std::string unsignedText(uint64_t value) { return str((unsigned long long)value); }

/** The smaller of [a] and [b]: NaN when either is NaN, and -0.0 below 0.0. */
double nanAwareMin(double a, double b) {
    if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<double>::quiet_NaN();
    if (a == 0.0 && b == 0.0) return std::signbit(a) ? a : b;
    return a < b ? a : b;
}

/** The larger of [a] and [b]: NaN when either is NaN, and 0.0 above -0.0. */
double nanAwareMax(double a, double b) {
    if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<double>::quiet_NaN();
    if (a == 0.0 && b == 0.0) return std::signbit(a) ? b : a;
    return a > b ? a : b;
}

/** The units of [s] and back, for string functions whose results are counted in UTF-16 units. */
std::u16string u16(std::string_view s) { return decodeWtf8(s); }
std::string u8(const std::u16string& s) { return encodeUtf8(s); }

/** String.replace(oldValue, newValue): every occurrence, scanning on past each. */
std::string replaceText(const std::string& text, const std::string& oldValue, const std::string& newValue) {
    std::u16string self = u16(text);
    std::u16string old = u16(oldValue);
    std::u16string replacement = u16(newValue);
    size_t occurrence = self.find(old, 0);
    if (occurrence == std::u16string::npos) return text;
    size_t searchStep = old.size() < 1 ? 1 : old.size();
    std::u16string out;
    size_t i = 0;
    while (true) {
        out.append(self, i, occurrence - i);
        out += replacement;
        i = occurrence + old.size();
        if (occurrence >= self.size()) break;
        size_t from = occurrence + searchStep;
        occurrence = from > self.size() ? std::u16string::npos : self.find(old, from);
        if (occurrence == std::u16string::npos || occurrence == 0) break;
    }
    if (i < self.size()) out.append(self, i, std::u16string::npos);
    return u8(out);
}

/** String.split(delimiter): the pieces between occurrences; an empty delimiter splits between units. */
std::vector<std::string> splitText(const std::string& text, const std::string& delimiter) {
    std::u16string self = u16(text);
    std::u16string separator = u16(delimiter);
    std::vector<std::string> out;
    if (!separator.empty()) {
        size_t current = 0;
        size_t next = self.find(separator, current);
        if (next == std::u16string::npos) return {text};
        do {
            out.push_back(u8(self.substr(current, next - current)));
            current = next + separator.size();
            next = self.find(separator, current);
        } while (next != std::u16string::npos);
        out.push_back(u8(self.substr(current)));
        return out;
    }
    // Every position matches the empty delimiter.
    size_t start = 0;
    size_t search = 0;
    while (true) {
        if (search > self.size()) {
            out.push_back(u8(self.substr(start)));
            break;
        }
        out.push_back(u8(self.substr(start, search - start)));
        start = search;
        search = start + 1;
    }
    return out;
}

int64_t utf16IndexOf(const std::string& text, const std::string& part) {
    size_t at = text.find(part);
    if (at == std::string::npos) return -1;
    return u16len(std::string_view(text).substr(0, at));
}

void* taskThread(void* context);

class Machine {
public:
    explicit Machine(IrInterpreter& config) : config(config) { monotonicOrigin = std::chrono::steady_clock::now(); }

    std::string interpret(const IrProgram& program);
    TestResult runTest(const IrProgram& program, const IrTopLevelTest& test);

private:
    IrInterpreter& config;
    std::string output;
    /** The one lock every synchronized block takes. */
    std::recursive_mutex sync;
    /** Whether the run has started a task: until then nothing is shared, and nothing below is locked. */
    bool concurrent = false;
    /** Guards every Turn. */
    std::mutex turns;
    std::condition_variable turnEnded;
    /** Held to write output, and to tell the host of it. */
    std::mutex writing;
    std::unordered_map<std::string, const IrFunction*> functions;
    /** Bridges to a function outside the compiler (`bridge .C`), whatever they are named. */
    std::unordered_set<std::string> foreign;
    std::unordered_map<std::string, const IrTopLevelStruct*> structs;
    std::unordered_map<std::string, const IrVariantShape*> variants;
    /** The one instance of each `solo` asked for, by its type's name. */
    struct Singleton {
        Value value;
        /** Taken to build it. */
        Turn turn;
    };
    std::map<std::string, Singleton> singletons;
    /** The thread-local variables declared so far, by the names the program has for them. */
    std::vector<std::pair<std::string_view, IrExpr>> threadLocalInits;
    /** Every task the run started, joined before it ends. */
    std::vector<std::shared_ptr<Job>> tasks;
    std::shared_ptr<Job> rootJob;
    /** The first failure of a task, which ends the run. */
    std::optional<InterpError> rootFailure;
    std::string testChild;
    // Weak ownership identity survives the loss of the last host reference.
    // A discarded Azora allocation must still be reported, even if its host
    // address has since been reused. Pointer arithmetic never allocates.
    using Block = std::weak_ptr<ValueList>;
    std::map<Block, size_t, std::owner_less<Block>> liveBlocks;
    Value allocated(const std::shared_ptr<Pointer>& pointer) {
        if (config.checkLeaks) {
            std::lock_guard<std::recursive_mutex> hold(sync);
            liveBlocks.emplace(pointer->buffer, pointer->buffer->items.size());
        }
        return pointerValue(pointer);
    }
    std::map<ReactiveSlotKey, CellRef> rememberedValues;
    std::map<ReactiveSlotKey, bool> effectConditionEdges;
    std::map<ReactiveSlotKey, CellRef> retainedValues;
    std::map<ReactiveSlotKey, CellRef> preservedValues;
    std::map<ReactiveSlotKey, std::shared_ptr<std::mutex>> reactiveInitLocks;
    std::chrono::steady_clock::time_point monotonicOrigin;

    // -- Running -----------------------------------------------------------------------------

    ExecState resetFor();
    void registerStructs(const IrProgram& program);
    void registerFunctions(const IrProgram& program);
    void runProgramBody(const IrProgram& program);
    void executeTest(const IrTopLevelTest& test);
    void executeGlobal(const IrStmt& stmt);
    /** Runs [body] as the run's main task on a thread with a large stack, then ends the run. */
    void runMain(ExecState& mainState, const std::function<void()>& body);
    void finishRun(std::exception_ptr failure);

    // -- Scopes ------------------------------------------------------------------------------

    void pushScope() { state().scopes.push_back(std::make_shared<Scope>(state().code)); }
    void popScope() { state().scopes.pop_back(); }
    /** The variable [name] is here, none when there is no such variable; [holder] is told the scope it is in. */
    Variable* findVar(const std::string& name, ScopeRef* holder = nullptr);
    /** The value [place] keeps. */
    Value readPlace(Place& place) {
        if (!concurrent) return place.value;
        std::lock_guard<Place> hold(place);
        return place.value;
    }
    void writePlace(Place& place, Value value) {
        if (!concurrent) {
            place.value = std::move(value);
            return;
        }
        // What was there goes with [value], once the place is free again: it may be a whole structure.
        std::lock_guard<Place> hold(place);
        std::swap(place.value, value);
    }
    void defineVar(const std::string& name, Value value);
    void assignVar(const std::string& name, Value value);
    Value lookupVar(const std::string& name);
    Value rawBinding(const std::string& name);
    std::vector<std::pair<std::string, Value>> snapshotLocals();

    // -- Execution ---------------------------------------------------------------------------

    /** The element an argument names through an index that is worked out once: `f(items[next()])`. */
    struct LentElement {
        int32_t argument;
        std::shared_ptr<ValueList> list;
        int32_t at;
    };
    std::optional<LentElement> lentElement(const IrExpr& arg, int32_t argument);
    Value callLending(const OrderedSet<int32_t>& borrowed, const OrderedSet<int32_t>& written, const std::vector<Value>& args,
                      const std::vector<IrExpr>& places, const std::vector<LentElement>& elements,
                      const std::function<Value(const std::vector<Value>&)>& run);
    Value callLending(const Closure& closure, const std::vector<Value>& args, const std::vector<IrExpr>& places,
                      const std::vector<LentElement>& elements);
    Value callLending(const IrFunction& func, const std::vector<Value>& args, const std::vector<IrExpr>& places,
                      const std::vector<LentElement>& elements = {});
    std::shared_ptr<RefCell> lentVariable(const IrExpr& place);
    void storeLent(const IrExpr& place, const Value& value);
    Value executeFunction(const Callable& func, const std::vector<Value>& args);
    void runDeferred(const DeferredBlock& block);
    void letGoSince(size_t reached);
    Value executeFunction(const IrFunction& original, const std::vector<Value>& args) {
        if (!config.reload) return executeNamed(original, args);
        CodeOwner owner;
        const IrFunction& func = config.reload->resolve(original, owner);
        UsingCode active(std::move(owner));
        return executeNamed(func, args);
    }
    Value executeNamed(const IrFunction& func, const std::vector<Value>& args) {
        bool failable = func.isFailable || func.name == "main";
        return executeFunction(Callable{func.name, func.params, func.returnType, func.body, func.isReactive, failable}, args);
    }
    Signal executeBody(const std::vector<IrStmt>& body);
    Signal executeStmt(const IrStmt& stmt);
    Signal loopSignal(Signal result, const std::optional<std::string>& label, bool& stop);
    void executeDeclaration(const std::string& name, const IrType& type, const IrExpr& initializer,
                            const std::optional<ReactiveLifetime>& lifetime, bool lazy);
    void registerReactiveEffect(const IrStmtEffect& stmt);
    void runReactiveEffect(const std::shared_ptr<RuntimeEffect>& effect);
    void runReactiveEffect(const std::shared_ptr<RuntimeEffect>& effect, bool collectDependencies);
    void bindExplicitDependencies(RuntimeEffect& effect);
    void subscribe(const std::shared_ptr<RuntimeEffect>& effect);
    void unsubscribe(const std::shared_ptr<RuntimeEffect>& effect);
    std::optional<std::string> unionSlotKey(const ValueMap& receiver);
    int64_t primitiveHash(const Value& value);
    bool fitsSixtyFourBits(const std::string& text, const IrType& type);

    struct ExchangeLocation {
        const void* owner = nullptr;
        std::variant<std::string, int64_t> key;
        std::function<Value()> read;
        std::function<void(Value)> write;
    };
    ExchangeLocation exchangeLocation(const IrExpr& place);

    // -- Expressions -------------------------------------------------------------------------

    Value evalExpr(const IrExpr& expr);
    Value evalMember(const IrExprMember& expr, bool& direct);
    Value evalMethodCall(const IrExprMethodCall& expr, bool& direct);
    Value evalNumCast(const IrExprNumCast& expr);
    Value converted(const Value& v, const IrType& fromType, const IrType& type);
    Value evalLambda(const IrExprLambda& expr);
    Value evalBinary(const IrExprBinary& expr);
    std::optional<Value> dispatchOperatorOnRuntimeType(IrBinaryOp op, const Value& left, const Value& right);
    Value wideBinary(const IrExprBinary& expr, const Value& left, const Value& right);
    WideInt widened(const Value& value, const IrType& type, const IrType& target);
    WideInt wideOfDouble(double value, bool isSigned);
    Value wideCast(const Value& value, const IrType& from, const IrType& to);
    int compare(const Value& left, const Value& right);
    Value takeOwnedPlace(const IrExpr& place);
    bool neverRead(const IrExpr& place);
    void destroyOwned(const Value& value);
    std::string repeated(const std::string& text, int64_t count);
    Value evalCall(const IrExprCall& expr);
    Value evalCallValue(const IrExprCall& expr);
    void releaseTemporaries(size_t mark, const Value& result);
    std::optional<Value> callExtern(const std::string& name, const std::vector<Value>& args);

    // -- Tasks -------------------------------------------------------------------------------

    ExecState childState();
    std::shared_ptr<Job> startTask(ExecState child, std::function<Value()> body);
    Value awaitJob(const std::shared_ptr<Job>& job);
    bool takeTurn(Turn& turn);
    void endTurn(Turn& turn);
    void delayFor(int64_t milliseconds);
    void checkCancelled();
    Value invokeClosure(const Closure& closure, const std::vector<Value>& args = {});
    void releaseCaptures(ClosureLifetime& lifetime);

    // -- Text --------------------------------------------------------------------------------

    std::string formatTyped(const Value& value, const IrType& type);
    std::string formatValue(const Value& value);
    std::string formatMapValue(const ValueMap& value);
    std::string formatStructuredValue(const Value& value);
    std::string quoteValue(const std::string& value);
    std::string tupleTypeName(const std::string& internalName, const std::vector<std::string>& visiting = {});
    bool isTupleStruct(const std::string& name);
    std::string sourceTypeName(const IrType& type, const std::vector<std::string>& visiting);
    Value deepCopy(const Value& value);
    void write(const std::string& text, const std::string& line);
    int32_t slot(const Value& index, int32_t size);
    std::shared_ptr<Pointer> asPointer(const Value& value);

    bool isIntrinsic(const std::string& name, const std::string& local) {
        if (!symbolDenotes(name, local) || foreign.count(name)) return false;
        auto found = functions.find(name);
        return found == functions.end() || (found->second->isLibrary && Intrinsics::isRuntime(name));
    }

    const IrFunction* function(const std::string& name) {
        auto found = functions.find(name);
        return found == functions.end() ? nullptr : found->second;
    }

    const IrTopLevelStruct* structNamed(const std::string& name) {
        auto found = structs.find(name);
        return found == structs.end() ? nullptr : found->second;
    }

    void guard() {
        if (stackExhausted()) throw InterpError{Throwable::StackOverflow, std::nullopt, {}};
    }

    friend void* taskThread(void* context);
};

// -- The run -----------------------------------------------------------------------------------

ExecState Machine::resetFor() {
    output.clear();
    functions.clear();
    foreign.clear();
    structs.clear();
    variants.clear();
    rememberedValues.clear();
    retainedValues.clear();
    preservedValues.clear();
    reactiveInitLocks.clear();
    concurrent = false;
    ExecState mainState;
    auto global = std::make_shared<Scope>();
    global->add("__null", Value{});
    mainState.scopes.push_back(global);
    rootJob = std::make_shared<Job>();
    mainState.job = rootJob;
    return mainState;
}

void Machine::registerStructs(const IrProgram& program) {
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) structs[s->name] = s;
    }
    for (const IrVariantShape& shape : program.variants) variants[shape.name] = &shape;
}

void Machine::registerFunctions(const IrProgram& program) {
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) functions[f->function.name] = &f->function;
        if (const IrTopLevelExtern* e = as<IrTopLevelExtern>(item); e && e->foreign) foreign.insert(e->name);
    }
}

struct RunStart {
    std::function<void()> body;
    ExecState* state = nullptr;
    std::exception_ptr failure;
};

void* runThread(void* context) {
    auto* start = static_cast<RunStart*>(context);
    initStackGuard(RUN_STACK);
    currentState = start->state;
    try {
        start->body();
    } catch (...) {
        start->failure = std::current_exception();
    }
    currentState = nullptr;
    return nullptr;
}

/** Runs [body] on a new thread with [stackSize] bytes of stack and waits for it. */
void runOnThread(RunStart& start, size_t stackSize) {
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, stackSize);
    pthread_t thread;
    int created = pthread_create(&thread, &attributes, runThread, &start);
    pthread_attr_destroy(&attributes);
    if (created != 0) fail("cannot start a thread for the program");
    pthread_join(thread, nullptr);
}

void Machine::runMain(ExecState& mainState, const std::function<void()>& body) {
    RunStart start{body, &mainState, nullptr};
    runOnThread(start, RUN_STACK);
    finishRun(start.failure);
}

/** Waits for every task the run started; then fails as the run failed. */
void Machine::finishRun(std::exception_ptr failure) {
    if (failure) rootJob->cancelled = true;
    while (true) {
        std::shared_ptr<Job> next;
        {
            std::lock_guard<std::recursive_mutex> hold(sync);
            for (const std::shared_ptr<Job>& job : tasks) {
                if (!job->joined) {
                    next = job;
                    break;
                }
            }
        }
        if (!next) break;
        pthread_join(next->thread, nullptr);
        next->joined = true;
    }
    std::optional<InterpError> childFailure;
    {
        std::lock_guard<std::recursive_mutex> hold(sync);
        childFailure = rootFailure;
    }
    if (childFailure) throw *childFailure;
    if (failure) std::rethrow_exception(failure);
}

std::string Machine::interpret(const IrProgram& program) {
    ExecState mainState = resetFor();
    registerStructs(program);
    runMain(mainState, [&] { runProgramBody(program); });
    return trimEnd(output);
}

TestResult Machine::runTest(const IrProgram& program, const IrTopLevelTest& test) {
    ExecState mainState = resetFor();
    registerStructs(program);
    try {
        runMain(mainState, [&] {
            registerFunctions(program);
            for (const IrTopLevel& item : program.items) {
                if (const IrTopLevelGlobal* global = as<IrTopLevelGlobal>(item)) executeGlobal(global->stmt);
            }
            // The test inherits globals. Charge only allocations made during
            // this test, including those made by tasks before they join.
            if (config.checkLeaks) {
                std::lock_guard<std::recursive_mutex> hold(sync);
                liveBlocks.clear();
            }
            executeTest(test);
        });
    } catch (InterpError& e) {
        if (!e.isException()) throw;
        return TestResult{test.name, false, testChild + e.messageOrName()};
    } catch (CompileFailure& e) {
        if (e.kind == FailureKind::StackOverflow) throw;
        return TestResult{test.name, false, testChild + e.message};
    }
    if (!liveBlocks.empty()) {
        size_t slots = 0;
        for (const auto& entry : liveBlocks) slots += entry.second;
        return TestResult{test.name, false, "memory leak: " + std::to_string(liveBlocks.size()) +
                          (liveBlocks.size() == 1 ? " unreleased allocation, " : " unreleased allocations, ") +
                          std::to_string(slots) + (slots == 1 ? " slot" : " slots")};
    }
    return TestResult{test.name, true, std::nullopt};
}

void Machine::runProgramBody(const IrProgram& program) {
    std::vector<const IrTopLevelTest*> tests;
    registerFunctions(program);

    for (const IrTopLevel& item : program.items) {
        switch (item.kind()) {
            case IrTopLevelKind::Global: executeGlobal(cast<IrTopLevelGlobal>(item).stmt); break;
            case IrTopLevelKind::Test: tests.push_back(&cast<IrTopLevelTest>(item)); break;
            default: break;
        }
    }

    const IrFunction* main = function("main");
    if (!main) raiseState("No 'main' function found");
    std::vector<Value> mainArgs;
    if (!main->params.empty()) {
        std::vector<Value> items;
        for (const std::string& a : config.programArgs) items.push_back(stringValue(a));
        mainArgs.push_back(listValue(std::move(items)));
    }
    executeFunction(*main, mainArgs);

    for (const IrTopLevelTest* test : tests) executeTest(*test);
}

void Machine::executeGlobal(const IrStmt& stmt) {
    const std::string* name = nullptr;
    IrExpr init;
    if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(stmt)) {
        name = &v->name;
        init = v->initializer;
    } else if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(stmt)) {
        name = &f->name;
        init = f->initializer;
    } else if (const IrStmtLetDecl* l = as<IrStmtLetDecl>(stmt)) {
        name = &l->name;
        init = l->initializer;
    }
    if (!name || !startsWith(*name, "__tl_")) {
        executeStmt(stmt);
        return;
    }
    // A thread-local variable lives in each task's own state, initialized afresh per task.
    pushScope();
    executeStmt(stmt);
    const Variable* made = state().scopes.back()->find(*name);
    Value value = made ? made->place.value : Value{};
    popScope();
    state().threadLocals->add(*name, std::move(value));
    std::lock_guard<std::recursive_mutex> hold(sync);
    if (init) threadLocalInits.emplace_back(*name, init);
}

void Machine::executeTest(const IrTopLevelTest& test) {
    static const std::string name = "__test";
    executeFunction(Callable{name, noParams(), IrTypes::unit(), test.body, false}, {});
}

// -- Scopes ------------------------------------------------------------------------------------

Variable* Machine::findVar(const std::string& name, ScopeRef* holder) {
    ExecState& st = state();
    auto in = [&](const ScopeRef& scope) {
        Variable* found = scope->find(name);
        if (found && holder) *holder = scope;
        return found;
    };
    if (startsWith(name, "__tl_")) {
        if (Variable* local = in(st.threadLocals)) return local;
    }
    for (size_t i = st.scopes.size(); i-- > 0;) {
        if (Variable* found = in(st.scopes[i])) return found;
    }
    return nullptr;
}

void Machine::defineVar(const std::string& name, Value value) {
    Scope& scope = *state().scopes.back();
    if (Variable* existing = scope.find(name)) writePlace(existing->place, std::move(value));
    else scope.add(name, std::move(value));
}

void Machine::assignVar(const std::string& name, Value value) {
    Variable* variable = findVar(name);
    if (!variable) {
        state().scopes.back()->add(name, std::move(value));
        return;
    }
    Value copy;
    const Value& held = concurrent ? (copy = readPlace(variable->place)) : variable->place.value;
    switch (held.kind()) {
        case ValueKind::RefCell: {
            RefCell& cell = *held.asRefCell();
            writePlace(cell.place(), std::move(value));
            cell.written = true;
            break;
        }
        case ValueKind::Reactive: {
            CellRef cell = held.asReactive()->cell;
            std::vector<std::shared_ptr<RuntimeEffect>> effects;
            {
                std::lock_guard<std::recursive_mutex> hold(sync);
                cell->value = std::move(value);
                cell->version++;
                effects = cell->effects;
            }
            for (const auto& effect : effects) runReactiveEffect(effect);
            break;
        }
        default: writePlace(variable->place, std::move(value)); break;
    }
}

std::vector<std::pair<std::string, Value>> Machine::snapshotLocals() {
    std::vector<std::pair<std::string, Value>> snapshot;
    for (const ScopeRef& scope : state().scopes) {
        for (Variable* variable = scope->first(); variable; variable = variable->following()) {
            std::string name(variable->name);
            if (startsWith(name, "__")) continue;
            Value value = readPlace(variable->place);
            bool replaced = false;
            for (auto& entry : snapshot) {
                if (entry.first == name) {
                    entry.second = value;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) snapshot.emplace_back(name, value);
        }
    }
    return snapshot;
}

Value Machine::lookupVar(const std::string& name) {
    Variable* found = findVar(name);
    if (!found) return Value{};
    ExecState& st = state();
    Value value = readPlace(found->place);
    switch (value.kind()) {
        case ValueKind::RefCell: return readPlace(value.asRefCell()->place());
        case ValueKind::Reactive: {
            const CellRef& cell = value.asReactive()->cell;
            if (st.lazyDependencyCollector) addCell(*st.lazyDependencyCollector, cell);
            if (st.effectDependencyCollector) addCell(*st.effectDependencyCollector, cell);
            std::lock_guard<std::recursive_mutex> hold(sync);
            return cell->value;
        }
        case ValueKind::Lazy: {
            // The first task to read it works it out; the others wait for that.
            LazyBinding& lazy = *value.asLazy();
            if (!takeTurn(lazy.turn)) raiseState("cyclic lazy initialization of '" + name + "'");
            bool stale = false;
            for (const auto& [cell, version] : lazy.dependencies) {
                std::lock_guard<std::recursive_mutex> hold(sync);
                if (cell->version != version) {
                    stale = true;
                    break;
                }
            }
            if (!lazy.initialized || stale) {
                std::vector<CellRef>* parentCollector = st.lazyDependencyCollector;
                std::vector<CellRef> dependencies;
                st.lazyDependencyCollector = &dependencies;
                // A closure that reads it may have variables of the same names.
                std::vector<ScopeRef> reading = std::move(st.scopes);
                st.scopes.clear();
                for (const std::weak_ptr<Scope>& scope : lazy.scopes) st.scopes.push_back(scope.lock());
                try {
                    UsingCode active(lazy.code);
                    lazy.value = evalExpr(lazy.initializer);
                    std::vector<std::pair<CellRef, int64_t>> versions;
                    for (const CellRef& cell : dependencies) {
                        std::lock_guard<std::recursive_mutex> hold(sync);
                        versions.emplace_back(cell, cell->version);
                    }
                    lazy.dependencies = std::move(versions);
                    lazy.initialized = true;
                } catch (...) {
                    st.scopes = std::move(reading);
                    st.lazyDependencyCollector = parentCollector;
                    endTurn(lazy.turn);
                    throw;
                }
                st.scopes = std::move(reading);
                st.lazyDependencyCollector = parentCollector;
            }
            if (st.lazyDependencyCollector) {
                for (const auto& dependency : lazy.dependencies) addCell(*st.lazyDependencyCollector, dependency.first);
            }
            Value result = lazy.value;
            endTurn(lazy.turn);
            return result;
        }
        default: return value;
    }
}

Value Machine::rawBinding(const std::string& name) {
    Variable* found = findVar(name);
    return found ? readPlace(found->place) : Value{};
}

Machine::ExchangeLocation Machine::exchangeLocation(const IrExpr& place) {
    switch (place.kind()) {
        case IrExprKind::Var: {
            const std::string& name = cast<IrExprVar>(place).name;
            ScopeRef scope;
            Variable* variable = findVar(name, &scope);
            if (!variable) raiseState("undefined exchange location '" + name + "'");
            Value value = readPlace(variable->place);
            if (value.kind() == ValueKind::Reactive || value.kind() == ValueKind::Lazy) {
                raiseState("exchange of reactive/lazy storage is not supported");
            }
            if (value.kind() == ValueKind::RefCell) {
                std::shared_ptr<RefCell> cell = value.asRefCell();
                return ExchangeLocation{&cell->place(), std::string("value"), [this, cell] { return readPlace(cell->place()); },
                                        [this, cell](Value v) {
                                            writePlace(cell->place(), std::move(v));
                                            cell->written = true;
                                        }};
            }
            return ExchangeLocation{&variable->place, std::string("value"), [this, scope, variable] { return readPlace(variable->place); },
                                    [this, scope, variable](Value v) { writePlace(variable->place, std::move(v)); }};
        }
        case IrExprKind::Member: {
            const IrExprMember& member = cast<IrExprMember>(place);
            Value target = evalExpr(member.target);
            if (target.kind() != ValueKind::Map) raiseState("exchange field requires pack storage");
            std::shared_ptr<ValueMap> owner = target.asMap();
            if (!owner->containsString(member.name)) raiseState("unknown exchange field '" + member.name + "'");
            std::string name = member.name;
            return ExchangeLocation{owner.get(), name, [owner, name] { return owner->getString(name); },
                                    [owner, name](Value v) { owner->putString(name, std::move(v)); }};
        }
        case IrExprKind::Index: {
            const IrExprIndex& index = cast<IrExprIndex>(place);
            Value target = evalExpr(index.target);
            if (target.kind() != ValueKind::List) raiseState("exchange index requires array storage");
            std::shared_ptr<ValueList> owner = target.asList();
            int64_t at = expectLong(evalExpr(index.index));
            if (!(at >= 0 && at < (int64_t)owner->size())) {
                raiseState("exchange array index " + str((long long)at) + " out of bounds for size " + str(owner->size()));
            }
            return ExchangeLocation{owner.get(), at, [owner, at] { return owner->get((int32_t)at); },
                                    [owner, at](Value v) { owner->set((int32_t)at, std::move(v)); }};
        }
        default: raiseState("unsupported exchange location");
    }
}

// -- Execution ---------------------------------------------------------------------------------

Value Machine::callLending(const IrFunction& func, const std::vector<Value>& args, const std::vector<IrExpr>& places,
                           const std::vector<LentElement>& elements) {
    return callLending(func.refParams, func.exclusiveParams, args, places, elements,
                       [&](const std::vector<Value>& given) { return executeFunction(func, given); });
}

Value Machine::callLending(const Closure& closure, const std::vector<Value>& args, const std::vector<IrExpr>& places,
                           const std::vector<LentElement>& elements) {
    if (!closure.places) return invokeClosure(closure, args);
    return callLending(*closure.places, *closure.places, args, places, elements,
                       [&](const std::vector<Value>& given) { return invokeClosure(closure, given); });
}

/** The variable [place] names, as a borrowed parameter's cell; none for any other place, and for a reactive or lazy one. */
std::shared_ptr<RefCell> Machine::lentVariable(const IrExpr& place) {
    const IrExprVar* var = as<IrExprVar>(place);
    if (const IrExprCall* kept = as<IrExprCall>(place); kept && kept->name == "__held") var = as<IrExprVar>(kept->args[0]);
    if (!var) return nullptr;
    ScopeRef scope;
    Variable* variable = findVar(var->name, &scope);
    if (!variable) return nullptr;
    Value value = readPlace(variable->place);
    if (value.kind() == ValueKind::RefCell) return value.asRefCell();
    if (value.kind() == ValueKind::Reactive || value.kind() == ValueKind::Lazy) return nullptr;
    auto cell = std::make_shared<RefCell>();
    cell->variable = variable;
    cell->scope = std::move(scope);
    return cell;
}

/**
 * Has [run] make a call with [args], read from [places]: a [borrowed] parameter
 * is the variable it was lent. Lent anything else, it arrives in a cell, and
 * what the call wrote there goes back to the place it was lent from, a field or
 * an element only where the parameter is [written] - also when the call fails,
 * since the writes before that happened.
 */
Value Machine::callLending(const OrderedSet<int32_t>& borrowed, const OrderedSet<int32_t>& written, const std::vector<Value>& args,
                           const std::vector<IrExpr>& places, const std::vector<LentElement>& elements,
                           const std::function<Value(const std::vector<Value>&)>& run) {
    if (borrowed.empty()) return run(args);
    std::vector<std::pair<int32_t, std::shared_ptr<RefCell>>> cells;
    std::vector<Value> given = args;
    for (int32_t i : borrowed) {
        if (i < 0 || (size_t)i >= given.size()) continue;
        if (std::shared_ptr<RefCell> variable = (size_t)i < places.size() ? lentVariable(places[(size_t)i]) : nullptr) {
            given[(size_t)i] = refCellValue(variable);
            continue;
        }
        auto cell = std::make_shared<RefCell>();
        cell->own.value = given[(size_t)i];
        cells.emplace_back(i, cell);
        given[(size_t)i] = refCellValue(cell);
    }
    auto returnPlaces = [&] {
        for (const auto& [i, cell] : cells) {
            if (!cell->written) continue;
            Value left = readPlace(cell->own);
            IrExpr place = (size_t)i < places.size() ? places[(size_t)i] : IrExpr{};
            const LentElement* known = nullptr;
            for (const LentElement& element : elements) {
                if (element.argument == i) known = &element;
            }
            if (known) {
                if (written.contains(i) && known->at < known->list->size()) known->list->set(known->at, left);
            } else if (const IrExprVar* var = as<IrExprVar>(place)) {
                assignVar(var->name, left);
            } else if (const IrExprCall* kept = as<IrExprCall>(place); kept && kept->name == "__held") {
                assignVar(cast<IrExprVar>(kept->args[0]).name, left);
            } else if (written.contains(i)) {
                storeLent(place, left);
            }
        }
    };
    Value result;
    try {
        result = run(given);
    } catch (...) {
        returnPlaces();
        throw;
    }
    returnPlaces();
    return result;
}

namespace {

/** Whether reading [expr] again answers the same and does nothing else. */
bool readsOnly(const IrExpr& expr) {
    switch (expr.kind()) {
        case IrExprKind::Var:
        case IrExprKind::IntLiteral:
        case IrExprKind::StringLiteral:
        case IrExprKind::EnumLiteral:
            return true;
        case IrExprKind::Member: return readsOnly(cast<IrExprMember>(expr).target);
        case IrExprKind::Index: return readsOnly(cast<IrExprIndex>(expr).target) && readsOnly(cast<IrExprIndex>(expr).index);
        case IrExprKind::Binary: return readsOnly(cast<IrExprBinary>(expr).left) && readsOnly(cast<IrExprBinary>(expr).right);
        case IrExprKind::NumCast: return readsOnly(cast<IrExprNumCast>(expr).value);
        default: return false;
    }
}

}  // namespace

/** The array element [arg] names, when working out which does something, so that it is done once; none for any other. */
std::optional<Machine::LentElement> Machine::lentElement(const IrExpr& arg, int32_t argument) {
    const IrExprIndex* index = as<IrExprIndex>(arg);
    if (!index || !irIs<IrTypeArray>(typeOf(index->target)) || readsOnly(arg)) return std::nullopt;
    Value owner = evalExpr(index->target);
    if (owner.kind() != ValueKind::List) raiseState("cannot index " + valueText(owner));
    std::shared_ptr<ValueList> list = owner.asList();
    int32_t at = slot(evalExpr(index->index), list->size());
    return LentElement{argument, list, at};
}

/** Puts [value] in the field or element [place] names. */
void Machine::storeLent(const IrExpr& place, const Value& value) {
    if (const IrExprMember* member = as<IrExprMember>(place)) {
        Value owner = evalExpr(member->target);
        if (owner.kind() == ValueKind::Pointer) owner = owner.asPointer()->value();
        if (owner.kind() != ValueKind::Map) return;
        ValueMap& map = *owner.asMap();
        map.putString(unionSlotKey(map).value_or(member->name), value);
    } else if (const IrExprIndex* index = as<IrExprIndex>(place)) {
        Value owner = evalExpr(index->target);
        if (owner.kind() != ValueKind::List) return;
        std::shared_ptr<ValueList> list = owner.asList();
        list->set(slot(evalExpr(index->index), list->size()), value);
    }
}

/** Runs the deferred [block] where it was reached. */
void Machine::runDeferred(const DeferredBlock& block) {
    ExecState& st = state();
    std::vector<ScopeRef> activeScopes = std::move(st.scopes);
    st.scopes = block.scopes;
    UsingCode active(block.code);
    try {
        executeBody(*block.body);
    } catch (...) {
        st.scopes = std::move(activeScopes);
        throw;
    }
    st.scopes = std::move(activeScopes);
}

/** Lets go of the locals of the blocks a caught failure left, those declared since there were [reached] deferred blocks. */
void Machine::letGoSince(size_t reached) {
    std::vector<DeferredBlock>& stack = state().deferStack;
    std::vector<DeferredBlock> left;
    for (size_t i = stack.size(); i-- > reached;) {
        if (!stack[i].ended) continue;
        left.push_back(stack[i]);
        stack.erase(stack.begin() + (std::ptrdiff_t)i);
    }
    for (const DeferredBlock& block : left) runDeferred(block);
}

Value Machine::executeFunction(const Callable& func, const std::vector<Value>& args) {
    guard();
    pushScope();
    try {
        for (size_t i = 0; i < func.params.size(); i++) defineVar(func.params[i].first, arg(args, i));

        ExecState& st = state();
        if (func.isReactive) st.reactiveOwners.push_back(func.name);
        if (func.isReactive) st.activeReactiveEffects.emplace_back();
        std::vector<DeferredBlock> savedDefers = std::move(st.deferStack);
        st.deferStack.clear();
        Value retValue;
        bool failed = false;
        std::optional<InterpError> toRethrow;
        bool suppressed = false;
        std::exception_ptr pending;
        try {
            Signal result = executeBody(func.body);
            if (result.kind == SignalKind::Return) retValue = result.value;
        } catch (InterpError& e) {
            if (e.kind == Throwable::Thrown) {
                // The function exited by `throw` or `fail`: its fail-defers run.
                failed = true;
                toRethrow = e;
            } else {
                pending = std::current_exception();
            }
        } catch (...) {
            pending = std::current_exception();
        }
        std::exception_ptr inner;
        try {
            // Deferred blocks run last-in first-out; `fail defer` blocks only when the function failed.
            size_t count = st.deferStack.size();
            for (size_t i = count; i-- > 0;) {
                DeferredBlock d = st.deferStack[i];
                if (d.onFail && !failed) continue;
                runDeferred(d);
                if (d.suppress) suppressed = true;
            }
        } catch (...) {
            inner = std::current_exception();
        }
        st.deferStack = std::move(savedDefers);
        if (func.isReactive) {
            std::vector<std::shared_ptr<RuntimeEffect>> effects = std::move(st.activeReactiveEffects.back());
            st.activeReactiveEffects.pop_back();
            for (const auto& effect : effects) {
                bool taken = takeTurn(effect->turn);
                unsubscribe(effect);
                if (taken) endTurn(effect->turn);
            }
            st.reactiveOwners.pop_back();
        }
        if (inner) std::rethrow_exception(inner);
        if (pending) std::rethrow_exception(pending);
        if (toRethrow && !suppressed) {
            if (!func.isFailable) toRethrow->message = toRethrow->messageOrName(), toRethrow->kind = Throwable::Panic;
            throw *toRethrow;
        }
        Value result;
        if (isType(func.returnType, IrTypes::unit())) {
            result = unitValue();
        } else if (isType(func.returnType, IrTypes::nothing())) {
            raiseState("Nothing-returning function '" + func.name + "' returned normally");
        } else {
            result = retValue;
        }
        popScope();
        return result;
    } catch (...) {
        popScope();
        throw;
    }
}

Signal Machine::executeBody(const std::vector<IrStmt>& body) {
    for (const IrStmt& stmt : body) {
        Signal result = executeStmt(stmt);
        if (result.isControl()) return result;
    }
    return Signal{};
}

/**
 * What a loop does with its body's signal: [stop] when a `break` aimed at
 * it ends it; a signal for an outer construct is handed back to propagate.
 */
Signal Machine::loopSignal(Signal result, const std::optional<std::string>& label, bool& stop) {
    // Even an empty tight loop must be interruptible. Unwind through the
    // normal function exit so deferred cleanup runs before the next machine.
    if (config.reload && (config.reload->stopping || rootJob->cancelled)) checkCancelled();
    stop = false;
    switch (result.kind) {
        case SignalKind::Return: return result;
        case SignalKind::Break:
            if (!result.label || result.label == label) {
                stop = true;
                return Signal{};
            }
            return result;
        case SignalKind::Continue:
            if (result.label && result.label != label) return result;
            return Signal{};
        case SignalKind::None: return Signal{};
    }
    return Signal{};
}

Signal Machine::executeStmt(const IrStmt& stmt) {
    guard();
    switch (stmt.kind()) {
        case IrStmtKind::VarDecl: {
            const IrStmtVarDecl& s = cast<IrStmtVarDecl>(stmt);
            executeDeclaration(s.name, s.type, s.initializer, s.reactiveLifetime, s.lazy);
            break;
        }
        case IrStmtKind::FinDecl: {
            const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
            executeDeclaration(s.name, s.type, s.initializer, s.reactiveLifetime, s.lazy);
            break;
        }
        case IrStmtKind::LetDecl: {
            const IrStmtLetDecl& s = cast<IrStmtLetDecl>(stmt);
            executeDeclaration(s.name, s.type, s.initializer, s.reactiveLifetime, s.lazy);
            break;
        }
        case IrStmtKind::Assignment: {
            const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
            Value value = evalExpr(s.value);
            assignVar(s.name, std::move(value));
            break;
        }
        case IrStmtKind::Return: {
            const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
            Signal signal{SignalKind::Return, {}, std::nullopt};
            if (s.value) signal.value = evalExpr(s.value);
            return signal;
        }
        case IrStmtKind::ExprStmt: {
            const IrExpr& expr = cast<IrStmtExprStmt>(stmt).expr;
            const auto* call = as<IrExprCall>(expr);
            const auto* place = call && call->name == "__take" && call->args.size() == 1 ? as<IrExprIndex>(call->args[0]) : nullptr;
            const auto* array = place ? irAs<IrTypeArray>(typeOf(place->target)) : nullptr;
            // A standalone take empties the slot without transferring its owner.
            Value value = evalExpr(expr);
            if (array && !array->lent) destroyOwned(value);
            break;
        }
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            bool cond = expectBool(evalExpr(s.condition));
            const std::vector<IrStmt>* branch = cond ? &s.thenBranch : (s.elseBranch ? &*s.elseBranch : nullptr);
            if (branch) {
                Signal result = executeBody(*branch);
                if (result.isControl()) return result;
            }
            break;
        }
        case IrStmtKind::Scope: {
            pushScope();
            Signal result;
            try {
                const auto& scope = cast<IrStmtScope>(stmt);
                if (scope.label) testChild = "failed child: " + *scope.label + "\n";
                result = executeBody(scope.body);
                if (scope.label) testChild.clear();
            } catch (...) {
                popScope();
                throw;
            }
            popScope();
            if (result.isControl()) return result;
            break;
        }
        case IrStmtKind::While: {
            const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
            while (expectBool(evalExpr(s.condition))) {
                pushScope();
                Signal result;
                try {
                    result = executeBody(s.body);
                } catch (...) {
                    popScope();
                    throw;
                }
                popScope();
                bool stop = false;
                Signal out = loopSignal(std::move(result), s.label, stop);
                if (out.isControl()) return out;
                if (stop) break;
            }
            break;
        }
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            int64_t start = expectLong(evalExpr(s.start));
            int64_t end = expectLong(evalExpr(s.end));
            int64_t step = s.step ? expectLong(evalExpr(s.step)) : 1;
            if (!(step > 0)) raiseState("range step must be positive");
            // Int bounds are widened to Long before subtracting, so even an empty
            // range at Int.MIN_VALUE cannot wrap into a valid row.
            int64_t i = s.descending ? (int64_t)((uint64_t)start - 1) : start;
            int64_t ordinal = 0;
            while (s.descending ? i >= end : (s.inclusive ? i <= end : i < end)) {
                pushScope();
                defineVar(s.counter, longValue(i));
                if (s.indexName) defineVar(*s.indexName, longValue(ordinal));
                Signal result;
                try {
                    result = executeBody(s.body);
                } catch (...) {
                    popScope();
                    throw;
                }
                popScope();
                bool stop = false;
                Signal out = loopSignal(std::move(result), s.label, stop);
                if (out.isControl()) return out;
                if (stop) break;
                ordinal++;
                i = s.descending ? (int64_t)((uint64_t)i - (uint64_t)step) : (int64_t)((uint64_t)i + (uint64_t)step);
            }
            break;
        }
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
            Value iterable = evalExpr(s.iterable);
            if (iterable.kind() != ValueKind::List) raiseState("cannot iterate over " + valueText(iterable));
            std::shared_ptr<ValueList> list = iterable.asList();
            // The list's iterator: it fails once the list changes size under it.
            int64_t expected = list->modCount;
            int32_t cursor = 0;
            int64_t ordinal = 0;
            while (cursor != list->size()) {
                if (list->modCount != expected) raise(Throwable::ConcurrentModification, "an array changed its size inside the 'for' that walks it");
                if (cursor >= list->size()) raise(Throwable::NoSuchElement, "");
                Value item = list->items[(size_t)cursor];
                cursor++;
                pushScope();
                defineVar(s.elem, std::move(item));
                if (s.indexName) defineVar(*s.indexName, longValue(ordinal));
                Signal result;
                try {
                    result = executeBody(s.body);
                } catch (...) {
                    popScope();
                    throw;
                }
                popScope();
                bool stop = false;
                Signal out = loopSignal(std::move(result), s.label, stop);
                if (out.isControl()) return out;
                if (stop) break;
                ordinal++;
            }
            break;
        }
        case IrStmtKind::Loop: {
            const IrStmtLoop& s = cast<IrStmtLoop>(stmt);
            while (true) {
                pushScope();
                Signal result;
                try {
                    result = executeBody(s.body);
                } catch (...) {
                    popScope();
                    throw;
                }
                popScope();
                bool stop = false;
                Signal out = loopSignal(std::move(result), s.label, stop);
                if (out.isControl()) return out;
                if (stop) break;
            }
            break;
        }
        case IrStmtKind::Break: return Signal{SignalKind::Break, {}, cast<IrStmtBreak>(stmt).label};
        case IrStmtKind::Continue: return Signal{SignalKind::Continue, {}, cast<IrStmtContinue>(stmt).label};
        case IrStmtKind::Defer: {
            const IrStmtDefer& s = cast<IrStmtDefer>(stmt);
            state().deferStack.push_back(DeferredBlock{&s.body, s.onFail, s.suppress, s.ended, state().scopes, state().code});
            break;
        }
        case IrStmtKind::Effect: registerReactiveEffect(cast<IrStmtEffect>(stmt)); break;
        case IrStmtKind::Yield:
            // No flow channel or eager accumulator is ever open here, so the value goes nowhere.
            evalExpr(cast<IrStmtYield>(stmt).value);
            break;
        case IrStmtKind::Exchange: {
            const IrStmtExchange& s = cast<IrStmtExchange>(stmt);
            ExchangeLocation left = exchangeLocation(s.left);
            ExchangeLocation right = exchangeLocation(s.right);
            if (left.owner != right.owner || left.key != right.key) {
                Value a = left.read();
                Value b = right.read();
                left.write(std::move(b));
                right.write(std::move(a));
            }
            break;
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
            Value target = evalExpr(s.target);
            Value key = evalExpr(s.index);
            Value value = evalExpr(s.value);
            switch (target.kind()) {
                case ValueKind::Map: {
                    // A pack instance assigns through its `oper[]=` (`Type_indexSet`).
                    std::optional<std::string> structType = target.asMap()->typeName();
                    const IrFunction* setFn = structType ? function(*structType + "_indexSet") : nullptr;
                    if (setFn) {
                        executeFunction(*setFn, {target, key, value});
                    } else {
                        target.asMap()->put(key, std::move(value));
                    }
                    break;
                }
                case ValueKind::List: {
                    const std::shared_ptr<ValueList>& list = target.asList();
                    int32_t index = slot(key, list->size());
                    Value previous = list->get(index);
                    list->set(index, std::move(value));
                    if (!list->owned) destroyOwned(previous);
                    break;
                }
                case ValueKind::Pointer: {
                    const Pointer& pointer = *target.asPointer();
                    pointer.buffer->set(pointer.index + (int32_t)expectLong(key), std::move(value));
                    break;
                }
                default: raiseState("Cannot index-assign to " + valueText(target));
            }
            break;
        }
        case IrStmtKind::MemberAssign: {
            const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
            // Assigning through a pointer writes through it (`p.v = x` is `(*p).v = x`).
            Value target = evalExpr(s.target);
            if (target.kind() == ValueKind::Pointer) target = target.asPointer()->value();
            std::shared_ptr<ValueMap> map = expectMap(target);
            std::string key = unionSlotKey(*map).value_or(s.name);
            Value value = evalExpr(s.value);
            map->putString(key, std::move(value));
            break;
        }
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            Value scrut = evalExpr(s.scrutinee);
            bool matched = false;
            for (const IrWhenBranch& b : s.branches) {
                bool hit = false;
                for (const IrExpr& p : b.patterns) {
                    if (const IrExprSlotPattern* slotPattern = as<IrExprSlotPattern>(p)) {
                        if (scrut.kind() == ValueKind::Map) {
                            const ValueMap& scrutMap = *scrut.asMap();
                            const Value* tag = scrutMap.findString("__tag");
                            if (tag && tag->kind() == ValueKind::String && tag->asString() == slotPattern->variantName) {
                                for (size_t i = 0; i < slotPattern->bindings.size(); i++) {
                                    defineVar(slotPattern->bindings[i], scrutMap.getString("__" + str((long long)i)));
                                }
                                hit = true;
                                break;
                            }
                        }
                    } else if (const IrExprCall* call = as<IrExprCall>(p); call && call->name == "__isCheck") {
                        // An `is Type` pattern: a type test on the scrutinee.
                        Value test = evalExpr(p);
                        if (test.kind() == ValueKind::Bool && test.asBool()) {
                            hit = true;
                            break;
                        }
                    } else if (valueEquals(evalExpr(p), scrut)) {
                        hit = true;
                        break;
                    }
                }
                if (hit) {
                    matched = true;
                    pushScope();
                    Signal result = executeBody(b.body);
                    popScope();
                    if (result.isControl()) return result;
                    break;
                }
            }
            if (!matched && s.elseBranch) {
                pushScope();
                Signal result = executeBody(*s.elseBranch);
                popScope();
                if (result.isControl()) return result;
            }
            break;
        }
        case IrStmtKind::Throw: raiseThrown(evalExpr(cast<IrStmtThrow>(stmt).value));
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            size_t reached = state().deferStack.size();
            pushScope();
            std::optional<InterpError> thrown;
            Signal signal;
            try {
                Signal result = executeBody(s.body);
                if (result.isControl()) signal = std::move(result);
            } catch (InterpError& e) {
                if (e.kind != Throwable::Thrown) throw;
                thrown = e;
            }
            popScope();
            if (signal.isControl()) return signal;
            if (thrown && s.catchBody) {
                letGoSince(reached);
                pushScope();
                if (s.catchName) defineVar(*s.catchName, thrown->value);
                Signal result = executeBody(*s.catchBody);
                popScope();
                if (result.isControl()) return result;
            } else if (thrown) {
                throw *thrown;
            }
            break;
        }
        case IrStmtKind::Assert: {
            const IrStmtAssert& s = cast<IrStmtAssert>(stmt);
            bool cond = expectBool(evalExpr(s.condition));
            if (!cond) {
                std::string msg = formatValue(evalExpr(s.message));
                raiseState("Assertion failed: " + msg);
            }
            break;
        }
        case IrStmtKind::Trace: {
            const IrStmtTrace& s = cast<IrStmtTrace>(stmt);
            std::string level = uppercase(formatValue(evalExpr(s.level)));
            std::string msg = formatValue(evalExpr(s.message));
            std::string line = "[" + level + "] " + msg;
            if (s.toStderr) std::fprintf(stderr, "%s\n", line.c_str());
            else write(line + "\n", line);
            break;
        }
        case IrStmtKind::None: break;
    }
    return Signal{};
}

void Machine::executeDeclaration(const std::string& name, const IrType& type, const IrExpr& initializer,
                                 const std::optional<ReactiveLifetime>& lifetime, bool lazy) {
    if (!lifetime) {
        if (lazy) {
            auto binding = std::make_shared<LazyBinding>();
            binding->code = state().code;
            binding->type = type;
            binding->initializer = initializer;
            binding->scopes.assign(state().scopes.begin(), state().scopes.end());
            defineVar(name, lazyValue(binding));
        } else {
            defineVar(name, evalExpr(initializer));
        }
        return;
    }

    ExecState& st = state();
    if (st.reactiveOwners.empty()) raiseState("reactive binding '" + name + "' executed outside a react owner");
    ReactiveSlotKey key{st.reactiveOwners.back(), name};
    std::map<ReactiveSlotKey, CellRef>* store = nullptr;
    switch (*lifetime) {
        case ReactiveLifetime::REMEMBER: store = &rememberedValues; break;
        case ReactiveLifetime::RETAIN: store = &retainedValues; break;
        case ReactiveLifetime::PRESERVE: store = &preservedValues; break;
    }
    auto lookup = [&]() -> CellRef {
        std::lock_guard<std::recursive_mutex> hold(sync);
        auto found = store->find(key);
        return found == store->end() ? nullptr : found->second;
    };
    CellRef cell = lookup();
    if (!cell) {
        std::shared_ptr<std::mutex> initLock;
        {
            std::lock_guard<std::recursive_mutex> hold(sync);
            std::shared_ptr<std::mutex>& existing = reactiveInitLocks[key];
            if (!existing) existing = std::make_shared<std::mutex>();
            initLock = existing;
        }
        std::unique_lock<std::mutex> holdInit(*initLock);
        cell = lookup();
        if (!cell) {
            Value initial = evalExpr(initializer);
            auto created = std::make_shared<ReactiveCell>();
            created->value = std::move(initial);
            {
                std::lock_guard<std::recursive_mutex> hold(sync);
                (*store)[key] = created;
            }
            cell = created;
        }
    }
    auto binding = std::make_shared<ReactiveBinding>();
    binding->cell = cell;
    defineVar(name, reactiveValue(binding));
}

void Machine::registerReactiveEffect(const IrStmtEffect& stmt) {
    ExecState& st = state();
    if (st.activeReactiveEffects.empty()) {
        raiseState("effect #" + str(stmt.id) + " executed outside a react owner");
    }
    auto effect = std::make_shared<RuntimeEffect>();
    effect->id = stmt.id;
    effect->code = state().code;
    effect->body = &stmt.body;
    effect->automatic = stmt.automatic;
    effect->explicitDependencies = &stmt.dependencies;
    effect->condition = stmt.condition;
    st.activeReactiveEffects.back().push_back(effect);
    runReactiveEffect(effect);
}

void Machine::runReactiveEffect(const std::shared_ptr<RuntimeEffect>& effect) {
    runReactiveEffect(effect, effect->automatic);
}

void Machine::runReactiveEffect(const std::shared_ptr<RuntimeEffect>& effect, bool collectDependencies) {
    UsingCode active(effect->code);
    if (!takeTurn(effect->turn)) raiseState("reactive cycle detected in effect #" + str(effect->id));
    ExecState& st = state();
    std::vector<CellRef>* previousCollector = st.effectDependencyCollector;
    std::vector<CellRef> observed;
    unsubscribe(effect);
    st.effectDependencyCollector = collectDependencies ? &observed : nullptr;
    auto finish = [&] {
        st.effectDependencyCollector = previousCollector;
        if (collectDependencies) {
            for (const CellRef& cell : observed) addCell(effect->dependencies, cell);
        }
        subscribe(effect);
        endTurn(effect->turn);
    };
    try {
        if (!collectDependencies) bindExplicitDependencies(*effect);

        // A conditional effect acts on the transition: it runs when the condition
        // becomes true and stays quiet while it remains true.
        bool fire = true;
        if (effect->condition) {
            if (state().reactiveOwners.empty()) {
                raiseState("conditional effect #" + str(effect->id) + " ran outside a react owner");
            }
            ReactiveSlotKey edgeKey{state().reactiveOwners.back(), "effect#" + str(effect->id)};
            Value now = evalExpr(effect->condition);
            bool nowTrue = now.kind() == ValueKind::Bool && now.asBool();
            bool wasTrue = false;
            {
                std::lock_guard<std::recursive_mutex> hold(sync);
                auto found = effectConditionEdges.find(edgeKey);
                if (found != effectConditionEdges.end()) wasTrue = found->second;
            }
            {
                std::lock_guard<std::recursive_mutex> hold(sync);
                effectConditionEdges[edgeKey] = nowTrue;
            }
            fire = nowTrue && !wasTrue;
        }

        if (fire) {
            pushScope();
            Signal signal;
            try {
                signal = executeBody(*effect->body);
            } catch (...) {
                popScope();
                throw;
            }
            popScope();
            if (signal.isControl()) raiseState("effect #" + str(effect->id) + " cannot return, break, or continue");
        }
    } catch (...) {
        finish();
        throw;
    }
    finish();
}

void Machine::bindExplicitDependencies(RuntimeEffect& effect) {
    for (const std::string& name : *effect.explicitDependencies) {
        Value binding = rawBinding(name);
        if (binding.kind() == ValueKind::Reactive) {
            addCell(effect.dependencies, binding.asReactive()->cell);
        } else if (binding.kind() == ValueKind::Lazy) {
            // Reading it initializes it or refreshes its derived dependency set, which is what the collector is given.
            ExecState& st = state();
            std::vector<CellRef>* previousCollector = st.lazyDependencyCollector;
            st.lazyDependencyCollector = &effect.dependencies;
            try {
                lookupVar(name);
            } catch (...) {
                st.lazyDependencyCollector = previousCollector;
                throw;
            }
            st.lazyDependencyCollector = previousCollector;
        }
    }
}

void Machine::subscribe(const std::shared_ptr<RuntimeEffect>& effect) {
    for (const CellRef& cell : effect->dependencies) {
        std::lock_guard<std::recursive_mutex> hold(sync);
        bool present = false;
        for (const auto& existing : cell->effects) present = present || existing == effect;
        if (!present) cell->effects.push_back(effect);
    }
}

void Machine::unsubscribe(const std::shared_ptr<RuntimeEffect>& effect) {
    for (const CellRef& cell : effect->dependencies) {
        std::lock_guard<std::recursive_mutex> hold(sync);
        for (size_t i = 0; i < cell->effects.size(); i++) {
            if (cell->effects[i] == effect) {
                cell->effects.erase(cell->effects.begin() + (std::ptrdiff_t)i);
                break;
            }
        }
    }
    effect->dependencies.clear();
}

/**
 * The key a union member reads and writes: a union's members share one
 * storage slot. Values rather than bytes are held here, so reading a member
 * other than the one last written yields that value, not its bits.
 */
std::optional<std::string> Machine::unionSlotKey(const ValueMap& receiver) {
    std::optional<std::string> typeName = receiver.typeName();
    if (!typeName) return std::nullopt;
    const IrTopLevelStruct* s = structNamed(*typeName);
    if (s && s->isUnion) return std::string(UNION_SLOT);
    return std::nullopt;
}

/**
 * `Hash`'s value for a built-in type, as LLVM and Wasm compute it: an
 * integer, char or bool is its value, a float its bit pattern, and a string
 * the 64-bit FNV-1a of its UTF-8 bytes.
 */
int64_t Machine::primitiveHash(const Value& value) {
    switch (value.kind()) {
        case ValueKind::Null: return 0;
        case ValueKind::Long: return value.asLong();
        case ValueKind::Bool: return value.asBool() ? 1 : 0;
        case ValueKind::String: {
            uint64_t h = FNV_OFFSET;
            for (unsigned char b : utf8BytesReplacingLoneSurrogates(value.asString())) h = (h ^ (uint64_t)b) * FNV_PRIME;
            return (int64_t)h;
        }
        case ValueKind::Double: return (int64_t)doubleBits(value.asDouble());
        case ValueKind::Float: return (int64_t)(uint64_t)floatBits(value.asFloat());
        case ValueKind::Char: return value.asChar();
        default: return valueHash(value);
    }
}

/** Whether literal digits [text] of [type] are a 64-bit value: a `ULong` up to 2^64 - 1. */
bool Machine::fitsSixtyFourBits(const std::string& text, const IrType& type) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    if (!integer) return false;
    if (integer->bits > 64) return false;
    std::string digits = replaceAll(text, "_", "");
    return integer->isSigned ? toLongOrNull(digits, 10).has_value() : toULongOrNull(digits, 10).has_value();
}

// -- Expressions -------------------------------------------------------------------------------

bool isWide(const IrType& type) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    return integer && integer->bits == 128;
}

bool evalTypeIsWide(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    return isWide(nullable ? nullable->inner : type);
}

bool isSignedWide(const IrType& type) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    return integer ? integer->isSigned : true;
}

bool isUnsigned64(const IrType& type) { return isType(type, IrTypes::ulongType()) || isType(type, IrTypes::usize()); }

Value Machine::evalExpr(const IrExpr& expr) {
    guard();
    Value value;
    switch (expr.kind()) {
        case IrExprKind::UnitLiteral: value = unitValue(); break;
        case IrExprKind::IntLiteral: {
            const IrExprIntLiteral& e = cast<IrExprIntLiteral>(expr);
            if (isWide(e.type)) {
                // `Cent` and `UCent` are 128 bits, held as a WideInt from their own digits.
                value = wideValue(WideInt::parse(e.text ? *e.text : str((long long)e.value), 128, isSignedWide(e.type)));
            } else if (e.text) {
                // Integers are 64-bit values; a `ULong` past `Long.MAX` is held as its bit pattern.
                if (!fitsSixtyFourBits(*e.text, e.type)) {
                    raiseState("a " + toString(e.type) + " literal '" + *e.text + "' is wider than this backend evaluates");
                }
                value = longValue(e.value);
            } else {
                value = longValue(e.value);
            }
            break;
        }
        case IrExprKind::DoubleLiteral: {
            // A `Float` literal is the nearest `Float`, as the native targets read it.
            const IrExprDoubleLiteral& e = cast<IrExprDoubleLiteral>(expr);
            value = isType(e.type, IrTypes::floatType()) ? floatValue((float)e.value) : doubleValue(e.value);
            break;
        }
        case IrExprKind::StringLiteral: value = stringValue(cast<IrExprStringLiteral>(expr).value); break;
        case IrExprKind::EnumLiteral: value = stringValue(cast<IrExprEnumLiteral>(expr).variant); break;
        case IrExprKind::BoolLiteral: value = boolValue(cast<IrExprBoolLiteral>(expr).value); break;
        case IrExprKind::CharLiteral: value = charValue(cast<IrExprCharLiteral>(expr).value); break;
        case IrExprKind::EnumToString: {
            Value shown = evalExpr(cast<IrExprEnumToString>(expr).value);
            // An error with data is a slot, which has its case's name in it.
            const Value* tag = shown.kind() == ValueKind::Map ? shown.asMap()->findString("__tag") : nullptr;
            value = tag ? *tag : stringValue(formatValue(shown));
            break;
        }
        case IrExprKind::Var: value = lookupVar(cast<IrExprVar>(expr).name); break;
        case IrExprKind::Unary: {
            const IrExprUnary& e = cast<IrExprUnary>(expr);
            Value operand = evalExpr(e.operand);
            if (operand.kind() == ValueKind::Vector) {
                value = vectorUnary(e.op, operand);
                break;
            }
            switch (e.op) {
                case IrUnaryOp::NEG:
                    if (operand.kind() == ValueKind::Long) value = longValue((int64_t)(0 - (uint64_t)operand.asLong()));
                    else if (operand.kind() == ValueKind::Double) value = doubleValue(-operand.asDouble());
                    else if (operand.kind() == ValueKind::Float) value = floatValue(-operand.asFloat());
                    else if (operand.kind() == ValueKind::Wide) value = wideValue(operand.asWide().negated());
                    else raiseState("Cannot negate " + valueText(operand));
                    break;
                case IrUnaryOp::NOT: value = boolValue(!expectBool(operand)); break;
                case IrUnaryOp::BIT_NOT:
                    if (operand.kind() == ValueKind::Long) value = longValue(~operand.asLong());
                    else if (operand.kind() == ValueKind::Wide) value = wideValue(operand.asWide().inv());
                    else raiseState("Cannot bitwise-NOT " + valueText(operand));
                    break;
            }
            break;
        }
        case IrExprKind::IncDec: {
            const IrExprIncDec& e = cast<IrExprIncDec>(expr);
            Value old = lookupVar(e.target->name);
            Value updated;
            switch (old.kind()) {
                case ValueKind::Wide:
                    updated = wideValue(old.asWide().plus(WideInt::of(e.delta, 128, old.asWide().isSigned)));
                    break;
                case ValueKind::Long:
                    updated = longValue(wrapInteger(e.target->type, (int64_t)((uint64_t)old.asLong() + (uint64_t)(int64_t)e.delta)));
                    break;
                case ValueKind::Double: updated = doubleValue(old.asDouble() + (double)e.delta); break;
                case ValueKind::Float: updated = floatValue(old.asFloat() + (float)e.delta); break;
                default: raiseState("Cannot increment or decrement " + valueText(old));
            }
            assignVar(e.target->name, updated);
            value = e.prefix ? updated : old;
            break;
        }
        case IrExprKind::Binary: value = evalBinary(cast<IrExprBinary>(expr)); break;
        case IrExprKind::Call: {
            const IrExprCall& e = cast<IrExprCall>(expr);
            Value result = evalCall(e);
            value = isType(e.type, IrTypes::unit()) ? unitValue() : result;
            break;
        }
        case IrExprKind::ArrayLiteral: {
            std::vector<Value> values;
            for (const IrExpr& element : cast<IrExprArrayLiteral>(expr).elements) {
                if (const IrExprSpread* spread = as<IrExprSpread>(element)) {
                    Value array = evalExpr(spread->array);
                    if (array.kind() != ValueKind::List) raiseState("spread requires an array, got " + valueText(array));
                    for (const Value& item : array.asList()->items) values.push_back(item);
                } else {
                    values.push_back(evalExpr(element));
                }
            }
            value = listValue(std::move(values));
            if (irCast<IrTypeArray>(typeOf(expr)).lent) value.asList()->owned = 0;
            break;
        }
        case IrExprKind::SetLit: {
            std::vector<Value> values;
            for (const IrExpr& element : cast<IrExprSetLit>(expr).elements) {
                Value item = evalExpr(element);
                bool seen = false;
                for (const Value& v : values) {
                    if (valueEquals(v, item)) {
                        seen = true;
                        break;
                    }
                }
                if (!seen) values.push_back(std::move(item));
            }
            value = listValue(std::move(values));
            break;
        }
        case IrExprKind::MapLit: {
            auto map = std::make_shared<ValueMap>();
            for (const auto& [k, v] : cast<IrExprMapLit>(expr).entries) {
                Value key = evalExpr(k);
                Value item = evalExpr(v);
                map->put(key, std::move(item));
            }
            value = mapValue(map);
            break;
        }
        case IrExprKind::Index: {
            const IrExprIndex& e = cast<IrExprIndex>(expr);
            size_t mark = state().temporaries.size();
            Value target = evalExpr(e.target);
            Value key = evalExpr(e.index);
            switch (target.kind()) {
                case ValueKind::Map: {
                    // A pack instance indexes through its `oper[]`, not its field map.
                    std::optional<std::string> structType = target.asMap()->typeName();
                    const IrFunction* indexFn = structType ? function(memberSymbol(*structType, "oper[]")) : nullptr;
                    if (indexFn) {
                        value = executeFunction(*indexFn, {target, key});
                    } else {
                        value = target.asMap()->get(key);
                    }
                    break;
                }
                case ValueKind::List: {
                    const ValueList& list = *target.asList();
                    value = list.items[(size_t)slot(key, list.size())];
                    break;
                }
                case ValueKind::Pointer: {
                    const Pointer& pointer = *target.asPointer();
                    value = pointer.buffer->get(pointer.index + (int32_t)expectLong(key));
                    break;
                }
                case ValueKind::String: {
                    // Code point `i`, as LLVM and WebAssembly read it.
                    std::vector<int32_t> codes = codePoints(target.asString());
                    value = charValue(codes[(size_t)slot(key, (int32_t)codes.size())]);
                    break;
                }
                default: raiseState("Cannot index into " + valueText(target));
            }
            releaseTemporaries(mark, value);
            break;
        }
        case IrExprKind::Member: {
            bool direct = false;
            size_t mark = state().temporaries.size();
            value = evalMember(cast<IrExprMember>(expr), direct);
            releaseTemporaries(mark, value);
            if (direct) return value;
            break;
        }
        case IrExprKind::StructCtor: {
            const IrExprStructCtor& e = cast<IrExprStructCtor>(expr);
            auto map = std::make_shared<ValueMap>();
            map->putString("__type", stringValue(e.name));
            const IrTopLevelStruct* s = structNamed(e.name);
            if (s && s->isUnion) {
                map->putString(UNION_SLOT, e.args.empty() ? Value{} : evalExpr(e.args.front()));
            } else {
                try {
                    for (size_t i = 0; i < e.fieldNames.size(); i++) {
                        Value field = evalExpr(e.args.at(i));
                        map->putString(e.fieldNames[i], std::move(field));
                    }
                } catch (InterpError& error) {
                    if (error.kind != Throwable::Thrown) throw;
                    // Only completed fields exist; the pack's own dtor cannot run before construction succeeds.
                    for (size_t i = map->entries.size(); i-- > 1;) {
                        const std::string& name = e.fieldNames[i - 1];
                        if (s && std::any_of(s->fields.begin(), s->fields.end(), [&](const IrField& f) {
                                return f.name == name && !f.ownsValue;
                            })) continue;
                        destroyOwned(map->entries[i].second);
                    }
                    throw;
                }
            }
            // A `ctor .()` is not run here: lowering calls it where a construction asks for it.
            value = mapValue(map);
            break;
        }
        case IrExprKind::TupleLit: {
            std::vector<Value> values;
            for (const IrExpr& element : cast<IrExprTupleLit>(expr).elements) values.push_back(evalExpr(element));
            value = listValue(std::move(values));
            value.asList()->owned = cast<IrExprTupleLit>(expr).owned;
            break;
        }
        case IrExprKind::VariantLit: {
            // A Var<…> holds exactly one value; at run time it is just that value.
            const IrExprVariantLit& e = cast<IrExprVariantLit>(expr);
            value = e.elements.empty() ? Value{} : evalExpr(e.elements.front());
            break;
        }
        case IrExprKind::TupleAccess: {
            const IrExprTupleAccess& e = cast<IrExprTupleAccess>(expr);
            size_t mark = state().temporaries.size();
            Value target = evalExpr(e.target);
            if (target.kind() != ValueKind::List) raiseCast(target, Expected::ElementList);
            value = target.asList()->get(e.index);
            releaseTemporaries(mark, value);
            break;
        }
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
            value = expectBool(evalExpr(e.condition)) ? evalExpr(e.thenExpr) : evalExpr(e.elseExpr);
            break;
        }
        case IrExprKind::CatchExpr: {
            const IrExprCatchExpr& e = cast<IrExprCatchExpr>(expr);
            try {
                value = evalExpr(e.expr);
                if (e.successOnly) value = boolValue(true);
            } catch (InterpError& error) {
                if (error.kind != Throwable::Thrown) throw;
                // Nothing names the error: it goes, with what it carries.
                destroyOwned(error.value);
                value = evalExpr(e.fallback);
            }
            break;
        }
        case IrExprKind::NumCast: value = evalNumCast(cast<IrExprNumCast>(expr)); break;
        case IrExprKind::Lambda: value = evalLambda(cast<IrExprLambda>(expr)); break;
        case IrExprKind::Await: {
            Value task = evalExpr(cast<IrExprAwait>(expr).value);
            if (task.kind() == ValueKind::Task) {
                value = awaitJob(task.asTask()->job);
            } else if (task.kind() == ValueKind::Closure) {
                // Legacy `await task { … }`: the thunk runs as a structured child.
                std::shared_ptr<Closure> closure = task.asClosure();
                std::shared_ptr<Job> job = startTask(childState(), [this, closure] { return invokeClosure(*closure); });
                value = awaitJob(job);
            } else {
                raiseState("await requires Task<T>, got " + valueText(task));
            }
            break;
        }
        case IrExprKind::SlotPattern: raiseState("SlotPattern should be handled by when matching, not evaluated");
        case IrExprKind::Spread: raiseState("Spread should be handled by evalCall, not evaluated directly");
        case IrExprKind::StringTemplate: {
            std::string sb;
            for (const IrTemplatePart& part : cast<IrExprStringTemplate>(expr).parts) {
                if (part.isLiteral) {
                    sb = concatText(sb, part.text);
                } else {
                    Value item = evalExpr(part.expr);
                    sb = concatText(sb, formatTyped(item, typeOf(part.expr)));
                }
            }
            value = stringValue(std::move(sb));
            break;
        }
        case IrExprKind::MethodCall: {
            bool direct = false;
            value = evalMethodCall(cast<IrExprMethodCall>(expr), direct);
            if (direct) return value;
            break;
        }
        case IrExprKind::None: break;
    }
    if (value.kind() == ValueKind::Long) return longValue(wrapInteger(typeOf(expr), value.asLong()));
    return value;
}

Value Machine::evalMember(const IrExprMember& expr, bool& direct) {
    Value receiver = evalExpr(expr.target);
    // Member access on a pointer reads through it (`p.v` is `(*p).v`).
    if (receiver.kind() == ValueKind::Pointer) receiver = receiver.asPointer()->value();
    // `Hash`'s member on a primitive: a pack supplies its own.
    if (isIntrinsic(expr.name, "hash") && receiver.kind() != ValueKind::Map) {
        Value hashed = receiver;
        // A Float is held as a Double here; it hashes as the Float it is.
        if (isType(typeOf(expr.target), IrTypes::floatType())) {
            if (std::optional<Number> number = numberOf(receiver)) hashed = floatValue(number->toFloat());
        }
        direct = true;
        return longValue(primitiveHash(hashed));
    }
    switch (receiver.kind()) {
        case ValueKind::List: {
            if (expr.name == "length" || expr.name == "size") return longValue(receiver.asList()->size());
            if (expr.name == "data") {
                auto pointer = std::make_shared<Pointer>();
                pointer->buffer = receiver.asList();
                pointer->index = 0;
                return pointerValue(pointer);
            }
            raiseState("no member '" + expr.name + "' on array");
        }
        case ValueKind::String: {
            if (expr.name == "length" || expr.name == "size") return longValue(codePointCount(receiver.asString()));
            raiseState("no member '" + expr.name + "' on string");
        }
        case ValueKind::Map: {
            const std::shared_ptr<ValueMap>& map = receiver.asMap();
            std::optional<std::string> typeName = map->typeName();
            if (std::optional<std::string> slotKey = unionSlotKey(*map)) {
                direct = true;
                return map->getString(*slotKey);
            }
            if (typeName && map->containsString(expr.name)) {
                direct = true;
                return map->getString(expr.name);
            }
            // A computed property is dispatched before the generic map fallbacks, so a
            // spec-typed value reads the pack's own `.size`, not its field count.
            if (typeName) {
                const IrFunction* propFunc = function(*typeName + "_prop_" + expr.name);
                if (!propFunc) propFunc = function(memberSymbol(*typeName, expr.name));
                if (!propFunc && contains(expr.name, '@')) propFunc = function(memberSymbol(*typeName, substringBefore(expr.name, "@")));
                if (propFunc && propFunc->params.size() == 1) {
                    direct = true;
                    return executeFunction(*propFunc, {receiver});
                }
            }
            if (expr.name == "length" || expr.name == "size") {
                direct = true;
                return longValue(map->size());
            }
            if (expr.name == "isEmpty") {
                direct = true;
                return boolValue(map->isEmpty());
            }
            if (expr.name == "isNotEmpty") {
                direct = true;
                return boolValue(!map->isEmpty());
            }
            return map->getString(expr.name);
        }
        default: {
            // A primitive has no runtime type tag, so a property extension on one is
            // found through the receiver's static type.
            const IrFunction* propFunc = function(toString(typeOf(expr.target)) + "_" + expr.name);
            if (propFunc && propFunc->params.size() == 1) return executeFunction(*propFunc, {receiver});
            raiseState("no member '" + expr.name + "' on " + valueText(receiver));
        }
    }
}

Value Machine::evalMethodCall(const IrExprMethodCall& expr, bool& direct) {
    Value receiver = evalExpr(expr.target);
    std::vector<Value> args;
    std::vector<LentElement> elements;
    for (const IrExpr& a : expr.args) {
        if (std::optional<LentElement> element = lentElement(a, (int32_t)args.size() + 1)) {
            args.push_back(element->list->get(element->at));
            elements.push_back(std::move(*element));
        } else {
            args.push_back(evalExpr(a));
        }
    }
    if (receiver.kind() == ValueKind::Map) {
        // A pack instance carries its concrete type in `__type`: a spec-typed call
        // reaches the concrete implementation rather than a builtin.
        if (std::optional<std::string> structType = receiver.asMap()->typeName()) {
            const IrFunction* func = function(memberSymbol(*structType, expr.name));
            if (!func && contains(expr.name, '@') && (!Operators::isMember(expr.name) || startsWith(expr.name, "oper["))) {
                func = function(memberSymbol(*structType, substringBefore(expr.name, "@")));
            }
            if (func) {
                std::vector<Value> callArgs{receiver};
                callArgs.insert(callArgs.end(), args.begin(), args.end());
                std::vector<IrExpr> places{IrExpr{}};
                places.insert(places.end(), expr.args.begin(), expr.args.end());
                direct = true;
                return callLending(*func, callArgs, places, elements);
            }
        }
    }
    const std::string& name = expr.name;
    if (isIntrinsic(name, "hash") && args.empty()) return longValue(primitiveHash(receiver));
    switch (receiver.kind()) {
        case ValueKind::String: {
            const std::string& text = receiver.asString();
            if (name == "toUpperCase") return stringValue(uppercase(text));
            if (name == "toLowerCase") return stringValue(lowercase(text));
            if (name == "contains") return boolValue(text.find(expectString(arg(args, 0))) != std::string::npos);
            if (name == "startsWith") return boolValue(startsWith(text, expectString(arg(args, 0))));
            if (name == "endsWith") return boolValue(endsWith(text, expectString(arg(args, 0))));
            if (name == "trim") return stringValue(trim(text));
            if (name == "replace") {
                const std::string& oldValue = expectString(arg(args, 0));
                const std::string& newValue = expectString(arg(args, 1));
                return stringValue(replaceText(text, oldValue, newValue));
            }
            if (name == "split") {
                std::vector<Value> parts;
                for (std::string& part : splitText(text, expectString(arg(args, 0)))) parts.push_back(stringValue(std::move(part)));
                return listValue(std::move(parts));
            }
            if (name == "indexOf") return longValue(utf16IndexOf(text, expectString(arg(args, 0))));
            raiseState("no method '" + name + "' on String");
        }
        case ValueKind::Map: {
            ValueMap& map = *receiver.asMap();
            if (name == "get") return map.get(arg(args, 0));
            if (name == "put") {
                map.put(arg(args, 0), arg(args, 1));
                return Value{};
            }
            if (name == "containsKey") return boolValue(map.containsKey(arg(args, 0)));
            if (name == "clear") {
                map.clear();
                return Value{};
            }
            if (name == "isEmpty") return boolValue(map.isEmpty());
            if (name == "isNotEmpty") return boolValue(!map.isEmpty());
            if (std::optional<std::string> type = map.typeName(); type && Operators::isMember(name)) raiseState(lacksOperator(*type, name));
            raiseState("no method '" + name + "' on map");
        }
        case ValueKind::List: {
            std::shared_ptr<ValueList> list = receiver.asList();
            if (irIs<IrTypeSet>(typeOf(expr.target))) {
                direct = true;
                if (name == "add") {
                    if (list->contains(arg(args, 0))) return boolValue(false);
                    list->add(arg(args, 0));
                    return boolValue(true);
                }
                if (name == "remove") return boolValue(list->remove(arg(args, 0)));
                if (name == "contains") return boolValue(list->contains(arg(args, 0)));
                if (name == "clear") {
                    list->clear();
                    return Value{};
                }
                if (name == "isEmpty") return boolValue(list->items.empty());
                if (name == "isNotEmpty") return boolValue(!list->items.empty());
                raiseState("no method '" + name + "' on set");
            }
            if (name == "add") {
                list->add(arg(args, 0));
                return Value{};
            }
            // `List`/`MutableList` positional access.
            if (name == "get") return list->get((int32_t)expectLong(arg(args, 0)));
            if (name == "set") {
                int32_t index = (int32_t)expectLong(arg(args, 0));
                Value previous = list->get(index);
                list->set(index, arg(args, 1));
                if (!list->owned) destroyOwned(previous);
                return Value{};
            }
            if (name == "removeAt") return list->removeAt((int32_t)expectLong(arg(args, 0)));
            if (name == "removeFirst") return list->removeAt(0);
            if (name == "removeLast" || name == "pop") return list->removeAt(list->size() - 1);
            if (name == "clear") {
                destroyOwned(receiver);
                return Value{};
            }
            if (name == "first") {
                if (list->items.empty()) raise(Throwable::NoSuchElement, "List is empty.");
                return list->items.front();
            }
            if (name == "last") {
                if (list->items.empty()) raise(Throwable::NoSuchElement, "List is empty.");
                return list->items.back();
            }
            if (name == "size") return longValue(list->size());
            if (name == "insert") {
                list->insert((int32_t)expectLong(arg(args, 0)), arg(args, 1));
                return Value{};
            }
            // An index outside the array removes nothing, as the native lowering skips it.
            if (name == "remove") {
                int32_t at = (int32_t)expectLong(arg(args, 0));
                if (at >= 0 && at < list->size()) {
                    Value removed = list->removeAt(at);
                    if (!list->owned) destroyOwned(removed);
                }
                return Value{};
            }
            if (name == "contains") return boolValue(list->contains(arg(args, 0)));
            if (name == "indexOf") return longValue(list->indexOf(arg(args, 0)));
            if (name == "isEmpty") return boolValue(list->items.empty());
            if (name == "isNotEmpty") return boolValue(!list->items.empty());
            if (name == "fill") {
                // `arr().fill(count)`: `count` null slots.
                int32_t count = (int32_t)expectLong(arg(args, 0));
                for (int32_t i = 0; i < count; i++) list->add(Value{});
                return receiver;
            }
            raiseState("no method '" + name + "' on array");
        }
        default: raiseState("no method '" + name + "' on " + valueText(receiver));
    }
}

Value Machine::evalNumCast(const IrExprNumCast& expr) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(expr.type);
    Value v = evalExpr(expr.value);
    if (!optional) return converted(v, typeOf(expr.value), expr.type);
    // A `Cent?` that is there holds a `Cent`, made from what it is given as a `Cent` is.
    const IrType from = typeOf(expr.value);
    const IrTypeNullable* maybe = irAs<IrTypeNullable>(from);
    bool number = IrTypes::isNumeric(optional->inner) || irIs<IrTypeVector>(optional->inner);
    return v.kind() == ValueKind::Null || !number ? v : converted(v, maybe ? maybe->inner : from, optional->inner);
}

/** [v], of type [fromType], as the [type] a cast makes it. */
Value Machine::converted(const Value& v, const IrType& fromType, const IrType& type) {
    if (irIs<IrTypeVector>(type)) return vectorCast(v, type);
    if (isWide(type) || evalTypeIsWide(fromType)) return wideCast(v, fromType, type);
    std::optional<Number> n = numberOf(v);
    if (!n) {
        if (v.kind() == ValueKind::Char) n = Number{Number::Int, v.asChar(), 0, 0};
        else if (v.kind() == ValueKind::Bool) n = Number{Number::Int, v.asBool() ? 1 : 0, 0, 0};
    }
    // A pointer-like FFI cast has no meaning here and passes through.
    if (!n) return v;
    // A real number becomes an integer truncated and saturated to the integer's range, NaN being 0.
    if ((n->kind == Number::Float || n->kind == Number::Double) && IrTypes::isInteger(type)) {
        return longValue(realToInteger(n->toDouble(), type));
    }
    if (isType(type, IrTypes::intType()) || isType(type, IrTypes::uintType())) return longValue(n->toInt());
    if (isType(type, IrTypes::byteType()) || isType(type, IrTypes::ubyteType())) return longValue(n->toByte());
    if (isType(type, IrTypes::shortType()) || isType(type, IrTypes::ushortType())) return longValue(n->toShort());
    if (isType(type, IrTypes::longType()) || isType(type, IrTypes::ulongType()) || isType(type, IrTypes::cent()) ||
        isType(type, IrTypes::ucent()) || isType(type, IrTypes::isize()) || isType(type, IrTypes::usize())) {
        return longValue(n->toLong());
    }
    if (isType(type, IrTypes::floatType())) return floatValue(n->toFloat());
    if (isType(type, IrTypes::doubleType()) || isType(type, IrTypes::quad())) return doubleValue(n->toDouble());
    if (isType(type, IrTypes::charType())) return charValue(n->toInt());
    return v;
}

Value Machine::evalLambda(const IrExprLambda& expr) {
    ExecState& st = state();
    // A value capture is the closure's own, taken now: snapshotted into a scope of
    // its own rather than read back through the scope chain.
    std::vector<ScopeRef> scopes = st.scopes;
    auto ownedCaptures = std::make_shared<Scope>();
    if (!expr.valueCaptures.items.empty()) {
        auto snapshot = std::make_shared<Scope>(st.code);
        for (const std::string& name : expr.valueCaptures.items) {
            Variable* variable = findVar(name);
            if (!variable) continue;
            Value value = readPlace(variable->place);
            // A copy of a borrowed parameter is of what was lent, and one of a lazy value of the value.
            if (value.kind() == ValueKind::RefCell) value = readPlace(value.asRefCell()->place());
            if (value.kind() == ValueKind::Lazy || value.kind() == ValueKind::Reactive) value = lookupVar(name);
            Value captured;
            if (const IrExpr* initializer = expr.captureInitializers.get(name)) {
                captured = evalExpr(*initializer);
            } else if (expr.cloneCaptures.contains(name)) {
                captured = deepCopy(value);
            } else {
                captured = value;
            }
            snapshot->add(name, std::move(captured));
        }
        if (snapshot->first()) scopes.push_back(snapshot);
        ownedCaptures = snapshot;
    }
    auto closure = std::make_shared<Closure>();
    closure->code = st.code;
    closure->params = &expr.params;
    closure->body = &expr.body;
    closure->capturedScopes = std::move(scopes);
    const IrTypeFunction* functionType = irAs<IrTypeFunction>(expr.type);
    closure->returnType = functionType ? functionType->ret : IrTypes::unit();
    if (functionType && !functionType->exclusive.empty()) closure->places = &functionType->exclusive;
    closure->lifetime = std::make_shared<ClosureLifetime>();
    closure->lifetime->captures = ownedCaptures;
    return closureValue(closure);
}

/**
 * The operator a value's runtime type declares, or none to fall through. A
 * generic body is compiled once with its type parameter erased, so `a + b`
 * reaches here as a built-in add over two pack values; the operator is found
 * from the `__type` the value carries.
 */
std::optional<Value> Machine::dispatchOperatorOnRuntimeType(IrBinaryOp op, const Value& left, const Value& right) {
    if (left.kind() != ValueKind::Map) return std::nullopt;
    std::optional<std::string> typeName = left.asMap()->typeName();
    if (!typeName) return std::nullopt;
    std::optional<std::string> symbol = binaryOperatorSymbol(op);
    if (!symbol) return std::nullopt;
    std::optional<std::string> operandType;
    if (right.kind() == ValueKind::Map) operandType = right.asMap()->typeName();
    std::vector<std::string> candidates;
    if (operandType) candidates.push_back(memberSymbol(*typeName, *symbol + "@" + *operandType));
    candidates.push_back(memberSymbol(*typeName, *symbol));
    for (const std::string& candidate : candidates) {
        if (const IrFunction* target = function(candidate)) return executeFunction(*target, {left, right});
    }
    return std::nullopt;
}

WideInt Machine::widened(const Value& value, const IrType& type, const IrType& target) {
    bool isSigned = isSignedWide(target);
    switch (value.kind()) {
        case ValueKind::Wide: return value.asWide().at(128, isSigned);
        case ValueKind::Long:
            // A 64-bit unsigned value is held as its bit pattern: zero-extended.
            if (isUnsigned64(type)) return WideInt::parse(unsignedText((uint64_t)value.asLong()), 128, isSigned);
            return WideInt::of(value.asLong(), 128, isSigned);
        case ValueKind::Char: return WideInt::of(value.asChar(), 128, isSigned);
        case ValueKind::Double: return wideOfDouble(value.asDouble(), isSigned);
        case ValueKind::Float: return wideOfDouble((double)value.asFloat(), isSigned);
        default: raiseState("Cannot read " + valueText(value) + " as a 128-bit integer");
    }
}

/** A float truncated toward zero, then wrapped to 128 bits as every conversion wraps. */
WideInt Machine::wideOfDouble(double value, bool isSigned) {
    if (std::isnan(value) || std::isinf(value)) return WideInt::of(0, 128, isSigned);
    double whole = std::trunc(value);
    double two64 = 18446744073709551616.0;
    double high = std::floor(whole / two64);
    double low = whole - high * two64;
    // Double.toULong saturates: negative and NaN to 0, past the range to ULong.MAX.
    uint64_t lowBits = low <= 0 ? 0 : (low >= two64 ? std::numeric_limits<uint64_t>::max() : (uint64_t)low);
    return WideInt::of(doubleToLong(high), 128, isSigned).shiftedLeft(64).plus(WideInt::parse(unsignedText(lowBits), 128, isSigned));
}

/** `x as T` where either side is `Cent`/`UCent`: widened, truncated or read as a float. */
Value Machine::wideCast(const Value& value, const IrType& from, const IrType& to) {
    if (value.isNull()) return Value{};
    // Into an erased slot the value itself goes, all 128 bits of it.
    if (isType(to, IrTypes::any())) return value;
    if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(to); nullable && isType(nullable->inner, IrTypes::any())) {
        return value;
    }
    if (isWide(to)) return wideValue(widened(value, from, to));
    if (value.kind() != ValueKind::Wide) return value;
    const WideInt& wide = value.asWide();
    if (isType(to, IrTypes::floatType())) return floatValue((float)parseDoubleLiteral(wide.toString()));
    if (isType(to, IrTypes::doubleType()) || isType(to, IrTypes::quad())) return doubleValue(parseDoubleLiteral(wide.toString()));
    if (isType(to, IrTypes::charType())) return charValue((int32_t)wide.toLong());
    return longValue(wrapInteger(to, wide.toLong()));
}

/** `a op b` at 128 bits: arithmetic wraps modulo 2^128 and divides toward zero. */
Value Machine::wideBinary(const IrExprBinary& expr, const Value& left, const Value& right) {
    IrType operandType = IrTypes::cent();
    for (const IrType& candidate : {typeOf(expr.left), typeOf(expr.right), expr.type}) {
        if (isWide(candidate)) {
            operandType = candidate;
            break;
        }
    }
    if (isShift(expr.op)) {
        int64_t count = 0;
        if (std::optional<Number> number = numberOf(right)) {
            count = number->toLong();
        } else if (right.kind() == ValueKind::Wide) {
            count = right.asWide().toLong();
        } else {
            raiseCast(right, Expected::Number);
        }
        if (!(count >= 0 && count <= 127)) raiseState("panic: integer shift count is outside the operand width");
        WideInt value = widened(left, typeOf(expr.left), operandType);
        return wideValue(expr.op == IrBinaryOp::SHL   ? value.shiftedLeft((int32_t)count)
                         : expr.op == IrBinaryOp::SHR ? value.shiftedRight((int32_t)count)
                                                      : value.shiftedRightUnsigned((int32_t)count));
    }
    WideInt a = widened(left, typeOf(expr.left), operandType);
    WideInt b = widened(right, typeOf(expr.right), operandType);
    switch (expr.op) {
        case IrBinaryOp::ADD: return wideValue(a.plus(b));
        case IrBinaryOp::SUB: return wideValue(a.minus(b));
        case IrBinaryOp::MUL: return wideValue(a.times(b));
        case IrBinaryOp::DIV:
            if (b.isZero()) raisePanic("division by zero");
            return wideValue(a.div(b));
        case IrBinaryOp::MOD:
            if (b.isZero()) raisePanic("division by zero");
            return wideValue(a.rem(b));
        case IrBinaryOp::EQ: return boolValue(a.equals(b));
        case IrBinaryOp::NEQ: return boolValue(!a.equals(b));
        case IrBinaryOp::LT: return boolValue(a.compareTo(b) < 0);
        case IrBinaryOp::LTE: return boolValue(a.compareTo(b) <= 0);
        case IrBinaryOp::GT: return boolValue(a.compareTo(b) > 0);
        case IrBinaryOp::GTE: return boolValue(a.compareTo(b) >= 0);
        case IrBinaryOp::BIT_AND: return wideValue(a.andWith(b));
        case IrBinaryOp::BIT_OR: return wideValue(a.orWith(b));
        case IrBinaryOp::BIT_XOR: return wideValue(a.xorWith(b));
        default: raiseState(std::string("Cannot apply ") + name(expr.op) + " to 128-bit integers");
    }
}

Value Machine::evalBinary(const IrExprBinary& expr) {
    // Short-circuit logical operators: the right operand runs only when needed.
    if (expr.op == IrBinaryOp::AND) {
        if (!expectBool(evalExpr(expr.left))) return boolValue(false);
        return boolValue(expectBool(evalExpr(expr.right)));
    }
    if (expr.op == IrBinaryOp::OR) {
        if (expectBool(evalExpr(expr.left))) return boolValue(true);
        return boolValue(expectBool(evalExpr(expr.right)));
    }

    Value left = evalExpr(expr.left);
    Value right = evalExpr(expr.right);

    if (left.kind() == ValueKind::Vector && right.kind() == ValueKind::Vector) return vectorBinary(expr.op, left, right);

    // A null on either side is an optional's comparison, which the general path makes.
    if ((left.kind() == ValueKind::Wide || right.kind() == ValueKind::Wide) && !left.isNull() && !right.isNull()) {
        return wideBinary(expr, left, right);
    }

    // A generic body sees its type parameter erased; the values know their own type.
    if (std::optional<Value> dispatched = dispatchOperatorOnRuntimeType(expr.op, left, right)) return *dispatched;

    // A pack's own equality has already been dispatched by its witness.
    // The remaining erased comparison compares the two addresses.
    const IrTypeNullable* optional = irAs<IrTypeNullable>(typeOf(expr.left));
    if ((expr.op == IrBinaryOp::EQ || expr.op == IrBinaryOp::NEQ) &&
        irIs<IrTypeAny>(optional ? optional->inner : typeOf(expr.left)) &&
        left.kind() == ValueKind::Map && right.kind() == ValueKind::Map && left.asMap()->containsString("__type")) {
        return boolValue((left.asMap() == right.asMap()) == (expr.op == IrBinaryOp::EQ));
    }

    bool bothLong = left.kind() == ValueKind::Long && right.kind() == ValueKind::Long;
    if (bothLong && isShift(expr.op)) {
        // Shifted at the left operand's width, whatever the count's is.
        const IrTypeInteger* shifted = irAs<IrTypeInteger>(typeOf(expr.left));
        int32_t width = shifted ? shifted->bits : 64;
        if (!(right.asLong() >= 0 && right.asLong() < width)) {
            raiseState("panic: integer shift count is outside the operand width");
        }
        if (expr.op == IrBinaryOp::USHR) return longValue((int64_t)(((uint64_t)left.asLong() & (~0ULL >> (64 - width))) >> right.asLong()));
    }

    // A 64-bit unsigned value is held in a Long; dividing and ordering it reads
    // the top bit as magnitude, as LLVM and Wasm do.
    if (bothLong && (isUnsigned64(typeOf(expr.left)) || isUnsigned64(typeOf(expr.right)))) {
        uint64_t a = (uint64_t)left.asLong();
        uint64_t b = (uint64_t)right.asLong();
        switch (expr.op) {
            case IrBinaryOp::DIV:
                if (b == 0) raise(Throwable::Arithmetic, "/ by zero");
                return longValue((int64_t)(a / b));
            case IrBinaryOp::MOD:
                if (b == 0) raise(Throwable::Arithmetic, "/ by zero");
                return longValue((int64_t)(a % b));
            case IrBinaryOp::LT: return boolValue(a < b);
            case IrBinaryOp::LTE: return boolValue(a <= b);
            case IrBinaryOp::GT: return boolValue(a > b);
            case IrBinaryOp::GTE: return boolValue(a >= b);
            case IrBinaryOp::SHR: return longValue((int64_t)(a >> (right.asLong() & 63)));
            default: break;
        }
    }

    // A float compares as IEEE 754 says: a NaN relates to nothing and `0.0 == -0.0`.
    bool real = left.kind() == ValueKind::Double || right.kind() == ValueKind::Double || left.kind() == ValueKind::Float ||
                right.kind() == ValueKind::Float;
    if (real && left.isNumber() && right.isNumber()) {
        double a = toNum(left);
        double b = toNum(right);
        switch (expr.op) {
            case IrBinaryOp::LT: return boolValue(a < b);
            case IrBinaryOp::LTE: return boolValue(a <= b);
            case IrBinaryOp::GT: return boolValue(a > b);
            case IrBinaryOp::GTE: return boolValue(a >= b);
            case IrBinaryOp::EQ: return boolValue(a == b);
            case IrBinaryOp::NEQ: return boolValue(a != b);
            default: break;
        }
    }

    bool numbers = left.isNumber() && right.isNumber();
    bool single = numbers && singlePrecision(left, right);
    switch (expr.op) {
        case IrBinaryOp::ADD:
            if (left.kind() == ValueKind::String || right.kind() == ValueKind::String) {
                return stringValue(concatText(formatValue(left), formatValue(right)));
            }
            if (bothLong) return longValue((int64_t)((uint64_t)left.asLong() + (uint64_t)right.asLong()));
            if (single) return floatValue(toSingle(left) + toSingle(right));
            if (numbers) return doubleValue(toNum(left) + toNum(right));
            raiseState("Cannot add " + valueText(left) + " and " + valueText(right));
        case IrBinaryOp::SUB:
            if (bothLong) return longValue((int64_t)((uint64_t)left.asLong() - (uint64_t)right.asLong()));
            if (single) return floatValue(toSingle(left) - toSingle(right));
            if (numbers) return doubleValue(toNum(left) - toNum(right));
            raiseState("Cannot subtract " + valueText(left) + " and " + valueText(right));
        case IrBinaryOp::MUL:
            // `"ab" * 3` and `3 * "ab"` repeat the text; a negative count is a failure.
            if (left.kind() == ValueKind::String && right.isNumber()) {
                return stringValue(repeated(left.asString(), numberOf(right)->toLong()));
            }
            if (left.isNumber() && right.kind() == ValueKind::String) {
                return stringValue(repeated(right.asString(), numberOf(left)->toLong()));
            }
            if (bothLong) return longValue((int64_t)((uint64_t)left.asLong() * (uint64_t)right.asLong()));
            if (single) return floatValue(toSingle(left) * toSingle(right));
            if (numbers) return doubleValue(toNum(left) * toNum(right));
            raiseState("Cannot multiply " + valueText(left) + " and " + valueText(right));
        case IrBinaryOp::DIV:
            if (bothLong) return longValue(divide(left.asLong(), right.asLong()));
            if (single) return floatValue(toSingle(left) / toSingle(right));
            if (numbers) return doubleValue(toNum(left) / toNum(right));
            raiseState("Cannot divide " + valueText(left) + " and " + valueText(right));
        case IrBinaryOp::MOD:
            if (bothLong) return longValue(remainder(left.asLong(), right.asLong()));
            if (single) return floatValue(std::fmod(toSingle(left), toSingle(right)));
            if (numbers) return doubleValue(std::fmod(toNum(left), toNum(right)));
            raiseState("Cannot modulo " + valueText(left) + " and " + valueText(right));
        case IrBinaryOp::EQ: return boolValue(valueEquals(left, right));
        case IrBinaryOp::NEQ: return boolValue(!valueEquals(left, right));
        case IrBinaryOp::LT: return boolValue(compare(left, right) < 0);
        case IrBinaryOp::LTE: return boolValue(compare(left, right) <= 0);
        case IrBinaryOp::GT: return boolValue(compare(left, right) > 0);
        case IrBinaryOp::GTE: return boolValue(compare(left, right) >= 0);
        case IrBinaryOp::AND: {
            bool a = expectBool(left);
            return boolValue(a && expectBool(right));
        }
        case IrBinaryOp::OR: {
            bool a = expectBool(left);
            return boolValue(a || expectBool(right));
        }
        case IrBinaryOp::BIT_AND: {
            int64_t a = expectLong(left);
            return longValue(a & expectLong(right));
        }
        case IrBinaryOp::BIT_OR: {
            int64_t a = expectLong(left);
            return longValue(a | expectLong(right));
        }
        case IrBinaryOp::BIT_XOR: {
            int64_t a = expectLong(left);
            return longValue(a ^ expectLong(right));
        }
        case IrBinaryOp::SHL: {
            int64_t a = expectLong(left);
            int32_t count = (int32_t)expectLong(right);
            return longValue((int64_t)((uint64_t)a << (count & 63)));
        }
        case IrBinaryOp::SHR: {
            int64_t a = expectLong(left);
            int32_t count = (int32_t)expectLong(right);
            return longValue(a >> (count & 63));
        }
        case IrBinaryOp::USHR: {
            int64_t a = expectLong(left);
            int32_t count = (int32_t)expectLong(right);
            return longValue((int64_t)((uint64_t)a >> (count & 63)));
        }
    }
    return Value{};
}

int Machine::compare(const Value& left, const Value& right) {
    if (left.kind() == ValueKind::Long && right.kind() == ValueKind::Long) {
        return left.asLong() < right.asLong() ? -1 : (left.asLong() > right.asLong() ? 1 : 0);
    }
    if (left.kind() == ValueKind::Double && right.kind() == ValueKind::Double) {
        return compareDoubles(left.asDouble(), right.asDouble());
    }
    if (left.kind() == ValueKind::Char && right.kind() == ValueKind::Char) {
        return left.asChar() < right.asChar() ? -1 : (left.asChar() > right.asChar() ? 1 : 0);
    }
    // Lexicographic by code point, which is what `impl Order for String` promises.
    if (left.kind() == ValueKind::String && right.kind() == ValueKind::String) {
        return compareByCodePoint(left.asString(), right.asString());
    }
    // `false < true`, the order `impl Order for Bool` states.
    if (left.kind() == ValueKind::Bool && right.kind() == ValueKind::Bool) return (int)left.asBool() - (int)right.asBool();
    if (left.isNumber() && right.isNumber()) return compareDoubles(toNum(left), toNum(right));
    raiseState("Cannot compare " + valueText(left) + " and " + valueText(right));
}

Value Machine::takeOwnedPlace(const IrExpr& place) {
    switch (place.kind()) {
        case IrExprKind::Var: {
            Value value = evalExpr(place);
            assignVar(cast<IrExprVar>(place).name, Value{});
            return value;
        }
        case IrExprKind::Member: {
            const IrExprMember& member = cast<IrExprMember>(place);
            Value receiver = evalExpr(member.target);
            if (receiver.kind() == ValueKind::Pointer) receiver = receiver.asPointer()->value();
            std::shared_ptr<ValueMap> fields = expectMap(receiver);
            Value value = fields->getString(member.name);
            fields->putString(member.name, Value{});
            return value;
        }
        case IrExprKind::Index: {
            const IrExprIndex& index = cast<IrExprIndex>(place);
            Value target = evalExpr(index.target);
            int32_t at = (int32_t)expectLong(evalExpr(index.index));
            if (target.kind() == ValueKind::Pointer) {
                const Pointer& pointer = *target.asPointer();
                Value value = pointer.buffer->get(pointer.index + at);
                pointer.buffer->set(pointer.index + at, Value{});
                return value;
            }
            if (target.kind() == ValueKind::List) {
                Value value = target.asList()->get(at);
                target.asList()->set(at, Value{});
                return value;
            }
            raiseState("cannot move out of " + valueText(target));
        }
        case IrExprKind::TupleAccess: {
            const IrExprTupleAccess& part = cast<IrExprTupleAccess>(place);
            Value target = evalExpr(part.target);
            if (target.kind() != ValueKind::List) raiseCast(target, Expected::ElementList);
            Value value = target.asList()->get(part.index);
            target.asList()->set(part.index, Value{});
            return value;
        }
        default: return evalExpr(place);
    }
}

/** Whether [place] is a lazy value that was not worked out. */
bool Machine::neverRead(const IrExpr& place) {
    const IrExprVar* var = as<IrExprVar>(place);
    Variable* variable = var ? findVar(var->name) : nullptr;
    if (!variable) return false;
    Value value = readPlace(variable->place);
    if (value.kind() != ValueKind::Lazy) return false;
    LazyBinding& lazy = *value.asLazy();
    if (!takeTurn(lazy.turn)) return true;
    bool made = lazy.initialized;
    endTurn(lazy.turn);
    return !made;
}

/** Gives up one owner of what a closure captured, and destroys it with the last. */
void Machine::releaseCaptures(ClosureLifetime& lifetime) {
    {
        std::lock_guard<std::recursive_mutex> hold(sync);
        if (--lifetime.references > 0) return;
    }
    std::vector<Variable*> captures;
    for (Variable* v = lifetime.captures->first(); v; v = v->following()) captures.push_back(v);
    for (size_t i = captures.size(); i-- > 0;) {
        Value captured = readPlace(captures[i]->place);
        writePlace(captures[i]->place, Value{});
        destroyOwned(captured);
    }
}

void Machine::destroyOwned(const Value& value) {
    switch (value.kind()) {
        case ValueKind::Closure: {
            Closure& closure = *value.asClosure();
            if (closure.released) return;
            closure.released = true;
            releaseCaptures(*closure.lifetime);
            break;
        }
        case ValueKind::List: {
            std::shared_ptr<ValueList> elements = value.asList();
            for (size_t i = elements->items.size(); i-- > 0;) {
                if (i >= elements->items.size()) continue;
                Value element = elements->items[i];
                elements->items[i] = Value{};
                bool owned = !elements->owned || (i < IrExprTupleLit::MOST_OWNED && (*elements->owned >> i & 1));
                if (owned) destroyOwned(element);
            }
            elements->clear();
            break;
        }
        case ValueKind::Pointer: {
            std::shared_ptr<Pointer> pointer = value.asPointer();
            if (config.checkLeaks && pointer->index == 0) {
                std::lock_guard<std::recursive_mutex> hold(sync);
                liveBlocks.erase(pointer->buffer);
            }
            for (int32_t i = pointer->index; i < pointer->buffer->size(); i++) {
                Value element = pointer->buffer->items[(size_t)i];
                pointer->buffer->items[(size_t)i] = Value{};
                // Pointees that are packs keep their runtime concrete type; an array or a tuple holds what it owns.
                if (element.kind() == ValueKind::Map || element.kind() == ValueKind::List) destroyOwned(element);
            }
            break;
        }
        case ValueKind::Map: {
            std::shared_ptr<ValueMap> fields = value.asMap();
            std::optional<std::string> typeName = fields->typeName();
            if (!typeName) return;
            if (fields->containsString("__tag")) {
                auto shape = variants.find(*typeName);
                Value tag = fields->getString("__tag");
                const IrVariantCase* built = nullptr;
                for (size_t c = 0; shape != variants.end() && c < shape->second->cases.size(); c++) {
                    const IrVariantCase& known = shape->second->cases[c];
                    if (tag.kind() == ValueKind::String && tag.asString() == known.name) built = &known;
                }
                auto borrowed = [&](const std::string& name) {
                    for (size_t i = 0; built && i < built->payloads.size(); i++) {
                        if (built->payloads[i].borrowed && name == "__" + str((int32_t)i)) return true;
                    }
                    return false;
                };
                std::vector<Value> keys;
                for (const auto& entry : fields->entries) keys.push_back(entry.first);
                for (size_t i = keys.size(); i-- > 0;) {
                    if (keys[i].kind() != ValueKind::String) continue;
                    const std::string& name = keys[i].asString();
                    if (!startsWith(name, "__") || name == "__type" || name == "__tag" || borrowed(name)) continue;
                    Value element = fields->get(keys[i]);
                    fields->put(keys[i], Value{});
                    destroyOwned(element);
                }
                return;
            }
            const IrFunction* dtor = function(*typeName + "_dtor");
            if (dtor) executeFunction(*dtor, {value});
            const IrTopLevelStruct* s = structNamed(*typeName);
            if (!s) return;
            for (size_t i = s->fields.size(); i-- > 0;) {
                const IrField& field = s->fields[i];
                if (!field.ownsValue) continue;
                Value element = fields->getString(field.name);
                if (auto param = OwnershipCleanup::storedParameter(field.ownershipType, s->typeParams)) {
                    Value descriptor = fields->getString(OwnershipCleanup::dropField(s->typeParams[*param]));
                    if (descriptor.kind() == ValueKind::Long && descriptor.asLong() == OwnershipCleanup::BORROWED_SLOT) {
                        // The buffer belongs to the collection, the objects in it do not.
                        if (element.kind() == ValueKind::Pointer) element.asPointer()->buffer->clear();
                        else if (irIs<IrTypeArray>(field.type) && element.kind() == ValueKind::List) element.asList()->clear();
                        else continue;
                    }
                }
                bool named = element.kind() == ValueKind::Map && element.asMap()->containsString("__type");
                bool ownedPointer = element.kind() == ValueKind::Pointer && !dtor && typeName->find("Weak") == std::string::npos;
                if (named || ownedPointer || element.kind() == ValueKind::List || element.kind() == ValueKind::Closure) {
                    fields->putString(field.name, Value{});
                    destroyOwned(element);
                }
            }
            break;
        }
        default: break;
    }
}

/** [text] [count] times over, as every backend repeats a string. */
std::string Machine::repeated(const std::string& text, int64_t count) {
    if (count < 0) raisePanic("a string repeated " + str((long long)count) + " times: a repeat count cannot be negative");
    int32_t n = (int32_t)count;
    if (n < 0) raise(Throwable::IllegalArgument, "Count 'n' must be non-negative, but was " + str(n) + ".");
    return repeat(text, n);
}

std::optional<Value> Machine::callExtern(const std::string& name, const std::vector<Value>& args) {
    auto d = [&](size_t i) { return expectDouble(arg(args, i)); };
    auto lookup = [&](const std::string& key) -> std::optional<Value> {
        // The correctly rounded functions run the routine every backend runs,
        // so a program prints the same digits however it is run.
        if (std::optional<RoundedMath::Function> rounded = RoundedMath::named(key)) {
            double x = d(0);
            return doubleValue(RoundedMath::evaluate(*rounded, x, RoundedMath::arity(*rounded) == 2 ? d(1) : 0.0));
        }
        if (key == "sqrt") return doubleValue(std::sqrt(d(0)));
        for (auto [op, spelled] : {std::pair{BitOp::TrailingZeros, "trailingZeros"}, {BitOp::LeadingZeros, "leadingZeros"}, {BitOp::BitCount, "bitCount"}}) {
            if (key == spelled) return longValue(evaluateBitOp(op, (uint64_t)expectLong(arg(args, 0))));
        }
        if (key == "ln") return doubleValue(std::log(d(0)));
        if (key == "floor") return doubleValue(std::floor(d(0)));
        if (key == "ceil") return doubleValue(std::ceil(d(0)));
        if (key == "round") return doubleValue(std::nearbyint(d(0)));
        if (key == "abs") {
            const Value& a = arg(args, 0);
            if (a.kind() == ValueKind::Long) {
                int64_t v = a.asLong();
                return longValue(v < 0 ? (int64_t)(0 - (uint64_t)v) : v);
            }
            return doubleValue(std::fabs(d(0)));
        }
        // The libm spellings, so a `bridge .C` that names the C function still runs here.
        if (key == "fabs") return doubleValue(std::fabs(d(0)));
        if (key == "fmod") {
            double a = d(0);
            return doubleValue(std::fmod(a, d(1)));
        }
        if (key == "fmin") {
            double a = d(0);
            return doubleValue(nanAwareMin(a, d(1)));
        }
        if (key == "fmax") {
            double a = d(0);
            return doubleValue(nanAwareMax(a, d(1)));
        }
        if (key == "trunc") return doubleValue(std::trunc(d(0)));
        // `std.time`'s host hooks.
        if (key == "azoraTimeUnixNanoseconds") {
            auto now = std::chrono::system_clock::now().time_since_epoch();
            return longValue(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
        }
        if (key == "azoraTimeMonotonicNanoseconds") {
            auto elapsed = std::chrono::steady_clock::now() - monotonicOrigin;
            return longValue(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
        }
        return std::nullopt;
    };
    static const char* const known[] = {"sin",   "cos",   "tan",   "asin",  "acos",  "atan",  "sqrt",  "exp",
                                        "ln",    "log",   "floor", "ceil",  "round", "abs",   "pow",   "fabs",
                                        "fmod",  "fmin",  "fmax",  "atan2", "hypot", "log2",  "log10", "sinh",
                                        "cosh",  "tanh",  "trunc", "cbrt",  "exp2",  "trailingZeros", "leadingZeros", "bitCount", "azoraTimeUnixNanoseconds",
                                        "azoraTimeMonotonicNanoseconds"};
    auto isKnown = [&](const std::string& key) {
        for (const char* k : known) {
            if (key == k) return true;
        }
        return false;
    };
    // `scope std` mangles its members (`sqrt` -> `__std_math_sqrt`), so a mangled
    // call falls back to its name without the scope.
    if (isKnown(name)) return lookup(name);
    std::string last = unscopedName(name);
    if (last == "powr") last = "pow";
    if (isKnown(last)) return lookup(last);
    return std::nullopt;
}

/** Whether two values are one and the same object. */
bool sameObject(const Value& one, const Value& other) {
    if (one.kind() != other.kind()) return false;
    switch (one.kind()) {
        case ValueKind::List: return one.asList() == other.asList();
        case ValueKind::Map: return one.asMap() == other.asMap();
        case ValueKind::Closure: return one.asClosure() == other.asClosure();
        case ValueKind::Pointer: return one.asPointer()->buffer == other.asPointer()->buffer;
        default: return false;
    }
}

/** Destroys the temporaries made since there were [mark] of them, latest first, as they are natively; [result] came of them. */
void Machine::releaseTemporaries(size_t mark, const Value& result) {
    while (state().temporaries.size() > mark) {
        auto [temporary, unlessReturned] = std::move(state().temporaries.back());
        state().temporaries.pop_back();
        if (!unlessReturned || !sameObject(temporary, result)) destroyOwned(temporary);
    }
}

Value Machine::evalCall(const IrExprCall& expr) {
    if ((expr.name == "__temporary" || expr.name == "__temporaryUnlessReturned") && expr.args.size() == 1) {
        Value value = evalExpr(expr.args.front());
        // An array of a type parameter's values does not say how they are destroyed: it goes without them.
        const IrTypeArray* array = irAs<IrTypeArray>(expr.type);
        if (array && irIs<IrTypeAny>(array->element)) return value;
        state().temporaries.emplace_back(value, expr.name != "__temporary");
        return value;
    }
    size_t mark = state().temporaries.size();
    try {
        Value value = evalCallValue(expr);
        if (state().temporaries.size() > mark) releaseTemporaries(mark, value);
        return value;
    } catch (...) {
        releaseTemporaries(mark, Value{});
        throw;
    }
}

Value Machine::evalCallValue(const IrExprCall& expr) {
    // `a ?? b` short-circuits: `b` runs only when `a` is null.
    if (expr.name == Intrinsics::NULL_COALESCE) {
        Value first = evalExpr(expr.args.at(0));
        if (!first.isNull()) return first;
        return evalExpr(expr.args.at(1));
    }
    if (expr.name == "__replace") {
        // The pack its owners share becomes the new one; what it was leaves with the old fields.
        Value place = evalExpr(expr.args[0]);
        Value value = evalExpr(expr.args[1]);
        std::shared_ptr<ValueMap> held = expectMap(place);
        std::shared_ptr<ValueMap> incoming = expectMap(value);
        if (held != incoming) {
            std::swap(*held, *incoming);
            destroyOwned(value);
        }
        return Value{};
    }
    // The statement's own local keeps the value until the statement is done; one of an earlier turn of a loop goes.
    if (expr.name == "__held") {
        Value value = evalExpr(expr.args[1]);
        destroyOwned(takeOwnedPlace(expr.args[0]));
        assignVar(cast<IrExprVar>(expr.args[0]).name, value);
        return value;
    }
    if (expr.name == "__take" || expr.name == "__lift" || expr.name == "__purge") {
        if (expr.args.size() != 1) raise(Throwable::IllegalArgument, expr.args.empty() ? "List is empty." : "List has more than one element.");
        if (expr.name == "__purge" && neverRead(expr.args.front())) return Value{};
        Value value = takeOwnedPlace(expr.args.front());
        if (expr.name == "__purge") {
            destroyOwned(value);
            return Value{};
        }
        return value;
    }
    // What is called comes first: an argument may put another closure in its place.
    Value called = expr.receiver ? evalExpr(expr.receiver) : Value{};
    // Arguments, a spread (arr...) spliced into its elements.
    std::vector<Value> args;
    std::vector<LentElement> elements;
    std::vector<size_t> transfers;
    try {
        for (size_t i = 0; i < expr.args.size(); i++) {
            const IrExpr& argExpr = expr.args[i];
            if (const IrExprSpread* spread = as<IrExprSpread>(argExpr)) {
                Value array = evalExpr(spread->array);
                if (array.kind() != ValueKind::List) raiseState("spread requires an array, got " + valueText(array));
                for (const Value& item : array.asList()->items) args.push_back(item);
            } else {
                if (std::optional<LentElement> element = lentElement(argExpr, (int32_t)args.size())) {
                    args.push_back(element->list->get(element->at));
                    elements.push_back(std::move(*element));
                } else {
                    args.push_back(evalExpr(argExpr));
                    if (expr.transfersAt(i)) transfers.push_back(args.size() - 1);
                }
            }
        }
    } catch (InterpError& error) {
        if (error.kind == Throwable::Thrown) {
            for (auto it = transfers.rbegin(); it != transfers.rend(); ++it) destroyOwned(args[*it]);
        }
        throw;
    }

    if (Intrinsics::isSimd(expr.name)) return vectorIntrinsic(expr.name, args, expr.type);
    if (expr.name == Intrinsics::BIT_CAST) return reinterpretBits(arg(args, 0), expr.type);

    const char* atomic = nullptr;
    for (const char* candidate : {"_atomicLoad", "_atomicStore", "_atomicAdd", "_atomicCas"}) {
        if (isIntrinsic(expr.name, candidate)) {
            atomic = candidate;
            break;
        }
    }
    if (atomic) {
        if (arg(args, 0).kind() != ValueKind::Pointer) raiseState("atomic operation needs an allocated word");
        const Pointer& pointer = *args[0].asPointer();
        std::lock_guard<std::recursive_mutex> hold(sync);
        int64_t old = expectLong(pointer.buffer->get(pointer.index));
        std::string op = atomic;
        if (op == "_atomicLoad") return longValue(old);
        if (op == "_atomicStore") {
            pointer.buffer->set(pointer.index, longValue(wrapInteger(IrTypes::intType(), expectLong(arg(args, 1)))));
            return unitValue();
        }
        if (op == "_atomicAdd") {
            int64_t sum = (int64_t)((uint64_t)old + (uint64_t)expectLong(arg(args, 1)));
            pointer.buffer->set(pointer.index, longValue(wrapInteger(IrTypes::intType(), sum)));
            return longValue(old);
        }
        bool matches = valueEquals(longValue(old), arg(args, 1));
        if (matches) pointer.buffer->set(pointer.index, longValue(wrapInteger(IrTypes::intType(), expectLong(arg(args, 2)))));
        return boolValue(matches);
    }

    // A value call `receiver(args)`: the receiver is a function value.
    if (expr.receiver) {
        if (called.kind() == ValueKind::Closure) return callLending(*called.asClosure(), args, expr.args, elements);
        raiseState("value is not callable: " + valueText(called));
    }

    const std::string& name = expr.name;
    auto typeTest = [this](const Value& value, const std::string& typeName) {
        static const char* const integers[] = {"Int",  "UInt", "Byte", "UByte", "Short", "UShort",
                                               "Long", "ULong", "Cent", "UCent", "ISize", "USize"};
        for (const char* integer : integers) {
            if (typeName == integer) return value.kind() == ValueKind::Long;
        }
        if (typeName == "Double" || typeName == "Float" || typeName == "Quad") return value.kind() == ValueKind::Double;
        if (typeName == "String") return value.kind() == ValueKind::String;
        if (typeName == "Bool") return value.kind() == ValueKind::Bool;
        if (typeName == "Char") return value.kind() == ValueKind::Char;
        if (value.kind() != ValueKind::Map) return false;
        const ValueMap& map = *value.asMap();
        const Value* type = map.findString("__type");
        const Value* tag = map.findString("__tag");
        bool typeIs = type && type->kind() == ValueKind::String && type->asString() == typeName;
        bool tagIs = tag && tag->kind() == ValueKind::String && tag->asString() == typeName;
        // A variant enum's value is the case its tag names, whatever the checker knows of its type.
        if (tag) return typeIs || tagIs;
        // A pack value is the pack it was built as; a spec the checker answers for.
        return typeIs || !type || !structNamed(typeName);
    };
    if (name == "__isCheck") {
        // `x is T`: any of the names the check lists (lowerIsCheck), perhaps none.
        Value value = arg(args, 0);
        for (size_t i = 1; i < args.size(); i++) {
            if (typeTest(value, expectString(args[i]))) return boolValue(true);
        }
        return boolValue(false);
    }
    if (name == "__alloc") {
        Value value = arg(args, 0);
        if (value.kind() != ValueKind::List) return allocated(asPointer(value));
        // The elements move into a buffer of their own: the array keeps its length, and nothing to destroy.
        std::shared_ptr<ValueList> source = value.asList();
        Value moved = listValue(std::vector<Value>(source->items));
        for (Value& item : source->items) {
            bool owns = item.kind() == ValueKind::Map || item.kind() == ValueKind::List || item.kind() == ValueKind::Closure || item.kind() == ValueKind::Pointer;
            if (owns) item = Value{};
        }
        return allocated(asPointer(moved));
    }
    if (name == "__allocBuffer") {
        // alloc T(count): `count` null slots, pointed at from index 0.
        int32_t count = (int32_t)expectLong(arg(args, 0));
        if (count < 0) raise(Throwable::IllegalArgument, "Illegal Capacity: " + str(count));
        auto pointer = std::make_shared<Pointer>();
        pointer->buffer = std::make_shared<ValueList>();
        pointer->buffer->items.resize((size_t)count);
        return allocated(pointer);
    }
    if (name == "__deref") return expectPointer(arg(args, 0))->value();
    if (name == "__derefAssign") {
        expectPointer(arg(args, 0))->setValue(arg(args, 1));
        return Value{};
    }
    if (name == "__ptrAdd" || name == "__ptrSub") {
        const Pointer& ptr = *expectPointer(arg(args, 0));
        int32_t n = (int32_t)expectLong(arg(args, 1));
        auto moved = std::make_shared<Pointer>();
        moved->buffer = ptr.buffer;
        moved->index = name == "__ptrAdd" ? ptr.index + n : ptr.index - n;
        return pointerValue(moved);
    }
    if (name == "__ptrDiff") {
        const Pointer& a = *expectPointer(arg(args, 0));
        const Pointer& b = *expectPointer(arg(args, 1));
        return longValue((int64_t)(a.index - b.index));
    }
    if (name == "__isolated") return deepCopy(arg(args, 0));
    if (name == "__blockCopy" || name == "__blockLike") {
        if (arg(args, 0).kind() != ValueKind::Pointer) return listValue(std::vector<Value>(arg(args, 0).asList()->items));
        const Pointer& pointer = *arg(args, 0).asPointer();
        auto copy = std::make_shared<Pointer>();
        copy->buffer = std::make_shared<ValueList>();
        copy->buffer->items = pointer.buffer->items;
        if (name == "__blockLike") copy->buffer->items.assign(pointer.buffer->items.size(), Value{});
        copy->index = pointer.index;
        return allocated(copy);
    }
    if (name == "__blockSlots") return longValue((int64_t)expectPointer(arg(args, 0))->buffer->items.size());
    if (name == "__cellResult") return arg(args, 0);
    // A heap cell the interpreter never made: nothing to give up.
    if (name == "__dropCell") return unitValue();
    // Every element of a list here is a value of its own.
    if (name == "__elementBytes") return longValue(0);
    if (name == "__inject") {
        std::string typeName = expectString(arg(args, 0));
        Singleton* one;
        {
            std::lock_guard<std::recursive_mutex> hold(sync);
            one = &singletons[typeName];
            if (!one->value.isNull()) return one->value;
        }
        std::string factoryName = "__singleton_" + removePrefix(typeName, "__");
        const IrFunction* factory = function(factoryName);
        if (!factory) raiseState("No singleton factory for '" + typeName + "' - is it declared as `solo`?");
        // The first task that asks for it builds it; the others wait for that.
        if (!takeTurn(one->turn)) raisePanic(injectsItself(typeName));
        struct Ending {
            Machine& machine;
            Turn& turn;
            ~Ending() { machine.endTurn(turn); }
        } ending{*this, one->turn};
        {
            std::lock_guard<std::recursive_mutex> hold(sync);
            if (!one->value.isNull()) return one->value;
        }
        Value instance = executeFunction(*factory, {});
        std::lock_guard<std::recursive_mutex> hold(sync);
        one->value = instance;
        return instance;
    }
    if (name == "__dbg") {
        // A debug build's line marker: a debugger attached here pauses until it returns.
        if (config.debugHost) {
            Value line = firstOrNull(args);
            config.debugHost(line.kind() == ValueKind::Long ? (int32_t)line.asLong() : 0, snapshotLocals());
        }
        return Value{};
    }
    if (isIntrinsic(name, "print") || isIntrinsic(name, "println")) {
        Value value = firstOrNull(args);
        std::string text = expr.args.empty() ? formatValue(value) : formatTyped(value, typeOf(expr.args.front()));
        write(isIntrinsic(name, "println") ? text + "\n" : text, text);
        return Value{};
    }
    if (name == "__panic") raisePanic(formatValue(firstOrNull(args)));
    if (isIntrinsic(name, "toString")) {
        Value value = firstOrNull(args);
        return stringValue(expr.args.empty() ? formatValue(value) : formatTyped(value, typeOf(expr.args.front())));
    }

    if (isIntrinsic(name, "_ioReadByte")) {
        int byte = std::fgetc(stdin);
        return longValue(byte == EOF ? (std::ferror(stdin) ? -2 : -1) : byte);
    }
    if (isIntrinsic(name, "_ioFlush") || isIntrinsic(name, "_ioWriteByte") || isIntrinsic(name, "_ioWrite")) {
        int64_t channel = expectLong(arg(args, 0));
        if (channel != 1 && channel != 2) return boolValue(false);
        FILE* file = channel == 1 ? stdout : stderr;
        if (isIntrinsic(name, "_ioFlush")) return boolValue(std::fflush(file) == 0);
        std::string text = isIntrinsic(name, "_ioWriteByte") ? std::string(1, (char)expectLong(arg(args, 1))) : expectString(arg(args, 1));
        if (channel == 2) return boolValue(std::fwrite(text.data(), 1, text.size(), file) == text.size());
        write(text, text);
        return boolValue(!std::ferror(file));
    }

    // std.os: the process and its surroundings.
    if (isIntrinsic(name, "envVar")) return stringValue(osEnvVar(expectString(arg(args, 0))).value_or(""));
    if (isIntrinsic(name, "hasEnvVar")) return boolValue(osEnvVar(expectString(arg(args, 0))).has_value());
    if (isIntrinsic(name, "setEnvVar")) {
        const std::string& key = expectString(arg(args, 0));
        return boolValue(osSetEnvVar(key, expectString(arg(args, 1))));
    }
    if (isIntrinsic(name, "currentDirectory")) return stringValue(osCurrentDirectory());
    if (isIntrinsic(name, "changeDirectory")) return boolValue(osChangeDirectory(expectString(arg(args, 0))));
    if (isIntrinsic(name, "processId")) return longValue(osProcessId());
    // std.filesystem: each bridge reports failure as the name of a FileError variant in its first slot.
    if (isIntrinsic(name, "_fsRead")) {
        FsOutcome<std::string> result = fsReadText(expectString(arg(args, 0)));
        // Error name, newline, contents.
        return stringValue(result.error.value_or("") + "\n" + result.value.value_or(""));
    }
    if (isIntrinsic(name, "_fsReadBytes")) {
        FsOutcome<std::string> result = fsReadBytes(expectString(arg(args, 0)));
        if (!result.value) return listValue(std::vector<Value>{longValue(1)});
        std::vector<Value> out;
        out.reserve(result.value->size() + 1);
        out.push_back(longValue(0));
        for (char byte : *result.value) out.push_back(longValue((int8_t)byte));
        return listValue(std::move(out));
    }
    if (isIntrinsic(name, "_fsWrite")) {
        const std::string& path = expectString(arg(args, 0));
        const std::string& content = expectString(arg(args, 1));
        return stringValue(fsWriteText(path, content, expectBool(arg(args, 2))).value_or(""));
    }
    if (isIntrinsic(name, "_fsList")) {
        FsOutcome<std::vector<std::string>> result = fsList(expectString(arg(args, 0)));
        std::vector<Value> out{stringValue(result.error.value_or(""))};
        if (result.value) {
            for (const std::string& entry : *result.value) out.push_back(stringValue(entry));
        }
        return listValue(std::move(out));
    }
    if (isIntrinsic(name, "_fsStat")) {
        FsOutcome<FsInfo> result = fsStat(expectString(arg(args, 0)));
        if (!result.value) {
            return listValue(std::vector<Value>{stringValue(result.error.value_or("ReadFailed")), stringValue(""), stringValue(""),
                                                stringValue(""), stringValue("")});
        }
        const FsInfo& info = *result.value;
        return listValue(std::vector<Value>{stringValue(""), stringValue(info.kind), stringValue(str((long long)info.size)),
                                            stringValue(str((long long)info.modifiedSeconds)),
                                            stringValue(str((long long)info.modifiedNanoseconds))});
    }
    if (isIntrinsic(name, "_fsExists")) return boolValue(fsExists(expectString(arg(args, 0))));
    if (isIntrinsic(name, "_fsMutate")) {
        const std::string& op = expectString(arg(args, 0));
        const std::string& from = expectString(arg(args, 1));
        return stringValue(fsMutate(op, from, expectString(arg(args, 2))).value_or(""));
    }
    if (isIntrinsic(name, "_fsPathQuery")) {
        const std::string& argument = expectString(arg(args, 1));
        const std::string& query = expectString(arg(args, 0));
        FsOutcome<std::string> result = query == "canonical"                  ? fsCanonical(argument)
                                        : query == "temporaryDirectory"       ? fsTemporaryDirectory()
                                        : query == "createTemporaryDirectory" ? fsCreateTemporaryDirectory(argument)
                                                                              : FsOutcome<std::string>::failed("Unsupported");
        return listValue(std::vector<Value>{stringValue(result.error.value_or("")), stringValue(result.value.value_or(""))});
    }
    if (isIntrinsic(name, "_commandParts")) {
        OsCommandResult result = osRunCommand(expectString(arg(args, 0)));
        // Exit code, started, output: one per line, output last as the only one with newlines.
        return stringValue(str(result.exitCode) + "\n" + (result.started ? "true" : "false") + "\n" + result.output);
    }
    // A `String` is counted and indexed in code points, as LLVM and WebAssembly count its UTF-8.
    if (isIntrinsic(name, "stringLength")) return longValue(codePointCount(expectString(arg(args, 0))));
    if (isIntrinsic(name, "charAt")) {
        const std::string& text = expectString(arg(args, 0));
        int32_t index = expectNumber(arg(args, 1)).toInt();
        std::vector<int32_t> codes = codePoints(text);
        return charValue(codes[(size_t)slot(longValue(index), (int32_t)codes.size())]);
    }
    if (isIntrinsic(name, "substring")) {
        const std::string& text = expectString(arg(args, 0));
        int32_t start = expectNumber(arg(args, 1)).toInt();
        int32_t end = expectNumber(arg(args, 2)).toInt();
        int32_t count = codePointCount(text);
        if (start < 0 || end > count || start > end) {
            raisePanic("substring " + str(start) + "..<" + str(end) + " out of bounds for size " + str(count));
        }
        size_t from = codePointOffset(text, start);
        size_t to = codePointOffset(text, end);
        return stringValue(text.substr(from, to - from));
    }
    if (isIntrinsic(name, "ord")) return longValue(expectChar(arg(args, 0)));
    if (isIntrinsic(name, "chr")) return charValue(expectNumber(arg(args, 0)).toInt());
    if (isIntrinsic(name, "isDigit")) {
        int32_t code = expectChar(arg(args, 0));
        return boolValue(code >= '0' && code <= '9');
    }
    // Low-level string intrinsics behind std.string's free functions.
    if (isIntrinsic(name, "startsWith")) {
        const std::string& text = expectString(arg(args, 0));
        return boolValue(startsWith(text, expectString(arg(args, 1))));
    }
    if (isIntrinsic(name, "endsWith")) {
        const std::string& text = expectString(arg(args, 0));
        return boolValue(endsWith(text, expectString(arg(args, 1))));
    }
    if (isIntrinsic(name, "contains")) {
        const std::string& text = expectString(arg(args, 0));
        return boolValue(text.find(expectString(arg(args, 1))) != std::string::npos);
    }
    if (isIntrinsic(name, "indexOf")) {
        const std::string& text = expectString(arg(args, 0));
        size_t at = text.find(expectString(arg(args, 1)));
        if (at == std::string::npos) return longValue(-1);
        return longValue(codePointCount(std::string_view(text).substr(0, at)));
    }
    if (isIntrinsic(name, "toChars")) {
        std::vector<Value> out;
        for (int32_t code : codePoints(expectString(arg(args, 0)))) out.push_back(charValue(code));
        return listValue(std::move(out));
    }
    if (isIntrinsic(name, "fromChars")) {
        const Value& chars = arg(args, 0);
        if (chars.kind() != ValueKind::List) raiseCast(chars, Expected::ElementList);
        std::u16string units;
        for (const Value& c : chars.asList()->items) units += decodeWtf8(codePointText(expectChar(c)));
        return stringValue(encodeUtf8(units));
    }
    if (isIntrinsic(name, "isAlpha")) {
        int32_t code = expectChar(arg(args, 0));
        return boolValue((code >= 'A' && code <= 'Z') || (code >= 'a' && code <= 'z'));
    }
    // `Array::fill<T>(count)`: `count` slots holding T's zero value.
    if (isIntrinsic(name, "Array_fill")) {
        int32_t count = expectNumber(arg(args, 0)).toInt();
        Value zero;
        if (const IrTypeArray* array = irAs<IrTypeArray>(expr.type)) {
            switch (array->element.kind()) {
                case IrTypeKind::Integer:
                case IrTypeKind::ISize:
                case IrTypeKind::USize: zero = longValue(0); break;
                case IrTypeKind::Double:
                case IrTypeKind::Float: zero = doubleValue(0.0); break;
                case IrTypeKind::String: zero = stringValue(""); break;
                case IrTypeKind::Bool: zero = boolValue(false); break;
                case IrTypeKind::Char: zero = charValue(0); break;
                default: break;
            }
        }
        if (count < 0) raise(Throwable::IllegalArgument, "Illegal Capacity: " + str(count));
        return listValue(std::vector<Value>((size_t)count, zero));
    }
    if (isIntrinsic(name, "async")) {
        Value thunk = firstOrNull(args);
        if (thunk.kind() != ValueKind::Closure) raiseState("async expects a task body");
        std::shared_ptr<Closure> closure = thunk.asClosure();
        auto handle = std::make_shared<TaskHandle>();
        handle->job = startTask(childState(), [this, closure] { return invokeClosure(*closure); });
        return taskValue(handle);
    }
    if (isIntrinsic(name, "concurrency_cancel")) {
        Value task = firstOrNull(args);
        if (task.kind() == ValueKind::Task) task.asTask()->job->cancelled = true;
        return Value{};
    }
    if (name == "__delay") {
        // Cooperative: the task gives up its time, so the others make progress.
        Value v = firstOrNull(args);
        int64_t ms = 0;
        if (v.kind() == ValueKind::Long) ms = v.asLong();
        else if (v.kind() == ValueKind::Double) ms = doubleToLong(v.asDouble());
        if (ms > 0) delayFor(ms);
        return Value{};
    }

    if (const IrFunction* func = function(name)) {
        if (func->isTask) {
            auto handle = std::make_shared<TaskHandle>();
            handle->job = startTask(childState(), [this, func, args] { return executeFunction(*func, args); });
            return taskValue(handle);
        }
        return callLending(*func, args, expr.args, elements);
    }

    // A lambda stored in a variable.
    Value callee = lookupVar(name);
    if (callee.kind() == ValueKind::Closure) return callLending(*callee.asClosure(), args, expr.args, elements);
    // A `bridge` function the interpreter can run itself (C math, the clocks).
    if (std::optional<Value> result = callExtern(name, args)) return *result;
    raiseState("Undefined function: " + name);
}

// -- Tasks -------------------------------------------------------------------------------------

/** A child state: a snapshot of the current scopes, with thread-locals initialized afresh. */
ExecState Machine::childState() {
    ExecState& current = state();
    ExecState child;
    child.scopes = current.scopes;
    child.reactiveOwners = current.reactiveOwners;
    std::vector<std::pair<std::string_view, IrExpr>> inits;
    {
        std::lock_guard<std::recursive_mutex> hold(sync);
        inits = threadLocalInits;
    }
    for (const auto& [name, init] : inits) child.threadLocals->add(name, evalExpr(init));
    return child;
}

struct TaskStart {
    Machine* machine = nullptr;
    std::shared_ptr<Job> job;
    ExecState state;
    std::function<Value()> body;
};

void* taskThread(void* context) {
    std::unique_ptr<TaskStart> start(static_cast<TaskStart*>(context));
    initStackGuard(TASK_STACK);
    currentState = &start->state;
    Machine& machine = *start->machine;
    std::shared_ptr<Job> job = start->job;
    std::optional<InterpError> failure;
    Value result;
    try {
        result = start->body();
    } catch (InterpError& e) {
        failure = e;
    } catch (CompileFailure& e) {
        failure = InterpError{e.kind == FailureKind::StackOverflow ? Throwable::StackOverflow : Throwable::IllegalState,
                              e.message, {}};
    }
    if (failure && failure->kind != Throwable::Cancellation) {
        // A failed task fails the run: the other tasks are cancelled.
        std::lock_guard<std::recursive_mutex> hold(machine.sync);
        if (!machine.rootFailure) machine.rootFailure = failure;
        machine.rootJob->cancelled = true;
    }
    {
        std::lock_guard<std::mutex> hold(job->lock);
        job->result = std::move(result);
        job->failure = std::move(failure);
        job->done = true;
    }
    job->finished.notify_all();
    currentState = nullptr;
    start.reset();
    return nullptr;
}

std::shared_ptr<Job> Machine::startTask(ExecState child, std::function<Value()> body) {
    // Written once, by the run's own thread while it is the only one.
    if (!concurrent) concurrent = true;
    auto job = std::make_shared<Job>();
    child.job = job;
    auto* start = new TaskStart{this, job, std::move(child), std::move(body)};
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, TASK_STACK);
    std::lock_guard<std::recursive_mutex> hold(sync);
    int created = pthread_create(&job->thread, &attributes, taskThread, start);
    pthread_attr_destroy(&attributes);
    if (created != 0) {
        delete start;
        raiseState("cannot start a task");
    }
    tasks.push_back(job);
    return job;
}

void Machine::checkCancelled() {
    ExecState& st = state();
    if (config.reload && config.reload->stopping) {
        if (st.unwindingForReload) return;
        st.unwindingForReload = true;
        raise(Throwable::Cancellation, "watched program stopped");
    }
    if ((st.job && st.job->cancelled) || rootJob->cancelled) {
        raise(Throwable::Cancellation, st.job == rootJob ? "BlockingCoroutine was cancelled" : "DeferredCoroutine was cancelled");
    }
}

namespace {

/** Says, while it lives, that task [waiting] waits for another. */
struct WaitMark {
    WaitMark(Job& waiting, const Job* awaited) : waiting(waiting) { waiting.waitsFor = awaited; }
    ~WaitMark() { waiting.waitsFor = nullptr; }
    Job& waiting;
};

}  // namespace

/**
 * Waits until nobody has [turn], then takes it for this task, which ends it with
 * endTurn. False when that would never be: this task has it already, or the one
 * that has it waits for this task, directly or through others.
 */
bool Machine::takeTurn(Turn& turn) {
    Job& mine = *state().job;
    auto waitsForMe = [&](const Job* job) {
        size_t longest;
        {
            std::lock_guard<std::recursive_mutex> hold(sync);
            longest = tasks.size() + 1;
        }
        // Tasks further on may be found waiting in a ring, which this one is no part of.
        for (size_t i = 0; job && i < longest; i++) {
            if (job == &mine) return true;
            job = job->waitsFor;
        }
        return false;
    };
    std::unique_lock<std::mutex> hold(turns, std::defer_lock);
    if (concurrent) hold.lock();
    while (turn.holder) {
        if (waitsForMe(turn.holder)) return false;
        // Another task has it, so the run is concurrent and the lock held.
        WaitMark mark(mine, turn.holder);
        turnEnded.wait_for(hold, std::chrono::milliseconds(5));
        checkCancelled();
    }
    turn.holder = &mine;
    return true;
}

void Machine::endTurn(Turn& turn) {
    // The work may have started the run's first task.
    if (!concurrent) {
        turn.holder = nullptr;
        return;
    }
    {
        std::lock_guard<std::mutex> hold(turns);
        turn.holder = nullptr;
    }
    turnEnded.notify_all();
}

Value Machine::awaitJob(const std::shared_ptr<Job>& job) {
    {
        std::unique_lock<std::mutex> hold(job->lock);
        while (!job->done) {
            hold.unlock();
            checkCancelled();
            hold.lock();
            WaitMark mark(*state().job, job.get());
            job->finished.wait_for(hold, std::chrono::milliseconds(5));
        }
    }
    if (job->failure) throw *job->failure;
    if (job->cancelled) raise(Throwable::Cancellation, "DeferredCoroutine was cancelled");
    return job->result;
}

void Machine::delayFor(int64_t milliseconds) {
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (true) {
        checkCancelled();
        auto now = std::chrono::steady_clock::now();
        if (now >= until) break;
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - now);
        std::this_thread::sleep_for(left < std::chrono::milliseconds(5) ? left : std::chrono::milliseconds(5));
    }
}

/** Runs a closure with its captured scopes and returns its result. */
Value Machine::invokeClosure(const Closure& closure, const std::vector<Value>& args) {
    static const std::string name = "__closure";
    ExecState& st = state();
    std::vector<ScopeRef> saved = std::move(st.scopes);
    st.scopes = closure.capturedScopes;
    UsingCode active(closure.code);
    // It may be replaced while it runs: what it captured stays until it is done.
    std::shared_ptr<ClosureLifetime> captured = closure.lifetime && closure.lifetime->captures->first() ? closure.lifetime : nullptr;
    if (captured) {
        std::lock_guard<std::recursive_mutex> hold(sync);
        captured->references++;
    }
    try {
        Value result = executeFunction(Callable{name, *closure.params, closure.returnType, *closure.body, false, false}, args);
        st.scopes = std::move(saved);
        if (captured) releaseCaptures(*captured);
        return result;
    } catch (...) {
        st.scopes = std::move(saved);
        if (captured) releaseCaptures(*captured);
        throw;
    }
}

// -- Text --------------------------------------------------------------------------------------

/**
 * [value] rendered as a value of [type]. Every integer is held as a 64-bit
 * value, so an unsigned one is read back at its own width.
 */
std::string Machine::formatTyped(const Value& value, const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    IrType declared = nullable ? nullable->inner : type;
    if (value.kind() != ValueKind::Long) return formatValue(value);
    int32_t bits;
    const IrTypeInteger* integer = irAs<IrTypeInteger>(declared);
    if (integer && !integer->isSigned) {
        bits = integer->bits;
    } else if (isType(declared, IrTypes::usize())) {
        bits = 64;
    } else {
        return formatValue(value);
    }
    if (bits > 64) return formatValue(value);
    uint64_t raw = (uint64_t)value.asLong();
    uint64_t unsignedValue = bits == 64 ? raw : raw & (((uint64_t)1 << bits) - 1);
    return unsignedText(unsignedValue);
}

std::string Machine::formatValue(const Value& value) {
    switch (value.kind()) {
        case ValueKind::Map: return formatMapValue(*value.asMap());
        default: return valueText(value);
    }
}

std::string Machine::formatMapValue(const ValueMap& value) {
    std::optional<std::string> internalType = value.typeName();
    if (!internalType || !isTupleStruct(*internalType)) {
        return valueText(Value{std::shared_ptr<ValueMap>(std::shared_ptr<ValueMap>{}, const_cast<ValueMap*>(&value))});
    }
    std::vector<Value> values;
    if (const IrTopLevelStruct* s = structNamed(*internalType)) {
        for (const IrField& field : s->fields) values.push_back(value.getString(field.name));
    } else {
        for (const auto& [key, fieldValue] : value.entries) {
            if (key.kind() == ValueKind::String && key.asString() == "__type") continue;
            values.push_back(fieldValue);
        }
    }
    std::string out = tupleTypeName(*internalType) + "(";
    for (size_t i = 0; i < values.size(); i++) {
        if (i > 0) out += ", ";
        out += formatStructuredValue(values[i]);
    }
    return out + ")";
}

std::string Machine::formatStructuredValue(const Value& value) {
    switch (value.kind()) {
        case ValueKind::Null: return "null";
        case ValueKind::String: return quoteValue(value.asString());
        case ValueKind::Char: return quoteValue(codePointText(value.asChar()));
        case ValueKind::Map: return formatMapValue(*value.asMap());
        default: return valueText(value);
    }
}

std::string Machine::quoteValue(const std::string& value) {
    std::string out = "\"";
    for (char c : value) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    return out + "\"";
}

std::string Machine::tupleTypeName(const std::string& internalName, const std::vector<std::string>& visiting) {
    for (const std::string& v : visiting) {
        if (v == internalName) return internalName;
    }
    const IrTopLevelStruct* s = structNamed(internalName);
    if (!s) return internalName;
    std::vector<std::string> nextVisiting = visiting;
    nextVisiting.push_back(internalName);
    std::string qualifiedName = s->namespace_ ? *s->namespace_ + "::Tuple" : "Tuple";
    std::string out = qualifiedName + "<";
    for (size_t i = 0; i < s->fields.size(); i++) {
        if (i > 0) out += ", ";
        out += sourceTypeName(s->fields[i].type, nextVisiting);
    }
    return out + ">";
}

bool Machine::isTupleStruct(const std::string& name) {
    const IrTopLevelStruct* s = structNamed(name);
    if (!s || s->fields.size() < 2) return false;
    for (size_t i = 0; i < s->fields.size(); i++) {
        if (s->fields[i].name != str((long long)i)) return false;
    }
    return true;
}

std::string Machine::sourceTypeName(const IrType& type, const std::vector<std::string>& visiting) {
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) {
        return isTupleStruct(named->name) ? tupleTypeName(named->name, visiting) : named->name;
    }
    return toString(type);
}

/** An independent deep copy of [value] (for `.clone()`). */
Value Machine::deepCopy(const Value& value) {
    switch (value.kind()) {
        case ValueKind::Closure: {
            const Closure& closure = *value.asClosure();
            {
                std::lock_guard<std::recursive_mutex> hold(sync);
                closure.lifetime->references++;
            }
            auto copy = std::make_shared<Closure>();
            copy->code = closure.code;
            copy->params = closure.params;
            copy->body = closure.body;
            copy->capturedScopes = closure.capturedScopes;
            copy->returnType = closure.returnType;
            copy->places = closure.places;
            copy->lifetime = closure.lifetime;
            return closureValue(copy);
        }
        case ValueKind::List: {
            std::vector<Value> items;
            for (const Value& item : value.asList()->items) items.push_back(deepCopy(item));
            return listValue(std::move(items));
        }
        case ValueKind::Map: {
            auto copy = std::make_shared<ValueMap>();
            for (const auto& [key, item] : value.asMap()->entries) copy->put(key, deepCopy(item));
            return mapValue(copy);
        }
        // A pointer a pack owns is copied with its block by the program (see ValueCopies); any other leads where it did.
        default: return value;
    }
}

/** Writes program output, [text], to the sink, or keeps it for interpret to return; the listener is told of it as [line]. */
void Machine::write(const std::string& text, const std::string& line) {
    std::lock_guard<std::mutex> hold(writing);
    if (config.outputSink) config.outputSink(text);
    else output = concatText(output, text);
    if (config.outputListener) config.outputListener(line);
}

/**
 * The position [index] names in a run of [size] elements, or a panic. The
 * index is checked as the 64-bit value it is: narrowing it first would turn
 * `2^32 + 1` into `1`.
 */
int32_t Machine::slot(const Value& index, int32_t size) {
    int64_t at = expectLong(index);
    if (at < 0 || at >= size) {
        raisePanic("index " + str((long long)at) + " out of bounds for size " + str(size));
    }
    return (int32_t)at;
}

/** A pointer to [value]: a list is pointed into directly, anything else gets a buffer of its own. */
std::shared_ptr<Pointer> Machine::asPointer(const Value& value) {
    auto pointer = std::make_shared<Pointer>();
    if (value.kind() == ValueKind::List) {
        pointer->buffer = value.asList();
    } else {
        pointer->buffer = std::make_shared<ValueList>();
        pointer->buffer->items.push_back(value);
    }
    return pointer;
}

}  // namespace

std::string IrInterpreter::interpret(const IrProgram& program) {
    Machine machine(*this);
    return machine.interpret(program);
}

std::vector<TestResult> IrInterpreter::runTests(const IrProgram& program) {
    std::vector<TestResult> results;
    for (const IrTopLevel& item : program.items) {
        const IrTopLevelTest* test = as<IrTopLevelTest>(item);
        if (!test) continue;
        // One of its own for each, as natively each is a process of its own.
        Machine machine(*this);
        results.push_back(machine.runTest(program, *test));
    }
    return results;
}

}  // namespace azora
