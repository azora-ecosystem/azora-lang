"""Compare a real edit with an empty-cache LLVM build, through native linking."""
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory
from time import perf_counter
import os

default = Path(__file__).resolve().parents[1] / "build" / os.environ.get("BUILD", "release") / "azora"
azora = Path(os.environ.get("AZORA_BIN", default)).resolve()


def compile_parts(directory, *flags, parts=4):
    result = run([azora, "compile", "llvm", "src/main.az", f"--parts={parts}",
                  "--interface=cache", "--interface-sources=pkg", "-o", "parts", *flags],
                 cwd=directory, check=True, stderr=-1, text=True)
    return result.stderr


def build(directory, answer, cold, increment=0):
    directory.mkdir(exist_ok=True)
    source = directory / "src"
    (source / "pkg").mkdir(parents=True, exist_ok=True)
    (source / "pkg/math.az").write_text(
        f"module pkg.math\nfunc twice(n: Int): Int = n * 2 + {increment}\n")
    (source / "main.az").write_text(f"""import pkg.math
import std.io::println
func offset(): Int = {answer - 40}
func main() {{ println(twice(20) + offset()) }}
""")
    start = perf_counter()
    notes = compile_parts(directory)
    assert ("package interface made" in notes) == cold, notes
    assert "package interface used" in notes, notes
    parts = directory / "parts"
    files = sorted(parts.glob("*.ll"))
    links = (parts / "link.txt").read_text().splitlines()
    assert links and all(line.startswith("link ") for line in links), links
    files.extend(Path(line[5:]) for line in links)

    # Reuse objects only when the exact input to clang is unchanged.
    objects = []
    compiled = 0
    inputs = {}
    for path in files:
        data = path.read_bytes()
        inputs[path.name] = data
        saved = directory / (path.name + ".saved")
        obj = directory / (path.name + ".o")
        if not saved.exists() or saved.read_bytes() != data:
            run(["clang", "-Wno-override-module", "-O1", "-c", "-x", "ir", "-", "-o", obj],
                input=data, check=True)
            saved.write_bytes(data)
            compiled += 1
        objects.append(obj)
    run(["clang", *objects, "-o", "program"], cwd=directory, check=True)
    elapsed = perf_counter() - start
    program = directory / "program"
    assert run([program], check=True, stdout=-1).stdout == f"{answer + increment}\n".encode()
    return inputs, program.read_bytes(), compiled, elapsed


with TemporaryDirectory(prefix="azora-incremental-") as root:
    warm = Path(root).resolve() / "warm"
    clean = warm.parent / "clean"
    build(warm, 41, True)
    edited = build(warm, 42, False)
    fresh = build(clean, 42, True)
    assert edited[0] == fresh[0], "different LLVM inputs"
    assert edited[1] == fresh[1], "different executables"
    assert edited[2] == 1 < fresh[2], (edited[2], fresh[2])
    print(f"One function edited: {edited[2]}/{fresh[2]} objects rebuilt, "
          f"{edited[3]:.3f}s vs {fresh[3]:.3f}s clean ({edited[3] / fresh[3]:.0%})")

    # Change just the dependency body. Its old interface must be invalidated.
    changed = build(warm, 42, True, increment=1)
    clean_dependency = build(warm.parent / "clean-dependency", 42, True, increment=1)
    assert changed[:2] == clean_dependency[:2], "stale dependency after a body edit"

    # Each step changes just one key input. Reordering defines is a cache hit.
    for flags, count, miss in [
        (["--interface-compiler=next"], 4, True),
        (["--interface-compiler=next", "-DA=true", "-DB=false"], 4, True),
        (["--interface-compiler=next", "-DB=false", "-DA=true"], 4, False),
        (["--interface-compiler=next", "-DA=true", "-DB=false", "--warnings-as-errors"], 4, True),
        (["--interface-compiler=next", "-DA=true", "-DB=false", "--warnings-as-errors"], 5, True),
    ]:
        notes = compile_parts(warm, *flags, parts=count)
        assert ("package interface made" in notes) == miss, notes

    # The return type stays the same, but the field lent to the caller changes.
    pkg = warm / "src/pkg/math.az"
    (warm / "src/main.az").write_text("""import pkg.math
func main() {
    var pair = Pair(Item(1), Item(2))
    put(first(pair), selected(pair))
}
""")

    def select(field):
        pkg.write_text("""module pkg.math
pack Item { var number: Int }
pack Pair {
    var left: Item
    var right: Item
}
func first(pair: Pair!): Item! = pair.left
func selected(pair: Pair&): Item& = pair.""" + field + """
func put(target: Item!, source: Item&) { target.number = source.number }
""")

    select("right")
    assert "package interface made" in compile_parts(warm)
    assert "package interface used" in compile_parts(warm)
    select("left")
    for _ in range(2):
        result = run([azora, "compile", "llvm", "src/main.az", "--parts=4",
                      "--interface=cache", "--interface-sources=pkg", "-o", "parts"],
                     cwd=warm, capture_output=True, text=True)
        assert result.returncode and "cannot pass" in result.stdout + result.stderr, result
