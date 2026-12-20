## Summary

<!-- What this PR does and why. -->

## Related issue

<!-- Reference the issue this closes if any, e.g. `Closes #12`. -->

## Verification

<!-- What you ran to confirm it works: build presets, manual tests, Lua versions exercised. -->

## Checklist

- [ ] Built with the CMake presets (`windows-x64`, `windows-x86`, `linux-x64`, `linux-x86`, `linux-arm64`, or `linux-arm`)
- [ ] Formatting passes (`clang-format --dry-run --Werror --style=file`)
- [ ] Tested against the affected Lua targets (5.1, 5.2, 5.3, 5.4, 5.5, LuaJIT)
- [ ] TLS changes were tested with `SELENITE_ENABLE_TLS=ON` if applicable
