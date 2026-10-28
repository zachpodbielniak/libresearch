# libresearch — notes for coding agents

GLib/GObject metasearch engine: library `libresearch-1.0` (src/), CLI `libresearch` (clients/cli/), web server `libresearchd` (clients/web/, htmx-glib). Docs are org-mode in `docs/`; start at `docs/index.org`. The `/libresearch` skill in `skills/libresearch/` documents use, configuration and extension.

- Build: `make -j8`; test: `make tests` (hermetic, must pass); sanitizers: `make DEBUG=1 SANITIZE=1 tests`; GIR: `make GIR=1 gir`.
- Zero warnings (gnu89, gcc). Fix code, never flags. Tabs, `snake_case`, `/* */` comments, GIR annotations on public API, SPDX AGPL-3.0-or-later headers.
- Business rules live in `src/`. Every surface calls `lrs_search_service_search_async()`.
- New config keys: add to the schema table in `src/config/lrs-config.c`, then `make generate` (a test checks drift).
- Output format changes: regenerate `tests/golden/` with `LRS_UPDATE_GOLDEN=1` and review.
- Built-in engines need a fixture in `tests/fixtures/engines/` and a parse case in `tests/test-engines.c`.
- Behaviour changes come with tests and the matching `docs/*.org` update in the same commit.
- Work in a git worktree under `trees/`; Conventional Commits (`feat(scope): ...`, `fix`, `docs`, `test`, `refactor`, ...). Do not push unless asked, except that a version bump is always pushed with its tag (see Versioning).
- Fedora build packages: `make list-packages`. Never install host packages without asking.

## Versioning

The version lives in `config.mk` (`VERSION_MAJOR`, `VERSION_MINOR`, `VERSION_MICRO`) and every
release on master carries an annotated tag `v<MAJOR>.<MINOR>.<MICRO>` (e.g. `v0.1.0`) on the
commit that sets it. `v0.1.0` is the first release (library, CLI, daemon, engines, tests, docs).

- **Micro** (+1): every change landing on master that changes what is built: bug fixes, patches,
  small features, options, engine fixes, polish (`fix`, `perf`, small `feat`, `refactor`). Changes
  that touch only docs, tests or tooling (`docs`, `test`, `ci`, `chore`) do not bump; they ride
  with the next release.
- **Minor** (+1, micro back to 0): a major feature: a new subsystem, a new surface, a new engine
  format, or anything that breaks compatibility with earlier versions (config keys, CLI/JSON
  output schemas, REST API, module ABI/hook interfaces, GIR API).
- **Major**: never bumped without asking the user first.
- `API_VERSION` (GIR namespace / `libresearch-1.0`) and `LRS_MODULE_ABI_VERSION` are separate and
  not changed by these bumps; the module ABI changes only with an incompatible module contract.

One bump per landing, the highest kind it contains: a merge that lands several changes bumps once
(minor if any is a major feature, else micro).

- **Every landing is released at once.** Each landing on master that changes the build bumps,
  is tagged and pushed immediately; nothing that changes the build waits on master untagged for a
  later release. Tag only after `make clean all`, `make tests` and `make GIR=1 gir` pass with zero
  warnings; the long opt-in runs (`make DEBUG=1 SANITIZE=1 tests`, `make test-live`) run
  afterwards, and every fix they need lands as its own micro (`v0.1.1`, `v0.1.2`, ...), each
  tagged and pushed.
- **Merging a branch** (the usual case): bump in the merge commit itself, so the tag marks the
  merge and the branch never carries a version:

  ```bash
  git merge --no-ff --no-commit feat/x     # resolve conflicts if any
  $EDITOR config.mk                        # bump VERSION_MINOR or VERSION_MICRO
  make clean all && make tests             # the targets the change needs
  git commit                               # merge message names the new version
  git tag -a v0.2.0 -m 'v0.2.0'
  git push origin master v0.2.0
  ```

  Fast-forward merges have no commit to hold the bump; use `--no-ff`. A merge that lands only
  docs/tests may fast-forward and is not tagged.
- **Working directly on master**: bump `config.mk` in the change's own commit (or, for a run of
  commits, in the last one), then tag that commit and push it with the tag.
- Tag only a commit whose `config.mk` matches the tag, after its build and tests pass; never move
  or delete a pushed tag; a broken release is fixed by the next micro.
