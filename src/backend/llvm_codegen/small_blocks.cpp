// LlvmCodegen: where the memory of a program's values comes from. A block of up
// to 256 bytes, header included, is cut from a slab and used again by its own
// thread; a larger one is the C library's.
//
// Blocks of one size in 16-byte steps - a class - are kept together. A thread
// has a cache with a free list for each class: taking a block and giving one
// back touch nothing another thread reads. A list that reaches 64 blocks is set
// aside whole, first in the cache and then in a stack all threads share, so
// blocks one thread makes and another destroys find their way back. The stacks
// only have a list pushed onto them or are taken whole, so they need no lock.
//
// Every block names its class in its header, and one without a class is the C
// library's: any copy of this code, in the program or in a library it loads,
// can give back a block any other copy made.
//
// AZORA_ALLOCATOR=system in the environment takes every block from the C
// library, for tools that watch each allocation.
#include "backend/llvm_codegen.h"
#include "base/text.h"

namespace azora {

void LlvmCodegen::buildSmallBlocks(std::string& sb) {
    usesMalloc = true;
    usesFree = true;
    usesAbort = true;
    usesGetenv = true;
    usesStrcmp = true;
    usesMemset = true;
    StringRef variable = addStringConstant("AZORA_ALLOCATOR");
    StringRef system = addStringConstant("system");
    auto text = [](const StringRef& ref) {
        std::string type = "[" + str(ref.byteLen) + " x i8]";
        return "getelementptr (" + type + ", " + type + "* " + ref.name + ", i64 0, i64 0)";
    };
    // A block set aside keeps the next of its list in its first word, and the
    // first block of a list the next list in its second.
    sb += trimIndent(R"LL(
; runtime: small blocks. A class's free list, how many it holds, a full list set aside, and what is left of its slab.
%azora.blocks = type { i8*, i64, i8*, i8*, i8* }
; The next idle cache, the newest slab, and the classes.
%azora.cache = type { i8*, i8*, [17 x %azora.blocks] }
; The thread's own %azora.cache.
@__azora_cache = internal thread_local global i8* null
@__azora_idle_caches = internal global i8* null
@__azora_shared_lists = internal global [17 x i8*] zeroinitializer
; The blocks a free list holds before it is set aside: 0 until known, below 0 when every block is the C library's.
@__azora_list_limit = internal global i64 0
; What a program calls. LLVM is told what it knows of `malloc` and `free`: a block nobody
; uses need not be made, and neither call changes what the program can see. The functions
; below, which do share memory with these, call the ones without the attributes.
define noalias nonnull i8* @__azora_block(i64 %bytes) noinline nounwind willreturn nofree memory(inaccessiblemem: readwrite) allockind("alloc,uninitialized") allocsize(0) "alloc-family"="azora" {
entry:
  %small = icmp ule i64 %bytes, 256
  br i1 %small, label %own, label %large
own:
  %rounded = add i64 %bytes, 15
  %class = lshr i64 %rounded, 4
  %taken = call i8* @__azora_block_take(i64 %class)
  ret i8* %taken
large:
  %block = call i8* @__azora_system_block(i64 %bytes)
  ret i8* %block
}
define void @__azora_block_free(i8* allocptr nocapture %block, i64 %class) noinline nounwind willreturn memory(argmem: readwrite, inaccessiblemem: readwrite) allockind("free") "alloc-family"="azora" {
entry:
  %small = icmp ne i64 %class, 0
  br i1 %small, label %own, label %large
own:
  call void @__azora_block_put(i8* %block, i64 %class)
  ret void
large:
  call void @free(i8* %block)
  ret void
}
define i8* @__azora_block_take(i64 %class) alwaysinline {
entry:
  %cache.raw = load i8*, i8** @__azora_cache
  %cache = bitcast i8* %cache.raw to %azora.cache*
  %known = icmp ne i8* %cache.raw, null
  br i1 %known, label %list, label %refill
list:
  %free.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 0
  %free = load i8*, i8** %free.slot
  %none = icmp eq i8* %free, null
  br i1 %none, label %fresh, label %pop
pop:
  %next.slot = bitcast i8* %free to i8**
  %next = load i8*, i8** %next.slot
  store i8* %next, i8** %free.slot
  %count.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 1
  %count = load i64, i64* %count.slot
  %fewer = sub i64 %count, 1
  store i64 %fewer, i64* %count.slot
  ret i8* %free
fresh:
  %start.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 3
  %end.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 4
  %start = load i8*, i8** %start.slot
  %end = load i8*, i8** %end.slot
  %size = shl i64 %class, 4
  %start.at = ptrtoint i8* %start to i64
  %end.at = ptrtoint i8* %end to i64
  %left = sub i64 %end.at, %start.at
  %fits = icmp uge i64 %left, %size
  br i1 %fits, label %cut, label %refill
cut:
  %after = getelementptr i8, i8* %start, i64 %size
  store i8* %after, i8** %start.slot
  ret i8* %start
refill:
  %refilled = call i8* @__azora_block_refill(i64 %class)
  ret i8* %refilled
}
define void @__azora_block_put(i8* %block, i64 %class) alwaysinline {
entry:
  %cache.raw = load i8*, i8** @__azora_cache
  %cache = bitcast i8* %cache.raw to %azora.cache*
  %known = icmp ne i8* %cache.raw, null
  br i1 %known, label %list, label %give
list:
  %count.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 1
  %count = load i64, i64* %count.slot
  %limit = load atomic i64, i64* @__azora_list_limit monotonic, align 8
  %room = icmp slt i64 %count, %limit
  br i1 %room, label %push, label %give
push:
  %free.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 0
  %free = load i8*, i8** %free.slot
  %next.slot = bitcast i8* %block to i8**
  store i8* %free, i8** %next.slot
  store i8* %block, i8** %free.slot
  %more = add i64 %count, 1
  store i64 %more, i64* %count.slot
  ret void
give:
  call void @__azora_block_give(i8* %block, i64 %class)
  ret void
}
define i8* @__azora_system_block(i64 %bytes) {
entry:
  %block = call i8* @malloc(i64 %bytes)
  %failed = icmp eq i8* %block, null
  br i1 %failed, label %oom, label %ok
oom:
  call void @__azora_abort()
  unreachable
ok:
  ret i8* %block
}
define i64 @__azora_find_list_limit() {
entry:
  %known = load atomic i64, i64* @__azora_list_limit monotonic, align 8
  %found = icmp ne i64 %known, 0
  br i1 %found, label %end, label %ask
ask:
  %chosen = call i8* @getenv(i8* )LL" + text(variable) + R"LL()
  %unset = icmp eq i8* %chosen, null
  br i1 %unset, label %decide, label %compare
compare:
  %order = call i32 @strcmp(i8* %chosen, i8* )LL" + text(system) + R"LL()
  %same = icmp eq i32 %order, 0
  br label %decide
decide:
  %system = phi i1 [ false, %ask ], [ %same, %compare ]
  %limit = select i1 %system, i64 -1, i64 64
  store atomic i64 %limit, i64* @__azora_list_limit monotonic, align 8
  br label %end
end:
  %result = phi i64 [ %known, %entry ], [ %limit, %decide ]
  ret i64 %result
}
; Puts an item, whose link is kept at %link, on top of a stack other threads use.
define void @__azora_push(i8** %stack, i8** %link, i8* %item) {
entry:
  %top = load atomic i8*, i8** %stack monotonic, align 8
  br label %try
try:
  %under = phi i8* [ %top, %entry ], [ %seen, %try ]
  store i8* %under, i8** %link
  %outcome = cmpxchg weak i8** %stack, i8* %under, i8* %item release monotonic
  %seen = extractvalue { i8*, i1 } %outcome, 0
  %pushed = extractvalue { i8*, i1 } %outcome, 1
  br i1 %pushed, label %end, label %try
end:
  ret void
}
; Gives the thread a cache: one a finished thread left, with all it holds, or a new one.
define void @__azora_cache_adopt() noinline {
entry:
  %idle = atomicrmw xchg i8** @__azora_idle_caches, i8* null acquire
  %any = icmp ne i8* %idle, null
  br i1 %any, label %take, label %create
take:
  %first = bitcast i8* %idle to %azora.cache*
  %first.link = getelementptr inbounds %azora.cache, %azora.cache* %first, i64 0, i32 0
  %rest = load i8*, i8** %first.link
  br label %test
test:
  %other = phi i8* [ %rest, %take ], [ %following, %keep ]
  %more = icmp ne i8* %other, null
  br i1 %more, label %keep, label %adopted
keep:
  %kept = bitcast i8* %other to %azora.cache*
  %link = getelementptr inbounds %azora.cache, %azora.cache* %kept, i64 0, i32 0
  %following = load i8*, i8** %link
  call void @__azora_push(i8** @__azora_idle_caches, i8** %link, i8* %other)
  br label %test
create:
  %bytes = ptrtoint %azora.cache* getelementptr (%azora.cache, %azora.cache* null, i32 1) to i64
  %raw = call i8* @__azora_system_block(i64 %bytes)
  %zeroed = call i8* @memset(i8* %raw, i32 0, i64 %bytes)
  br label %adopted
adopted:
  %found = phi i8* [ %idle, %test ], [ %raw, %create ]
  store i8* %found, i8** @__azora_cache
  ret void
}
; Leaves the finished thread's cache for the next thread to start.
define void @__azora_cache_leave() {
entry:
  %raw = load i8*, i8** @__azora_cache
  %none = icmp eq i8* %raw, null
  br i1 %none, label %end, label %leave
leave:
  store i8* null, i8** @__azora_cache
  %cache = bitcast i8* %raw to %azora.cache*
  %link = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 0
  call void @__azora_push(i8** @__azora_idle_caches, i8** %link, i8* %raw)
  br label %end
end:
  ret void
}
; A block of a class whose free list and slab are used up.
define i8* @__azora_block_refill(i64 %class) noinline {
entry:
  %size = shl i64 %class, 4
  %limit = call i64 @__azora_find_list_limit()
  %system = icmp slt i64 %limit, 0
  br i1 %system, label %outside, label %inside
outside:
  %block = call i8* @__azora_system_block(i64 %size)
  ret i8* %block
inside:
  %cache.raw = load i8*, i8** @__azora_cache
  %cache = bitcast i8* %cache.raw to %azora.cache*
  %known = icmp ne i8* %cache.raw, null
  br i1 %known, label %look, label %adopt
adopt:
  call void @__azora_cache_adopt()
  %adopted = call i8* @__azora_block_take(i64 %class)
  ret i8* %adopted
look:
  %aside.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 2
  %aside = load i8*, i8** %aside.slot
  %own = icmp ne i8* %aside, null
  br i1 %own, label %reuse, label %shared
shared:
  %stack = getelementptr inbounds [17 x i8*], [17 x i8*]* @__azora_shared_lists, i64 0, i64 %class
  %lists = atomicrmw xchg i8** %stack, i8* null acquire
  %any = icmp ne i8* %lists, null
  br i1 %any, label %reuse, label %slab
reuse:
  %list = phi i8* [ %aside, %look ], [ %lists, %shared ]
  %words = bitcast i8* %list to i8**
  %next = load i8*, i8** %words
  %others.slot = getelementptr inbounds i8*, i8** %words, i64 1
  %others = load i8*, i8** %others.slot
  store i8* %others, i8** %aside.slot
  %free.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 0
  store i8* %next, i8** %free.slot
  ; A list is never set aside with more blocks than the limit, so this is at least what is left of it.
  %count = sub i64 %limit, 1
  %count.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 1
  store i64 %count, i64* %count.slot
  ret i8* %list
slab:
  %raw = call i8* @__azora_system_block(i64 65536)
  %newest.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 1
  %newest = load i8*, i8** %newest.slot
  %older.slot = bitcast i8* %raw to i8**
  store i8* %newest, i8** %older.slot
  store i8* %raw, i8** %newest.slot
  %start = getelementptr inbounds i8, i8* %raw, i64 16
  %after = getelementptr inbounds i8, i8* %start, i64 %size
  %start.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 3
  store i8* %after, i8** %start.slot
  %end = getelementptr inbounds i8, i8* %raw, i64 65536
  %end.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 4
  store i8* %end, i8** %end.slot
  ret i8* %start
}
; Takes back a block when the thread has no cache yet, or its free list is full.
define void @__azora_block_give(i8* %block, i64 %class) noinline {
entry:
  %limit = call i64 @__azora_find_list_limit()
  %system = icmp slt i64 %limit, 0
  br i1 %system, label %outside, label %inside
outside:
  call void @free(i8* %block)
  ret void
inside:
  %cache.raw = load i8*, i8** @__azora_cache
  %cache = bitcast i8* %cache.raw to %azora.cache*
  %known = icmp ne i8* %cache.raw, null
  br i1 %known, label %full, label %adopt
adopt:
  call void @__azora_cache_adopt()
  call void @__azora_block_put(i8* %block, i64 %class)
  ret void
full:
  %free.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 0
  %list = load i8*, i8** %free.slot
  %words = bitcast i8* %list to i8**
  %others.slot = getelementptr inbounds i8*, i8** %words, i64 1
  %aside.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 2
  %aside = load i8*, i8** %aside.slot
  %vacant = icmp eq i8* %aside, null
  br i1 %vacant, label %keep, label %share
keep:
  store i8* null, i8** %others.slot
  store i8* %list, i8** %aside.slot
  br label %start
share:
  %stack = getelementptr inbounds [17 x i8*], [17 x i8*]* @__azora_shared_lists, i64 0, i64 %class
  call void @__azora_push(i8** %stack, i8** %others.slot, i8* %list)
  br label %start
start:
  %next.slot = bitcast i8* %block to i8**
  store i8* null, i8** %next.slot
  store i8* %block, i8** %free.slot
  %count.slot = getelementptr inbounds %azora.cache, %azora.cache* %cache, i64 0, i32 2, i64 %class, i32 1
  store i64 1, i64* %count.slot
  ret void
}
)LL");
    sb += "\n\n";
}

}  // namespace azora
