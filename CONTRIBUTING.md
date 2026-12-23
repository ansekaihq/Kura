# Contributing to Kura

Turkish: [CONTRIBUTING.tr.md](CONTRIBUTING.tr.md). Thank you for helping.

This repo is the object store of Ansekai: a C++23 library on Tsunagi that keeps objects in buckets on disk with a log, uploads in parts and a way to follow the store.

Kura is Apache 2.0, see `LICENSE` and `NOTICE`. Sign the CLA of Ansekai in your first pull request, see [CLA.md](https://github.com/ansekaihq/Ansekai/blob/main/CLA.md).

## Setup

Linux, a C++23 compiler, CMake and liburing. Tsunagi is found next to Kura (`../Tsunagi`) as in the layout of the workspace.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```
`-DKURA_SANITIZE=ON` builds with the address and undefined behavior sanitizers, `-DCMAKE_CXX_FLAGS=-fsanitize=thread` with the thread sanitizer. A change to the threads or the lock needs a run with the second one.

## Test

```sh
ctest --test-dir build --output-on-failure
./build/store_bench <an empty folder on the disk to measure> [threads]   # benchmark of a real disk, never runs by itself
```
The tests include a power cut file system that fails an fsync like Linux; a change to the log or to recovery needs a test around it.

## Code style

Same rules as Tsunagi, in `me/STYLE.MD`: `PascalCase` types, `snake_case` functions and variables, members `snake_case_`, `enum class` values `PascalCase`, lowercase namespace `kura`, constants `kPascalCase`, macros `UPPER_CASE`. Headers include only what they need. Comments are plain English sentences that say why. No callbacks under the lock.

## How to add a feature

Public headers in `include/`, code in `src/`, a test in `tests/` for each change (the log, recovery and the disk are where bugs hide, test failures too). A benchmark goes in `benchmarks/`.

## Commit messages

`me/COMMIT.MD` lists the types (`feat`, `fix`, `perf`, `refactor`, `test`, `docs`, `build`, `ci`, `chore`). The message is `type: what was done`, past tense, lower case. Example: `fix: wrote a record of the log again when the disk had no room`. Write the message in English. Commit your change in small steps, one idea in each commit.

## Pull request checklist

- [ ] It builds and the tests above pass (add a test for new behavior or a fix).
- [ ] The style rules above are followed, headers and files include only what they need.
- [ ] A line is added under `Unreleased` in the changelog.
- [ ] The guide page of the module you changed is updated (see below).
- [ ] No version number changed, no tag made.
- [ ] Security impact was thought through, see the [THREAT_MODEL.md](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md) (in the Ansekai repo).
- [ ] The commit messages follow the style above.

## Changelog

Every change adds one line under `## Unreleased` in [CHANGELOG.md](CHANGELOG.md) (create that heading at the top if it is missing).

**Never bump a version or make a tag yourself.** Versions are raised by the maintainer, who merges the Unreleased lines into a new version section. Do not edit version numbers in `package.json`, `CMakeLists.txt` or similar files.

## The guide and how to update it

The reading guide of this repo is in `guide/`: an entry page ([guide/README.md](guide/README.md)), one folder per module under `guide/en/<module>/` with a Turkish twin under `guide/tr/<module>/`, and an `ARCHITECTURE.md` / `ARCHITECTURE.tr.md` next to the source of each module. When you change a module, change its guide page and its architecture file in the same pull request, in both languages if you can (say so in the pull request if you write only one). Keep the plain style: what it is, who uses it, where to look, what bites. Check that every relative link still points at a file.

## Security

The threat model is in [THREAT_MODEL.md](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md) (in the Ansekai repo). Report a security problem privately to the email in `SECURITY.md` of the Ansekai repo, not in a public issue.
