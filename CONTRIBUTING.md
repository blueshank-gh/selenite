# Contributing to Selenite

This file covers the build, the review rules, and what a useful report looks like.\
It is short on purpose: a clean history and a reviewable diff matter more than process.

If you just want to fix something, branch, make a focused change, rebase onto the latest develop, and open a pull request.

## Build

The build targets CMake presets.\
Initialize the DynSOL submodule first, then configure the preset for your platform and build the configuration preset:

```powershell
git submodule update --init --recursive
```

```powershell
cmake --preset windows-x64
cmake --build --preset release --parallel
```

Use `windows-x86` for a 32-bit Windows build.\
On Linux:

```bash
cmake --preset linux-x64
cmake --build --preset linux-x64-release --parallel
```

Use `linux-x64`, `linux-x86`, `linux-arm64`, or `linux-arm` with the matching `<preset>-release` build preset.\
Cross-compile 32-bit ARM on another Linux host with `-DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/linux-arm.cmake`.

Output is written under `build/<preset>/bin/<Config>/`, for example `build/windows-x64/bin/Release/`.\
Build `debug` when the change touches lifecycle, timing, or queue behavior.

## Test

The end-to-end suite lives under `tests/` and is wired into CTest.\
When you add behavior, add a test and wire it into CTest in the same change.\
State exactly what you ran to verify the change.

For a networking change, include at least one of:

- A loopback test with a real socket close and a real timeout path.
- A test that proves no Lua callback runs outside `selenite.runtime()`.
- A load or backpressure check for the queue path you touched.

## Format and style

- Use ASCII punctuation in source, documentation, commit messages, and examples.
- Do not use em dashes, en dashes, curly quotes, ellipses, or emojis.
- Match the indentation and naming of the file you are editing.
- Keep comments sparse. Do not add a comment that restates the code.
- Do not mix formatting churn into a functional change.
- Keep public examples runnable or clearly marked as a design draft.

If a `.clang-format` file lands, run it on changed C++ files.\
Do not reformat files you did not otherwise touch.

## Dependencies

A new dependency needs a module, a flag, and a reason.

- Tie it to a specific module or feature.
- Gate optional modules behind a build flag. TLS, libsodium, and libdatachannel are enabled by default when found, and auto-disabled with a warning otherwise.
- Prefer header-only libraries and pin the version.
- Check the license before adding it.
- Do not add a second TLS stack or a second event loop backend without a compatibility reason.
- Do not make configure download arbitrary packages.

## Reporting issues

Search existing issues first.\
Duplicates are closed.

### Bugs

A good bug report answers:

- What happened.
- What you expected instead.
- Which module and which Lua version (5.1, 5.2, 5.3, 5.4, or LuaJIT).
- Platform and architecture, for example Windows x64, Linux x64, or Linux arm64.
- Build configuration: `release` or `debug`, and whether TLS was enabled.
- How to reproduce it, with the smallest snippet or script you have.
- Any relevant log output, sanitized.

Do not paste keys, tokens, private URLs, or raw user payloads.\
Sanitize first.

### Feature requests

Describe the problem you are trying to solve, not just a name for a feature.\
Say which module it belongs to and whether it needs a new flag or dependency.\
If the feature only makes sense for one host, such as Garry's Mod or a specific engine loop, say so up front.

## Pull requests

1. Branch from the latest develop branch.
2. Make one logical change per pull request.
3. Keep unrelated formatting, renames, and refactors out of the diff.
4. Rebase before opening the pull request.
5. Build `release` and, when the change touches lifecycle or timing, `debug`.
6. Update the docs when behavior or a public name changes.
7. Explain what you verified and how.

Commit messages use the `type - description` form, for example `docs - clarify TLS selection`, `feature - add TCP listener`, or `fix - drain closed handles`.\
Do not create a release, tag, or package from a pull request.\
Maintainers handle publication.

### What gets closed

Pull requests that are primarily generated without human review, that do not build, or that claim unfinished modules are done will be closed.\
A reviewer may ask for a change instead of closing, but a second attempt starts from a clean branch and a smaller diff.

## AI and LLM usage

Limited AI use is allowed as an assistive tool.\
It is not a replacement for authorship, understanding, or review.

- Disclose AI or LLM use in the pull request or issue.
- Understand and verify what you submit. If you cannot explain it, do not ship it.
- Do not use AI output to answer reviewers for you.
- Do not open generated pull requests, issues, or trackers without human verification.

Contributors are expected to stand behind the result.

## License

Selenite is licensed under the Apache License, Version 2.0.\
See [LICENSE](./LICENSE) and [NOTICE](./NOTICE).\
By contributing, you agree that your contribution is provided under the Apache License, Version 2.0.
