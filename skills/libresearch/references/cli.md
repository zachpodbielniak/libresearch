# libresearch CLI reference

`libresearch COMMAND [OPTIONS] [ARGS]` — in-process by default; `--server URL` (or `LIBRESEARCH_SERVER`) talks to a `libresearchd` and prints the identical document. Machine formats print only the document on stdout; diagnostics go to stderr; nothing prompts (except `search --fzf`, the interactive picker for people; never use it from an agent).

## Global options

| Option | Meaning |
|---|---|
| `-c, --config FILE` | use FILE instead of system + user config |
| `-s, --set KEY=VALUE` | override any config key (repeatable; lists comma separated) |
| `--server URL` / `--token TOKEN` | remote mode (also `LIBRESEARCH_SERVER`, `LIBRESEARCH_TOKEN`) |
| `-q` / `-v` | quiet / debug on stderr |
| `--color auto\|always\|never` | colour plain output; auto = only when stdout is a terminal and `NO_COLOR` is unset; machine formats never coloured |
| `-V`, `--license`, `-h` | version, AGPLv3 text, help (`help COMMAND`, `COMMAND --help`) |

## Output options

| Option | Meaning |
|---|---|
| `-f, --format` | `plain` (default), `json`, `jsonl`, `yaml`, `csv`, `rss` (also for `query`: one item per row) |
| `-j`/`--json`, `--jsonl`, `-y`/`--yaml`, `--plain` | shorthands |
| `--fields LIST` | `url,title,snippet,engines,score,position,category,thumbnail,image,published,author,extra` |

## Commands

```bash
libresearch search [opts] QUERY...        # -C category, -e engines, -p page, -n limit,
                                          # -t any|day|week|month|year, -l lang,
                                          # --safesearch off|moderate|strict, --no-cache, --no-infobox
libresearch query [opts] 'LQL'            # -x/--explain, -f json|jsonl|yaml|csv|plain, --fields COLS;
                                          # search options become defaults of every search (see lql.md)
libresearch research [-d|--deep] [-P N] [-f text|markdown|org|json|yaml] QUESTION...
                                          # research module: cited answer from the pages read; search options
                                          # shape its searches; exit 4 = module not loaded/active (research.md)
libresearch fetch [-m MAXCHARS] [--archive|--archive-only] URL   # readable text (SSRF-guarded); --archive: Wayback copy if dead
libresearch read [-f org|text] [--json|--yaml] [--fresh] URL   # the reader: Wikipedia, Stack Overflow, recipes, forges,
                                          # arXiv, man7, MDN, Reddit (any page via the generic adapter); see reader.md
libresearch infobox QUERY...              # instant answers only
libresearch engines [-C category]         # ids, state, categories, why disabled
libresearch bangs                         # !shortcuts
libresearch modules                       # loaded modules + errors (exit 4 on errors)
libresearch health                        # engine health (meaningful with --server)
libresearch config check|dump|defaults|reference|paths
libresearch schema search|fetch|engines|bangs|page   # JSON Schema of each document (page: the reader's record)
```

Categories: `web` (default), `images`, `videos`, `news`, `code`.

LQL in `search`: `'TEXT | filter ...'` (pipe shorthand, when the word after `|` is a known command) or `'lql: ...'` runs as `query`. With `--server`, `search` recognises only `lql:`; `query` uses `/api/v1/query`. Details: [lql.md](lql.md).

## Exit codes

| Code | Meaning |
|---|---|
| 0 | results, an infobox, or a bang redirect |
| 1 | no results |
| 2 | usage: bad option/command/query, no engine for the category |
| 3 | every selected engine failed |
| 4 | configuration or module error |
| 5 | network, remote server or fetch failure |

In machine formats an error also prints `{"error":{"code","message"}}` on stdout.

For `query`: 0 rows (or an `--explain` plan), 1 no rows, 2 query error (message plus caret excerpt on stderr), 3 every engine of its searches failed, 5 a search failed (redirecting bang, no engine).

## The search document (`libresearch.search/1`)

```json
{
  "schema": "libresearch.search/1",
  "query": {"q": "...", "category": "web", "page": 1, "language": "en-US",
            "safesearch": "moderate", "time_range": "any", "engines": null},
  "results": [{"url": "...", "title": "...", "snippet": "...", "engines": ["ddg","bing"],
               "score": 0.0325, "position": 1, "category": "web", "thumbnail": null,
               "image": null, "published": null, "author": null, "extra": {"stars": "42"}}],
  "hidden": [],
  "infoboxes": [{"provider": "calculator", "title": "4", "subtitle": "2+2 =", "body": null,
                 "url": null, "image": null, "swatch": null, "facts": [{"key":"Steps","value":"2 + 2 = 4"}]}],
  "engines": [{"id": "ddg", "name": "DuckDuckGo", "state": "ok", "http_status": 200,
               "results": 10, "elapsed_ms": 412, "cached": false, "message": null}],
  "suggestions": [], "warnings": [], "redirect": null, "elapsed_ms": 640, "created": 1793145600
}
```

`warnings`: lines saying what degraded the answer without failing it — today a relevance filter that could not run ("relevance filter off: typesafe / jev-latest is out of credits (HTTP 402); ...; results are not filtered"). Non-empty means the results are unfiltered: tell the user. Plain output prints them as `! warning:` lines under the header.

`hidden`: results a filter hid (the decide module's off-topic ones), same members plus `hidden_by` ("Jev") and `extra.relevance`; not part of `results` — check it before concluding a source was never found.

Engine states: `ok`, `empty`, `blocked`, `timeout`, `fetch-error`, `parse-mismatch`, `suspended`, `cancelled`. `redirect` is set for bangs (`!w x`) and lucky searches (a lone `!`).

## The fetch document (`libresearch.fetch/1`)

`{"schema","url","title","description","content_type","length","truncated","archive_url","archived_at","text"}` — `archive_url`/`archived_at` are set (else null) when `--archive` read a Wayback snapshot; cite `archive_url` then — text has paragraphs separated by blank lines; navigation, scripts, forms and hidden elements are removed. Private/loopback targets are refused unless `safe_fetch.allow_private`.

## Agent research workflow

1. `libresearch search --jsonl -n 8 --fields url,title,snippet,engines 'QUERY'`
2. Choose sources: multi-engine agreement first, primary sources (docs, repos, standards) over aggregators.
3. `libresearch fetch --plain -m 6000 --archive URL` for each chosen source (or `--json` to keep metadata); `--archive` reads the Wayback Machine copy of dead links.
4. Answer with citations to the fetched URLs.

Tips:
- `-C code` for programming; `-C news -t week` for recent events; `-e github,crates` to restrict.
- Typed operators are enforced in plain searches: `site:`, `-site:`, `filetype:`/`ext:`, `intitle:`, `inurl:`, `intext:`/`inbody:`, `after:YYYY-MM-DD`, `before:YYYY-MM-DD` become constraints (engines that cannot send one have it checked on their results). Quoted phrases stay in the text.
- `-t` narrows only engines with a date filter (`ddg`, `brave`, ...); an `ok` engine that ignored it carries a `message` (text output: a `~ ENGINE: ...` line). Use `after:` when the date must hold.
- `libresearch infobox` for arithmetic (`'2^16 - 1'`), units (`'10 km to mi'`), currency (`'100 usd to eur'`), colours (`'#ff8800'`), UNIX time (`'unix 1700000000'`), definitions (`'define X'`).
- Bangs: `!gh`/`!rs`/`!py`/`!js` (code engines inside libresearch), `!img`, `!news`, `!w` (redirect URL only).
- Exit 3 = this machine is being blocked; retry later or use `--server` to a hosted instance.

## Examples

```bash
libresearch search glib gobject tutorial
libresearch search --json -n 5 'rust async runtime comparison' | jq -r '.results[].url'
libresearch search -C news -t week --jsonl --fields url,title,published 'fedora 44'
libresearch search -C images --json 'catppuccin wallpaper' | jq -r '.results[].image'
libresearch fetch --plain https://docs.gtk.org/gobject/concepts.html
libresearch search --fzf emacs | less   # people: pick in fzf, read picked pages (LIBRESEARCH_FZF overrides the picker)
libresearch --server http://127.0.0.1:8087 search -C code 'yaml parser'
libresearch -s search.timeout_ms=1500 -s engines.brave.enabled=false search q
libresearch query --explain 'search "rust async" | filter not site("reddit.com") and filetype("pdf")'
libresearch query -f jsonl 'search "yaml parser", category: CODE | filter extra.stars > 100 | fields title, url'
libresearch search 'gobject signals | filter site("docs.gtk.org")'
```

## saved

Saved LQL queries and their RSS feeds, in this machine's `saved.path` (shared with libresearchd); see [saved-queries.md](saved-queries.md).

```bash
libresearch saved add [-D TEXT] [--replace] NAME 'LQL'   # planned first; prints the feed URL
libresearch saved list [--json]                          # names, rows seen, queries (json: feed_url)
libresearch saved show NAME                              # the query and its feed URL
libresearch saved run NAME [-f csv|json|...]             # like query; history untouched
libresearch saved feed NAME                              # RSS; records rows not seen before
libresearch saved remove NAME
```

Exit 1 nothing saved / unknown name, 2 usage (bad or taken name, query that does not plan), 4 saved queries off or file unreadable. Refused with `--server` (use `/api/v1/saved`).
