# Guidelines

## Safety / legal
- Treat the game install as read-only. Never write under it; never copy game files into the repo; never commit extracted game data or large disassembly listings.
- Only open-source dependencies. Record each dependency's license in README when added.

## Engineering
- Implement APIs to match the real Win32/DirectX signature; verify arg counts and struct offsets (a wrong count silently corrupts the guest stack).
- Prefer real behavior over stubs when the game depends on the result; log (`fprintf(stderr, "[win32] ...")`) when a stub is hit that might matter.
- Keep host code robust against bad guest pointers where cheap, but do not over-engineer: unknown situations should trap loudly with context.
- Keep the Unicorn backend and (future) JIT behind the same `Cpu` surface so they can be diffed.
- Performance work (JIT, Metal) must be measured: frame-time histograms, not impressions.
- Add tests when adding deterministic components (PE loader, VFS, instruction translators).

## Process
- Use the "run → first failure → fix → repeat" loop; keep fixes minimal and general.
- Report honestly what was verified (ran the game, saw output) versus what only compiles.
