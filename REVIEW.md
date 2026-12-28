1. Does the PR change the syntax, or what existing code means? If so, the author must approve it.
2. Is it reasonable, correct and concise?
3. Is it best practice, or made up on the spot? Every implementation needs a reference, such as Go, LLVM, Rust or Zig.
4. Does it have redundant fallbacks, or hide errors? Every problem must surface directly. Logic must be simple and direct, not padded with safety nets.
