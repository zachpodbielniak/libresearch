# Building, testing and changing libresearch

## Dependencies

Fedora: `gcc make pkgconf-pkg-config glib2-devel libsoup3-devel json-glib-devel libxml2-devel libyaml-devel` (+ `gobject-introspection-devel` for `make gir`). `make list-packages` prints them. On Immutablue/Hyacinth Macaw add them to the image build; do not layer packages or start a usr-overlay without the user's approval.

Submodules (`git submodule update --init --recursive`): `deps/yaml-glib` (`make lib`), `deps/htmx-glib` (`make static`, daemon only, pinned to v1.2.0), `deps/crispy` (`make lib`), `deps/libre-query-language` (LQL, pinned to a release, ≥0.9 for `get_extra_time_ms`; `make lib` only; whole-archive into `libresearch-1.0.so`), `deps/ai-glib` (`make static`, only with `AI=1`, one private `libresearch-ai-glib.so` linked into `ai.so`, `decide.so`, `research.so`, `test-ai` and `test-research`; needs `libdex-devel gstreamer1-devel gstreamer1-plugins-base-devel`). Archives build once when missing; `make deps` forces a rebuild after a submodule bump. `INDEX=1` builds the personal index module `modules/index/index.so` and `test-index` against system SQLite (Fedora `sqlite-devel`).

## Targets

| Target | Effect |
|---|---|
| `make` / `make all` | library (.a/.so/.pc), `libresearch`, `libresearchd`, modules |
| `make tests` | build + run the hermetic suite (13 suites; +`test-ai`, `test-research` with `AI=1`, +`test-index` with `INDEX=1`; logs in `build/<type>/tests/*.log`) |
| `make DEBUG=1 SANITIZE=1 tests` | ASan + UBSan run |
| `make test-valgrind` | valgrind run |
| `make test-live` | opt-in live engine check (network) |
| `make generate` | regenerate `data/default-config.yaml` + `docs/config-reference.org` from the schema |
| `make GIR=1 gir` | `Libresearch-1.0.gir`/`.typelib` (builds LQL's `Lql-1.0.gir` first) |
| `make install` / `uninstall` | `PREFIX`, `DESTDIR` honoured |
| `make install-skills` / `uninstall-skills` | this skill → `~/.agents/skills/libresearch` + links in `~/.claude/skills`, `~/.grok/skills` (`SKILLS_LINK=1` symlinks the tree) |
| `make container` | podman image from `Containerfile` |
| `make clean` / `distclean` | remove builds; never run `clean` concurrently with a build |

Flags: `DEBUG=1`, `SANITIZE=1`, `V=1`, `GIR=1`, `SKILLS_LINK=1`; overrides `AGENTS_HOME`, `CLAUDE_DIR`, `GROK_DIR`.

## Source layout

`src/` library (`model/ core/ config/ net/ cache/ engine/ infobox/ interfaces/ module/ lens/ bang/ extract/`, umbrella `libresearch.h`), `clients/cli/`, `clients/web/` (`web-app.c` middleware + composition, `web-pages.c`, `web-api.c`, `web-proxy.c`, `web-static.c`, `web-util.c`), `modules/<name>/`, `data/` (engines, bangs, schemas, web assets, themes — compiled in as GResources), `tests/` (suites, `support/`, `fixtures/`, `golden/`, `modules/`), `docs/*.org`, `skills/libresearch/`.

Everything is discovered by wildcard: new `src/*/*.c`, `tests/test-*.c`, `modules/<name>/*.c`, `data/engines/*.yaml` need no Makefile edits. Public headers go into `src/libresearch.h`.

## Conventions (enforced)

- C: gnu89, gcc, tabs (4 wide), `snake_case` functions/variables, `PascalCase` types, `/* */` comments only, `g_autoptr`/`g_autofree`/`g_steal_pointer`, GObject-Introspection annotations on public API, SPDX AGPL-3.0-or-later headers.
- Zero warnings with `-Wall -Wextra -Wshadow -Wformat=2 -Wmissing-prototypes -Wstrict-prototypes -Wdeclaration-after-statement -Wundef -Wwrite-strings`. Fix code, never flags.
- One operation: every surface calls `lrs_search_service_search_async()`; business rules live in `src/`, not `clients/`.
- Configuration keys are added to the schema table in `src/config/lrs-config.c`, then `make generate`; the drift test fails otherwise.
- Output format changes: regenerate golden files with `LRS_UPDATE_GOLDEN=1 build/release/tests/test-output -p /serialize/golden` and review the diff.
- Docs are org-mode in `docs/`, updated in the same change as the code.

## Tests

Hermetic: engines point at `LrsTestServer` (local SoupServer, canned bodies, delays, hit counts); each case gets isolated XDG dirs (`lrs_test_init`). Web tests run real routes over HTTP; CLI tests run the binary as a subprocess (including `--server` against an in-process daemon). Add a test with every behaviour change; exercise the failure path (timeouts, cancellation, rejection), not just success. Run one case: `build/release/tests/test-web -p /web/auth`.

Engine fixtures: `tests/fixtures/engines/` are real captures (scrub echoed IPs/cookies). Built-in engines must have a parse case in `tests/test-engines.c`.

## Commits

Conventional Commits; work in a git worktree under `./trees/`.
