# libresearchd REST API reference

Base: `http://127.0.0.1:8087` by default. OpenAPI 3.1: `GET /api/v1/openapi.yaml`. JSON unless `format=` says otherwise; `Cache-Control: no-store`. Errors: `{"error":{"code","message"}}` with a matching status. Partial engine failure is still 200 — check `engines[].state`.

## Auth, CORS, limits

- `api.require_token: true` → send `Authorization: Bearer TOKEN` (missing 401 + `WWW-Authenticate: Bearer`, wrong 403). Also gates `/search?format=json`.
- `/api/v1/config` always needs a token (403 if none configured).
- `api.enabled: false` → API routes 404.
- `api.cors_origins: [...]` (or `"*"`) → browser origins allowed; preflight `OPTIONS` → 204.
- Rate limits per client address/minute (`rate_limit.*`, always on when `server.public`) → 429 `rate_limited`, `Retry-After: 60`.

## Endpoints

| Method/path | Purpose |
|---|---|
| `GET /api/v1/search` | search (`libresearch.search/1`, same as CLI `--json`) |
| `GET /api/v1/query?q=LQL` | run an LQL query (`libresearch.query/1`); see below and [lql.md](lql.md) |
| `GET /api/v1/research?q=&deep=&pages=&format=` | research mode: a cited answer (`libresearch.research/1`, or `org`/`markdown`/`text`/`yaml`); needs the research module (404 otherwise); takes minutes; see [research.md](research.md) |
| `GET /api/v1/read?url=&format=&fresh=` | a page through the reader: the record (`libresearch.page/1`, default) or `org`/`text`/`html`; 403 reader off / public without `reader.allow_public`, 404 no adapter, 502 site failed, 504 timeout; see [reader.md](reader.md) |
| `GET /api/v1/infobox?q=` | instant answers only |
| `GET /api/v1/fetch?url=&max_chars=&archive=` | readable page text (`libresearch.fetch/1`), SSRF-guarded; `archive=fallback\|only` uses the Wayback Machine (sets `archive_url`, `archived_at`) |
| `GET /api/v1/autocomplete?q=` | `["q", ["suggestion", ...]]` |
| `GET /api/v1/engines` | engines (`libresearch.engines/1`) |
| `GET /api/v1/stats` | engines + live health, `uptime_s`, `version` |
| `GET /api/v1/bangs` | bangs (`libresearch.bangs/1`) |
| `GET /api/v1/modules` | modules + load errors |
| `GET /api/v1/config` | effective config as YAML, secrets redacted (token required) |
| `GET /api/v1/openapi.yaml` | OpenAPI document |
| `GET /search?q=&format=json` | SearXNG-compatible JSON (also `csv`, `rss`; `categories`, `pageno`, `language` accepted) |
| `GET /healthz` | `{"status":"ok","version":"..."}` |
| `GET /read?url=` | the reader view (HTML); without `url`, a form and the adapter list |
| `GET /wiki?q=&p=&lang=` | searches `wiki.engines` (Wikipedia); articles open in the reader (HTML; for JSON use `/api/v1/search?engines=wikipedia`) |
| `GET /research?q=` | the research page (HTML); the form posts to `/x/research/start`, polled at `/x/research/poll?r=ID`, exported at `/x/research/export?r=ID&format=org` |

### /api/v1/search parameters

| Param | Values |
|---|---|
| `q` (required) | ≤1024 bytes; bangs honoured |
| `category` | `web` `images` `videos` `news` `code` (`general`, `it` aliases) |
| `page` | 1..50 |
| `limit` | 1..100 |
| `engines` | comma-separated ids |
| `lang` | e.g. `en-US` |
| `safesearch` | `off`/`moderate`/`strict` or `0`/`1`/`2` |
| `time_range` | `any` `day` `week` `month` `year` |
| `nocache=1`, `infobox=0` | bypass cache, skip infoboxes |
| `format` | `json` (default) `jsonl` `yaml` `csv` `rss` `plain` |
| `fields` | result fields to keep |

### /api/v1/query parameters

`q` (required, ≤ `lql.max_query_chars`; shorthand and `lql:` accepted), `explain=1` (plan only, in `explain`), `format` (`json` `jsonl` `yaml` `csv` `rss` `plain`), `fields` (column names, in order). `category`, `engines`, `lang`, `safesearch`, `time_range`, `nocache` (and `page`, `limit`) are defaults for every `search` in the query. Document: `schema`, `query`, `columns` `[{name,type}]`, `rows`, `engines`, `confidential`, `explain`, `elapsed_ms`. Errors: `{"error":{"code":"invalid_query"|"search_failed","message","detail","line","column"}}` — 400 query error, 422 over a limit, 502 a search failed; 403 when `lql.enabled` is false; 429 over `rate_limit.query_per_minute` (10). `/query` is the HTML page.

Saved queries ([saved-queries.md](saved-queries.md)): `GET /api/v1/saved` (`{schema: "libresearch.saved-list/1", queries: [{name, query, description, created, updated, seen, feed_url}]}`), `POST /api/v1/saved` (`name`, `q`, `description`, `replace=1`; 201, the query is planned first), `GET`/`DELETE /api/v1/saved/NAME`. The feed is `GET /feeds/NAME?key=KEY` (RSS; 404 for a wrong key or name). Off on `server.public` without `saved.allow_public`.

## Error codes

| HTTP | code | When |
|---|---|---|
| 400 | `invalid_argument` | bad/missing parameter, format or field |
| 400 | `no_engines` | nothing serves that category/engine list |
| 401 | `unauthorized` | missing token |
| 403 | `forbidden` | wrong token, origin refused, SSRF guard, wrong media type |
| 404 | `not_found` | unknown endpoint / API disabled |
| 413 | `too_large` | fetched body over the limit |
| 429 | `rate_limited` | over the per-client limit |
| 502 | `network` `http` `parse` | remote page failed |
| 504 | `timeout` | remote page too slow |

## Examples

```bash
S=http://127.0.0.1:8087
curl -fsS "$S/api/v1/search?q=gobject&limit=3" | jq '.results[] | {url,title,engines}'
curl -fsS "$S/api/v1/search?q=yaml+parser&category=code&engines=github,crates&fields=url,title"
curl -fsS "$S/api/v1/search?q=linux&category=news&time_range=week&format=rss"
curl -fsS "$S/api/v1/fetch?url=https%3A%2F%2Fdocs.gtk.org%2Fgobject%2F&max_chars=4000" | jq -r .text
curl -fsS "$S/api/v1/infobox?q=100%20usd%20to%20eur" | jq '.infoboxes[0]'
curl -fsS -H "Authorization: Bearer $LIBRESEARCH_TOKEN" "$S/api/v1/stats" | jq '.engines[] | {id, health}'
curl -fsS "$S/search?q=gobject&format=json" | jq '.results[0]'      # SearXNG shape
curl -fsSG "$S/api/v1/query" --data-urlencode 'q=search "glib", category: CODE | filter extra.stars > 100' | jq '.rows'
curl -fsSG "$S/api/v1/query" --data-urlencode 'q=gtk docs | filter site("docs.gtk.org")' -d explain=1 | jq -r .explain
```

SearXNG-speaking tools (Open WebUI, Perplexica, ...) work by pointing them at the instance root.

## HTML routes

`/` home, `/search` results (`fragment=1` → results body only, used by htmx; LQL typed there redirects to `/query`), `/query` (LQL editor, plan or rows), `/autocomplete` (htmx), `/help` (user guide rendered from the live instance: bangs, engines, answers, themes), `/settings` (GET form, POST save with CSRF token), `/proxy?url=` (image proxy, `image/*` only), `/opensearch.xml`, `/static/...`, `/favicon.svg`.
