# libresearch AI assistant module

Full documentation: `docs/ai.org`.

## What it is

An opt-in GModule module (`modules/ai/ai.so`) that adds an **AI summary** panel to the results page: the top results (plus the readable text of the first pages) go to a model through ai-glib; the answer cites results as `[n]` links; visitors can ask follow-up questions. Conversations live in memory only, under 128-bit random ids, and expire.

## Build and enable

```sh
git submodule update --init --recursive
make AI=1 && make AI=1 tests            # Fedora: libdex-devel gstreamer1-devel gstreamer1-plugins-base-devel
```
```yaml
modules:
  ai:
    enabled: true          # required: the module is opt-in
```
Check with `libresearch modules` (`ai active`, or `inactive` + reason) and the daemon log line `ai: using PROVIDER / MODEL`.

## Model selection

Default: ai-glib's `apps.ai-tui` scope (`~/.config/ai-glib/config.yaml`), resolved as ai-tui does. Override with `app:`, `provider:`, `model:`, or load an extra ai-glib file with `ai_config:`. Credentials and CLI logins are ai-glib's; the daemon's user pays.

## File policy (allow_files: false by default)

| Provider | Enforcement |
|---|---|
| claude, openai, openai-compatible, gemini, grok, ollama | no tools are passed |
| grok-build | `--tools ""`, file/command/web tools denied, `dontAsk` |
| claude-code | file/command/web built-ins disallowed, `dontAsk`, `--strict-mcp-config` |
| opencode | every permission `deny` via `OPENCODE_CONFIG_CONTENT`, `--pure` |
| codex-cli, cursor, antigravity, claude-tmux | refused (reads cannot be disabled) unless `allow_files: true` |

Agent CLIs always run in a private empty directory, never auto-approve, never resume sessions. Live proof: `LIBRESEARCH_TEST_LIVE_AI=1 make AI=1 tests` (grok-build canary file).

## Keys (modules.ai)

`provider`, `model`, `app` (ai-tui), `ai_config`, `allow_files` (false), `allow_public` (false; required on `server.public`), `auto_summary` (false), `max_results` (8), `read_pages` (3), `page_chars` (4000), `max_tokens` (1024), `timeout` (180 s), `ttl` (3600 s), `max_conversations` (200), `max_turns` (20), `per_minute` (6), `max_busy` (4), `system_prompt`, `workdir`, `research` (true), `research_pages` (6), `research_chars` (12000), `research_min_relevance` (0.7), `research_max_tokens` (3000). Unknown keys or bad values keep it inactive with a named error.

## Endpoints (htmx, from the panel)

`POST /x/ai/start c=ID`, `GET /x/ai/poll?c=ID`, `POST /x/ai/ask c=ID message=…`, `POST /x/ai/research c=ID` (deep research: a new conversation that reads the pages decide rated ≥ `research_min_relevance`, else the top `research_pages`, in full, then a structured answer citing every statement with a "Gaps" section; poll it by the id in its `ai-body-ID`). Errors: 404 expired, 400 empty, 409 busy, 429 limits, 503 `max_busy`. With the **research** module active the deep-research button is a link to `/research?q=...` instead (see [research.md](research.md)). Provider setup, the file policy and config readers are shared with research in `modules/ai/ai-setup.c`. `modules.ai.local_only: true` refuses any provider that is not an HTTP client on localhost/private addresses (and Ollama cloud models), like research's (see [research.md](research.md)).

## LQL functions

`ai_summarize([text])` → one sentence per row; `ai_ask(question[, text])` → short answer per row ("unknown" when the row does not say). Batch functions: one model request per stage. At most `lql.max_model_rows` (20) rows: put `limit` first. Refused when the query searched a confidential engine. Per row only: no aggregate answer over all rows (LQL aggregates are synchronous). Slow agent-CLI providers: `-s lql.timeout_ms=120000`. Not available on `server.public` without `allow_public`. See [lql.md](lql.md).

```bash
libresearch query 'search "fedora 44 release", category: NEWS | limit 5 | fields title, summary = ai_summarize()'
```

## Troubleshooting

- No panel: not built with `AI=1`, not enabled, or inactive (`libresearch modules`).
- "cannot be kept from reading local files": pick another `provider:` (or, only if the user asks, `allow_files: true`).
- "The assistant could not answer: …": provider error (login, API key, model, timeout); see the daemon log.

## The decide module (relevance filtering)

Full documentation: `docs/decide.org`. Opt-in (`modules.decide.enabled: true`), built with `make AI=1`. One decision request per search asks, for each of the top `max_results` results, whether it is about what the query wants; below `drop_below` (0.15) it is hidden — listed under `hidden` in the JSON (with `hidden_by`, e.g. "Jev", and `extra.relevance`), as "N hidden by Jev" plus a toggle on the page — otherwise `demote` scales its score; `annotate: true` adds `extra.relevance` to every judged result. Answers are cached per model+query+URL (`cache_ttl`). Failures leave results unfiltered and add a line to the response's `warnings` (out of credits, rejected key, rate limited, timed out, or the provider's message), shown as a notice on the results page and a `! warning:` line in plain output.

```yaml
modules:
  decide:
    enabled: true
    backend: ollama        # local: `ollama pull tev1`
    model: tev1
    # backend: jev         # TypeSafe Jev (hosted); key from TYPESAFE_API_KEY or:
    # api_key_file: ~/.config/libresearch/typesafe.key
```

LQL functions: `decide_relevance([query])` (Double; default: the search's text), `decide_ask(question)` (Double, P(yes)), `decide_classify(labels)` (String; ≥2 labels); also `jev_*` with TypeSafe. One decision request per stage, same row cap and confidential refusal as the ai functions.

```bash
libresearch query 'gtk list view | limit 10 | fields title, url, rel = decide_relevance(), kind = decide_classify(["docs", "blog", "forum"])'
```

Backends: `auto` (TypeSafe if `TYPESAFE_API_KEY`, else Laya if `LAYA_BASE_URL`, else Ollama), `ollama`, `jev`/`typesafe`, `laya`. Keys: `model`, `base_url`, `api_key_file`, `ai_config`, `timeout_ms` (5000), `relevance`, `drop_below`, `demote`, `annotate`, `categories` ([web, news, code]), `max_results` (30), `cache_ttl` (86400), `allow_public`, `display_name` (default: model's first word, "Jev"). Check: `libresearch modules`, log line `decide: using BACKEND / MODEL`, `/api/v1/search?q=…&fields=url,extra` with `annotate: true`.
