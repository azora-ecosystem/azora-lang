"""Drive real watched programs. Synchronize on output, never a build duration."""
import os
import re
import subprocess
import threading
from collections import deque
from contextlib import contextmanager
from pathlib import Path
from queue import Empty, Queue
from tempfile import TemporaryDirectory
from time import monotonic

default = Path(__file__).resolve().parents[1] / "build" / os.environ.get("BUILD", "release") / "azora"
azora = Path(os.environ.get("AZORA_BIN", default)).resolve()


def save(path, text):
    # The common editor pattern, including same-size replacements.
    temporary = path.with_suffix(".writing")
    temporary.write_text(text)
    temporary.replace(path)


@contextmanager
def watch(directory, *args, stdin=None):
    target = os.environ.get("AZORA_TEST_LLVM_TARGET")
    options = args[:args.index("--")] if "--" in args else args
    if target and "--llvm" in options:
        args = ("--target=" + target, *args)
    with subprocess.Popen([azora, "run", *args], cwd=directory, text=True,
                          stdin=stdin, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as child:
        lines = Queue()
        recent = deque(maxlen=30)

        def read():
            for line in child.stdout:
                lines.put(line.rstrip())
            lines.put(None)

        reader = threading.Thread(target=read, daemon=True)
        reader.start()

        def expect(pattern, *, restart=False):
            deadline = monotonic() + float(os.environ.get("AZORA_TEST_TIMEOUT", "30"))
            while monotonic() < deadline:
                try:
                    line = lines.get(timeout=max(0, deadline - monotonic()))
                except Empty:
                    break
                if line is None:
                    break
                recent.append(line)
                terminal = ("failed:", "waiting for edits", "terminated by signal")
                if line.startswith("[watch]") and any(t in line for t in terminal) and not re.search(pattern, line):
                    raise AssertionError(list(recent))
                if not restart and line.startswith("[watch] restarting"):
                    raise AssertionError(list(recent))
                if "AddressSanitizer" in line or "runtime error:" in line:
                    raise AssertionError(list(recent))
                match = re.search(pattern, line)
                if match:
                    return match
            raise AssertionError((pattern, child.poll(), list(recent)))

        try:
            yield expect
        finally:
            child.terminate()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                raise
            reader.join(timeout=5)


source = """import std.io
spec Shape { func &.area(): Int }
pack Box { var width: Int }
func initial(): Int {
    println("initializing")
    return 17
}
fin total: Int = initial()
threadlocal var localCount = 0
func label(): String = "old"
react func tick(n: Int) {
    remember var a: Int = 0
    retain var b: Int = 20
    preserve var c: Int = 40
    localCount++
    a++
    b++
    c++
    fin text = label()
    println("$text:$n:$a:$b:$c:$total:$localCount")
}
react func main(...args: String) {
    println(args[0])
    defer {
        for i in 0..<2 { println("cleanup $i") }
        println("stopped")
    }
    var n = 0
    loop {
        n++
        tick(n)
        delay 20
    }
}
"""


def frame(expect, label):
    pattern = rf"^{label}:(\d+):(\d+):(\d+):(\d+):(\d+):(\d+)$"
    n, a, b, c, total, local = map(int, expect(pattern).groups())
    assert total == 17 and local == n, (n, total, local)
    assert (a, b, c) == (n, n + 20, n + 40), (n, a, b, c)
    return n


# The live Node host has a reload channel of its own. Standard input and
# standard error must still belong to the watched program.
with TemporaryDirectory() as work:
    entry = Path(work) / "streams.az"
    save(entry, """import std.io
func echo(): Unit ?! StreamError {
    fin line = try stdin.readLine()
    try stderr.writeLine(line ?? "EOF")
    try stdout.writeByte(65)
    try stdout.writeLine("BC")
    try stdout.flush()
}
func main() { echo() catch println("stream error") }
""")
    data = Path(work) / "input.txt"
    data.write_bytes("stream 🌿\n".encode())
    with data.open() as stream, watch(work, entry.name, "--watch", "--wasm", stdin=stream) as expect:
        expect("^stream 🌿$")
        expect("^ABC$")


for flag, backend in (("--llvm", "LLVM"), ("--wasm", "Wasm")):
    with TemporaryDirectory() as work:
        entry = Path(work) / "game.az"
        save(entry, source)
        with watch(work, entry.name, "--watch", flag, "--", "--wasm") as expect:
            expect(rf"starting .*\({backend}\)")
            expect("^initializing$")
            expect("^--wasm$")
            assert frame(expect, "old") == 1
            before = frame(expect, "old")
            updated = source.replace('"old"', '"a longer label"').replace("= 20", "= 99")
            save(entry, updated)
            expect("hot reload applied")
            after = frame(expect, "a longer label")
            assert after > before
            save(entry, updated.replace("label()", "missing()", 1))
            expect("compilation failed, keeping")
            assert frame(expect, "a longer label") > after
            # A frontend-valid source can still fail while linking its
            # imports. The old program must survive this build, too.
            save(entry, """import std.io
bridge .C { func unavailableImport(): Int }
func main() { println(unavailableImport()) }
""")
            failure = r"failed \(status" if flag == "--llvm" else "Wasm host does not provide 'unavailableImport'"
            expect(failure + ".*keeping running program")
            assert frame(expect, "a longer label") > after
            save(entry, source)
            expect("hot reload applied")
            assert frame(expect, "old") > after
            save(entry, source.replace("width: Int", "width: Long"))
            expect("restarting:", restart=True)
            expect("^cleanup 0$")
            expect("^cleanup 1$")
            expect("^stopped$")
            expect("^initializing$")
            expect("^--wasm$")
            assert frame(expect, "old") == 1


with TemporaryDirectory() as work:
    entry = Path(work) / "game.az"
    save(entry, "func main( {")
    rejected = subprocess.run([azora, "run", "--watch", "--llvm", "--wasm", entry.name], cwd=work,
                              text=True, stderr=subprocess.PIPE, timeout=10)
    assert rejected.returncode == 2 and "choose one" in rejected.stderr
    with watch(work, "--watch", entry.name, "--", "--watch") as expect:
        expect("compilation failed, waiting")
        save(entry, source)
        expect("^initializing$")
        expect("^--watch$")
        assert frame(expect, "old") == 1
        before = frame(expect, "old")
        updated = source.replace('"old"', '"new"').replace("= 20", "= 99")
        save(entry, updated)
        expect("hot reload applied")
        after = frame(expect, "new")
        assert after > before
        save(entry, updated.replace("label()", "missing()", 1))
        expect("compilation failed, keeping")
        assert frame(expect, "new") > after
        save(entry, "")
        expect("missing 'main'|compilation failed")
        after = frame(expect, "new")
        # A burst of saves should converge to the latest file.
        for i in range(10):
            save(entry, source.replace('"old"', f'"pending{i}"'))
        save(entry, source)
        expect("hot reload applied")
        assert frame(expect, "old") > after

        for old, new in (("remember var", "retain var"),
                         ("width: Int", "width: Long"),
                         ("area()", "perimeter()"),
                         ("label()", "label(x: Int = 1)"),
                         ("delay 20", "delay 21")):
            source = source.replace(old, new, 1)
            save(entry, source)
            expect("restarting:", restart=True)
            expect("^cleanup 0$")
            expect("^cleanup 1$")
            expect("^stopped$")
            expect("^initializing$")
            expect("^--watch$")
            assert frame(expect, "old") == 1


# An escaped closure retains its code and capture. Its ordinary calls go
# through the latest dispatch table, even when the change is in another file.
for flag in ("--llvm", "--wasm"):
    with TemporaryDirectory() as work:
        project = Path(work) / "demo"
        subprocess.run([azora, "new", project.name], cwd=work, check=True, stdout=subprocess.DEVNULL)
        entry = project / "src/main.az"
        library = project / "src/math.az"
        code = """module math
enum Mode { Slow, Fast }
func step(n: Int): Int = n * 2
func mode(): Mode = .Fast
func check(m: Mode): Bool = m == .Fast
func reader(n: Int): () -> Int {
    return [n] { step(n) + 10 }
}
"""
        save(library, code)
        save(entry, """import std.io
import math
func main() {
    fin saved = reader(3)
    fin first = mode()
    var n = 0
    loop {
        n++
        fin current = reader(3)
        println("$n ${saved()} ${current()} ${check(first)}")
        delay 25
    }
}
""")
        with watch(work, "--watch", flag, "--project", project.name) as expect:
            expect("^1 16 16 true$")
            save(library, code.replace("* 2", "* 3").replace("+ 10", "+ 100"))
            expect("hot reload applied")
            last = int(expect(r"^(\d+) 19 109 true$")[1])
            assert last > 1
            save(library, code.replace("* 2", "* 5").replace("+ 10", "+ 200"))
            expect("hot reload applied")
            assert int(expect(r"^(\d+) 25 215 true$")[1]) > last


with TemporaryDirectory() as work:
    project = Path(work) / "demo"
    subprocess.run([azora, "new", project.name], cwd=work, check=True, stdout=subprocess.DEVNULL)
    entry = project / "src/main.az"
    library = project / "src/math.az"
    save(library, "module math\nfunc step(n: Int): Int = n + 1\n")
    save(entry, """import std.io
import math
func main(...args: String) {
    println(args[0])
    fin task = async {
        var n = 0
        loop {
            n = step(n)
            println(n)
            delay 20
        }
    }
    await task
}
""")
    with watch(work, "--project", project.name, "--watch", "--", "boot") as expect:
        expect("^boot$")
        expect("^2$")
        library.unlink()
        expect("compilation failed, keeping")
        last = int(expect("^\\d+$")[0])
        save(library, "module math\nfunc step(n: Int): Int = n + 1000\n")
        expect("hot reload applied")
        assert int(expect(r"^\d{4,}$")[0]) >= last + 1000
        save(entry, 'import std.io\nfunc main() { println("once") }\n')
        expect("restarting:", restart=True)
        expect("^once$")
        expect("program finished")
        save(entry, entry.read_text().replace("once", "twice"))
        expect("^twice$")


# Hold an async frame across publication. Its own code stays old and the
# next nested call sees the new version. Check the real native PID as well.
for flag in ("--llvm", "--wasm"):
    with TemporaryDirectory() as work:
        entry = Path(work) / "main.az"
        code = """import std.io
func version(): Int = 1
async func worker() {
    fin start = version()
    println("entered $start")
    while version() == start { delay 15 }
    println("old frame $start ${version()}")
}
func main() { await worker() }
"""
        if flag == "--llvm":
            code = code.replace("func version", "bridge .C { func getpid(): Int }\nfunc version")
            code = code.replace('println("', 'println("pid ${getpid()} ')
        save(entry, code)
        with watch(work, "--watch", flag, entry.name) as expect:
            prefix = r"pid (\d+) " if flag == "--llvm" else ""
            first = expect("^" + prefix + "entered 1$")
            save(entry, code.replace("Int = 1", "Int = 2").replace("old frame", "new frame"))
            # The loader runs on a separate thread in native programs.
            # The resumed code can print before the loader logs publication.
            last = expect("^" + prefix + "old frame 1 2$")
            assert first.groups() == last.groups()
            expect("program finished")


# No calls, delay, output or statements in the loop to trigger cancellation.
with TemporaryDirectory() as work:
    entry = Path(work) / "main.az"
    busy = 'import std.io\nfunc main() {\n defer { println("unwound") }\n println("busy")\n loop {}\n}\n'
    for options in ((), ("--llvm",), ("--wasm",)):
        save(entry, busy)
        with watch(work, entry.name, "--watch", *options) as expect:
            expect("^busy$")
            save(entry, 'import std.io\nfunc main() { println("fresh") }\n')
            expect("restarting:", restart=True)
            expect("^unwound$")
            expect("^fresh$")
            expect("program finished")

print("hot reload: interpreter, LLVM and Wasm live edits, failures, restart and closures passed")
