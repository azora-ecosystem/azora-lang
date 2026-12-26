// LlvmCodegen: the runtime helpers a module uses, emitted after its functions
// so that string-constant ids are stable.
#include "backend/llvm_codegen.h"

#include "backend/llvm_utf8_runtime.h"
#include "backend/quad_runtime.h"
#include "base/text.h"

namespace azora {

/**
 * [declaration], of a C function the runtime calls. The runtime's declaration
 * is the symbol's only one: a `bridge` to the same function is not declared again.
 */
std::string LlvmCodegen::runtimeDeclaration(const std::string& declaration) {
    size_t symbol = declaration.find('@') + 1;
    runtimeDeclared.insert(declaration.substr(symbol, declaration.find('(', symbol) - symbol));
    return declaration;
}

std::string LlvmCodegen::buildRuntimeHelpers() {
    std::string sb;

    buildStringIntrinsics(sb);
    // The UTF-8 runtime reports an index or slice outside its string.
    if (usesUtf8) {
        usesIndexFail = true;
        usesPrintf = true;
        usesAbort = true;
    }

    if (usesQuad) {
        sb += "; runtime: Quad arithmetic\n";
        sb += QuadRuntime::llvm;
        sb += "\n";
        intrinsicDeclarations.add(QuadRuntime::llvmDeclaration);
    }

    if (usesTextKeep || usesTextReplace) usesAllocatorRuntime = true;
    if (usesMainArguments) usesAllocatorRuntime = usesStrCopy = true;

    // Values created by language helpers follow the active allocation scope.
    // Runtime bookkeeping is handled separately with __azora_alloc_raw.
    if (usesStrConcat || usesStrCopy || usesStrRepeat || usesArrayGrow || usesArrayFill || usesElements || usesMapGrow || usesIntToStr || usesUintToStr ||
        usesUtf8) {
        usesAllocatorRuntime = true;
    }

    if (usesIndexFail) {
        usesPrintf = true;
        usesAbort = true;
        std::string fmt = addTextConstant("panic: index %lld out of bounds for size %lld\n");
        sb += "; runtime: an index outside its array\n";
        sb += "define void @__azora_index_fail(i64 %index, i64 %size) noreturn {\n";
        sb += "entry:\n";
        sb += "  %fmt = bitcast i8* " + fmt + " to i8*\n";
        sb += "  %r = call i32 (i8*, ...) @printf(i8* %fmt, i64 %index, i64 %size)\n";
        sb += "  call void @__azora_abort()\n";
        sb += "  unreachable\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesIsCheck) {
        // `x is Variant`: a slot carries its variant name as its first (`i8*`)
        // field; compare it to the requested tag. Null-safe (a null slot never
        // matches), which also covers the not-yet-modelled slot payloads.
        sb += "; runtime: slot variant tag check\n";
        sb += "define i1 @__isCheck(i8* %slot, i8* %tag) {\n";
        sb += "entry:\n";
        sb += "  %isnull = icmp eq i8* %slot, null\n";
        sb += "  br i1 %isnull, label %nomatch, label %check\n";
        sb += "check:\n";
        sb += "  %tagpp = bitcast i8* %slot to i8**\n";
        sb += "  %slottag = load i8*, i8** %tagpp\n";
        sb += "  %c = call i32 @strcmp(i8* %slottag, i8* %tag)\n";
        sb += "  %eq = icmp eq i32 %c, 0\n";
        sb += "  ret i1 %eq\n";
        sb += "nomatch:\n";
        sb += "  ret i1 0\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesNullableStrEq) {
        sb += "; runtime: text equality where a side may be null\n";
        sb += "define i1 @__azora_nullable_str_eq(i8* %a, i8* %b) {\n";
        sb += "entry:\n";
        sb += "  %noa = icmp eq i8* %a, null\n";
        sb += "  %nob = icmp eq i8* %b, null\n";
        sb += "  %missing = or i1 %noa, %nob\n";
        sb += "  br i1 %missing, label %absent, label %check\n";
        sb += "check:\n";
        sb += "  %c = call i32 @strcmp(i8* %a, i8* %b)\n";
        sb += "  %eq = icmp eq i32 %c, 0\n";
        sb += "  ret i1 %eq\n";
        sb += "absent:\n";
        sb += "  %neither = and i1 %noa, %nob\n";
        sb += "  ret i1 %neither\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesAllocatorRuntime) {
        buildSmallBlocks(sb);
        sb += trimIndent(R"LL(
; runtime: allocation headers retain the concrete destructor across erased generic calls.
; Header alignment is sixteen bytes and the payload keeps malloc alignment. The header's
; second word is what the destructor is given in its low 40 bits, and the block's class
; in the 8 above them.
define i8* @__azora_alloc_raw(i64 %size) {
entry:
  %total = add i64 %size, 16
  %overflow = icmp ult i64 %total, %size
  br i1 %overflow, label %oom, label %allocate
oom:
  call void @__azora_abort()
  unreachable
allocate:
  %base = call i8* @__azora_block(i64 %total)
  %drop = bitcast i8* %base to void (i8*, i64)**
  store void (i8*, i64)* null, void (i8*, i64)** %drop
  %small = icmp ule i64 %total, 256
  %rounded = add i64 %total, 15
  %steps = lshr i64 %rounded, 4
  %class = select i1 %small, i64 %steps, i64 0
  %word = shl i64 %class, 40
  %word.raw = getelementptr inbounds i8, i8* %base, i64 8
  %word.slot = bitcast i8* %word.raw to i64*
  store i64 %word, i64* %word.slot
  %payload = getelementptr inbounds i8, i8* %base, i64 16
  ret i8* %payload
}
define i8* @__azora_alloc(i64 %size) {
entry:
  %p = call i8* @__azora_alloc_raw(i64 %size)
  ret i8* %p
}
define void @__azora_set_drop(i8* %ptr, void (i8*, i64)* %destroy, i64 %count) {
entry:
  %isnull = icmp eq i8* %ptr, null
  br i1 %isnull, label %end, label %set
set:
  %base = getelementptr inbounds i8, i8* %ptr, i64 -16
  %slot = bitcast i8* %base to void (i8*, i64)**
  store void (i8*, i64)* %destroy, void (i8*, i64)** %slot
  %word.raw = getelementptr inbounds i8, i8* %base, i64 8
  %word.slot = bitcast i8* %word.raw to i64*
  %word = load i64, i64* %word.slot
  %kept = and i64 %word, -1099511627776
  %counted = or i64 %kept, %count
  store i64 %counted, i64* %word.slot
  br label %end
end:
  ret void
}
define void @__azora_set_array_drop(i8* %ptr, void (i8*, i64)* %destroy) {
entry:
  %isnull = icmp eq i8* %ptr, null
  br i1 %isnull, label %end, label %set
set:
  %base = getelementptr inbounds i8, i8* %ptr, i64 -16
  %slot = bitcast i8* %base to void (i8*, i64)**
  store void (i8*, i64)* %destroy, void (i8*, i64)** %slot
  br label %end
end:
  ret void
}
define void @__azora_release(i8* %ptr) {
entry:
  %isnull = icmp eq i8* %ptr, null
  br i1 %isnull, label %end, label %release
release:
  %base = getelementptr inbounds i8, i8* %ptr, i64 -16
  %word.raw = getelementptr inbounds i8, i8* %base, i64 8
  %word.slot = bitcast i8* %word.raw to i64*
  %word = load i64, i64* %word.slot
  %above = lshr i64 %word, 40
  %class = and i64 %above, 255
  call void @__azora_block_free(i8* %base, i64 %class)
  br label %end
end:
  ret void
}
; What is freed may be a text (see `__azora_text_keep`): a constant, at an odd address, stays,
; and one with more owners only loses one.
define void @__azora_free(i8* %ptr) {
entry:
  %address = ptrtoint i8* %ptr to i64
  %low = and i64 %address, 1
  %constant = icmp ne i64 %low, 0
  %none = icmp eq i8* %ptr, null
  %nothing = or i1 %none, %constant
  br i1 %nothing, label %end, label %viewcheck
viewcheck:
  ; No allocation has class 255. A retained spec view belongs to the pack it shows.
  %marker.raw = getelementptr i8, i8* %ptr, i64 -8
  %marker.slot = bitcast i8* %marker.raw to i64*
  %marker = load i64, i64* %marker.slot
  %view = icmp eq i64 %marker, -1
  br i1 %view, label %shown, label %dropcheck
shown:
  %data.raw = getelementptr i8, i8* %ptr, i64 8
  %data.slot = bitcast i8* %data.raw to i8**
  %data = load i8*, i8** %data.slot
  tail call void @__azora_free(i8* %data)
  ret void
dropcheck:
  %base = getelementptr inbounds i8, i8* %ptr, i64 -16
  %slot = bitcast i8* %base to void (i8*, i64)**
  %destroy = load atomic void (i8*, i64)*, void (i8*, i64)** %slot unordered, align 8
  %hasdrop = icmp ne void (i8*, i64)* %destroy, null
  %word.raw = getelementptr inbounds i8, i8* %base, i64 8
  %word.slot = bitcast i8* %word.raw to i64*
  %word = load i64, i64* %word.slot
  %above = lshr i64 %word, 40
  %class = and i64 %above, 255
  br i1 %hasdrop, label %special, label %release
special:
  %bits = ptrtoint void (i8*, i64)* %destroy to i64
  %shared = icmp slt i64 %bits, 0
  br i1 %shared, label %oneless, label %destroyvalue
oneless:
  %owners = bitcast i8* %base to i64*
  %before = atomicrmw add i64* %owners, i64 1 acq_rel
  %last = icmp sge i64 %before, 0
  br i1 %last, label %release, label %end
destroyvalue:
  store void (i8*, i64)* null, void (i8*, i64)** %slot
  %count = and i64 %word, 1099511627775
  call void %destroy(i8* %ptr, i64 %count)
  br label %release
release:
  call void @__azora_block_free(i8* %base, i64 %class)
  br label %end
end:
  ret void
}
)LL");
        sb += "\n";
        if (usesDeferList) {
            sb += trimIndent(R"LL(
; runtime: the list of what a function reached that runs as it ends. A block of it is the one
; reached before, a code, and what the code says of it; an odd code is needless once its block
; of the program ended.
define i8* @__azora_defer(i8** %list, i64 %code, i64 %size) {
entry:
  %node = call i8* @__azora_alloc_raw(i64 %size)
  %before = load i8*, i8** %list
  %link = bitcast i8* %node to i8**
  store i8* %before, i8** %link
  %at = getelementptr inbounds i8, i8* %node, i64 8
  %slot = bitcast i8* %at to i64*
  store i64 %code, i64* %slot
  store i8* %node, i8** %list
  ret i8* %node
}
; Takes the needless ones out of the list, back to the one with the code %last or to %mark.
define void @__azora_defer_drop(i8** %list, i8* %mark, i64 %last) {
entry:
  br label %look
look:
  %place = phi i8** [ %list, %entry ], [ %place, %drop ], [ %link, %keep ]
  %node = load i8*, i8** %place
  %end = icmp eq i8* %node, %mark
  br i1 %end, label %done, label %ask
ask:
  %at = getelementptr inbounds i8, i8* %node, i64 8
  %slot = bitcast i8* %at to i64*
  %code = load i64, i64* %slot
  %link = bitcast i8* %node to i8**
  %before = icmp eq i64 %code, %last
  br i1 %before, label %done, label %kind
kind:
  %odd = and i64 %code, 1
  %needless = icmp ne i64 %odd, 0
  br i1 %needless, label %drop, label %keep
drop:
  %next = load i8*, i8** %link
  store i8* %next, i8** %place
  call void @__azora_free(i8* %node)
  br label %look
keep:
  br label %look
done:
  ret void
}
)LL");
            sb += "\n";
        }
        if (usesZeroedAlloc) {
            usesMemset = true;
            sb += trimIndent(R"LL(
define i8* @__azora_alloc_zeroed(i64 %count, i64 %size) {
entry:
  %negative = icmp slt i64 %count, 0
  %bytes = mul i64 %count, %size
  %checked = udiv i64 %bytes, %size
  %overflow = icmp ne i64 %checked, %count
  %failed = or i1 %negative, %overflow
  br i1 %failed, label %oom, label %allocate
oom:
  call void @__azora_abort()
  unreachable
allocate:
  %p = call i8* @__azora_alloc_raw(i64 %bytes)
  %zeroed = call i8* @memset(i8* %p, i32 0, i64 %bytes)
  ret i8* %p
}
)LL");
            sb += "\n";
        }
    }

    bool threadLocals = false;
    for (const auto& [name, _] : globalVars) threadLocals = threadLocals || startsWith(name, "__tl_");
    if (threadLocals) {
        sb += "; runtime: lli fallback for Mach-O emulated TLS lookup\n";
        sb += "define i8* @__emutls_get_address(i8* %control) {\n";
        sb += "entry:\n";
        sb += "  %templ.addr.raw = getelementptr i8, i8* %control, i64 24\n";
        sb += "  %templ.addr = bitcast i8* %templ.addr.raw to i8**\n";
        sb += "  %templ = load i8*, i8** %templ.addr\n";
        sb += "  ret i8* %templ\n";
        sb += "}\n";
        sb += "\n";
    }


    if (usesTaskRuntime) {
        usesAllocatorRuntime = true;
        usesFree = true;
        sb += "; runtime: pthread-backed structured tasks\n";
        sb += "define %azora.task* @__azora_task_spawn(i8* (i8*)* %fn, i8* %ctx) {\n";
        sb += "entry:\n";
        sb += "  %task.raw = call i8* @__azora_alloc_raw(i64 24)\n";
        sb += "  %task = bitcast i8* %task.raw to %azora.task*\n";
        sb += "  %thread.slot.raw = call i8* @__azora_alloc_raw(i64 8)\n";
        sb += "  %thread.slot = bitcast i8* %thread.slot.raw to i8**\n";
        sb += "  %create = call i32 @pthread_create(i8** %thread.slot, i8* null, i8* (i8*)* %fn, i8* %ctx)\n";
        sb += "  %thread = load i8*, i8** %thread.slot\n";
        sb += "  call void @__azora_free(i8* %thread.slot.raw)\n";
        sb += "  %thread.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 0\n";
        sb += "  %result.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 1\n";
        sb += "  %joined.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 2\n";
        sb += "  %cancel.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 3\n";
        sb += "  store i8* %thread, i8** %thread.field\n";
        sb += "  store i8* null, i8** %result.field\n";
        sb += "  store i1 false, i1* %joined.field\n";
        sb += "  store i1 false, i1* %cancel.field\n";
        sb += "  ret %azora.task* %task\n";
        sb += "}\n";
        sb += "\n";
        sb += "define i8* @__azora_task_join(%azora.task* %task) {\n";
        sb += "entry:\n";
        sb += "  %isnull = icmp eq %azora.task* %task, null\n";
        sb += "  br i1 %isnull, label %null, label %check\n";
        sb += "null:\n";
        sb += "  ret i8* null\n";
        sb += "check:\n";
        sb += "  %joined.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 2\n";
        sb += "  %joined = load i1, i1* %joined.field\n";
        sb += "  br i1 %joined, label %done, label %join\n";
        sb += "join:\n";
        sb += "  %thread.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 0\n";
        sb += "  %thread = load i8*, i8** %thread.field\n";
        sb += "  %result.addr = alloca i8*\n";
        sb += "  store i8* null, i8** %result.addr\n";
        sb += "  %rc = call i32 @pthread_join(i8* %thread, i8** %result.addr)\n";
        sb += "  %result = load i8*, i8** %result.addr\n";
        sb += "  %result.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 1\n";
        sb += "  store i8* %result, i8** %result.field\n";
        sb += "  store i1 true, i1* %joined.field\n";
        sb += "  br label %done\n";
        sb += "done:\n";
        sb += "  %stored.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 1\n";
        sb += "  %stored = load i8*, i8** %stored.field\n";
        sb += "  ret i8* %stored\n";
        sb += "}\n";
        sb += "\n";
        sb += "define void @__azora_task_cancel(%azora.task* %task) {\n";
        sb += "entry:\n";
        sb += "  %isnull = icmp eq %azora.task* %task, null\n";
        sb += "  br i1 %isnull, label %end, label %check\n";
        sb += "check:\n";
        sb += "  %cancel.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 3\n";
        sb += "  store i1 true, i1* %cancel.field\n";
        sb += "  %joined.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 2\n";
        sb += "  %joined = load i1, i1* %joined.field\n";
        sb += "  br i1 %joined, label %end, label %cancel\n";
        sb += "cancel:\n";
        sb += "  %thread.field = getelementptr %azora.task, %azora.task* %task, i32 0, i32 0\n";
        sb += "  %thread = load i8*, i8** %thread.field\n";
        sb += "  %rc = call i32 @pthread_cancel(i8* %thread)\n";
        sb += "  br label %end\n";
        sb += "end:\n";
        sb += "  ret void\n";
        sb += "}\n";
        sb += "\n";
        sb += "define void @__azora_task_destroy(%azora.task* %task) {\n";
        sb += "entry:\n";
        sb += "  %isnull = icmp eq %azora.task* %task, null\n";
        sb += "  br i1 %isnull, label %end, label %join\n";
        sb += "join:\n";
        sb += "  %result = call i8* @__azora_task_join(%azora.task* %task)\n";
        sb += "  call void @__azora_free(i8* %result)\n";
        sb += "  %raw = bitcast %azora.task* %task to i8*\n";
        sb += "  call void @__azora_free(i8* %raw)\n";
        sb += "  br label %end\n";
        sb += "end:\n";
        sb += "  ret void\n";
        sb += "}\n";
        sb += "\n";
        sb += "define void @__azora_scope_init(%azora.scope* %scope) {\n";
        sb += "entry:\n";
        sb += "  %count = getelementptr %azora.scope, %azora.scope* %scope, i32 0, i32 0\n";
        sb += "  %cap = getelementptr %azora.scope, %azora.scope* %scope, i32 0, i32 1\n";
        sb += "  %items = getelementptr %azora.scope, %azora.scope* %scope, i32 0, i32 2\n";
        sb += "  store i64 0, i64* %count\n";
        sb += "  store i64 0, i64* %cap\n";
        sb += "  store %azora.task** null, %azora.task*** %items\n";
        sb += "  ret void\n";
        sb += "}\n";
        sb += "\n";
        sb += "define void @__azora_scope_attach(%azora.scope* %scope, %azora.task* %task) {\n";
        sb += "entry:\n";
        sb += "  %countPtr = getelementptr %azora.scope, %azora.scope* %scope, i32 0, i32 0\n";
        sb += "  %capPtr = getelementptr %azora.scope, %azora.scope* %scope, i32 0, i32 1\n";
        sb += "  %itemsPtr = getelementptr %azora.scope, %azora.scope* %scope, i32 0, i32 2\n";
        sb += "  %count = load i64, i64* %countPtr\n";
        sb += "  %cap = load i64, i64* %capPtr\n";
        sb += "  %full = icmp uge i64 %count, %cap\n";
        sb += "  br i1 %full, label %grow, label %store\n";
        sb += "grow:\n";
        sb += "  %iszero = icmp eq i64 %cap, 0\n";
        sb += "  %double = mul i64 %cap, 2\n";
        sb += "  %newCap = select i1 %iszero, i64 8, i64 %double\n";
        sb += "  %bytes = mul i64 %newCap, 8\n";
        sb += "  %newRaw = call i8* @__azora_alloc_raw(i64 %bytes)\n";
        sb += "  %newItems = bitcast i8* %newRaw to %azora.task**\n";
        sb += "  %oldItems = load %azora.task**, %azora.task*** %itemsPtr\n";
        sb += "  br label %copy.cond\n";
        sb += "copy.cond:\n";
        sb += "  %i = phi i64 [ 0, %grow ], [ %next, %copy.body ]\n";
        sb += "  %done = icmp uge i64 %i, %count\n";
        sb += "  br i1 %done, label %copy.end, label %copy.body\n";
        sb += "copy.body:\n";
        sb += "  %oldSlot = getelementptr %azora.task*, %azora.task** %oldItems, i64 %i\n";
        sb += "  %oldVal = load %azora.task*, %azora.task** %oldSlot\n";
        sb += "  %newSlot = getelementptr %azora.task*, %azora.task** %newItems, i64 %i\n";
        sb += "  store %azora.task* %oldVal, %azora.task** %newSlot\n";
        sb += "  %next = add i64 %i, 1\n";
        sb += "  br label %copy.cond\n";
        sb += "copy.end:\n";
        sb += "  %oldRaw = bitcast %azora.task** %oldItems to i8*\n";
        sb += "  call void @__azora_free(i8* %oldRaw)\n";
        sb += "  store %azora.task** %newItems, %azora.task*** %itemsPtr\n";
        sb += "  store i64 %newCap, i64* %capPtr\n";
        sb += "  br label %store\n";
        sb += "store:\n";
        sb += "  %items = load %azora.task**, %azora.task*** %itemsPtr\n";
        sb += "  %slot = getelementptr %azora.task*, %azora.task** %items, i64 %count\n";
        sb += "  store %azora.task* %task, %azora.task** %slot\n";
        sb += "  %newCount = add i64 %count, 1\n";
        sb += "  store i64 %newCount, i64* %countPtr\n";
        sb += "  ret void\n";
        sb += "}\n";
        sb += "\n";
        sb += "define void @__azora_scope_join_all(%azora.scope* %scope) {\n";
        sb += "entry:\n";
        sb += "  %countPtr = getelementptr %azora.scope, %azora.scope* %scope, i32 0, i32 0\n";
        sb += "  %capPtr = getelementptr %azora.scope, %azora.scope* %scope, i32 0, i32 1\n";
        sb += "  %itemsPtr = getelementptr %azora.scope, %azora.scope* %scope, i32 0, i32 2\n";
        sb += "  %count = load i64, i64* %countPtr\n";
        sb += "  %items = load %azora.task**, %azora.task*** %itemsPtr\n";
        sb += "  br label %loop\n";
        sb += "loop:\n";
        sb += "  %i = phi i64 [ 0, %entry ], [ %next, %body ]\n";
        sb += "  %done = icmp uge i64 %i, %count\n";
        sb += "  br i1 %done, label %end, label %body\n";
        sb += "body:\n";
        sb += "  %slot = getelementptr %azora.task*, %azora.task** %items, i64 %i\n";
        sb += "  %task = load %azora.task*, %azora.task** %slot\n";
        sb += "  call void @__azora_task_destroy(%azora.task* %task)\n";
        sb += "  %next = add i64 %i, 1\n";
        sb += "  br label %loop\n";
        sb += "end:\n";
        sb += "  %raw = bitcast %azora.task** %items to i8*\n";
        sb += "  call void @__azora_free(i8* %raw)\n";
        sb += "  store i64 0, i64* %countPtr\n";
        sb += "  store i64 0, i64* %capPtr\n";
        sb += "  store %azora.task** null, %azora.task*** %itemsPtr\n";
        sb += "  ret void\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesStrConcat) {
        usesStrlen = true; usesStrcpy = true; usesStrcat = true;
        sb += "; runtime: string concatenation\n";
        sb += "define i8* @__azora_str_concat(i8* %a, i8* %b) {\n";
        sb += "entry:\n";
        sb += "  %la = call i64 @strlen(i8* %a)\n";
        sb += "  %lb = call i64 @strlen(i8* %b)\n";
        sb += "  %sum = add i64 %la, %lb\n";
        sb += "  %size = add i64 %sum, 1\n";
        sb += "  %buf = call i8* @__azora_alloc(i64 %size)\n";
        sb += "  %c1 = call i8* @strcpy(i8* %buf, i8* %a)\n";
        sb += "  %c2 = call i8* @strcat(i8* %buf, i8* %b)\n";
        sb += "  ret i8* %buf\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesStrCopy) {
        usesStrlen = true; usesMemcpy = true;
        sb += "; runtime: string copy\n";
        sb += "define i8* @__azora_str_copy(i8* %s) {\n";
        sb += "entry:\n";
        sb += "  %len = call i64 @strlen(i8* %s)\n";
        sb += "  %size = add i64 %len, 1\n";
        sb += "  %buf = call i8* @__azora_alloc(i64 %size)\n";
        sb += "  %c = call i8* @memcpy(i8* %buf, i8* %s, i64 %size)\n";
        sb += "  ret i8* %buf\n";
        sb += "}\n";
        sb += "\n";
    }

    // Text built at run time starts at a multiple of 16, a constant at an odd address (addTextConstant).
    // How many owners a text has besides its first is kept, below zero, in the word of its header where
    // another block has the address of its destructor.
    if (usesTextKeep) {
        sb += trimIndent(R"LL(
; runtime: one owner of a text more; a constant, or none, needs no owner
define i8* @__azora_text_keep(i8* returned %s) {
entry:
  %address = ptrtoint i8* %s to i64
  %low = and i64 %address, 1
  %constant = icmp ne i64 %low, 0
  %none = icmp eq i64 %address, 0
  %free = or i1 %constant, %none
  br i1 %free, label %end, label %built
built:
  %base = getelementptr inbounds i8, i8* %s, i64 -16
  %owners = bitcast i8* %base to i64*
  %before = atomicrmw sub i64* %owners, i64 1 monotonic
  br label %end
end:
  ret i8* %s
}
)LL") + "\n";
    }

    if (usesTextReplace) {
        sb += trimIndent(R"LL(
; runtime: frees what a slot of a type parameter's values held, now that it holds another. One put back
; in its own place stays - but a text given there came with an owner of its own, so it loses one.
define void @__azora_free_replaced(i8* %old, i8* %new) {
entry:
  %same = icmp eq i8* %old, %new
  br i1 %same, label %kept, label %other
other:
  call void @__azora_free(i8* %old)
  ret void
kept:
  %address = ptrtoint i8* %old to i64
  %low = and i64 %address, 1
  %constant = icmp ne i64 %low, 0
  %none = icmp eq i64 %address, 0
  %nothing = or i1 %constant, %none
  br i1 %nothing, label %end, label %block
block:
  %base = getelementptr inbounds i8, i8* %old, i64 -16
  %owners.slot = bitcast i8* %base to i64*
  %owners = load atomic i64, i64* %owners.slot monotonic, align 8
  %shared = icmp slt i64 %owners, 0
  br i1 %shared, label %other, label %end
end:
  ret void
}
)LL") + "\n";
    }

    if (usesMainArguments) {
        sb += trimIndent(R"LL(
; runtime: main's arguments, after the program's own name, as an Array<String>
define i8* @__azora_main_arguments(i32 %argc, i8** %argv) {
entry:
  %wide = sext i32 %argc to i64
  %named = icmp sgt i64 %wide, 0
  %after = sub i64 %wide, 1
  %count = select i1 %named, i64 %after, i64 0
  %bytes = mul i64 %count, 8
  %size = add i64 %bytes, 8
  %args = call i8* @__azora_alloc(i64 %size)
  %length = bitcast i8* %args to i64*
  store i64 %count, i64* %length
  %data.raw = getelementptr i8, i8* %args, i64 8
  %data = bitcast i8* %data.raw to i8**
  %first = getelementptr i8*, i8** %argv, i64 1
  br label %test
test:
  %i = phi i64 [ 0, %entry ], [ %next, %body ]
  %more = icmp ult i64 %i, %count
  br i1 %more, label %body, label %end
body:
  %from = getelementptr i8*, i8** %first, i64 %i
  %given = load i8*, i8** %from
  %text = call i8* @__azora_str_copy(i8* %given)
  %to = getelementptr i8*, i8** %data, i64 %i
  store i8* %text, i8** %to, align 1
  %next = add i64 %i, 1
  br label %test
end:
  ret i8* %args
}
)LL") + "\n";
    }

    if (usesStrHash) {
        // 64-bit FNV-1a over the bytes; the interpreter and Wasm use the same.
        sb += "; runtime: string content hash\n";
        sb += "define i64 @__azora_str_hash(i8* %s) {\n";
        sb += "entry:\n";
        sb += "  br label %loop\n";
        sb += "loop:\n";
        sb += "  %h = phi i64 [ -3750763034362895579, %entry ], [ %next, %body ]\n";
        sb += "  %p = phi i8* [ %s, %entry ], [ %p2, %body ]\n";
        sb += "  %c = load i8, i8* %p\n";
        sb += "  %end = icmp eq i8 %c, 0\n";
        sb += "  br i1 %end, label %done, label %body\n";
        sb += "body:\n";
        sb += "  %byte = zext i8 %c to i64\n";
        sb += "  %mixed = xor i64 %h, %byte\n";
        sb += "  %next = mul i64 %mixed, 1099511628211\n";
        sb += "  %p2 = getelementptr i8, i8* %p, i64 1\n";
        sb += "  br label %loop\n";
        sb += "done:\n";
        sb += "  ret i64 %h\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesWideToStr) {
        sb += "; runtime: a 128-bit integer's decimal text - counted, then written right to left\n";
        sb += "define i8* @__azora_wide_to_str(i128 %v, i1 %signed) {\n";
        sb += "entry:\n";
        sb += "  %below = icmp slt i128 %v, 0\n";
        sb += "  %neg = and i1 %signed, %below\n";
        sb += "  %flipped = sub i128 0, %v\n";
        sb += "  %mag = select i1 %neg, i128 %flipped, i128 %v\n";
        sb += "  br label %count\n";
        sb += "count:\n";
        sb += "  %cm = phi i128 [ %mag, %entry ], [ %cq, %count ]\n";
        sb += "  %cn = phi i64 [ 0, %entry ], [ %cn2, %count ]\n";
        sb += "  %cq = udiv i128 %cm, 10\n";
        sb += "  %cn2 = add i64 %cn, 1\n";
        sb += "  %cmore = icmp ne i128 %cq, 0\n";
        sb += "  br i1 %cmore, label %count, label %sized\n";
        sb += "sized:\n";
        sb += "  %signlen = zext i1 %neg to i64\n";
        sb += "  %len = add i64 %cn2, %signlen\n";
        sb += "  %size = add i64 %len, 1\n";
        sb += "  %buf = call i8* @__azora_alloc(i64 %size)\n";
        sb += "  %endp = getelementptr i8, i8* %buf, i64 %len\n";
        sb += "  store i8 0, i8* %endp\n";
        sb += "  br i1 %neg, label %minus, label %write\n";
        sb += "minus:\n";
        sb += "  store i8 45, i8* %buf\n";
        sb += "  br label %write\n";
        sb += "write:\n";
        sb += "  %wm = phi i128 [ %mag, %sized ], [ %mag, %minus ], [ %wq, %write ]\n";
        sb += "  %wp = phi i8* [ %endp, %sized ], [ %endp, %minus ], [ %wp2, %write ]\n";
        sb += "  %wq = udiv i128 %wm, 10\n";
        sb += "  %wr = urem i128 %wm, 10\n";
        sb += "  %wr8 = trunc i128 %wr to i8\n";
        sb += "  %digit = add i8 %wr8, 48\n";
        sb += "  %wp2 = getelementptr i8, i8* %wp, i64 -1\n";
        sb += "  store i8 %digit, i8* %wp2\n";
        sb += "  %wmore = icmp ne i128 %wq, 0\n";
        sb += "  br i1 %wmore, label %write, label %done\n";
        sb += "done:\n";
        sb += "  ret i8* %buf\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesStrRepeat) {
        usesStrlen = true; usesStrcpy = true; usesPuts = true; usesAbort = true;
        sb += "; runtime: string repetition; a negative count stops the program\n";
        sb += "@.str_repeat_negative = private unnamed_addr constant [45 x i8] c\"a string repeated a negative number of times\\00\"\n";
        sb += "define i8* @__azora_str_repeat(i8* %s, i32 %n) {\n";
        sb += "entry:\n";
        sb += "  %negative = icmp slt i32 %n, 0\n";
        sb += "  br i1 %negative, label %fail, label %start\n";
        sb += "fail:\n";
        sb += "  %message = getelementptr [45 x i8], [45 x i8]* @.str_repeat_negative, i64 0, i64 0\n";
        sb += "  %printed = call i32 @puts(i8* %message)\n";
        sb += "  call void @__azora_abort()\n";
        sb += "  unreachable\n";
        sb += "start:\n";
        sb += "  %len = call i64 @strlen(i8* %s)\n";
        sb += "  %n64 = sext i32 %n to i64\n";
        sb += "  %total = mul i64 %len, %n64\n";
        sb += "  %size = add i64 %total, 1\n";
        sb += "  %buf = call i8* @__azora_alloc(i64 %size)\n";
        sb += "  store i8 0, i8* %buf\n";
        sb += "  br label %cond\n";
        sb += "cond:\n";
        sb += "  %i = phi i32 [ 0, %start ], [ %inext, %body ]\n";
        sb += "  %dst = phi i8* [ %buf, %start ], [ %dst2, %body ]\n";
        sb += "  %done = icmp sge i32 %i, %n\n";
        sb += "  br i1 %done, label %end, label %body\n";
        sb += "body:\n";
        sb += "  %cpy = call i8* @strcpy(i8* %dst, i8* %s)\n";
        sb += "  %dst2 = getelementptr i8, i8* %dst, i64 %len\n";
        sb += "  %inext = add i32 %i, 1\n";
        sb += "  br label %cond\n";
        sb += "end:\n";
        sb += "  ret i8* %buf\n";
        sb += "}\n";
        sb += "\n";
    }

    buildElementRuntime(sb);
    if (usesArrayFill) {
        // An array generic code makes. [kept] is what `__witness_elements`
        // answers for its elements' type: the bytes of one that stands in the
        // array itself, -1 for one in an allocation of its own, which the
        // array's drop then frees, or 0 for one its slot holds.
        usesMemset = true;
        sb += "; runtime: an array of zeroed elements, kept as their type's descriptor tells\n";
        sb += trimIndent(R"LL(
define i8* @__azora_array_fill(i32 %count, i32 %kept, void (i8*, i64)* %destroy) {
entry:
  %inside = icmp sgt i32 %kept, 0
  %width = select i1 %inside, i32 %kept, i32 8
  %width64 = zext i32 %width to i64
  %count64 = sext i32 %count to i64
  %bytes = mul i64 %count64, %width64
  %total = add i64 %bytes, 8
  %raw = call i8* @__azora_alloc(i64 %total)
  %lenPtr = bitcast i8* %raw to i64*
  store i64 %count64, i64* %lenPtr
  %data = getelementptr i8, i8* %raw, i64 8
  %zeroed = call i8* @memset(i8* %data, i32 0, i64 %bytes)
  %step = select i1 %inside, i32 %kept, i32 0
  %step16 = trunc i32 %step to i16
  %step.raw = getelementptr i8, i8* %raw, i64 -2
  %step.ptr = bitcast i8* %step.raw to i16*
  store i16 %step16, i16* %step.ptr
  %apart = icmp slt i32 %kept, 0
  br i1 %apart, label %owning, label %end
owning:
  call void @__azora_set_array_drop(i8* %raw, void (i8*, i64)* %destroy)
  br label %end
end:
  ret i8* %raw
}
)LL");
        sb += "\n\n";
    }

    if (usesArrayGrow) {
        // The buffer grows to a power-of-two size, so appending n elements
        // copies O(n) bytes in all rather than O(n²). An array's drop takes no
        // count, so its header holds the size of the block it was last grown
        // to: while the next element fits that, the block stays as it is. One
        // that was never grown holds less there than any block takes. The
        // 16-byte header moves with the block, which has no room for more
        // elements than an `Int` counts.
        usesMemcpy = true;
        sb += "; runtime: append one element to a packed array buffer\n";
        sb += runtimeDeclaration("declare i8* @realloc(i8*, i64)") + "\n";
        sb += "declare i64 @llvm.ctlz.i64(i64, i1)\n";
        sb += trimIndent(R"LL(
define i8* @__azora_array_grow(i8* %old, i64 %elemSize) {
entry:
  %lenPtr = bitcast i8* %old to i64*
  %len = load i64, i64* %lenPtr
  %newLen = add i64 %len, 1
  %newBytes = mul i64 %newLen, %elemSize
  %needed = add i64 %newBytes, 24
  %wordRaw = getelementptr i8, i8* %old, i64 -8
  %wordPtr = bitcast i8* %wordRaw to i64*
  %word = load i64, i64* %wordPtr
  %size = and i64 %word, 1099511627775
  %fits = icmp ule i64 %needed, %size
  br i1 %fits, label %grown, label %grow
grown:
  store i64 %newLen, i64* %lenPtr
  ret i8* %old
grow:
  %moved = call i8* @__azora_array_move(i8* %old, i64 %newLen, i64 %needed)
  ret i8* %moved
}
define i8* @__azora_array_move(i8* %old, i64 %newLen, i64 %needed) noinline {
entry:
  %countable = icmp ule i64 %newLen, 2147483647
  br i1 %countable, label %measure, label %oom
measure:
  %base = getelementptr i8, i8* %old, i64 -16
  %wordRaw = getelementptr i8, i8* %base, i64 8
  %wordPtr = bitcast i8* %wordRaw to i64*
  %word = load i64, i64* %wordPtr
  %above = lshr i64 %word, 40
  %class = and i64 %above, 255
  %held = shl i64 %class, 4
  %minus = sub i64 %needed, 1
  %zeros = call i64 @llvm.ctlz.i64(i64 %minus, i1 false)
  %shift = sub i64 64, %zeros
  %rounded = shl i64 1, %shift
  %tiny = icmp ult i64 %rounded, 64
  %doubled = select i1 %tiny, i64 64, i64 %rounded
  %newBytes = sub i64 %needed, 24
  %elemSize = udiv i64 %newBytes, %newLen
  %mostBytes = mul i64 %elemSize, 2147483647
  %most = add i64 %mostBytes, 24
  %over = icmp ugt i64 %doubled, %most
  %larger = select i1 %over, i64 %most, i64 %doubled
  %small = icmp ne i64 %class, 0
  br i1 %small, label %own, label %system
own:
  %enough = icmp ule i64 %needed, %held
  br i1 %enough, label %ok, label %copy
copy:
  %copied = call i8* @__azora_block(i64 %larger)
  %from = call i8* @memcpy(i8* %copied, i8* %base, i64 %held)
  call void @__azora_block_free(i8* %base, i64 %class)
  %fromSmall = icmp ule i64 %larger, 256
  %steps = lshr i64 %larger, 4
  %copiedClass = select i1 %fromSmall, i64 %steps, i64 0
  br label %ok
system:
  %grown = call i8* @realloc(i8* %base, i64 %larger)
  %failed = icmp eq i8* %grown, null
  br i1 %failed, label %oom, label %ok
oom:
  call void @__azora_abort()
  unreachable
ok:
  %newBase = phi i8* [ %base, %own ], [ %copied, %copy ], [ %grown, %system ]
  %newClass = phi i64 [ %class, %own ], [ %copiedClass, %copy ], [ 0, %system ]
  %capacity = phi i64 [ %held, %own ], [ %larger, %copy ], [ %larger, %system ]
  %classBits = shl i64 %newClass, 40
  %newWord = or i64 %classBits, %capacity
  %newWordRaw = getelementptr i8, i8* %newBase, i64 8
  %newWordPtr = bitcast i8* %newWordRaw to i64*
  store i64 %newWord, i64* %newWordPtr
  %newRaw = getelementptr i8, i8* %newBase, i64 16
  %newLenPtr = bitcast i8* %newRaw to i64*
  store i64 %newLen, i64* %newLenPtr
  ret i8* %newRaw
}
)LL");
        sb += "\n\n";
    }

    if (usesMapGrow) {
        usesMemcpy = true;
        sb += "; runtime: append storage for one packed map entry\n";
        sb += "define i8* @__azora_map_grow(i8* %old, i64 %keySize, i64 %valueSize) {\n";
        sb += "entry:\n";
        sb += "  %lenPtr = bitcast i8* %old to i64*\n";
        sb += "  %len = load i64, i64* %lenPtr\n";
        sb += "  %newLen = add i64 %len, 1\n";
        sb += "  %oldKeyBytes = mul i64 %len, %keySize\n";
        sb += "  %oldValueBytes = mul i64 %len, %valueSize\n";
        sb += "  %newKeyBytes = mul i64 %newLen, %keySize\n";
        sb += "  %newValueBytes = mul i64 %newLen, %valueSize\n";
        sb += "  %payloadBytes = add i64 %newKeyBytes, %newValueBytes\n";
        sb += "  %totalBytes = add i64 %payloadBytes, 8\n";
        sb += "  %newRaw = call i8* @__azora_alloc(i64 %totalBytes)\n";
        sb += "  %newLenPtr = bitcast i8* %newRaw to i64*\n";
        sb += "  store i64 %newLen, i64* %newLenPtr\n";
        sb += "  %oldKeys = getelementptr i8, i8* %old, i64 8\n";
        sb += "  %oldValues = getelementptr i8, i8* %oldKeys, i64 %oldKeyBytes\n";
        sb += "  %newKeys = getelementptr i8, i8* %newRaw, i64 8\n";
        sb += "  %newValues = getelementptr i8, i8* %newKeys, i64 %newKeyBytes\n";
        sb += "  %copyKeys = call i8* @memcpy(i8* %newKeys, i8* %oldKeys, i64 %oldKeyBytes)\n";
        sb += "  %copyValues = call i8* @memcpy(i8* %newValues, i8* %oldValues, i64 %oldValueBytes)\n";
        sb += "  ret i8* %newRaw\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesIntToStr) {
        usesSnprintf = true;
        std::string fmt = addTextConstant("%lld");
        sb += "; runtime: integer to string\n";
        sb += "define i8* @__azora_int_to_str(i64 %v) {\n";
        sb += "entry:\n";
        sb += "  %buf = call i8* @__azora_alloc(i64 24)\n";
        sb += "  %fmt = bitcast i8* " + fmt + " to i8*\n";
        sb += "  %r = call i32 (i8*, i64, i8*, ...) @snprintf(i8* %buf, i64 24, i8* %fmt, i64 %v)\n";
        sb += "  ret i8* %buf\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesUintToStr) {
        usesSnprintf = true;
        std::string fmt = addTextConstant("%llu");
        sb += "; runtime: unsigned integer to string\n";
        sb += "define i8* @__azora_uint_to_str(i64 %v) {\n";
        sb += "entry:\n";
        sb += "  %buf = call i8* @__azora_alloc(i64 24)\n";
        sb += "  %fmt = bitcast i8* " + fmt + " to i8*\n";
        sb += "  %r = call i32 (i8*, i64, i8*, ...) @snprintf(i8* %buf, i64 24, i8* %fmt, i64 %v)\n";
        sb += "  ret i8* %buf\n";
        sb += "}\n";
        sb += "\n";
    }

    if (usesUtf8) {
    sb += LlvmUtf8Runtime::core();
    sb += "\n";
        sb += "\n";
    }

    if (hasTestChildren) sb += "@__azora_test_child = internal global i8* null\n";
    if (usesAbort) {
        // Every stop goes through here. `abort` does not flush stdio, so
        // without this a program whose output is a pipe or a file loses
        // everything it printed - its last message, the reason, included.
        sb += "; runtime: stop the program, keeping what it printed\n";
        sb += "define void @__azora_abort() noreturn {\n";
        sb += "entry:\n";
        if (hasTestChildren) {
            sb += R"(  %child = load i8*, i8** @__azora_test_child
  %active = icmp ne i8* %child, null
  br i1 %active, label %report, label %stop
report:
  call i32 @puts(i8* %child)
  br label %stop
stop:
)";
        }
        sb += "  %flushed = call i32 @fflush(i8* null)\n";
        sb += "  call void @abort()\n";
        sb += "  unreachable\n";
        sb += "}\n";
        sb += "\n";
    }

    // A pointer comparison against the integer `0` is written with `null`, as LLVM requires.
    std::string result;
    size_t start = 0;
    bool first = true;
    while (true) {
        size_t end = start;
        while (end < sb.size() && sb[end] != '\n' && sb[end] != '\r') end++;
        std::string line = sb.substr(start, end - start);
        if (contains(line, "icmp") && contains(line, "*") && contains(line, ", 0")) line = replaceAll(line, ", 0", ", null");
        if (!first) result += "\n";
        result += line;
        first = false;
        if (end >= sb.size()) break;
        start = end + (sb[end] == '\r' && end + 1 < sb.size() && sb[end + 1] == '\n' ? 2 : 1);
    }
    return result;
}

}  // namespace azora
