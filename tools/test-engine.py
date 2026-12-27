"""macOS compiler integration. Run with a clean Engine checkout and the SDK on PATH."""
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

engine = Path(sys.argv[1]).resolve()
compiler = shutil.which("azora")
if not compiler or not shutil.which("clang"):
    sys.exit("Install azora and clang first")
os.environ.update(AZORA_COMPILER_BIN=compiler, AZORA_BIN=compiler)
runtime = engine / "runtime/build"
covered = set()


def run(*args, capture=False):
    print("+", shlex.join(map(str, args)), flush=True)
    return subprocess.run(args, check=True, text=True,
                          stdout=subprocess.PIPE if capture else None).stdout


def check(project, link=False):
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

    if link:
        # Use the exact source staged by Engine, including the generated entry point.
        # Shader cooking and packaging belong to the renderer qualification suite.
        build = project / ".azora-build"
        ir = build / "program.ll"
        run(compiler, "compile", "llvm", build / "src" / entry, "-o", ir)
        run("clang", "-Wno-override-module", ir, "-L", runtime, "-lazora_runtime",
            f"-Wl,-rpath,{runtime}", *flags, "-o", build / "program")


run(compiler, "version")
run("bash", engine / "runtime/build.sh")
for group in ("templates", "tests"):
    projects = sorted(src.parent for src in (engine / group).glob("*/src") if src.is_dir())
    if not projects:
        sys.exit(f"No {group} discovered")
    for project in projects:
        check(project, link=group == "templates")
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
