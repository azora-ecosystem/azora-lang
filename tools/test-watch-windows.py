"""Generate LLVM in the compiler job. Link and run both images on native Windows."""
import argparse
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

parser = argparse.ArgumentParser()
parser.add_argument("triple", choices=["x86_64-pc-windows-msvc", "aarch64-pc-windows-msvc"])
parser.add_argument("directory", type=Path)
parser.add_argument("--compiler", type=Path)
args = parser.parse_args()
directory = args.directory.resolve()
target = args.triple
if args.compiler:
    source = """import std.io
threadlocal var visits = 0
func score(i: Int): Int = i * 2
react func tick() {
    remember var n = 0
    visits++
    n++
    println("turn $visits $n ${score(n)}")
}
react func main(...args: String) {
    println(args[0])
    loop {
        tick()
        delay 25
    }
}
"""
    with TemporaryDirectory() as work:
        base, patch = (Path(work) / name for name in ("before.az", "after.az"))
        base.write_text(source)
        patch.write_text(source.replace("* 2", "* 7").replace("turn ", "updated "))
        subprocess.run([args.compiler, target, base, patch, directory], check=True)
else:
    flags = (directory / "link.flags").read_text().splitlines()
    clang = ["clang", "--target=" + target, "-O1", *flags]
    subprocess.run(clang + ["base.ll", "host.c", "-o", "game.exe", "-Xlinker", "/implib:game.lib"],
                   cwd=directory, check=True)
    subprocess.run(clang + ["-shared", "patch.ll", "game.lib", "-o", "1.patch"], cwd=directory, check=True)
    process = subprocess.Popen([directory / "game.exe", directory, "boot"], cwd=directory,
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        assert process.stdout.readline().strip() == "boot"
        assert process.stdout.readline().strip() == "turn 1 1 2"
        process.stdin.write("1 0\n")
        process.stdin.flush()
        for i in range(2, 202):
            line = process.stdout.readline().strip()
            if line == f"updated {i} {i} {7*i}":
                print("Verified live DLL publication, TLS, globals and state on", target)
                break
            assert line == f"turn {i} {i} {2*i}", line
        else:
            raise AssertionError("Windows loader did not publish the replacement DLL")
    finally:
        process.stdin.close()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            raise
