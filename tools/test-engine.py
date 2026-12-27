"""macOS compiler integration. Run with a clean Engine checkout and the SDK on PATH."""
import argparse
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("engine", type=Path)
parser.add_argument("--memory", nargs="+", default=[], metavar="PROJECT",
                    help="headless native tests to run with the system allocator")
args = parser.parse_args()
engine = args.engine.resolve()
memory_tests = {engine / "tests" / name for name in args.memory}
compiler = shutil.which("azora")
if not compiler or not shutil.which("clang") or not shutil.which("node"):
    sys.exit("Install azora, clang and Node.js first")
wasm_runner = Path(__file__).with_name("run-wasm.cjs")
os.environ.update(AZORA_COMPILER_BIN=compiler, AZORA_BIN=compiler)
runtime = engine / "runtime/build"
covered = set()


def run(*args, capture=False, stdout=None, cwd=None, env=None):
    print("+", shlex.join(map(str, args)), flush=True)
    return subprocess.run(args, check=True, text=True, cwd=cwd, env=env,
                          stdout=subprocess.PIPE if capture else stdout).stdout


def check_wasm(source, expected=None):
    with tempfile.TemporaryDirectory() as tmp:
        module = Path(tmp) / (source.stem + ".wasm")
        host = module.with_suffix(".host.js")
        run(compiler, "compile", "wasm", source, "-o", module)
        if expected is None:
            run("node", wasm_runner, "--validate", module, host)
            return
        actual = module.with_suffix(".actual")
        with actual.open("wb") as out:
            run("node", wasm_runner, module, host, stdout=out)
        run("diff", "-u", expected, actual)
        print(f"PASS {expected.stem} (wasm)", flush=True)


def check_memory(project, program):
    settings = (project / "harness.env").read_text().splitlines()
    if "AZORA_ALLOCATOR=system" not in settings:
        sys.exit(f"{project.name} requires AZORA_ALLOCATOR=system in harness.env")
    actual = program.with_suffix(".actual")
    print(f"Running {project.name} in {project} with AZORA_ALLOCATOR=system", flush=True)
    with actual.open("wb") as out:
        run(program, cwd=project, env=dict(os.environ, AZORA_ALLOCATOR="system"), stdout=out)
    run("diff", "-u", project / "expected.txt", actual)
    print(f"PASS {project.name} (native memory)", flush=True)


def check(project, template=False):
    run("bash", engine / "tools/build.sh", project, "check")
    plan = run(sys.executable, engine / "tools/azpm.py", "resolve", project, capture=True)
    flags = []
    entry = None
    for line in plan.splitlines():
        kind, value, *_ = line.split("\t")
        if kind == "ENTRY":
            entry = value
        elif kind == "STAGE":
            covered.add(Path(value).resolve().parent)
        elif kind == "FRAMEWORK":
            flags.extend(["-framework", value])
        elif kind == "LIB":
            flags.append("-l" + value)

    if template or project in memory_tests:
        # Use the exact source staged by Engine, including the generated entry point.
        # Shader cooking and packaging belong to the renderer qualification suite.
        build = project / ".azora-build"
        ir = build / "program.ll"
        run(compiler, "compile", "llvm", build / "src" / entry, "-o", ir)
        run("clang", "-Wno-override-module", ir, "-L", runtime, "-lazora_runtime",
            f"-Wl,-rpath,{runtime}", *flags, "-o", build / "program")
        if template:
            check_wasm(build / "src" / entry)
        else:
            check_memory(project, build / "program")


run(compiler, "version")
run("node", "--version")
run("bash", engine / "runtime/build.sh")
for group in ("templates", "tests"):
    projects = sorted(src.parent for src in (engine / group).glob("*/src") if src.is_dir())
    if not projects:
        sys.exit(f"No {group} discovered")
    if group == "tests" and memory_tests.difference(projects):
        sys.exit(f"Missing native memory tests: {sorted(memory_tests.difference(projects))}")
    for project in projects:
        check(project, template=group == "templates")
    print(f"Checked {len(projects)} {group}", flush=True)

# Local packages outside workspace.azon need an explicit path dependency.
sys.path.insert(0, str(engine / "tools"))
import azpm

for manifest in sorted((engine / "packages").glob("*/package.azon")):
    package = manifest.parent
    if package in covered:
        continue
    info = azpm.load_manifest(str(manifest))["package"]
    if not any((package / "src").glob("*.az")) and not info.get("sharedSources"):
        print(f"{package.name}: manifest only, no sources to check")
        continue
    with tempfile.TemporaryDirectory() as tmp:
        probe = Path(tmp)
        (probe / "src").mkdir()
        (probe / "azora.azon").write_text(json.dumps({
            "dependencies": {info["name"]: {"path": str(package)}}}))
        (probe / "src/main.az").write_text(f"import {info['module']}\nfunc main() {{}}\n")
        check(probe)
        if package not in covered:
            sys.exit(f"Package was not staged: {package}")

tests = engine / "tests"
examples = sorted(tests.glob("*.az"))
if not examples or not all(p.with_suffix(".expected").is_file() for p in examples):
    sys.exit("Missing headless examples or expected output")
run("bash", tests / "run.sh")
for example in examples:
    # Reuse the exact module tree staged by the Engine runner.
    check_wasm(tests / ".azora-build" / example.stem / "main.az",
               example.with_suffix(".expected"))
