# Research mode (the `research` module)

A private answer engine: one *run* searches a question, reads the best pages, and has a model write an answer citing every statement as `[n]`; the citations are checked. Full documentation: `docs/research.org`.

## Is it available?

```bash
libresearch modules | grep research            # loaded and active?
libresearch research --help                    # the command exists in every build
curl -fsS "$S/api/v1/research?q=x" -o /dev/null -w '%{http_code}\n'   # 404 = module not active there
```

It needs `make AI=1` and `modules.research.enabled: true`. Exit code 4 from `libresearch research` means the module is not loaded or not active; `libresearch modules` says why (unknown key, `allow_public`, a provider the file policy refuses).

## When to use research instead of search + fetch

| Use `research` | Use `search` + `fetch` yourself |
|---|---|
| the user wants a written, cited answer and accepts the instance's model writing it | you (the agent) will read and synthesise, or must quote pages exactly |
| a question with an answer spread over several pages | finding a specific page, repo, package or file |
| monitoring how an answer changes (saved research feed) | monitoring new results (saved `search` feed) |
| a note for the user's org notes (`-f org`) | structured filtering (LQL `search | filter ...`) |

A run takes minutes (a local model reads ~70 000 characters). It sends page text to the configured AI provider: never research questions about private data, and note that confidential engines are refused anyway.

## CLI

```bash
libresearch research 'QUESTION'                          # text: answer, then [n] title / url
libresearch research --deep -P 10 'QUESTION'             # follow-up searches the model writes, 10 pages
libresearch research -f org 'QUESTION' > note.org        # notes-ready org file
libresearch research -f markdown 'QUESTION'
libresearch research --json 'QUESTION' | yq '.sources[] | select(.cited) | .url'
libresearch research -C code -e github,crates 'yaml parsers in C'   # search options shape the searches
libresearch --server "$S" research 'QUESTION'             # the server researches; any format locally
```

- Progress goes to stderr only when it is a terminal (and not `--quiet`); the answer prints when complete.
- `-f` accepts `text` (default), `markdown` (`md`), `org`, `json`, `yaml`; `--json`/`--yaml` too. `text`, `markdown`, `org` are refused by other commands.
- Exit codes: 0 answer, 2 usage, 4 module not loaded/active, 5 search/fetch/model failure.

### Org output (for the user's notes)

The header is `#+title:` (the question), `#+description:`, `#+authors: libresearch (provider · model)`, `#+categories: research`, `#+created:` / `#+updated:` (ISO 8601 with `+hh:mm` offset), `#+version: 1.0.0`; then `* Answer` (Markdown converted: headings from `**`, `*bold*`, `~code~`, `#+begin_src`, rules as `-----`, citations as `[[url][n]]`), `* Sources` (`n. [[url][title]]`, "(not cited)" where so) and, for deep runs, `* Searches`. Put it in the user's notes inbox (`~/Documents/notes/00_inbox/`) with an underscore file name when asked to save it.

## REST

```bash
curl -fsSG "$S/api/v1/research" --data-urlencode 'q=QUESTION' -d deep=1 -d pages=8
curl -fsSG "$S/api/v1/research" --data-urlencode 'q=QUESTION' -d format=org > note.org
```

Parameters: `q` (required, ≤2000 bytes), `pages` (1–20, capped at `max_pages`), `deep` (`1`/`true`/`on`), `format` (`json` default, `yaml`, `org`, `markdown`, `text`), and the search parameters (`category`, `engines`, `lang`, `time_range`, `safesearch`, `nocache`). Add the bearer token when the instance needs one.

The JSON document (`libresearch.research/1`):

```json
{"schema":"libresearch.research/1","question":"...","answer":"Markdown with [1] ...",
 "model":"ollama · gemma4:12b","elapsed_ms":157661,"deep":true,"dropped_citations":0,
 "queries":["question","follow-up 1","follow-up 2"],
 "sources":[{"n":1,"title":"...","url":"https://...","host":"...","excerpt":"...","query":"question",
             "read":true,"from_index":false,"cited":true,"engines":["duckduckgo"]}]}
```

Errors: 400 `invalid_argument`, 403 `research_failed` (confidential engine), 404 `not_found` (module not active), 429 `rate_limited`, 502 `research_failed` (search or model failed, including "the model answered with no text"), 503 (`max_busy` runs going), 504 `timeout`.

## LQL: `research "question"`

A source command (like `search`) added by the module:

```
research "QUESTION"
research "QUESTION", pages: 8, deep: TRUE, engines: ["github", "crates"]
research "QUESTION", deep: TRUE | filter kind == "source" and not cited | fields n, url
```

Booleans are `TRUE`/`FALSE` (upper case) in LQL. Rows: first an answer row (`kind = "answer"`: `title` = question, `text` = answer, `model`, `elapsed_ms`, `deep`, `queries`, `dropped_citations`), then one row per source (`kind = "source"`: `n`, `title`, `url`, `host`, `excerpt`, `read`, `from_index`, `cited`, `query`, `engines`). Unchanged, the table is presented as an answer (`/query`, RSS, the CLI's research formats); after `filter`/`fields` it is an ordinary table. The command lengthens the query's time limit by the module's model `timeout` (twice for deep) plus two minutes.

## Monitoring an answer

```bash
libresearch saved add io-uring-sec 'research "io_uring security issues this year", deep: TRUE'
libresearch saved show io-uring-sec     # the feed URL
```

The feed has one item per distinct answer (guid = hash of the answer text). The daemon serves the last answer for `saved.research_min_interval` seconds (6 h) before researching again; `libresearch saved feed NAME` always runs.

## Configuration (`modules.research`)

| Key | Default | Notes |
|---|---|---|
| `enabled` | false | opt-in |
| `provider`, `model`, `app`, `ai_config` | "", "", ai-tui, "" | resolve like the ai module (ai-tui's defaults) |
| `allow_files`, `allow_public`, `workdir` | false, false, "" | same meaning as the ai module; never enable without the user asking |
| `system_prompt` | "" | replaces the research instructions |
| `pages`, `max_pages` | 6, 12 | default and cap (≤20) |
| `page_chars` | 12000 | per page read |
| `min_relevance` | 0.7 | with decide |
| `max_per_domain` | 2 | 0 = no cap |
| `concurrency` | 4 | pages fetched at once |
| `deep`, `deep_queries` | false, 3 | |
| `max_tokens`, `timeout` | 3000, 240 | raise `max_tokens` for thinking models |
| `cache_max_age` | 604800 | personal index copies this fresh are used; -1 never |
| `per_minute`, `max_busy`, `ttl`, `max_runs` | 3, 2, 3600, 50 | web/run limits |

Plus `saved.research_min_interval` (21600). Validate with `libresearch config check` / `libresearch modules`.

## Behaviour to rely on

- Sources: relevance-ordered with decide; otherwise on-topic first (not a site's front page, shares a ≥4-letter word with the question). No duplicate URLs, ≤`max_per_domain` per host, http(s) only.
- Reading: personal index copy if fresh (`from_index`), else the SSRF-guarded fetch; unreadable pages fall back to the snippet (`read: false`).
- Citation check: `[1, 3]` → `[1][3]`; citations of nonexistent sources removed and counted (`dropped_citations`); `cited` per source. It does not verify that a page supports the sentence: when it matters, `fetch` the cited page and check.
- Confidential engines (tokens, `confidential: true`) end the run before the provider sees anything.

## Common errors

| Message | Fix |
|---|---|
| `the research module is not loaded/active` | `make AI=1`, `modules.research.enabled: true`, check `libresearch modules` |
| `unknown command 'research'` (LQL) | module not active on that instance |
| `the model answered with no text` | thinking model out of tokens: raise `max_tokens` |
| `the query ran longer than its time limit` | raise `timeout`, fewer `pages`, faster model |
| `research is busy` | `max_busy` runs going; wait |
| `reached a confidential engine` | by design; restrict `engines` |
| all sources `read: false` | sites block fetching; check `libresearch fetch URL` |
