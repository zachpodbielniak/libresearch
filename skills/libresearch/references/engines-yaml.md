# Writing libresearch engines (YAML)

Engines load from, later replacing earlier by `id`: built-ins (`data/engines/*.yaml`), `~/.config/libresearch/engines/*.yaml`, `plugins.engine_dirs`, modules (`LrsEngineProvider`), inline `engines.<id>` mappings that have a `url`.

## Keys

| Key | Meaning |
|---|---|
| `id` | `[A-Za-z0-9_-]`, required |
| `name`, `description`, `homepage` | identity |
| `categories` | `web`, `images`, `videos`, `news`, `code` (name or list), required |
| `format` | `html` (default), `xml` (RSS/Atom), `json` |
| `url` | request template, must render http(s), required |
| `method` / `body` / `body_type` | POST support (form encoding by default) |
| `headers` | header templates |
| `user_agent` | fixed UA template for APIs that want identification (`"libresearch/{version}"`) |
| `paging` | `{start: N, step: N}` or `false` |
| `time_range` / `safesearch` | maps `day/week/month/year`, `off/moderate/strict` to engine values |
| `vars`, `instance` | variables; an engine whose URL needs an empty one is disabled with a reason |
| `results` | XPath per result node, or JSON path to the result list (`""` = root, `a.*` = object values) |
| `fields` | `url` (required), `title`, `snippet`, `thumbnail`, `image`, `published`, `author`, `extra: {name: spec}` |
| `unwrap` | `[{param: name}]` or `[{regex: "/RU=([^/]+)/"}]` |
| `block_markers` | captcha/refusal text → `blocked` |
| `empty_markers` | honest "no results" text → `empty` |
| `expect_markers` | text every real results page has; 0 results + marker → `parse-mismatch` |
| `max_results` | 1..100 (default 20) |
| `enabled`, `weight`, `timeout_ms` | defaults (also overridable in config) |
| `namespaces` | extra XPath namespaces (`media`, `dc`, `atom`, `content` pre-registered) |
| `operators` | the engine's own search operators for LQL constraints (see below) |

Unknown keys are errors.

## Request placeholders

`{query}` (percent-encoded), `{query_raw}`, `{page}`, `{page0}`, `{offset}` (= start + (page-1)*step), `{limit}`, `{lang}` (`en-US`), `{lang_short}` (`en`), `{region}` (`US`), `{lang_underscore}`, `{time_range}`, `{safesearch}`, `{instance}`, `{var.NAME}`/`{NAME}`, `{version}`, `{token}` (headers only; a header whose placeholder is empty is not sent).

Filters: `{x|urlencode}`, `underscore`, `strip_html`, `lower`, `trim`, `seconds` (3725 → 1:02:05), `date` (UNIX → YYYY-MM-DD), `label` (research_note → Research note), `quote` (wraps text containing a space in double quotes), `wildcard` (`any`/`all`/`*` → empty, for an optional path part); chain with `|`; `{{`/`}}` are literal braces.

## Search operators (`operators:`)

LQL filters become constraints ([lql.md](lql.md)). Each constraint with a template here is rendered and appended to the query text that `{query}`/`{query_raw}` give; without a template it is not sent and libresearch checks it on the results.

```yaml
operators:
  site: "site:{value}"
  not_site: "-site:{value}"
  filetype: "filetype:{value}"
  intitle: "intitle:{value|quote}"
  phrase: "\"{value}\""
  exclude: "-{value|quote}"        # default for not_intext / not_phrase
  after: "after:{value}"           # YYYY-MM-DD (UTC); before: strictly before
  or: "({items})"                  # or_join defaults to " OR "
  qualifiers:                      # extra.NAME comparisons
    stars: "stars:{op}{value}"     # {op}: "" for ==, else > >= < <=
```

- Keys: `site`, `not_site`, `filetype`, `not_filetype`, `intitle`, `not_intitle`, `inurl`, `not_inurl`, `intext`, `not_intext`, `phrase`, `not_phrase`, `exclude`, `after`, `before`, `or`, `or_join`, `qualifiers`. Anything else is an error.
- Placeholders: `{value}`, `{op}` (qualifiers), `{items}` (`or`: members rendered and joined by `or_join`).
- Order: text, then single constraints in query order, then OR groups.
- An exact host (`host == "h"`) is sent with the `site` template but never counts as applied. An OR group is applied only with `or` plus a template for every member. Negated dates and negated qualifiers are never sent.
- No `after` but a `time_range` map: an AFTER date narrows `{time_range}` (smallest bucket covering it) when the query has none.
- The local fallback checks every result anyway; an engine only vouches where a result cannot decide (snippet lacks the word, no date, no extra). Partial blocks are always safe.
- Check with `libresearch query --explain 'x | filter site("a.org")'`. Built-ins are pinned in `tests/golden/lql-translation.txt`; after a deliberate change: `LRS_UPDATE_GOLDEN=1 build/release/tests/test-lql -p /lql/translation/golden`, review the diff.

## Tokens and more instances

- One token source per engine: `token`, `token_file`, `token_env`, or `token_env` + `token_env_file` (one variable from a shell env file; `export` lines and quoting are understood, nothing is executed). If the token is unreadable, the engine is disabled and the reason is shown.
- `engines.<new-id>: {base: <engine>, name: ..., instance: ..., token_...}` copies a YAML engine. The copy joins the base's family, and naming the family (`--engines forgejo`, a bang) selects every instance.
- On `server.public`, an engine with a token needs `allow_public: true`.

```yaml
engines:
  forgejo: { instance: https://git.example.org, token_env: FJ_TOKEN, token_env_file: ~/.config/libresearch/tokens.env }
  fj-work: { base: forgejo, name: Work Forgejo, instance: https://forge.work.example, token_file: ~/.config/libresearch/work.token }
```
`!fj` / `!forgejo` search all of them.

- `token_required: true` keeps an engine off until it has a token. `confidential: true` (implied by any token) marks its searches confidential: the decide and AI modules skip them and no infoboxes run.
- `venture` searches VENTURE records through `/api/v1/palette`. It needs `instance` and a token, runs only on `!venture`, covers the token's default organization, and returns at most 4 records per type and 24 in all.

```yaml
engines:
  venture: { instance: http://127.0.0.1:8747, token_env: VENTURE_TOKEN, token_env_file: ~/.config/libresearch/tokens.env }
```

## Field specs

- HTML/XML: XPath relative to the result node; elements give text, `@attr` gives values. `string(...)` and other XPath functions work.
- JSON: dotted path relative to the result: `owner.login`, `items[0].url`, `tags` (arrays of scalars join with ", ").
- Template: a string with `{...}` → placeholders are paths/XPaths: `"https://crates.io/crates/{id}"`. `{$lang_short}` etc. reach the request placeholders. A template with a missing part yields nothing.
- Alternatives: a list, first non-empty wins: `["url", "https://news.ycombinator.com/item?id={objectID}"]`.
- JSON inside an attribute: `{xpath: "@m", json: purl}`.

Results: URLs resolved against the response URL, unwrapped (your rules + DDG/Yahoo/Bing/Google trackers), must be http(s) or the result is dropped; titles/snippets whitespace-normalized (markup stripped for XML/JSON); snippets ≤600 chars; per-engine duplicate URLs dropped.

## HTML example

```yaml
id: mojeek
name: Mojeek
homepage: https://www.mojeek.com
categories: [web]
format: html
url: "https://www.mojeek.com/search?q={query}&s={offset}"
paging: { start: 1, step: 10 }
results: "//ul[contains(@class,'results-standard')]/li"
fields:
  url: ".//a[contains(@class,'title')]/@href"
  title: ".//a[contains(@class,'title')]"
  snippet: ".//p[contains(@class,'s')]"
block_markers: ["<title>Captcha</title>"]
expect_markers: ["results-standard"]
```

## JSON example

```yaml
id: github
name: GitHub
homepage: https://github.com
categories: [code]
format: json
url: "https://api.github.com/search/repositories?q={query}&page={page}&per_page=15"
headers: { Accept: "application/vnd.github+json" }
user_agent: "libresearch/{version}"
results: items
fields:
  url: html_url
  title: full_name
  snippet: description
  author: owner.login
  extra: { stars: stargazers_count, language: language }
```

## RSS example

```yaml
id: bing-news
categories: [news]
format: xml
url: "https://www.bing.com/news/search?q={query}&format=rss&first={offset}"
paging: { start: 1, step: 10 }
results: "//item"
fields: { url: link, title: title, snippet: description, published: pubDate }
unwrap: [ { param: url } ]
```

## Workflow

1. Save a real response for a sample query.
2. Write the YAML (start from `templates/engine.yaml.template`).
3. `libresearch config check` (definition errors name the key), then `libresearch search -e ID --json 'sample'` and check `engines[0].state` is `ok`.
4. Built-in engines only: add the capture to `tests/fixtures/engines/`, a parse case in `tests/test-engines.c` (min results, one known URL), `make tests`. The suite fails a built-in without a fixture.
5. When an engine later reports `parse-mismatch`: capture again, update fixture + selectors; `make test-live` checks every engine against the live web.

## States and health

`blocked` suspends immediately (60 s, doubling to 1 h); `timeout`/`fetch-error`/`parse-mismatch` after 3 in a row; any `ok`/`empty` clears it. `/api/v1/stats` shows it.
