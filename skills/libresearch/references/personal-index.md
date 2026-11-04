# Personal index (the index module)

Full documentation: `docs/personal-index.org`. Opt-in twice: built with `make INDEX=1` (Fedora: `sqlite-devel`), enabled with `modules.index.enabled: true`. A local SQLite FTS5 index of the pages libresearch reads, searched as the engine `index` (web, news, code), ranked with the other engines.

## What gets saved

- `auto_save: true` (default): every page libresearch reads — `libresearch fetch`, `/api/v1/fetch`, the ai module's summaries and deep research.
- `save_button: true` (default false): a "save" button per result (`POST /x/index/save url=…`), saved on purpose; also `libresearch index add URL`.
- Never: search results you did not open, or your clicks (links go straight to the page).
- Pages saved on purpose are never pruned; automatic ones age out (`max_age_days` 365, `max_pages` 10000).

## Configuration

```yaml
modules:
  index:
    enabled: true
    path: ""            # $XDG_DATA_HOME/libresearch/index.db (mode 0600)
    auto_save: true
    save_button: false
    max_pages: 10000    # automatic saves; 0 = no limit
    max_age_days: 365   # automatic saves; 0 = forever
    max_chars: 50000
    results: 10
    exclude: []         # hosts (with subdomains) never saved
    allow_public: false # refused on server.public unless true
```

`engines.index.weight` / `.enabled` work like any engine.

## Using it

```sh
libresearch index stats
libresearch index add https://docs.gtk.org/gobject/concepts.html
libresearch index forget https://example.org/page   # or a host: example.org
libresearch index purge
libresearch search -e index gobject signals          # only the index
```

Every query word must match (Porter stemming, diacritics folded); queries are never FTS5 syntax. Results carry `extra.indexed` (date) and `extra.saved: yes` for deliberate saves. `index` works locally only (not with `--server`).

## LQL

`fetch personal_index, match: "words"[, limit: N]` (limit 1-1000, default 50) gives index matches as `search` rows (`extra.indexed`, `extra.saved`, `extra.source`); `in_personal_index([url])` → Boolean. Local: no row cap, nothing sent anywhere (unless you pass the rows to an `ai_*`/`decide_*` function). See [lql.md](lql.md).

```sh
libresearch query 'fetch personal_index, match: "gobject" | sort published DESC | fields title, url'
libresearch query 'gtk list view | filter not in_personal_index() | fields title, url'
```

## Research reads from it

The research module asks the index (its `get-page` action signal → `lrs_index_store_get()`) before fetching each source and uses a copy updated within `modules.research.cache_max_age` s (a week; -1 = never); those sources are `from_index: true`. Pages research fetches are saved through `page-read` as usual.

## Constraints

- It is browsing history on disk: never enable `allow_public` or turn off `exclude` entries without the user asking.
- Org notes are planned (`source: org`); not implemented yet.
