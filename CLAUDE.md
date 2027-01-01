# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

Detailed guidance lives in project skills under `.claude/skills/`, loaded on demand:

- `architecture` — source layers, signal flow, threading rules, names in C++
  code, and where to make a change
- `format` — clang-format / cmake-format usage and style files
- `commit-messages` — commit message convention

## Critical constraint

**Never add `-ffast-math`** to C++ compilation flags. It enables
`-menable-no-nans` and `-menable-no-infs`, which let the compiler remove
`std::isfinite()` checks without a warning. The compressor's gain loop needs
these checks to recover from NaN and infinity. Use the CMake Release default,
`-O3 -DNDEBUG`, which already includes vectorization in Clang.

Use only American English spelling for documentation.

Mannered prose substitutes metaphor and flourish for direct statement. Instead of "a parameter worth varying," the mannered writer produces "a dial worth turning." Instead of "this point still matters," they write "this point earns its keep." The phrases exist to display the writer, not to convey the idea, and readers can tell. That is why mannered prose irritates: it makes the reader work harder so the writer can perform. It is also imprecise. Metaphors drag in connotations the writer did not choose and cannot control. The fix is to say what you mean. When a literal phrase is available, use it. Please remove all mannered prose.

When a repository's documentation and its existing code disagree, follow the conventions used in the existing code, and in your final reply point out each inconsistency you found between the documentation and the code.

