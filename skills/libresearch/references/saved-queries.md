# Saved queries and RSS feeds

Full reference: `docs/saved-queries.org` in the source tree.

## What it is

- An LQL query saved under a name gets an RSS feed at `BASE/feeds/NAME?key=KEY`. Every poll runs the query and answers RSS 2.0, one item per row.
- Each saved query remembers when each row (by guid) was first seen. Rows without a `published` Timestamp carry that time as their `pubDate`, so a feed reader shows new rows as new items: the query becomes a monitor.
- Any LQL query also prints as RSS without history: `libresearch query -f rss 'LQL'`, `/api/v1/query?format=rss&q=...`.

## Rows to items

| Item | From |
|------|------|
| `link` | `url` column (http/https), else the first `link(text, url)` value |
| `title` | `title` column, else the `link()` text, else the first other string, else `Row N` |
| `description` | `snippet`, else every non-NULL column as `name: value` lines |
| `guid` | the link, else `urn:sha256:` + hash of the row's non-NULL values (sorted keys) |
| `pubDate` | `published` Timestamp, else first-seen (saved queries), else none |

A row whose own values change (a star count) gets a new hash guid and counts as new: keep volatile columns out of monitored queries, or give rows a `url`.

A saved `research "q"` query (research module) is one item per distinct answer (guid = hash of the answer text); the daemon serves the last answer for `saved.research_min_interval` s (6 h) before researching again. See [research.md](research.md).

## Surfaces

- Web: the **Save** link next to the row count on `/query`; `/saved` lists queries with Run, RSS feed, Edit, Delete and the copyable feed URL.
- CLI: `libresearch saved list|add|show|run|feed|remove` (see [cli.md](cli.md)).
- API: `GET/POST /api/v1/saved`, `GET/DELETE /api/v1/saved/NAME` (see [api.md](api.md)).

## Rules to respect

- The feed key is the feed's password (feed readers cannot send tokens). Never paste feed URLs anywhere public; a feed of a confidential query carries private records. Revoke by removing and re-saving the query.
- `/saved` and `/api/v1/saved` show every key: set `api.require_token` on an instance others can reach.
- Off on `server.public` unless `saved.allow_public: true`; do not turn that on without the user asking.
- Every poll runs the query (searches, and any `ai_*`/`decide_*` calls): suggest hourly polling and no model functions in monitored queries.

## Configuration

`saved.enabled` (true), `saved.path` (empty: `$XDG_DATA_HOME/libresearch/saved.yaml`, mode 0600), `saved.max_queries` (100), `saved.max_seen` (1000 guids per query), `saved.allow_public` (false), `saved.research_min_interval` (21600 s; 0 = research on every poll).
