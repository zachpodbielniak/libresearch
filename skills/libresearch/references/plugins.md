# libresearch plugins and modules

A module is an `LrsModule` subclass implementing hook interfaces, delivered as a native `.so` or as a `.c` script plugin compiled by crispy at startup. Both export the same entry points via `LRS_MODULE_DEFINE_ENTRY(TYPE)`. Modules are trusted code (no sandbox).

## Where they load from

1. the build tree's `build/<type>/modules/` (when running from a build) or `$LIBDIR/libresearch/modules/`
2. `~/.config/libresearch/plugins/` (`.so` and `.c`)
3. each `plugins.dirs` entry

A module name loads once; later copies are reported as duplicates. `plugins.enabled: false` loads none. `libresearch modules` / `/api/v1/modules` list modules and every error.

## Lifecycle

| Phase | Behaviour |
|---|---|
| load | `.c` compiled (cached by source+flags+compiler); ABI checked (`libresearch_module_abi()` must equal `LRS_MODULE_ABI_VERSION`); made resident; type registered and instantiated |
| enable | `modules.<name>.enabled: false` skips it (default enabled); an opt-in module (`lrs_module_set_opt_in(self, TRUE)`, e.g. `ai`) runs only with `enabled: true` |
| order | dependencies first; missing/disabled dependency or a cycle → skipped with a named error |
| configure | `configure(self, YamlMapping *config)` gets `modules.<name>`; return FALSE + GError to refuse |
| activate | `activate(self, LrsContext *context)`; failure → inactive, dependents skipped |
| dispatch | ascending `priority` (default 100); ties keep load order |
| deactivate | reverse order when the owning context is released |

Errors never stop libresearch. Code is never unloaded: restart after editing plugin code (SIGHUP reloads configuration only).

## Hooks

| Interface | Reduction | Method |
|---|---|---|
| `LrsEngineProvider` | collector | `GPtrArray *get_engines(self)` — new `LrsEngine`s (same id replaces); an engine over local data implements `search_local(self, query, error)` instead of `build_message`/`parse` (no HTTP, never cached; must be quick) |
| `LrsInfoboxProvider` | collector | `get_id`, `matches` (cheap, sync), `compute` (local) or `fetch_async`/`fetch_finish` (network; gets shared `LrsHttpClient` and `LrsCache`, cache may be NULL) |
| `LrsQueryRewriter` | transform | `gchar *rewrite(self, LrsQuery *q)` — new text or NULL |
| `LrsResultFilter` | transform | `void filter(self, LrsQuery *q, GPtrArray *results)` — edit in place after merge + lens; prefer `lrs_result_hide(r, "Name")` over removing, so the search discloses it (`response->hidden`, "N hidden by Name"); or `filter_async`/`filter_finish` for a filter that calls a service (search waits; failure logged, search continues) |
| `LrsThemeProvider` | collector | `GHashTable *get_themes(self)` — name → CSS |
| `LqlFunctionProvider` | collector | `GPtrArray *get_functions(self)` — LQL functions (`lql_function_new_scalar`/`_batch`); see below |
| `LqlSource` | collector | `get_name`, `get_columns`, `fetch_async`/`fetch_finish` — a source for `fetch NAME, ...` |
| `LrsWebExtension` | collector | `get_mount` (→ `/x/<mount>/<action>`), `render_panel(self, response, page)` (trusted HTML at the top of the results sidebar; escape everything; htmx attributes, no inline JS/CSS), `get_css` (appended to themes.css), `handle_async`/`handle_finish` (`LrsWebRequest` → `LrsWebReply`), `render_result_actions(self, result, page)` (HTML appended to one result's facts row) |

Web extensions: the daemon refuses cross-site POSTs, rate-limits POSTs, adds `Cache-Control: no-store`. There is no session: key per-visitor state by `lrs_random_token(16)`. Example: `tests/modules/web-ext.c`; real one: `modules/ai/`.

`LrsContext::page-read` (an `LrsExtractResult`) fires whenever `lrs_context_fetch_async()` reads a page; connect in `activate`, disconnect in `deactivate` (the `index` module saves pages from it).

### LQL functions and sources

- The context's LQL environment is built on first use, after modules activate, and collects every active module's functions and sources once; `get_functions` may use what `activate` set up. Name clashes are refused with a warning.
- Names: functions `lower_snake_case` with a module prefix (`ai_summarize`), sources `lower_snake_case` (`personal_index`).
- Scalar functions: local and quick (main loop). `LQL_FUNCTION_FLAG_NEEDS_ROW` to read `lql_function_call_get_row()`; `LQL_FUNCTION_FLAG_VOLATILE` if answers can change.
- Anything remote must be a **batch** function: one request per stage, answer with exactly one of `lql_batch_call_return_values()` (one value per row, in order) or `lql_batch_call_return_error()`; ref the call across the async work, honour its cancellable.
- Model guard rails: call `lrs_lql_check_model_call(call, "service", &error)` first and return its error (confidential runs); `lql_function_set_max_rows(f, lrs_config_get_int(config, "lql.max_model_rows"))`; describe rows with `lrs_lql_describe_row(row, max_chars)` only; no tools or files; validate the answer count; refuse `server.public` unless `allow_public`.
- Source commands (`LqlSourceProvider.get_source_commands`, a source reached by its own name with arguments, like `research "q"`): return them only while active; declare `get_parameters`; search with the run's `lrs_lql_executor_get_base()` / `lrs_lql_executor_get_lens()`; if a fetch takes minutes implement `get_extra_time_ms` from the module's own config (never the query). Example: `modules/research/`.
- Sources of results: `lrs_lql_search_columns()`, `lrs_lql_search_table_new()`, `lrs_lql_search_row(result)` give rows identical to `search`. Bad parameters → `LQL_ERROR_ARGUMENT`; backend failure → `LQL_ERROR_SOURCE`.
- Examples: template `templates/plugin.c.template`; real ones `modules/ai/`, `modules/decide/` (batch), `modules/index/` (source + scalar), `modules/research/` (source command, web extension, shares `modules/ai/ai-setup.c`). Language and embedding API: the `/lql` skill.

Infobox content is plain text (renderers escape it). Results added by a filter need an http(s) URL, a title and engines.

## Minimal module

```c
#include <libresearch.h>

#define SHOUT_TYPE (shout_get_type())
G_DECLARE_FINAL_TYPE(Shout, shout, SHOUT, MODULE, LrsModule)
struct _Shout { LrsModule parent_instance; };

static void shout_rewriter_init(LrsQueryRewriterInterface *iface);
G_DEFINE_FINAL_TYPE_WITH_CODE(Shout, shout, LRS_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(LRS_TYPE_QUERY_REWRITER, shout_rewriter_init))

static gchar *
shout_rewrite(LrsQueryRewriter *self, LrsQuery *query)
{
	(void)self;
	return g_ascii_strup(query->text, -1);
}

static void shout_rewriter_init(LrsQueryRewriterInterface *iface) { iface->rewrite = shout_rewrite; }
static void shout_class_init(ShoutClass *klass) { (void)klass; }
static void
shout_init(Shout *self)
{
	lrs_module_set_info(LRS_MODULE(self), "shout", "Uppercases queries", "1.0");
}

LRS_MODULE_DEFINE_ENTRY(SHOUT_TYPE)
```

Full template with configure/activate and every hook: `templates/plugin.c.template`. A real one: `modules/infobox-hash/infobox-hash.c` in the source tree.

## Installing

```bash
# script plugin (needs gcc at runtime)
cp shout.c ~/.config/libresearch/plugins/
libresearch modules

# native module, against an installed libresearch (do not link the library: symbols come from the host)
# <libresearch.h> includes <lql.h>: install LQL's headers too (make -C deps/libre-query-language install)
gcc -std=gnu89 -shared -fPIC -o shout.so shout.c $(pkg-config --cflags libresearch-1.0 lql-1.0)
cp shout.so ~/.config/libresearch/plugins/

# in the source tree
mkdir modules/shout && cp shout.c modules/shout/ && make modules
```

Script plugin include flags: `LIBRESEARCH_PLUGIN_CFLAGS`, else the build tree's flags, else `pkg-config --cflags libresearch-1.0`. Compiled objects are cached in `~/.cache/libresearch/plugins/`.

## Configuration

```yaml
modules:
  shout:
    enabled: true
    priority_note: "any keys here are passed to configure()"
```

## Common errors

| Message | Fix |
|---|---|
| `missing libresearch_module_abi()` | add `LRS_MODULE_DEFINE_ENTRY(TYPE)` |
| `built for module ABI N ... rebuild it` | recompile against this version |
| `compilation failed: ...` | fix the C; gcc output follows |
| `already loaded from ...` | remove the duplicate copy |
| `requires module 'x', which is not installed` | install/enable the dependency |
| `'x' failed: ...` | `configure`/`activate` refused; read the message |
