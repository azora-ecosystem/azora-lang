# Azora Packages - DIP Implementation Profile

> Status: **v1 implemented** (roadmap A5, 2026-11-07).
> `azora new`, `build`, `run`, `test`, `add` and `remove`; path and git
> dependencies; `azora.lock`; workspaces. The code is `src/packages/` (format,
> manifest, lockfile, resolver, build plan - written once, behind
> `PackageHost`) and `src/driver/project_commands.cpp` (the commands). Tests:
> `tests/unit/manifest_test.cpp` and `tests/unit/resolver_test.cpp` (real git
> repositories and an empty cache). Not done: the items in §8 and §9.

A program that uses the Engine needs thirty-odd packages, the C files two of
them compile, and the frameworks they link. Before this DIP each tool found
those its own way: shell scripts listed source roots and `-framework` flags,
and AZLS read manifests with regular expressions. This DIP makes the manifest
the one description of a package, and makes `azora build` the one reader of it.

FULLSTACK_DIP §1 left the manifest's schema to "a package-management DIP";
this is that DIP. The format is AZON (§1), so that no tool needs a TOML, YAML
or JSON library.

---

## 1. AZON

AZON is the configuration format: JSON's values with less punctuation.

```azon
// A document is an object without its braces.
name: "demo"
count: 3
ratio: -1.5e2
enabled: true
missing: null
list: [ "a" "b" 3 ]          // commas are optional
nested: { key-with-dash: "x" }
/* block comments too */
```

- A document is an implicit object: `key: value` members, separated by
  newlines, spaces or commas. A document that starts with `{` is read as one
  object, so every JSON document is an AZON document.
- A key is a bare word (letters, digits, `_`, `-`, `.`, starting with a letter
  or `_`) or a quoted string.
- Values: strings (JSON escapes), numbers (kept as written), `true`, `false`,
  `null`, arrays, objects. A repeated key's last value wins.
- Comments: `//` and `#` to the end of the line, `/* … */`.
- An error names its line: `azora.azon: line 4: expected a value`.

The reader keeps each value's position in the text, which is how `azora add`
and `remove` edit a manifest without disturbing its comments or layout (§7).

## 2. The manifest

A directory is a project, a package or a workspace according to its manifest.

```azon
project: {
    name: "my-game"
    version: "0.1.0"
    entry: "main.az"         // default main.az
    src: "src"               // default src
}
dependencies: {
    azora-engine: { git: "https://example.org/azora-engine.git" tag: "v0.1.0" }
    my-lib: { path: "../my-lib" }
}
native: {
    frameworks: [ "AppKit" ]
}
```

### 2.1 File names

A manifest is named `azora.azon`, `package.azon` or `workspace.azon`. All
three are read the same way; the name does not decide what the directory is.
When a directory has more than one, `package.azon` is used, then
`workspace.azon`, then `azora.azon` - the order AZLS uses, so the editor and
the build never read different files. `azora new` writes `azora.azon`; the
Engine's manifests are `package.azon` and `workspace.azon`.

### 2.2 Project

`project:` is something built and run: `name`, `version`, `entry` (the file
holding `main`, relative to `src`), `src`. Its sources keep their place under
`src`, and need not declare modules.

### 2.3 Package

`package:` is something depended on: `name`, `version`, `module`, `src`.
`module` is the module prefix its sources declare (`engine.ecs`): the build
places each source under that prefix (§5), so `src/events.az` declaring
`module engine.ecs.events` is found where its module says it is. Other keys
(`kind`, `authors`, `license`) are kept and not interpreted.

`azora new` and `azora add` take package names of lowercase letters, digits,
`-` and `_`, starting with a letter. One manifest declares a project or a
package, not both.

### 2.4 Workspace

`workspace:` with `members:` - the directories of its packages and projects,
relative to the root - is a set of packages developed together:

```azon
workspace: { name: "azora-engine" version: "0.1.0-dev.1" }
members: [
    "packages/azora-core"
    "packages/azora-ecs"
]
package: { authors: [ "Azora" ] license: "Apache-2.0" }
```

A workspace root declares no project or package. A nameless `package:` at a
root is metadata for its members, not a package. `members` may also be written
inside `workspace:`.

Members depend on each other by `path`. One lockfile, at the root, covers every
member (§4).

### 2.5 Dependencies

Azora 0.1 supports only path and git dependencies (roadmap R-3, #118).
A local path covers packages developed together. A git URL and the revision
in the lockfile let projects share a package without a central service.
Registry hosting, publishing, authentication and yanking are deferred until
after 0.1. A package name or version alone never triggers a registry lookup.

`dependencies:` maps a package name to where the package is:

| Form | Meaning |
|---|---|
| `{ path: "../lib" }` | The package in that directory, relative to this manifest. |
| `{ git: "<url>" }` | The package of that name in the repository's default branch. |
| `{ git: "<url>" rev: "<commit>" }` | At that commit (a full or abbreviated hash). |
| `{ git: "<url>" tag: "<tag>" }` | At that tag. |
| `{ git: "<url>" branch: "<branch>" }` | At the tip of that branch. |

A dependency names exactly one of `path` and `git`, and at most one of `rev`,
`tag` and `branch`. The name must be the name the package's manifest declares:
`letters: { path: "../words" }` is an error when that package is `words`.

In a git repository the package is the repository's root package, or the
workspace member of that name. Two dependencies on one repository at one commit
share one checkout, so the Engine's packages depended on one by one resolve
their sibling packages to the same directories.

### 2.6 Native

`native:` is what a package or project adds to the link: system `frameworks`,
system `libs` (`-l`), and C `sources` compiled into the program, relative to
the manifest. A program links the union over its whole graph, in dependency
order, each entry once.

C sources are a bridge for today: the Engine's Objective-C trampolines are one
file, and roadmap B0 replaces it with Azora code. They are compiled by the same
`clang` that links (`AZORA_CLANG`, else `/usr/bin/clang`, else `clang` on
`PATH`).

### 2.7 Profiles and feature flags

A project or package can declare compile-time Boolean features and named profiles.

```azon
features: { fast: false log: true }
profiles: { ci: { release: true features: ["fast"] } }
```

`build`, project `run` and project `test` accept `--profile <name>`.
The built-in profiles are `debug` (unoptimized, `DEBUG` true) and `release`
(optimized, `RELEASE` true). The other constant is false. The aliases
`--debug` and `--release` select the same profiles. Choose just one.
Build and run default to release, tests to debug. A custom profile sets
`release` and can enable features.

Feature names begin with a lowercase ASCII letter followed by ASCII letters
or digits. The compiler capitalizes the first letter and prefixes `feature`,
so `inline if featureFast then useFastPath()` selects the fast code. Defaults apply
unless `--no-default-features` is given. Profile features and any
`--features fast,log` selections are then enabled. Unknown names fail the build.

Each workspace member uses its own declarations for the selected profile
and features. Its compilation sees one set of constants, including in imported
modules. These flags leave the dependency graph and lockfile unchanged.

## 3. Resolution

Resolution turns a manifest into the list of packages a build compiles.

1. Dependencies are followed transitively, depth first; a package comes after
   the packages it depends on.
2. A name stands for one package in the whole graph. Reaching a second
   directory for the same name is an error naming both.
3. A cycle is an error that spells it: `dependency cycle: app -> a -> b -> a`.
4. A `path` dependency of a git package must stay inside its repository: a
   checkout cannot depend on whatever happens to sit next to the cache.

There are no version ranges in v1. A git dependency is pinned by what it names
and by the lockfile; `version` is recorded, not compared.

### 3.1 The git cache

Git repositories live in one cache, `$AZORA_HOME` or else `~/.azora`:

```
~/.azora/git/db/<repository>-<fingerprint>/                 a bare clone
~/.azora/git/checkouts/<repository>-<fingerprint>/<commit>/ one per commit
```

`<repository>` is the last segment of the URL without `.git`; `<fingerprint>`
is the URL's 64-bit FNV-1a hash, so two repositories with one name do not
collide. `<commit>` is the commit's first 12 hex digits.

A repository is cloned once. A checkout is made once per commit and never
changed afterwards, so two projects pinned to different commits do not disturb
each other.

### 3.2 Which commit

- The lockfile's commit is used while the manifest asks for the same thing:
  same URL and same `rev`/`tag`/`branch`. Nothing is fetched unless that
  commit is missing from the cache.
- Otherwise - a new dependency, a changed reference, or `--update` - the
  repository is fetched and the reference resolved: `rev` as written,
  `refs/tags/<tag>`, `refs/heads/<branch>`, or `HEAD`.

Git is run as a program: `AZORA_GIT`, else `git` on `PATH`, else
`/usr/bin/git`, the first that runs (a `PATH` can lead to a git this machine
cannot execute; that one is passed over). Its failures are reported with what
was being resolved: `git rev-parse failed for words (tag:v9) in <url>`.

## 4. The lockfile

`azora.lock` records every package the graph resolved to:

```azon
// azora.lock - written by azora build, add and remove; do not edit.
version: 1
packages: [
    { name: "azora-core" version: "0.1.0-dev.1" source: "git" path: "packages/azora-core" url: "https://example.org/azora-engine.git" reference: "tag:v0.1.0" rev: "4f0c…" }
    { name: "my-lib" version: "0.2.0" source: "path" path: "../my-lib" }
]
```

- `source` is `path` or `git`. A path package's `path` is its directory
  relative to the lockfile; a git package's is its directory inside the
  repository (empty for the root).
- `reference` is what the manifest asked for (`rev:…`, `tag:…`, `branch:…` or
  `default`); `rev` is the full commit that answered.
- Entries are sorted by name, so the file changes only when the graph does.
- The file is written only when its text changes. It is meant to be committed.
- A `version` other than `1` is an error, not a guess.

In a workspace there is one lockfile, at the root, holding the union of every
member's packages. Members must agree: two members resolving one name to
different sources (two directories, or two commits) is an error naming both.
A command run inside a member resolves the whole workspace and writes the
root's lockfile, never one of its own.

## 5. The build plan

A resolved graph becomes a build plan: the sources to compile and what to link.

- A project's sources are library modules at their path under `src`, except
  the entry, which is compiled as the program.
- A package's sources are placed under its `module` prefix: in `azora-ecs`
  (`module: "engine.ecs"`), `src/events.az` is the library module
  `engine/ecs/events.az`.
- The link set is §2.6's union.

**A project** compiles its entry with every other source as a library, through
the LLVM target, and links `build/<name>.ll` with `clang -O2` (`-O0` with
`--debug`) into `build/<name>`.

**A package** has no program. `azora build` checks it: each of its sources is
compiled in turn as the entry, with its other sources and its dependencies as
libraries, through the LLVM target. One compile is not enough: the compiler
checks a library module only as far as the entry uses it, so a package compiled
only as a library would leave unreached code unchecked. Each source compiled as
the entry is checked in full - including what its `exposed import`s import,
which an entry names just as the same module does as a library.

**Tests** (`azora test`) are compiled the same way: each source that has a
`test` block is the entry, with the rest as libraries. They run in the
interpreter, or natively with `--llvm`, each test in its own process, linked
with the plan's link set.

### 5.1 Rebuilding a locked project

`std` and every module below it belong to the compiler's active standard
library. The build rejects a project or dependency that declares one of
these modules, even in an unused source or the entry file. Imports such as
`import std.io` resolve against the active library. Package sources may
use its compile-time lists. They cannot extend or replace its modules.

Commit the manifest and lock, then build with `azora build --locked`.
The lock pins Git revisions even when a branch moves. Keep project and path
sources, native inputs, profile, features, compiler, active standard library
(including any `AZORA_STDLIB` override), target and toolchain identical.
The lock records the dependency graph only. It cannot freeze those inputs.

`tools/test-cli.sh` builds a project twice in different directories with
fresh caches on the same host, advancing a Git branch between builds.
It compares the lock, LLVM text and executable byte for byte and runs the
second executable to check which revision it used.

## 6. Commands

A command works on the directory it runs in, or on the one `--project <dir>`
names. `azora run` and `azora test` with no file or directory argument mean
the project when the directory has a manifest; with one they keep their
single-file meaning.

| Command | Does |
|---|---|
| `azora new <name>` | Creates `<name>/azora.azon` and `<name>/src/main.az` (a greeting and a test). |
| `azora fetch [--update]` | Resolves all dependencies and reports the version and revision or path for each package. |
| `azora build [--update] [--debug]` | Resolves (writing the lockfile), then links a project or checks a package; at a workspace root, every member, reporting `N of M members built`. |
| `azora run [-- <args>]` | Builds the project and runs it with `<args>`. A package or a workspace root has no program to run, and says so. |
| `azora test [--llvm]` | Runs the `test` blocks of the project or package; at a root, of every member. |
| `azora add <name> --path <dir>` | Adds a path dependency. |
| `azora add <name> --git <url> [--rev … \| --tag … \| --branch …]` | Adds a git dependency. |
| `azora remove <name>` | Removes a dependency. |

`fetch`, `build`, project `run` and project `test` accept two independent options.

- `--offline` uses path dependencies and the local Git cache. An unpinned
  reference is resolved against cached refs. A missing repository or pinned
  commit fails the operation. A missing working checkout can be recreated
  locally from a cached repository.
- `--locked` requires the existing lockfile and compares the resolved graph
  with its entries, including the whole workspace when invoked from a member.
  It leaves the original bytes intact. Local path dependency contents are
  still read from disk.
- Use both options together for a cached build with a fixed dependency graph.
  Each conflicts with `--update`. The offline option applies to dependency
  resolution only. It places no restriction on the program being run.

`add` and `remove` edit the manifest's text: a dependency is added on its own
line inside `dependencies:` (the block is created when there is none), and
removing one takes its line and nothing else. Comments and layout survive.
The new manifest is kept only when the graph still resolves; otherwise the old
text is put back and the error is reported - a typo in a URL never leaves a
manifest that does not build.

### Vendoring

Run `azora vendor` to resolve the graph and copy dependencies into
`vendor/packages/<name>/`. The root also contains a normalized copy of
`azora.lock` and a SHA-256 digest of the snapshot. The command accepts
`--project`, `--locked`, `--offline` and `--update` with the same resolution
rules as `fetch`. Invoking it on a workspace member includes the whole workspace.

Each copy includes the manifest, Azora source tree, declared native sources,
adjacent .h, .hpp and .inc files, and top-level license and notice files.
Arbitrary data files, external include trees, system libraries and frameworks
remain outside that scope. Symlinks and source paths escaping a package are
rejected. Refreshing a snapshot refuses local changes and unrelated directories.

Commit `vendor/` and `azora.lock` together. With `--vendored`, project build,
run and test require the current lock, verify the digest and resolve all
transitive packages from that directory, without consulting the Git cache.
The digest detects drift. Its trust comes from the same checkout as the sources.

## 7. One reader

`Azon`, `Manifest`, `Lockfile`, `PackageResolver` and `BuildPlan` are written
once, in `src/packages/`. The machine is reached through `PackageHost` - files,
a process, the environment - so every command shares one reader.

The language server reads manifests with the same parser, so the editor's
package boundaries, source roots and path dependencies are the build's. (An
earlier server read them with regular expressions, which saw only the first of
several dependencies.)

## 8. Not done in v1

- **AZLS and git dependencies.** The editor indexes path dependencies; a git
  dependency's sources are in the cache, outside the editor's workspace, and
  are not indexed yet.
- **A workspace root's own dependencies** (`workspace.dependencies` shared by
  members) are not read; members declare their own.

## 9. Later, deliberately

These wait for a registry (roadmap D5) or for a need:

- a package registry, version ranges and a version solver;
- checksums of git checkouts in the lockfile (the commit hash pins the
  content today);
- per-target and feature-dependent dependencies.
