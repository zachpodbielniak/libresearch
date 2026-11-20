# Troubleshooting libresearch

## First commands

```bash
libresearch config check                          # config + engines + modules; exit 4 on problems
libresearch -v search --json -n 3 test | jq '.engines'
libresearch --server "$S" health                  # live engine health of a server
curl -fsS "$S/api/v1/modules" | jq .errors
```

## Engine states

| State | Meaning | Action |
|---|---|---|
| `blocked` | captcha/403/429/503 | rate-limited; suspended with backoff. Use `proxy.*`/Tor, a long-running server, or disable the engine |
| `timeout` | too slow | raise `search.timeout_ms` or `engines.ID.timeout_ms`; check proxy. "cut off N ms after the first engine answered": slower than the others by more than `search.straggler_ms` (1500; 0 = always wait); not counted toward suspension |
| `fetch-error` | transport/HTTP error | read `message` |
| `parse-mismatch` | page no longer matches selectors | engine markup changed: refresh fixture + YAML |
| `suspended` | skipped after failures; a repeat block doubles the wait up to `health.suspend_max_s` (1 day) | wait (message has seconds left) or restart |
| `empty` | no results | rephrase |

## Exit codes / API errors

- Exit 3 / all engines failed: this address is being refused. API engines (wikipedia, github, crates, npm, archlinux, ...) rarely block; scraped ones (brave, startpage, mojeek, bing) do; startpage is off by default (a JS proof-of-work page).
- Exit 2 / `no_engines`: the category/engine list has no enabled engine; `libresearch engines -C CATEGORY`. Engines needing `instance` (invidious, searxng, yacy) say so.
- 401/403 from the API: `api.require_token` is on; send `Authorization: Bearer TOKEN`. `/api/v1/config` always needs one.
- 421 `misdirected`: a private instance reached by a name it does not answer to (DNS-rebinding guard); add it to `server.allowed_hosts`, or use the IP/localhost.
- 403 on `/api/v1/saved` writes or `/x/` POSTs: `Sec-Fetch-Site: cross-site` or an `Origin` naming another host.
- Engine error `refusing a redirect from HOST to non-public address`: a public engine redirected into the local network; deliberate.
- 429: per-client rate limit; behind a proxy set `server.trusted_proxies` or everyone shares one bucket.
- 403 `forbidden` from fetch/proxy: the SSRF guard refused a private/loopback target or a non-image type. Only for trusted local use: `safe_fetch.allow_private: true`.

## Configuration errors

Messages name file and key (`unknown key 'server.prot'`, `must be an integer between ...`, `must be one of ...`). A layer with an error is ignored entirely. `libresearch config paths` shows which files are read; `-c FILE` replaces system and user files.

## Modules

| Error | Cause |
|---|---|
| `missing libresearch_module_abi()` | not built with `LRS_MODULE_DEFINE_ENTRY` |
| `rebuild it` | built for another module ABI |
| `compilation failed` | script plugin C error (gcc output included) |
| `no C compiler available` | gcc missing where script plugins run (e.g. the container image) |
| `already loaded from` | duplicate module in two directories |
| `requires module ... not installed/disabled`, `dependency cycle` | dependency problem |
Plugin code edits need a restart.

Research module: `unknown command 'research'` = not active; `the model answered with no text` = raise `modules.research.max_tokens`; time-limit errors = raise `modules.research.timeout` or use fewer `pages`; `research is busy` = `max_busy`. See [research.md](research.md).

## Web server

| Symptom | Check |
|---|---|
| `cannot listen` | port in use / bad address |
| images missing | proxy refused (private target, non-image) or CSP when `ui.image_proxy` is off on a public instance |
| settings "Not saved" | expired CSRF cookie, blocked cookies, or cross-origin POST |
| OpenSearch links use http | set `server.base_url` or trust the proxy for `X-Forwarded-Proto` |
| reload had no effect | key needs restart (logged), or the new config was invalid (logged; old one kept) |

## Build

`Missing pkg-config module 'X'` → install its Fedora `-devel` package. `deps/... missing` → `git submodule update --init`. Stale behaviour after a submodule bump → `make deps`. Any warning is a bug.
