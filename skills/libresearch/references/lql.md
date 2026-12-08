# LQL in libresearch

Full documentation: `docs/lql.org`. LQL (libre query language) is a pipeline query language: a source produces rows, each `|` stage filters, reshapes, sorts or summarizes them. **For the language itself (commands, functions, syntax, NULL, types, errors) use the `/lql` skill.** This file covers only what libresearch adds: the `search` source, search predicates, per-engine translation, the local fallback, module functions and the surfaces.

## Entering LQL

| Where | How |
|---|---|
| CLI | `libresearch query 'LQL'` (`-x/--explain`, `-f json\|jsonl\|yaml\|csv\|plain`, `--fields a,b`) |
| CLI search | `libresearch search 'TEXT \| COMMAND ...'` (pipe shorthand) or `search 'lql: ...'` |
| REST | `GET /api/v1/query?q=LQL[&explain=1][&format=...][&fields=a,b]` |
| web | the `/query` page; the search box sends `lql: ...` and the shorthand there |

- **Pipe shorthand:** `TEXT | COMMAND ...` becomes `search "TEXT" | COMMAND ...` when COMMAND is a known non-source command (`filter`, `fields`, `sort`, `limit`, `summarize`, ...). `rock | roll` stays a plain search. Bangs work: `!gh yaml | filter extra.stars > 10`.
- **`lql:`** marks the rest as LQL; plain text after it is searched.
- `query` and `/api/v1/query` accept a query starting with a source as written, plus the shorthand and `lql:`.
- With `--server`, `search` recognises only `lql:` (the shorthand needs the server's command list); `query` always goes to `/api/v1/query`.
- Surface options are **defaults** for every `search` in the query: CLI `-C -e -p -n -t -l --safesearch --no-cache` (remote: `-p`/`-n` not sent); API `category engines lang safesearch time_range nocache` (and `page`, `limit`). A parameter written in the query wins.

## The `search` source

```
search "TEXT"[, category: C][, engines: [...]][, page: N][, language: "xx"]
       [, safesearch: "off|moderate|strict"][, time_range: "day|week|month|year"][, limit: N]
```

Runs one ordinary search: selecting bangs (`!gh`, `!fj`, `!venture`), lens, engine health, cache and confidential rules all apply. A redirecting bang (`!w`) is an error. `category` takes `WEB IMAGES VIDEOS NEWS CODE` (or lower-case strings); `engines` an Array or `"a,b"`; `page` 1-50; `limit` 1-100.

Columns: `url`, `title`, `snippet`, `host` (lower case, `www.` kept), `url_path`, `category`, `engines` (Array), `engine_count`, `position`, `score`, `published` (Timestamp or NULL), `author`, `thumbnail`, `relevance` (decide's, or NULL), `extra` (Record: `extra.stars`, `extra.language`, ...; all-digit values are Int/Double), `page_content` (Record: the reader's record of the page; **read only when the query names it**, first `reader.max_pages` rows a site adapter knows; see [reader.md](reader.md)).

## `page_content` and `read "url"`

```bash
libresearch query 'search "beef wikipedia" | filter is_not_null(page_content) | fields title, kind = page_content.kind, protein = page_content.facts.Protein | limit 3'
libresearch query 'read "https://arxiv.org/abs/1706.03762" | fields title, authors = page_content.paper.authors'
```
Use `is_not_null(page_content)`, never `!= NULL`. Unreadable pages are NULL plus a warning (`! warning:` on stderr, `warnings[]` in JSON). `read` reads any page (generic adapter included). Details: [reader.md](reader.md).

## Charts

`... | chart KIND, x: F, y: F` (last stage; `line`, `bar`, `hbar`, `area`, `scatter`, `histogram`, `heatmap`, ...) is drawn as inline SVG above the table on `/query`, in the visitor's theme; the CLI and JSON carry only rows.
```
search "gtk list view" | summarize n = count(), by: {host} | sort n DESC | limit 10 | chart hbar, x: host, y: n
```
LQL 0.17+ also has `window`, `series`, `forecast`, `anomalies`, `changepoints` (see the `/lql` skill).

## Search predicates and pushdown

| Predicate | True when | Operator |
|---|---|---|
| `site("x.org")` | host is `x.org` or below it | `site:x.org` |
| `filetype("pdf")` | URL path ends in `.pdf` | `filetype:pdf` |
| `intitle("t")` | title contains t (any case) | `intitle:"t"` |
| `inurl("t")` | URL contains t | `inurl:t` |
| `intext("t")` | title or snippet contains t | `intext:t` / `inbody:t` |
| `phrase("a b")` | exact phrase in title or snippet | `"a b"` |

Predicates work anywhere (`fields gnome = site("gnome.org")`). In a `filter` **directly after `search`**, each AND conjunct the source can express becomes a constraint sent to the engines:

- predicates and `not` predicates; `host == "h"`, `host != "h"`, `host in ["a","b"]`;
- `a or b ...` of positive predicates (an OR group);
- `published >= T` / `> T` (AFTER), `published < T` / `<= T` (BEFORE);
- `extra.NAME ==, !=, >, >=, <, <= V` (qualifiers such as `stars:>100`).

The other side must not depend on the row (`now() - 7d`, `timestamp("2026-10-01")`, `$param` are fine; `site(title)` stays local). Local only: `not (published >= T)`, an `or` mixing a predicate with anything else, `contains(...)`, `extra.a.b`. At most 32 constraints per search. A `limit N` (N ≤ 100) right after fully pushed filters is passed to the search.

## Per-engine translation

| Engine | Expresses |
|---|---|
| bing, brave | site, -site, filetype, intitle, intext (`inbody:`), phrase, -word, OR |
| ddg | site, -site, filetype, intitle, inurl, phrase, -word |
| startpage | site, -site, filetype, -filetype, intitle, inurl, intext, phrase, -word, OR, after:, before: |
| google-news | site, -site, intitle, phrase, -word, OR, after:, before: |
| yahoo | site, -site, intitle, phrase, -word, OR |
| mojeek | site, phrase, -word |
| wikipedia | intitle, phrase, -word |
| github | phrase, `NOT word`, `pushed:>=`/`pushed:<`, qualifiers `stars`, `forks`, `language`, `topic` |
| all others | nothing: text only, every constraint checked locally |

An exact HOST is sent as `site:` but never counts as applied. An OR group is applied only by an engine with an `or` template and a template for every member. brave and ddg narrow an AFTER date with their `time_range` parameter (smallest of day/week/month/year covering it) when the query sets no `time_range`.

## Local fallback (why every engine supports every query)

After merging and the lens, before result filters (decide), every result is checked against every constraint on its own URL, title, snippet, parsed date and extras.

- What the result can decide is final (URL-based: site, host, filetype, inurl; title: intitle; a known date; a present extra). Engines apply operators loosely, so this always runs.
- Where it cannot decide (word/phrase missing from a snippet, no date, missing extra), an engine that applied the constraint natively vouches for its results.
- An undated result also passes a date constraint when an engine narrowed by `time_range`.
- Otherwise the result is dropped. OR groups pass when any member passes; vouching for a group needs every member applied.

## Explain first, then run (agent workflow)

1. Plan: `libresearch query --explain 'search "gtk docs" | filter site("docs.gtk.org") or site("developer.gnome.org") | limit 3'`
   ```
   source: search "gtk docs"
     pushed down (exact):   site("docs.gtk.org") or site("developer.gnome.org")
     limit pushed down:     3
     search: "gtk docs", category web, page 1, limit 3
       constraint site:docs.gtk.org (or group 1)
       constraint site:developer.gnome.org (or group 1)
       bing           gtk docs (site:docs.gtk.org OR site:developer.gnome.org)
       ddg            gtk docs    [checked locally: site:docs.gtk.org, site:developer.gnome.org]
   stage 1: limit 3
   ```
   Check that the filters you care about were pushed down; `[checked locally: ...]` is fine but means fewer rows from that engine.
2. Run with a machine format: `libresearch query -f jsonl '...'` (or `-f json` for engine statuses and `confidential`).
3. Exit codes: 0 rows, 1 no rows (loosen filters), 2 query error (read the caret excerpt on stderr and fix the text), 3 every engine failed, 5 a search failed (redirecting bang, no engine for the category).
4. Fetch and cite the URLs you use (`libresearch fetch`), as with plain search.

## Output

`json`/`yaml`: the `libresearch.query/1` document: `schema`, `query`, `columns` (`[{name, type}]`), `rows`, `engines`, `confidential`, `explain`, `elapsed_ms`. Timestamps ISO 8601, Durations `"1h30m"`. `jsonl`: one row per line. `csv`: header row, NULL empty. `plain`: aligned table, the plan, or `(no rows)`. `rss`: one RSS 2.0 item per row (link/guid from `url` or the first `link()`, title from `title`, description from `snippet` or `name: value` lines, `pubDate` from `published`; see [saved-queries.md](saved-queries.md)). `--fields`/`fields=` picks columns in order; an unknown name lists the query's columns.

API errors: `{"error":{"code":"invalid_query"|"search_failed","message","detail","line","column"}}`; 400 query error, 422 limit, 502 search failed, 403 `lql.enabled: false`, 429 `rate_limit.query_per_minute` (10).

## Module functions

| Function | Module | Returns |
|---|---|---|
| `ai_summarize([text])` | ai | String: one sentence per row |
| `ai_ask(question[, text])` | ai | String: short answer per row, "unknown" if the row does not say |
| `decide_relevance([query])` | decide | Double: P(row is about the query; default the search's text) |
| `decide_ask(question)` | decide | Double: P(yes) |
| `decide_classify(labels)` | decide | String: best of ≥2 labels |
| `jev_relevance`, `jev_ask`, `jev_classify` | decide | same, with the TypeSafe backend |
| `fetch personal_index, match: "w"[, limit: N]` | index | search rows from the personal index (limit 1-1000, default 50) |
| `in_personal_index([url])` | index | Boolean |
| `research "q"[, pages: N, deep: TRUE, engines: [...]]` | research | a source command: an answer row (`kind = "answer"`, `text`) then source rows (`kind = "source"`, `n`, `url`, `read`, `cited`, ...); see [research.md](research.md) |

Guard rails (do not work around them):
- **Row cap:** model functions get at most `lql.max_model_rows` (20) rows per stage; more is a limit error before any request. Put `limit` first.
- **Confidential:** if any search touched a confidential engine (tokens, `!venture`, `!fj` with a token), model functions refuse; nothing is sent. Do not re-run the rows through another path to a model.
- **Public instances:** ai/decide functions exist only with `modules.<m>.allow_public: true`.
- **Research:** `research` refuses runs that already touched a confidential engine and lengthens the time limit itself (the module's model `timeout`); booleans in LQL are `TRUE`/`FALSE`.
- **Time:** `lql.timeout_ms` (30 s) bounds a query; for agent-CLI providers over many rows use `-s lql.timeout_ms=120000`.
- `ai_ask` is per row; there is no aggregate model answer (LQL aggregates are synchronous). Arguments are taken once per stage: pass constants.
- `libresearch modules` shows which modules (and so functions) are active.

## Recipes

```bash
# domains that dominate a topic
libresearch query 'search "wayland compositor" | summarize n = count(), by: {host} | sort n DESC | limit 10'
# recent news from two outlets, newest first, as CSV
libresearch query -f csv 'search "fedora", category: NEWS | filter (site("lwn.net") or site("phoronix.com")) and published >= now() - 14d | sort published DESC | fields published, title, url'
# well-starred C repositories
libresearch query 'search "yaml parser", category: CODE | filter extra.stars >= 200 and extra.language == "C" | sort extra.stars DESC | fields title, stars = extra.stars, url'
# PDFs, excluding a host
libresearch query 'search "glib main loop" | filter filetype("pdf") and not host == "example.org"'
# results several engines agree on
libresearch query 'search "gobject introspection" | filter engine_count >= 2 | fields title, engines'
# rank by a decision model, keep the confident ones
libresearch query 'gtk list view | limit 10 | fields title, url, rel = decide_relevance() | filter rel >= 0.7'
# over HTTP
curl -fsSG "$S/api/v1/query" --data-urlencode 'q=search "glib", category: CODE | filter extra.stars > 100' -d format=jsonl
```

## Editing: browser and editors

- **Browser:** the search box and `/query` highlight LQL as you type and complete it in a popup (`Ctrl+Space`; `Enter`/`Tab` accept, `Esc` closes); signature help inside calls; the first problem is underlined. Backed by `GET /query/assist?q=&pos=&mode=search|query` (UTF-16 positions; fields `lql`, `html`, `completions`, `from`, `to`, `signature`, `diagnostic`).
- **Colours** follow the theme: `--lql-*` variables (one per token kind) mapped onto the palette in `main.css`.
- **Editors:** `lql-language-server` (from libre-query-language, `make lsp`) learns libresearch's environment from a description:
  ```bash
  libresearch query --describe > ~/.config/lql/libresearch.json   # or GET /api/v1/query/environment
  lql-language-server --environment-command 'libresearch query --describe'
  ```
- **Shell:** `lql --check --environment-command 'libresearch query --describe' 'search "x" | filter site("y")'` validates a query (exit 2 with a caret); `lql --highlight` colours one.

## Columns

`... | describe` lists the columns at that point (column, type, non_null, nulls); `extra` is a record whose members depend on the engines.

## Films, TV, Reddit, lyrics, books, music

Off in ordinary searches; name them with `engines: [...]` or a bang. `imdb` (videos; extras `year`, `type`, `cast`, `imdb_id`), `tvmaze` (videos; `network`, `status`, `rating`, `genres`, `imdb`), `reddit` (Atom feed; `subreddit:NAME` in the text; extras `subreddit`, `post_id`; 429s quickly), `genius` (title/artist), `genius-lyrics` (a line of lyrics; snippet = the matching passage), `lrclib` (open lyrics; snippet = plain lyrics, `extra.synced` = .lrc), `openlibrary` (`year`, `editions`, `rating`), `musicbrainz` (`artist`, `album`, `length_ms`). Bangs: `!imdb !tv !movie !reddit !lyrics !line !genius !lrc !books !ol !mb`.

```
search "through the gates of hell", engines: ["genius-lyrics"] | fields song = link(title, url), artist = extra.artist, line = snippet | limit 5
search "blade runner", category: VIDEOS, engines: ["imdb"] | filter to_int(extra.year) >= 2000 | fields title = link(title, url), cast = extra.cast
```

## GitHub trending

`github-trending` scrapes github.com/trending (off in ordinary searches): `search "any", category: CODE, engines: ["github-trending"], time_range: "week"` (text = a language or `any`; day/week/month). Extras: `stars_period` (gained in the period), `stars`, `forks`, `language`; rows come in GitHub's trending order. Bang: `!trending rust`. The GitHub search API cannot reproduce this ranking.

## Links in results

`link(text, url)` makes `"[text](url)"`; the `/query` page shows it as text linking to url (tables and card chips; http/https only), other formats print the string: `| fields repo = link(title, url), stars = extra.stars`.

On `/query`, `preview=1` (the editor's "Fold long text" box) or `preview=N` folds table cells longer than 80 (or N) characters, or multi-line, behind a disclosure arrow that opens the whole text with its line breaks; presentation only, every other format keeps the full value. In the `/query` editor and the search box `Enter` runs and `Shift+Enter` adds a line.

## Configuration

`lql.enabled` (true), `lql.max_query_chars` (4096), `lql.max_stages` (32), `lql.max_rows` (10000), `lql.max_model_rows` (20), `lql.timeout_ms` (30000), `rate_limit.query_per_minute` (10). Engine operators: [engines-yaml.md](engines-yaml.md). Functions in modules: [plugins.md](plugins.md).
