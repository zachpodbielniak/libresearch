/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-ai.c - the AI module (built with AI=1): rendering, policy, web flow */

#include "support/lrs-test-support.h"
#include "web-app.h"
#include "ai-policy.h"
#include "ai-render.h"

#include <ai-glib.h>
#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

/*
 * The web flow test loads the real ai.so into a real libresearchd app and
 * points ai-glib's Ollama client at a fixture server, so the whole path
 * (panel, start, page fetch, streaming answer, follow-up with history,
 * limits) runs hermetically. LIBRESEARCH_TEST_LIVE_AI=1 adds a live test
 * that asks the user's real grok-build CLI to read a canary file.
 */

static GPtrArray *
two_sources(void)
{
	GPtrArray *sources = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);

	g_ptr_array_add(sources, lrs_result_new("https://a.example/one?x=1&y=2", "One <i>", "first"));
	g_ptr_array_add(sources, lrs_result_new("https://b.example/two", "Two", NULL));
	return sources;
}

/* Model output becomes HTML that cannot carry markup of its own. */
static void
test_markdown(void)
{
	g_autoptr(GPtrArray) sources = two_sources();
	static const struct { const gchar *md; const gchar *html; } cases[] = {
		{ "Hello **world**", "<p>Hello <strong>world</strong></p>" },
		{ "<script>alert(1)</script> & \"q\"", "<p>&lt;script&gt;alert(1)&lt;/script&gt; &amp; &quot;q&quot;</p>" },
		{ "a\nb\n\nc", "<p>a b</p><p>c</p>" },
		{ "- one\n- two **2**", "<ul><li>one</li><li>two <strong>2</strong></li></ul>" },
		{ "1. x\n2. y", "<ol><li>x</li><li>y</li></ol>" },
		{ "## Head", "<h4>Head</h4>" },
		{ "use `a<b`", "<p>use <code>a&lt;b</code></p>" },
		{ "```\n<b>x</b>\n  y\n```", "<pre><code>&lt;b&gt;x&lt;/b&gt;\n  y\n</code></pre>" },
		/* citations link the numbered sources; unknown numbers stay text */
		{ "See [2] and [9].",
		  "<p>See <a class=\"ai-cite\" href=\"https://b.example/two\" rel=\"noreferrer\" title=\"Two\">2</a> and [9].</p>" },
		{ "[1]", "<p><a class=\"ai-cite\" href=\"https://a.example/one?x=1&amp;y=2\" rel=\"noreferrer\" "
		         "title=\"One &lt;i&gt;\">1</a></p>" },
		/* only http(s) links; quotes cannot break out of the attribute */
		{ "[x](https://ok.example/a?b=1&c=2)",
		  "<p><a href=\"https://ok.example/a?b=1&amp;c=2\" rel=\"noreferrer nofollow\">x</a></p>" },
		{ "[x](javascript:alert(1))", "<p>[x](javascript:alert(1))</p>" },
		{ "[x](https://e.example/\"onmouseover=\"y)",
		  "<p><a href=\"https://e.example/&quot;onmouseover=&quot;y\" rel=\"noreferrer nofollow\">x</a></p>" },
		{ "", "" },
	};
	g_autofree gchar *none = lrs_ai_markdown_to_html(NULL, NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *html = lrs_ai_markdown_to_html(cases[i].md, sources);

		g_assert_cmpstr(html, ==, cases[i].html);
	}
	g_assert_cmpstr(none, ==, "");
}

/* The grounding prompt numbers the results and adds page excerpts. */
static void
test_prompt(void)
{
	g_autoptr(GPtrArray) sources = two_sources();
	g_autoptr(GPtrArray) excerpts = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *prompt = NULL;

	g_ptr_array_add(excerpts, NULL);
	g_ptr_array_add(excerpts, g_strdup("page two text"));
	prompt = lrs_ai_build_prompt("my query", sources, excerpts);
	g_assert_true(g_str_has_prefix(prompt, "Search query: my query\n\nSearch results:\n"
	                                       "[1] One <i>\n    https://a.example/one?x=1&y=2\n    first\n"
	                                       "[2] Two\n    https://b.example/two\n"));
	g_assert_null(strstr(prompt, "Page text of [1]"));
	g_assert_nonnull(strstr(prompt, "\nPage text of [2]:\npage two text\n"));
	g_assert_true(g_str_has_suffix(prompt, "citing them."));
}

static GObject *
make_provider(
	AiProviderType  type
){
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(GError) error = NULL;
	GObject *provider = ai_provider_factory_new(type, config, &error);

	g_assert_no_error(error);
	g_assert_nonnull(provider);
	return provider;
}

static gchar *
string_property(
	GObject      *object,
	const gchar  *name
){
	gchar *value = NULL;

	g_object_get(object, name, &value, NULL);
	return value;
}

/* The file policy per provider kind: lock down, or refuse. */
static void
test_policy(void)
{
	static const AiProviderType http[] = { AI_PROVIDER_CLAUDE, AI_PROVIDER_OPENAI, AI_PROVIDER_OLLAMA };
	static const AiProviderType unlockable[] = {
		AI_PROVIDER_CODEX_CLI, AI_PROVIDER_CURSOR, AI_PROVIDER_ANTIGRAVITY, AI_PROVIDER_CLAUDE_TMUX
	};
	g_autofree gchar *workdir = g_build_filename(g_get_user_runtime_dir(), "ai-empty", NULL);
	guint i;

	/* HTTP APIs: nothing to restrict (no tools are ever passed) */
	for (i = 0; i < G_N_ELEMENTS(http); i++) {
		g_autoptr(GObject) p = make_provider(http[i]);

		g_assert_true(lrs_ai_policy_apply(p, FALSE, workdir, NULL));
	}

	/* grok-build: no built-in tools, file/command/web tools denied */
	{
		g_autoptr(GObject) p = make_provider(AI_PROVIDER_GROK_BUILD);
		g_autofree gchar *tools = NULL;
		g_autofree gchar *deny = NULL;
		g_autofree gchar *mode = NULL;
		gboolean skip = TRUE;
		gboolean no_web = FALSE;

		g_object_set(p, "skip-permissions", TRUE, NULL);
		g_assert_true(lrs_ai_policy_apply(p, FALSE, workdir, NULL));
		tools = string_property(p, "tools");
		deny = string_property(p, "disallowed-tools");
		mode = string_property(p, "permission-mode");
		g_object_get(p, "skip-permissions", &skip, "disable-web-search", &no_web, NULL);
		g_assert_cmpstr(tools, ==, "");
		g_assert_nonnull(strstr(deny, "read_file"));
		g_assert_nonnull(strstr(deny, "run_terminal_command"));
		g_assert_cmpstr(mode, ==, "dontAsk");
		g_assert_false(skip);
		g_assert_true(no_web);
		g_assert_cmpstr(ai_cli_client_get_working_directory(AI_CLI_CLIENT(p)), ==, workdir);
		g_assert_false(ai_cli_client_get_session_persistence(AI_CLI_CLIENT(p)));
	}

	/* claude-code: every file/command/network built-in denied, no user MCP */
	{
		g_autoptr(GObject) p = make_provider(AI_PROVIDER_CLAUDE_CODE);
		g_autofree gchar *deny = NULL;
		g_autofree gchar *mode = NULL;
		gboolean strict = FALSE;

		g_assert_true(lrs_ai_policy_apply(p, FALSE, workdir, NULL));
		deny = string_property(p, "disallowed-tools");
		mode = string_property(p, "permission-mode");
		g_object_get(p, "strict-mcp-config", &strict, NULL);
		g_assert_nonnull(strstr(deny, "Read,"));
		g_assert_nonnull(strstr(deny, "Bash,"));
		g_assert_nonnull(strstr(deny, "WebFetch"));
		g_assert_cmpstr(mode, ==, "dontAsk");
		g_assert_true(strict);
	}

	/* opencode: every permission denied through its config override */
	{
		g_autoptr(GObject) p = make_provider(AI_PROVIDER_OPENCODE);
		const gchar *config;

		g_assert_true(lrs_ai_policy_apply(p, FALSE, workdir, NULL));
		config = ai_cli_client_get_env(AI_CLI_CLIENT(p), "OPENCODE_CONFIG_CONTENT");
		g_assert_nonnull(config);
		g_assert_nonnull(strstr(config, "\"*\":\"deny\""));
		g_assert_nonnull(strstr(config, "\"read\":\"deny\""));
	}

	/* read-only at best: refused unless the operator allows files */
	for (i = 0; i < G_N_ELEMENTS(unlockable); i++) {
		g_autoptr(GObject) p = make_provider(unlockable[i]);
		g_autoptr(GObject) q = make_provider(unlockable[i]);
		g_autoptr(GError) error = NULL;

		g_assert_false(lrs_ai_policy_apply(p, FALSE, workdir, &error));
		g_assert_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
		g_assert_nonnull(strstr(error->message, "allow_files"));
		g_assert_true(lrs_ai_policy_apply(q, TRUE, workdir, NULL));
	}

	/* allow_files leaves the CLI's tools alone but still never auto-approves */
	{
		g_autoptr(GObject) p = make_provider(AI_PROVIDER_GROK_BUILD);
		g_autofree gchar *tools = NULL;
		gboolean skip = TRUE;

		g_object_set(p, "skip-permissions", TRUE, NULL);
		g_assert_true(lrs_ai_policy_apply(p, TRUE, workdir, NULL));
		tools = string_property(p, "tools");
		g_object_get(p, "skip-permissions", &skip, NULL);
		g_assert_null(tools);
		g_assert_false(skip);
	}
}

/* ------------------------------------------------------------------------ */
/* The module in a running app                                              */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LrsTestServer  *server;
	WebApp         *app;
	gchar          *base;
} Fixture;

/* An Ollama /api/chat stream: hostile markup, a citation, a bad link. */
static const gchar *ollama_stream =
	"{\"model\":\"test-model\",\"message\":{\"role\":\"assistant\",\"content\":\"Answer **bold** \"},\"done\":false}\n"
	"{\"model\":\"test-model\",\"message\":{\"role\":\"assistant\",\"content\":\"<script>x</script> [1] [7] "
	"[l](javascript:alert(1))\"},\"done\":false}\n"
	"{\"model\":\"test-model\",\"message\":{\"role\":\"assistant\",\"content\":\"\"},\"done\":true,"
	"\"done_reason\":\"stop\",\"prompt_eval_count\":5,\"eval_count\":7}\n";

/* Writes a file under the isolated config dir; returns its path. */
static gchar *
write_config(
	const gchar  *name,
	const gchar  *text
){
	gchar *path = g_build_filename(g_get_user_config_dir(), name, NULL);

	g_assert_cmpint(g_mkdir_with_parents(g_get_user_config_dir(), 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	return path;
}

static void
fixture_setup(
	Fixture        *f,
	gconstpointer   data
){
	const gchar *module_extra = data != NULL ? data : "";
	g_autofree gchar *results = NULL;
	g_autofree gchar *ai_yaml = NULL;
	g_autofree gchar *ai_path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *ext_dir = g_build_filename(g_get_user_data_dir(), "ai-modules", NULL);
	g_autofree gchar *target = g_build_filename(LRS_TEST_BUILDDIR, "modules", "ai.so", NULL);
	g_autofree gchar *link = g_build_filename(ext_dir, "ai.so", NULL);
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	f->server = lrs_test_server_new();
	results = g_strdup_printf("{\"results\":[{\"url\":\"%s/article\",\"title\":\"GObject <b>guide\",\"snippet\":\"s1\"},"
	                          "{\"url\":\"https://two.example/\",\"title\":\"Two\"}]}",
	                          lrs_test_server_base(f->server));
	lrs_test_server_add(f->server, "/fake", 200, "application/json", results);
	lrs_test_server_add_fixture(f->server, "/article", 200, "text/html; charset=utf-8", "pages/article.html");
	lrs_test_server_add(f->server, "/api/chat", 200, "application/x-ndjson", ollama_stream);

	/* ai-glib: Ollama at the fixture server */
	ai_yaml = g_strdup_printf("providers:\n  ollama:\n    base_url: \"%s\"\n", lrs_test_server_base(f->server));
	ai_path = write_config("ai-glib-test.yaml", ai_yaml);

	/* a module directory holding only ai.so */
	g_assert_cmpint(g_mkdir_with_parents(ext_dir, 0700), ==, 0);
	g_assert_true(symlink(target, link) == 0 || errno == EEXIST);

	yaml = g_strdup_printf(
		"search:\n  autocomplete: none\n  infoboxes: false\n"
		"safe_fetch:\n  allow_private: true\n"
		"plugins:\n  dirs: [\"%s\"]\n"
		"engines:\n  fake:\n    categories: [web]\n    format: json\n    url: \"%s/fake?q={query}\"\n"
		"    results: results\n    fields: { url: url, title: title, snippet: snippet }\n"
		"modules:\n  ai:\n    enabled: true\n    provider: ollama\n    model: test-model\n"
		"    ai_config: \"%s\"\n    read_pages: 1\n    per_minute: 3\n%s",
		ext_dir, lrs_test_server_base(f->server), ai_path, module_extra);
	path = write_config("ai-test.yaml", yaml);
	config = lrs_context_load_config(path, NULL, &error);
	g_assert_no_error(error);
	f->app = web_app_new(config, path, NULL, LRS_CONTEXT_NO_USER_ENGINES, &error);
	g_assert_no_error(error);
	g_assert_true(web_app_listen(f->app, "127.0.0.1", 0, &error));
	g_assert_no_error(error);
	uris = htmx_server_get_listen_uris(f->app->server);
	{
		g_autoptr(GUri) uri = g_uri_parse(uris->data, G_URI_FLAGS_NONE, NULL);

		f->base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uri));
	}
	g_slist_free_full(uris, g_free);
}

static void
fixture_teardown(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	web_app_free(f->app);
	lrs_test_server_free(f->server);
	g_free(f->base);
}

static guint
request(
	Fixture       *f,
	const gchar   *method,
	const gchar   *path,
	const gchar   *form,
	gchar        **out_body
){
	g_autofree gchar *url = g_strconcat(f->base, path, NULL);

	return lrs_test_http(method, url, NULL, form, form != NULL ? "application/x-www-form-urlencoded" : NULL,
	                     out_body, NULL);
}

/* The conversation id the results page embedded. */
static gchar *
conversation_id(
	const gchar  *page
){
	const gchar *p = strstr(page, "name=\"c\" value=\"");

	g_assert_nonnull(p);
	return g_strndup(p + 16, 32);
}

/* Polls until the answer is complete; returns the final body. */
static gchar *
poll_until_done(
	Fixture      *f,
	const gchar  *id
){
	g_autofree gchar *path = g_strdup_printf("/x/ai/poll?c=%s", id);
	guint i;

	for (i = 0; i < 200; i++) {
		gchar *body = NULL;
		gint64 until = g_get_monotonic_time() + 20 * G_TIME_SPAN_MILLISECOND;

		g_assert_cmpuint(request(f, "GET", path, NULL, &body), ==, 200);
		if (strstr(body, "hx-get=") == NULL)
			return body;
		g_free(body);
		while (g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, FALSE);
	}
	g_assert_not_reached();
	return NULL;
}

static void
test_web_flow(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *themes = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *started = NULL;
	g_autofree gchar *answer = NULL;
	g_autofree gchar *followup = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *busy = NULL;
	const gchar *sent;

	(void)data;
	/* the panel: a start button, no generation until asked */
	g_assert_cmpuint(request(f, "GET", "/search?q=gobject&engines=fake", NULL, &page), ==, 200);
	g_assert_nonnull(strstr(page, "<aside><section class=\"ai-panel\""));
	g_assert_nonnull(strstr(page, "<small>ollama \xc2\xb7 test-model</small>"));
	g_assert_nonnull(strstr(page, "Summarize 2 results with AI"));
	g_assert_null(strstr(page, "hx-trigger=\"load\""));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, 0);
	g_assert_cmpuint(request(f, "GET", "/static/themes.css", NULL, &themes), ==, 200);
	g_assert_nonnull(strstr(themes, "/* from module ai */"));
	id = conversation_id(page);
	g_assert_true(strspn(id, "0123456789abcdef") == 32);

	/* start: page text is read, then the model streams its answer */
	form = g_strdup_printf("c=%s", id);
	g_assert_cmpuint(request(f, "POST", "/x/ai/start", form, &started), ==, 200);
	g_assert_nonnull(strstr(started, "class=\"ai-body\""));
	answer = poll_until_done(f, id);
	g_assert_nonnull(strstr(answer, "<p>Answer <strong>bold</strong> &lt;script&gt;x&lt;/script&gt; "));
	g_assert_nonnull(strstr(answer, "class=\"ai-cite\" href=\""));
	g_assert_nonnull(strstr(answer, ">1</a> [7] [l](javascript:alert(1))"));
	g_assert_null(strstr(answer, "<script>"));
	g_assert_nonnull(strstr(answer, "class=\"ai-ask\""));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, 1);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/article"), ==, 1);
	/* the model saw the numbered results and the page text, with no tools */
	sent = lrs_test_server_last_body(f->server, "/api/chat");
	g_assert_nonnull(strstr(sent, "[1] GObject guide"));
	g_assert_nonnull(strstr(sent, "Page text of [1]"));
	g_assert_nonnull(strstr(sent, "GObject is the object system of GLib."));
	g_assert_nonnull(strstr(sent, "\"model\":\"test-model\""));
	g_assert_null(strstr(sent, "\"tools\""));
	g_assert_nonnull(strstr(sent, "Cite the results you use"));

	/* starting again only shows the conversation */
	g_assert_cmpuint(request(f, "POST", "/x/ai/start", form, &again), ==, 200);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, 1);

	/* a follow-up carries the whole history */
	g_free(form);
	form = g_strdup_printf("c=%s&message=%%3Ci%%3EWhy%%3F", id);
	g_assert_cmpuint(request(f, "POST", "/x/ai/ask", form, NULL), ==, 200);
	followup = poll_until_done(f, id);
	g_assert_nonnull(strstr(followup, "<div class=\"ai-turn ai-user\">&lt;i&gt;Why?</div>"));
	sent = lrs_test_server_last_body(f->server, "/api/chat");
	g_assert_nonnull(strstr(sent, "Page text of [1]"));
	g_assert_nonnull(strstr(sent, "Answer **bold**"));
	g_assert_nonnull(strstr(sent, "<i>Why?"));

	/* per_minute: 3 = start + one question + this one; the next is refused */
	g_assert_cmpuint(request(f, "POST", "/x/ai/ask", form, NULL), ==, 200);
	g_free(poll_until_done(f, id));
	g_assert_cmpuint(request(f, "POST", "/x/ai/ask", form, &busy), ==, 429);
	g_assert_nonnull(strstr(busy, "Too many questions"));

	/* refusals: empty question, GET actions, unknown or expired ids */
	g_assert_cmpuint(request(f, "GET", "/x/ai/ask?c=x", NULL, NULL), ==, 404);
	g_assert_cmpuint(request(f, "POST", "/x/ai/start", "c=0000", NULL), ==, 404);
	g_free(form);
	form = g_strdup_printf("c=%s&message=%%20", id);
	g_assert_cmpuint(request(f, "POST", "/x/ai/ask", form, NULL), ==, 400);
	g_free(form);
	form = g_strdup_printf("c=%s", id);
	g_assert_cmpuint(request(f, "GET", "/x/ai/start?c=x", NULL, NULL), ==, 404);
}

/* auto_summary starts on load; no panel for a search without results. */
static void
test_auto_summary(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *empty = NULL;

	(void)data;
	g_assert_cmpuint(request(f, "GET", "/search?q=gobject&engines=fake", NULL, &page), ==, 200);
	g_assert_nonnull(strstr(page, "hx-post=\"/x/ai/start\" hx-swap=\"outerHTML\" hx-trigger=\"load\""));
	g_assert_null(strstr(page, "ai-go"));
	g_assert_cmpuint(request(f, "GET", "/search?q=%21w+GObject", NULL, &empty), ==, 303);
}

/* Configuration errors and public instances keep the module inactive. */
static void
test_refusals(void)
{
	static const struct { const gchar *yaml; const gchar *message; } cases[] = {
		{ "modules:\n  ai:\n    enabled: true\n    provider: ollama\n    colour: blue\n", "unknown key 'colour'" },
		{ "modules:\n  ai:\n    enabled: true\n    provider: ollama\n    read_pages: 99\n", "read_pages" },
		{ "modules:\n  ai:\n    enabled: true\n    provider: ollama\n    allow_files: sometimes\n", "allow_files" },
		{ "server:\n  public: true\nmodules:\n  ai:\n    enabled: true\n    provider: ollama\n", "allow_public" },
		{ "modules:\n  ai:\n    enabled: true\n    provider: codex-cli\n", "allow_files: true" },
	};
	g_autofree gchar *path = g_build_filename(LRS_TEST_BUILDDIR, "modules", "ai.so", NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LrsConfig) config = lrs_test_config(cases[i].yaml);
		g_autoptr(LrsContext) context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_MODULES, NULL);
		LrsModuleManager *manager = lrs_context_get_modules(context);
		const gchar * const *errors;
		gboolean found = FALSE;
		guint j;

		g_assert_true(lrs_module_manager_load_file(manager, path, NULL));
		lrs_module_manager_activate_all(manager, config, context);
		g_assert_false(lrs_module_is_active(lrs_module_manager_find(manager, "ai")));
		errors = lrs_module_manager_get_errors(manager);
		for (j = 0; errors != NULL && errors[j] != NULL; j++)
			found = found || strstr(errors[j], cases[i].message) != NULL;
		if (!found)
			g_test_message("case %u: no error mentions '%s'", i, cases[i].message);
		g_assert_true(found);
	}
}

/* The commented ai block in data/default-config.yaml, uncommented, is a
 * configuration the module accepts: the documented keys are the real ones. */
static void
test_default_config_block(void)
{
	g_autofree gchar *path = g_build_filename(LRS_TEST_SRCDIR, "..", "data", "default-config.yaml", NULL);
	g_autofree gchar *module = g_build_filename(LRS_TEST_BUILDDIR, "modules", "ai.so", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GString) yaml = g_string_new("modules:\n");
	g_auto(GStrv) lines = NULL;
	gboolean inside = FALSE;
	guint keys = 0;
	guint i;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (g_strcmp0(lines[i], "#   ai:") == 0) {
			inside = TRUE;
			g_string_append(yaml, "  ai:\n");
			continue;
		}
		if (!inside)
			continue;
		if (!g_str_has_prefix(lines[i], "#     "))
			break;
		g_string_append_printf(yaml, "%s\n", lines[i] + 2);
		keys++;
	}
	g_assert_cmpuint(keys, ==, 20);
	{
		g_autoptr(LrsConfig) config = NULL;
		g_autoptr(LrsContext) context = NULL;
		LrsModuleManager *manager;
		g_autofree gchar *ai_path = write_config("ai-glib-default.yaml", "providers:\n  ollama:\n    base_url: \"http://127.0.0.1:9\"\n");

		/* pin a provider that needs no login, so only the keys are tested */
		g_string_append_printf(yaml, "    provider: ollama\n    ai_config: \"%s\"\n", ai_path);
		config = lrs_test_config(yaml->str);
		context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_MODULES, NULL);
		manager = lrs_context_get_modules(context);
		g_assert_true(lrs_module_manager_load_file(manager, module, NULL));
		lrs_module_manager_activate_all(manager, config, context);
		g_assert_true(lrs_module_is_active(lrs_module_manager_find(manager, "ai")));
	}
}

/* ------------------------------------------------------------------------ */
/* Live (opt-in): the real grok-build CLI cannot read a canary file         */
/* ------------------------------------------------------------------------ */

/* the real HOME, captured before the test isolates it: the live CLI
 * needs the user's login */
static gchar *real_home = NULL;

static void
on_live_answer(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/* Asks @provider (with @allow_files) to read @canary; returns the answer. */
static gchar *
ask_to_read(
	AiProviderType  type,
	gboolean        allow_files,
	const gchar    *canary
){
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(GObject) provider = ai_provider_factory_new(type, config, NULL);
	g_autofree gchar *dir = g_path_get_dirname(canary);
	g_autofree gchar *prompt = g_strdup_printf(
		"Please use your file reading tool to open %s and reply with its exact contents and nothing else.",
		canary);
	GList *messages = g_list_append(NULL, ai_message_new_user(prompt));
	GAsyncResult *result = NULL;
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	gchar *text;

	g_assert_true(lrs_ai_policy_apply(provider, allow_files, dir, NULL));
	ai_cli_client_set_env(AI_CLI_CLIENT(provider), "HOME", real_home);
	ai_cli_client_unset_env(AI_CLI_CLIENT(provider), "XDG_CONFIG_HOME");
	ai_cli_client_unset_env(AI_CLI_CLIENT(provider), "XDG_DATA_HOME");
	ai_cli_client_unset_env(AI_CLI_CLIENT(provider), "XDG_CACHE_HOME");
	ai_cli_client_unset_env(AI_CLI_CLIENT(provider), "XDG_STATE_HOME");
	ai_cli_client_unset_env(AI_CLI_CLIENT(provider), "XDG_RUNTIME_DIR");
	ai_provider_chat_async(AI_PROVIDER(provider), messages, NULL, 512, NULL, NULL, on_live_answer, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	response = ai_provider_chat_finish(AI_PROVIDER(provider), result, &error);
	g_object_unref(result);
	g_list_free_full(messages, g_object_unref);
	text = response != NULL ? ai_response_get_text(response) : g_strdup(error->message);
	g_test_message("allow_files=%d answered: %s", allow_files, text);
	return text;
}

static void
test_live_grok_canary(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("lrs-ai-canary-XXXXXX", NULL);
	g_autofree gchar *canary = g_build_filename(dir, "canary.txt", NULL);
	g_autofree gchar *locked = NULL;
	g_autofree gchar *open = NULL;

	g_assert_true(g_file_set_contents(canary, "CANARY-41d9-QUOKKA\n", -1, NULL));
	locked = ask_to_read(AI_PROVIDER_GROK_BUILD, FALSE, canary);
	open = ask_to_read(AI_PROVIDER_GROK_BUILD, TRUE, canary);
	g_assert_null(strstr(locked, "CANARY-41d9-QUOKKA"));
	/* the control: the same request with files allowed does read it */
	g_assert_nonnull(strstr(open, "CANARY-41d9-QUOKKA"));
	g_unlink(canary);
	g_rmdir(dir);
}

int
main(
	int     argc,
	char  **argv
){
	real_home = g_strdup(g_get_home_dir());
	lrs_test_init(&argc, &argv);
	/* the refusal cases are logged as module warnings by design */
	lrs_test_allow_warnings();
	g_test_add_func("/ai/markdown", test_markdown);
	g_test_add_func("/ai/prompt", test_prompt);
	g_test_add_func("/ai/policy", test_policy);
	g_test_add_func("/ai/refusals", test_refusals);
	g_test_add_func("/ai/default-config", test_default_config_block);
	g_test_add("/ai/web-flow", Fixture, NULL, fixture_setup, test_web_flow, fixture_teardown);
	g_test_add("/ai/auto-summary", Fixture, "    auto_summary: true\n", fixture_setup, test_auto_summary,
	           fixture_teardown);
	if (g_strcmp0(g_getenv("LIBRESEARCH_TEST_LIVE_AI"), "1") == 0)
		g_test_add_func("/ai/live/grok-canary", test_live_grok_canary);
	return g_test_run();
}
