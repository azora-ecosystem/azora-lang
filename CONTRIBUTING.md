# Contributing to Azora

Thank you for your interest in contributing to Azora. This document outlines the rules and expectations for all contributors. These rules are **strictly enforced**, pull requests that violate them will be rejected without review.

## Rules

### 1. Open an Issue First

**Every change must have a corresponding issue.** Do not open a pull request without an approved issue. This applies to bug fixes, features, refactors, and documentation changes alike. The only exceptions are typo fixes of three words or fewer.

### 2. One Pull Request, One Concern

Each pull request must address **exactly one issue**. Do not bundle unrelated changes. Do not sneak in refactors, formatting changes, or "improvements" alongside a bug fix. If you find something else that needs fixing, open a separate issue.

### 3. No Breaking Changes Without a Proposal

Any change that alters public-facing behavior, modifies the language syntax or semantics, changes the standard library API, or removes/renames anything that existing code depends on **must** go through the [Azora Proposal Process](README.md#language-proposals). Open a GitHub Discussion in the `Proposals` category and wait for acceptance before writing code.

### 4. Tests Are Mandatory

- Every bug fix must include a test that reproduces the bug.
- Every new feature must include tests covering its behavior.
- Every code generator change must include tests for **all** targets (the
  interpreter, LLVM IR and WebAssembly).
- All existing tests must pass. Run `tools/run-tests.sh` (and, for memory or ownership
  changes, `BUILD=asan tools/run-tests.sh`) locally before pushing. The recorded
  answers of `tests/cases` are not in git: run `tools/run-cases.sh --update` on a
  fresh clone before you change the compiler. Afterwards `tools/run-cases.sh --show`
  says which answers your change altered; read them, record them again with
  `--update`, and name the intended ones in the pull request. CI cannot see them.

### 5. Code Style

- Follow the existing code style exactly. Do not reformat files you did not change.
- The compiler is C++20 with the standard library and OS APIs only, built with
  `/usr/bin/clang++` and `/usr/bin/make`: no third-party libraries, no
  inheritance or virtual functions (a struct per node kind, a `std::variant`
  per category, a `switch` over the kinds without `default`), so that it can
  be rewritten in Azora: struct → `pack`, variant → `variant enum`,
  `switch` → `when`.
- Source comments say what the code does and guarantees, not where it came
  from.
- Azora (`.az`) files follow the patterns established in `std/`.
- No trailing whitespace. No unused imports. No commented-out code.

### 6. Commit Discipline

- Write clear, imperative commit messages: `Fix parser crash on empty block` not `fixed stuff`.
- Each commit must compile and pass tests independently.
- Squash fixup commits before requesting review. The final PR should have a clean, logical commit history.
- Do **not** include merge commits. Rebase onto `main` before submitting.

### 7. Documentation

- Public API changes must include documentation updates.
- Standard library additions must include `/** */` doc comments following the existing style in `std/`.
- Do not add documentation for internal implementation details.

### 8. No Dependencies Without Approval

Do not add new third-party dependencies without prior approval in the issue discussion. Azora aims to minimize its dependency footprint. If a dependency is necessary, justify it clearly and consider the impact on all target platforms.

### 9. Licensing

All contributions are submitted under the [Apache License 2.0](LICENSE). By submitting a pull request, you certify that you have the right to submit the code under this license and that you agree to the [Developer Certificate of Origin](https://developercertificate.org/).

### 10. Review Process

- All pull requests require at least one approving review from a maintainer.
- Address all review comments. Do not resolve conversations yourself, let the reviewer resolve them.
- Do not force-push after review has started. Push new commits so reviewers can see the delta.
- Maintainers may close stale PRs (no activity for 30 days) without merging.

## Setting Up Your Development Environment

```sh
# Clone your fork
git clone https://github.com/<your-username>/azora-lang.git
cd azora-lang

# Build (build/release/azora; ./build.sh debug or asan for the others)
./build.sh

# Run all tests
tools/run-tests.sh

# Run the CLI
build/release/azora run your_script.az
```

### Prerequisites

- macOS with the Xcode command-line tools (`xcode-select --install`), which
  provide `/usr/bin/clang++` and `/usr/bin/make`
- node, for the tests that run WebAssembly

## What to Work On

Look for issues tagged `good first issue` or `help wanted`. If you want to work on something, comment on the issue to claim it before starting. Do not start work on issues already assigned to someone else.

## Reporting Bugs

When reporting a bug, include:

1. Azora version (`azora version`)
2. Operating system and version
3. Minimal `.az` source code that reproduces the issue
4. Expected behavior
5. Actual behavior (include full error output)

## Requesting Features

Feature requests must include:

1. A clear description of the problem the feature solves
2. Proposed syntax or API (if applicable)
3. How it interacts with existing language features
4. Impact on each compilation target (the interpreter, LLVM IR, WebAssembly)
