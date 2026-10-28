# libresearch — notes for coding agents

GLib/GObject metasearch engine: library `libresearch-1.0` (src/), CLI `libresearch` (clients/cli/), web server `libresearchd` (clients/web/, htmx-glib). Docs are org-mode in `docs/`; start at `docs/index.org`. The `/libresearch` skill in `skills/libresearch/` documents use, configuration and extension.

- Build: `make -j8`; test: `make tests` (hermetic, must pass); sanitizers: `make DEBUG=1 SANITIZE=1 tests`; GIR: `make GIR=1 gir`.
- Zero warnings (gnu89, gcc). Fix code, never flags. Tabs, `snake_case`, `/* */` comments, GIR annotations on public API, SPDX AGPL-3.0-or-later headers.
- Business rules live in `src/`. Every surface calls `lrs_search_service_search_async()`.
- New config keys: add to the schema table in `src/config/lrs-config.c`, then `make generate` (a test checks drift).
- Output format changes: regenerate `tests/golden/` with `LRS_UPDATE_GOLDEN=1` and review.
- Built-in engines need a fixture in `tests/fixtures/engines/` and a parse case in `tests/test-engines.c`.
- Behaviour changes come with tests and the matching `docs/*.org` update in the same commit.
- Work in a git worktree under `trees/`; Conventional Commits.
- Fedora build packages: `make list-packages`. Never install host packages without asking.
