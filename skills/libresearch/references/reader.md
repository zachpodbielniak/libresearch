# The reader: page_content, /read, libresearch read

The reader turns a page of a known site into one structured record (`libresearch.page/1`) and shows it in libresearch's own reader view. Full documentation: `docs/reader.org`.

## Sites (adapters)

| Adapter | Reads | Upstream | kind |
|---|---|---|---|
| `mediawiki` | Wikipedia (all languages) and sister projects, ArchWiki, Gentoo wiki, `reader.mediawiki_hosts` | the wiki's parse API | `article` (infobox → `facts`) |
| `stackexchange` | Stack Overflow, Super User, Server Fault, Ask Ubuntu, `*.stackexchange.com` (`/questions/ID`, `/q/ID`, `/a/ID`) | api.stackexchange.com | `qa` |
| `forge` | GitHub, GitLab, Forgejo/Codeberg: READMEs (the repository page only), issues, PRs/MRs | their REST APIs | `readme`, `issue` |
| `arxiv` | arXiv `/abs/`, `/pdf/`, `/html/` | arXiv API | `paper` |
| `man7` | man7.org man pages | the page | `manpage` |
| `mdn` | developer.mozilla.org docs | `index.json` | `article` |
| `reddit` | Reddit threads | the thread's `.json` | `thread` |
| `recipe` | recipe sites (`reader.recipe_hosts`) | schema.org Recipe JSON-LD | `recipe` |
| `generic` | any other page, only when one page is asked for (`/read`, `read "url"`, `libresearch read`) | schema.org / Open Graph / readable blocks | `article` or `recipe` |

`reader.sites` adds hosts: `forgejo=git.example.org`, `gitlab=gitlab.example.com`, `mediawiki=wiki.example.org/w/api.php`, `recipe=...`, `reddit=...`, `man7=...`, `mdn=...`.

## The record

Every record: `schema, kind, adapter, site, url, title, lang, summary, author, published, updated, license, attribution, image, facts{}, sections[{heading, level, blocks[]}], truncated`. Blocks: `paragraph{text}`, `heading{level,text}`, `list{ordered,items}`, `code{lang,text}`, `quote{text}`, `table{header,rows}`, `image{src,alt}`. No markup ever. A block (or a section, for its heading) whose text holds links also has `links[{start,end,text,url}]`: character ranges of the text, plus `item` (list) or `row`,`cell` (table); absent without links.

Per kind:
- `qa`: `question{score,author,published,license,url,tags,blocks}`, `answers[{accepted,score,author,published,url,blocks}]` (accepted first, then votes).
- `recipe`: `recipe{ingredients[], steps[{section,text}], yield, times{prep,cook,total}, nutrition{}, category, cuisine, keywords, rating, rating_count}`.
- `paper`: `paper{id, authors[], abstract, primary_category, categories[], pdf, comment, journal_ref, doi}`.
- `thread`/`issue`: `thread{post, comments[{author,published,score,depth,blocks}]}`.
- `readme`: facts `repository, description, stars, forks, language, license, topics, default_branch`.

`libresearch schema page` prints the JSON Schema.

## LQL

- `page_content` (Record) is a column of `search` (and `fetch personal_index`) rows. **It is read only when the query names it** (LQL column demand): `search "x"` alone never fetches pages. Named, the first `reader.max_pages` (5) rows a *site* adapter knows are read in parallel; others stay NULL. Failures: NULL + a run warning. Confidential searches: never read. Time limit grows by `reader.timeout_ms`.
- Test with `is_not_null(page_content)`; `page_content != NULL` is never true (SQL NULL).
- `read "URL"[, "URL"...][, fresh: TRUE]` reads any page: rows `url, title, host, site, kind, adapter, summary, page_content`.

```bash
libresearch query 'search "beef wikipedia" | filter is_not_null(page_content) | fields title, kind = page_content.kind, protein = page_content.facts.Protein | limit 3'
libresearch query 'read "https://www.seriouseats.com/the-food-lab-complete-guide-to-pan-seared-steaks" | fields title, total = page_content.recipe.times.total, ingredients = page_content.recipe.ingredients'
libresearch query 'read "https://stackoverflow.com/questions/1642028" | fields accepted = page_content.answers[0].author, score = page_content.answers[0].score'
libresearch query 'search "smoked brisket recipe" | filter page_content.kind == "recipe" | fields title, page_content.recipe.times.total'
```

## CLI and API

```bash
libresearch read URL                         # text
libresearch read -f org URL > ~/Documents/notes/00_inbox/page.org   # notes
libresearch read --json URL | yq -p json '.facts'
libresearch read --fresh URL                 # skip cache
curl -fsS "$S/api/v1/read?url=$(printf %s "$URL" | jq -sRr @uri)&format=org"   # json|org|text|html
```
Web: the **Reader** link on results, `/read?url=...` (**Copy link** at the top copies the original's address; links to pages the reader can show stay in it; others are marked ↗ and lead out); `/wiki?q=&p=&lang=` searches the engines in `wiki.engines` (default `[wikipedia]`) and opens articles in the reader; on `/query`, `page_content` folds under "Read it here".

Exit codes: 2 usage (no URL, a format other than text/org/json/yaml), 5 the page could not be read. API errors: 400 bad URL/format, 403 reader off or public without `reader.allow_public`, 404 no adapter, 502 site/API failed, 504 `reader.timeout_ms`.

## Agent guidance

- For Wikipedia, Stack Overflow, GitHub READMEs/issues, arXiv, man pages, MDN and recipes, prefer `libresearch read --json URL` over `fetch`: you get structured fields (the accepted answer, ingredients, authors, infobox facts) instead of flattened text.
- Cite the record's `url`; keep `license`/`attribution` when quoting (Wikipedia, Stack Exchange and MDN are CC BY-SA).
- Reddit often refuses automated clients (exit 5 / a warning); fall back to search snippets.
- Stack Exchange has a 300/day quota without `reader.stackexchange_key`; GitHub 60/hour unauthenticated.

## Configuration

`wiki.engines` (`[wikipedia]`; add an engine id to search another wiki on `/wiki`, `[]` turns it off), `reader.enabled`, `reader.adapters`, `reader.sites`, `reader.allow_public` (false), `reader.max_pages` (5), `reader.timeout_ms` (15000), `reader.cache_ttl` (86400), `reader.max_blocks` (800), `reader.user_agent`, `reader.mediawiki_hosts`, `reader.stackexchange_api`, `reader.stackexchange_key` (secret), `reader.stackexchange_answers` (5), `reader.github_api`, `reader.arxiv_api`, `reader.recipe_hosts`, `reader.reddit_comments` (50), `reader.reddit_depth` (3), `reader.issue_comments` (50).
