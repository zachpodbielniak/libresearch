# libresearch configuration reference

YAML validated against one schema. Every key has a default; keep only what you change. Full key table: `docs/config-reference.org` or `libresearch config reference`; commented example: `libresearch config defaults`.

## Layers (later wins, key by key)

1. built-in defaults
2. `/etc/libresearch/config.yaml`
3. `$XDG_CONFIG_HOME/libresearch/config.yaml`
4. `config.c` (crispy C script: `~/.config/libresearch/config.c` or `plugins.config_script`)
5. `-s key=value` / `--set`

`-c FILE` / `--config FILE` / `LIBRESEARCH_CONFIG` replaces 2, 3 and the default `config.c`. `libresearch config paths` prints every location.

## Rules

- Unknown sections/keys, wrong YAML node kinds, out-of-range numbers and invalid choices are errors; a layer with any error changes nothing.
- `key:` with no value resets that key to its default.
- `engines`, `modules`, `lenses` merge mapping by mapping across layers; lists (and `bangs`) are replaced.
- Secrets (`api.tokens`, `proxy.url`) are redacted in `config dump` and `/api/v1/config`.
- Validate: `libresearch config check` (exit 4 on any problem, including broken user engines and modules). Inspect: `libresearch config dump`.
- `libresearchd` reloads on `SIGHUP`; keys marked restart (host, port, cache dir, plugin settings, rate-limit sizes) need a restart.

## Sections and the keys most often changed

| Key | Default | Notes |
|---|---|---|
| `server.host` / `server.port` | `127.0.0.1` / `8087` | restart |
| `server.public` | `false` | hosted mode: Secure cookies, HSTS, rate limits, image proxy forced |
| `server.base_url` | `""` | public URL for OpenSearch/absolute links |
| `server.trusted_proxies` | `[127.0.0.1/32, ::1/128]` | whose X-Forwarded-For/Proto to trust |
| `server.allowed_hosts` | `[]` | private instance: extra Host names (`.lan` = subdomains, `"*"` = any); IPs, localhost, machine name, base_url host always allowed |
| `search.default_category` | `web` | web, images, videos, news, code |
| `search.results_per_page` | `20` | 5..100 |
| `search.timeout_ms` | `4000` | per-engine default |
| `search.straggler_ms` | `1500` | after the first engine answers with results, others get this much more; 0 = wait for each timeout |
| `search.safesearch` / `search.language` | `moderate` / `en-US` | |
| `search.autocomplete` | `duckduckgo` | duckduckgo, brave, none |
| `search.infoboxes` | `true` | |
| `search.rrf_k` | `60` | rank-fusion constant |
| `http.user_agents` | built-in list | rotated per request |
| `http.max_retries` | `1` | transport retries (another proxy when listed) |
| `proxy.url` / `proxy.list_file` | `""` | one proxy, or a rotated list (`#` comments) |
| `proxy.randomize_credentials` | `false` | Tor stream isolation |
| `cache.enabled` / `cache.dir` | `true` / XDG cache | |
| `cache.ttl_search` / `ttl_infobox` / `ttl_media` | 3600 / 86400 / 604800 s | |
| `health.suspend_base_s` / `suspend_max_s` / `failures_before_suspend` | 60 / 86400 / 3 | |
| `rate_limit.enabled` | `false` | always on when public |
| `rate_limit.search_per_minute` / `api_per_minute` / `proxy_per_minute` | 30 / 60 / 600 | restart |
| `api.enabled` / `api.require_token` / `api.tokens` | true / false / [] | tokens are secrets |
| `api.cors_origins` | `[]` | `"*"` allows any |
| `api.searxng_compat` | `true` | `/search?format=json` |
| `ui.theme` / `ui.accent` | `catppuccin-mocha` / `mauve` | |
| `ui.open_in_new_tab` / `ui.infinite_scroll` / `ui.image_proxy` | false / true / true | |
| `safe_fetch.max_bytes` / `timeout_ms` / `max_redirects` | 5 MiB / 10000 / 5 | |
| `safe_fetch.media_timeout_ms` | `5000` | `/proxy` image deadline |
| `cache.ttl_media_miss` | `1800` | seconds a failed `/proxy` image is remembered |
| `safe_fetch.allow_private` | `false` | never on a public instance |
| `extract.max_chars` | `20000` | fetch text limit |
| `archive.links` | `true` | Wayback / archive.today links under results (visitors can turn off) |
| `archive.wayback_url` | `https://web.archive.org` | result links + `fetch --archive` snapshots; empty disables |
| `archive.today_url` | `https://archive.ph` | archive.today result link; empty hides it |
| `archive.availability_url` | `https://archive.org/wayback/available` | finds the newest snapshot |
| `privacy.log_queries` | `false` | |
| `plugins.enabled` / `plugins.dirs` / `plugins.engine_dirs` / `plugins.config_script` | true / [] / [] / "" | restart |

## Free-form sections

```yaml
engines:                 # overrides: enabled, weight, timeout_ms, instance, vars, max_results, user_agent,
                         #   token/token_file/token_env/token_env_file, allow_public; "base: <id>" adds an instance
  startpage: { enabled: true }   # off by default: a JS challenge for automated clients
  ddg: { weight: 1.5, timeout_ms: 3000 }
  invidious: { instance: "https://invidious.example.org" }
  myengine:              # a mapping with a url is a full inline engine definition
    categories: [web]
    format: json
    url: "https://api.example.org/search?q={query}"
    results: items
    fields: { url: link, title: name }
lenses:
  block: [pinterest.com]
  boost: { wikipedia.org: 1.5 }        # 0 < factor <= 10; most specific domain wins
  rewrite: { reddit.com: old.reddit.com }
bangs:
  - { trigger: aw, name: ArchWiki, url: "https://wiki.archlinux.org/index.php?search={query}" }
  - { trigger: rs, name: Rust, category: code, engines: [crates, github] }
modules:
  infobox-hash: { enabled: true, uppercase: true }
  ai: { enabled: true, auto_summary: true }   # opt-in; needs `make AI=1`; see references/ai.md
  research: { enabled: true, provider: ollama, model: gemma4:12b, pages: 6 }   # opt-in; `make AI=1`; references/research.md
```

## config.c

```c
#include <libresearch.h>
G_MODULE_EXPORT void libresearch_config_init(LrsConfig *config);
G_MODULE_EXPORT void
libresearch_config_init(LrsConfig *config)
{
	lrs_config_set_int(config, "search.timeout_ms", 2500);
	lrs_config_set_bool(config, "server.public", g_getenv("HOSTED") != NULL);
}
```
Compiled with crispy; trusted code; skipped when `plugins.enabled` is false. Setters: `lrs_config_set_string/int/bool/strv`.

## Environment

`LIBRESEARCH_CONFIG`, `LIBRESEARCH_SERVER`, `LIBRESEARCH_TOKEN`, `LIBRESEARCH_PLUGIN_CFLAGS`, `XDG_CONFIG_HOME`, `XDG_CACHE_HOME`.

## LQL

`lql.enabled`, `lql.max_query_chars`, `lql.max_stages`, `lql.max_rows`, `lql.max_model_rows`, `lql.timeout_ms`, `lql.max_bytes` (256 MiB), and `rate_limit.query_per_minute`; see [lql.md](lql.md).

## Reader

`reader.enabled`, `reader.adapters`, `reader.sites` (`ADAPTER=HOST[PATH]`: `forgejo=git.example.org`, `mediawiki=wiki.example.org/w/api.php`, `recipe=...`), `reader.allow_public`, `reader.max_pages`, `reader.timeout_ms`, `reader.cache_ttl`, `reader.max_blocks`, `reader.stackexchange_key` (secret), `reader.recipe_hosts`, ...; see [reader.md](reader.md).
