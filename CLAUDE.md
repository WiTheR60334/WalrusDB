# CLAUDE.md

## Commits and attribution

- Never add Claude as an author, co-author or contributor. Do not add
  `Co-Authored-By`, `Claude-Session`, "Generated with Claude Code" or any other
  Claude or Anthropic attribution to commit messages, PR descriptions, code
  comments or docs.
- Commit as the repository owner's git identity (set in the repo's local git
  config), never as `Claude <noreply@anthropic.com>`.
- Work directly on `main` unless asked otherwise.

## Project

walrusdb is a crash-safe, transactional key-value storage engine in C11
(B+tree, buffer pool, write-ahead log, ARIES-style recovery). The full plan is
`docs/DESIGN.md`; build stages are listed there with their gates.

- Build: `make`. Tests: `make test`, and `make test-crash` (kill -9). Sanitizers: `make asan`, `make tsan`.
  Benchmarks: `make bench` (smoke) or `bench/run_bench.sh` (full).
- Dependencies: a C11 compiler, `sqlite` and `leveldb` dev packages (only the
  benchmark links them; the engine never does).
- Flags are `-std=c11 -Wall -Wextra -Wpedantic`; keep the build warning-free
  (CI uses `-Werror` with gcc and clang).
- Each layer lives in its own folder under `src/` and only calls the layer
  directly below it. Public API goes in `include/walrus.h` only.
- Every sync a commit depends on goes through `wdb_sync_or_die`; never retry a
  failed fsync.
- Crash points use `WDB_FAILPOINT("name")` and are triggered with
  `WALRUS_FAILPOINT=name[:N]`.
