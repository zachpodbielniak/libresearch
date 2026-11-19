/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-ai.c - the AI module (built with AI=1): rendering, policy, web flow */

#include "support/lrs-test-support.h"
#include "web-app.h"
#include "ai-policy.h"
#include "ai-render.h"
#include "decide-backend.h"
#include "decide-module.h"
#include "decide-relevance.h"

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

/* Deep research picks judged-relevant pages, or the top ones. */
static void
test_research_select(void)
{
	g_autoptr(GPtrArray) pool = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	g_autoptr(GPtrArray) picked = NULL;
	gboolean judged = TRUE;
	guint i;

	for (i = 0; i < 5; i++) {
		g_autofree gchar *url = g_strdup_printf("https://r%u.example/", i);

		g_ptr_array_add(pool, lrs_result_new(url, url, NULL));
	}
	/* nobody judged them: the top pages */
	picked = lrs_ai_research_select(pool, 3, 0.7, &judged);
	g_assert_false(judged);
	g_assert_cmpuint(picked->len, ==, 3);
	g_assert_true(g_ptr_array_index(picked, 0) == g_ptr_array_index(pool, 0));
	g_clear_pointer(&picked, g_ptr_array_unref);

	/* judged: only those rated relevant enough, in rank order */
	((LrsResult *)g_ptr_array_index(pool, 0))->relevance = 0.2;
	((LrsResult *)g_ptr_array_index(pool, 1))->relevance = 0.95;
	((LrsResult *)g_ptr_array_index(pool, 2))->relevance = 0.5;
	((LrsResult *)g_ptr_array_index(pool, 3))->relevance = 0.7;
	picked = lrs_ai_research_select(pool, 3, 0.7, &judged);
	g_assert_true(judged);
	g_assert_cmpuint(picked->len, ==, 2);
	g_assert_true(g_ptr_array_index(picked, 0) == g_ptr_array_index(pool, 1));
	g_assert_true(g_ptr_array_index(picked, 1) == g_ptr_array_index(pool, 3));
	g_clear_pointer(&picked, g_ptr_array_unref);

	/* judged but none good enough: fall back to the top pages */
	picked = lrs_ai_research_select(pool, 2, 0.99, &judged);
	g_assert_false(judged);
	g_assert_cmpuint(picked->len, ==, 2);
	g_clear_pointer(&picked, g_ptr_array_unref);

	/* the research prompt: page text, or the snippet when unreadable */
	{
		g_autoptr(GPtrArray) sources = two_sources();
		g_autoptr(GPtrArray) excerpts = g_ptr_array_new_with_free_func(g_free);
		g_autofree gchar *prompt = NULL;

		g_ptr_array_add(excerpts, NULL);
		g_ptr_array_add(excerpts, g_strdup("page two text"));
		prompt = lrs_ai_build_research_prompt("my query", sources, excerpts);
		g_assert_true(g_str_has_prefix(prompt, "Research question: my query\n\nSources:\n[1] One <i>\n"));
		g_assert_nonnull(strstr(prompt, "\nText of [1] (page not readable; search snippet only):\nfirst\n"));
		g_assert_nonnull(strstr(prompt, "\nText of [2]:\npage two text\n"));
		g_assert_nonnull(strstr(lrs_ai_research_system_prompt(), "\"Gaps\""));
	}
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
	g_assert_nonnull(strstr(page, ">Deep research: read the top 2 pages</button>"));
	g_assert_null(strstr(page, "hx-trigger=\"load\""));
	/* no panel over a confidential engine's results */
	lrs_engine_set_confidential(lrs_context_get_engine(f->app->context, "fake"), TRUE);
	{
		g_autofree gchar *private_page = NULL;

		g_assert_cmpuint(request(f, "GET", "/search?q=secret&engines=fake", NULL, &private_page), ==, 200);
		g_assert_null(strstr(private_page, "class=\"ai-panel\""));
	}
	lrs_engine_set_confidential(lrs_context_get_engine(f->app->context, "fake"), FALSE);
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
	g_assert_nonnull(strstr(answer, "class=\"ai-research\" hx-post=\"/x/ai/research\""));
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
/* The conversation id of a chat body ("ai-body-<id>"). */
static gchar *
body_id(
	const gchar  *body
){
	const gchar *p = strstr(body, "id=\"ai-body-");

	g_assert_nonnull(p);
	return g_strndup(p + 12, 32);
}

/* Deep research: a new conversation that reads its pages in full first. */
static void
test_research_flow(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *started = NULL;
	g_autofree gchar *research_id = NULL;
	g_autofree gchar *answer = NULL;
	g_autofree gchar *followup = NULL;
	const gchar *sent;

	(void)data;
	g_assert_cmpuint(request(f, "GET", "/search?q=gobject&engines=fake", NULL, &page), ==, 200);
	id = conversation_id(page);
	form = g_strdup_printf("c=%s", id);
	g_assert_cmpuint(request(f, "POST", "/x/ai/research", form, &started), ==, 200);
	research_id = body_id(started);
	g_assert_cmpstr(research_id, !=, id);
	answer = poll_until_done(f, research_id);

	/* every source was attempted (read_pages: 1 does not apply), each marked */
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/article"), ==, 1);
	g_assert_nonnull(strstr(answer, "Read the top pages:"));
	g_assert_nonnull(strstr(answer, "guide</a><small class=\"ai-read\">page read</small>"));
	g_assert_nonnull(strstr(answer, ">Two</a><small class=\"ai-unread\">snippet only</small>"));
	g_assert_nonnull(strstr(answer, "class=\"ai-cite\""));
	/* no second research button inside a research conversation */
	g_assert_null(strstr(answer, "class=\"ai-research\""));

	sent = lrs_test_server_last_body(f->server, "/api/chat");
	g_assert_nonnull(strstr(sent, "Research question: gobject"));
	g_assert_nonnull(strstr(sent, "Text of [1]:"));
	g_assert_nonnull(strstr(sent, "GObject is the object system of GLib."));
	g_assert_nonnull(strstr(sent, "Gaps"));
	g_assert_null(strstr(sent, "\"tools\""));

	/* follow-ups keep the research instructions */
	g_free(form);
	form = g_strdup_printf("c=%s&message=more", research_id);
	g_assert_cmpuint(request(f, "POST", "/x/ai/ask", form, NULL), ==, 200);
	followup = poll_until_done(f, research_id);
	sent = lrs_test_server_last_body(f->server, "/api/chat");
	g_assert_nonnull(strstr(sent, "Gaps"));
	g_assert_nonnull(strstr(sent, "Research question: gobject"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, 2);
}

/* research: false hides the button and refuses the action. */
static void
test_research_off(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *refused = NULL;

	(void)data;
	g_assert_cmpuint(request(f, "GET", "/search?q=gobject&engines=fake", NULL, &page), ==, 200);
	g_assert_null(strstr(page, "Deep research"));
	id = conversation_id(page);
	form = g_strdup_printf("c=%s", id);
	g_assert_cmpuint(request(f, "POST", "/x/ai/research", form, &refused), ==, 404);
	g_assert_nonnull(strstr(refused, "Deep research is turned off"));
}

static void
test_auto_summary(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *empty = NULL;

	(void)data;
	g_assert_cmpuint(request(f, "GET", "/search?q=gobject&engines=fake", NULL, &page), ==, 200);
	g_assert_nonnull(strstr(page, "hx-post=\"/x/ai/start\" hx-target=\"#ai-actions-"));
	g_assert_nonnull(strstr(page, "\" hx-swap=\"outerHTML\" hx-trigger=\"load\">"));
	g_assert_null(strstr(page, "ai-go"));
	/* deep research is offered under the summary once it is in, not before */
	g_assert_null(strstr(page, "Deep research"));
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
	g_assert_cmpuint(keys, ==, 26);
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

/* ------------------------------------------------------------------------ */
/* The decide module                                                        */
/* ------------------------------------------------------------------------ */

/* One request per page: the query and r1..rN in the state, a Noul each. */
static void
test_decide_request(void)
{
	g_autoptr(GPtrArray) sources = two_sources();
	g_autoptr(AiDecisionRequest) request = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *json = NULL;

	request = lrs_decide_relevance_request("gtk list view", "code", sources, &error);
	g_assert_no_error(error);
	json = ai_decision_request_dup_json(request);
	g_assert_nonnull(strstr(json, "Search query: gtk list view\\nCategory: code\\n\\nSearch results:\\nr1: One <i>\\n"));
	g_assert_nonnull(strstr(json, "r2: Two\\n    https://b.example/two\\n"));
	g_assert_nonnull(strstr(json, "\"r1\":{"));
	g_assert_nonnull(strstr(json, "\"r2\":{"));
	g_assert_nonnull(strstr(json, "\"type\":\"noul\""));
	g_assert_nonnull(strstr(json, "Is search result r2 relevant"));
	g_assert_null(strstr(json, "\"r3\""));
}

/* What an answer does: hide (with the reason), demote, annotate; nonsense is ignored. */
static void
test_decide_apply(void)
{
	g_autoptr(GPtrArray) all = two_sources();
	LrsResult *one = g_ptr_array_index(all, 0);
	LrsResult *two = g_ptr_array_index(all, 1);
	LrsRelevancePolicy policy = { 0.15, TRUE, TRUE, "Jev" };
	LrsRelevancePolicy plain = { 0.15, FALSE, FALSE, NULL };

	one->score = 1.0;
	g_assert_false(lrs_decide_relevance_apply(all, one, 0.5, &policy));
	g_assert_cmpfloat_with_epsilon(one->score, 0.625, 1e-9);
	g_assert_cmpstr(lrs_result_get_extra(one, "relevance"), ==, "0.50");
	/* the probability is kept on the result for deep research */
	g_assert_cmpfloat_with_epsilon(one->relevance, 0.5, 1e-9);
	g_assert_false(lrs_decide_relevance_apply(all, one, 7.0, &policy));
	g_assert_false(lrs_decide_relevance_apply(all, one, -1.0, &policy));
	g_assert_cmpfloat_with_epsilon(one->score, 0.625, 1e-9);
	g_assert_false(lrs_decide_relevance_apply(all, one, 0.9, &plain));
	g_assert_cmpfloat_with_epsilon(one->score, 0.625, 1e-9);
	g_assert_null(one->hidden_by);
	/* hidden, not removed: the search discloses it with its score */
	g_assert_true(lrs_decide_relevance_apply(all, two, 0.05, &policy));
	g_assert_cmpuint(all->len, ==, 2);
	g_assert_cmpstr(two->hidden_by, ==, "Jev");
	g_assert_cmpstr(lrs_result_get_extra(two, "relevance"), ==, "0.05");
	/* without annotate the reason is still recorded on a hidden result */
	g_assert_true(lrs_decide_relevance_apply(all, two, 0.01, &plain));
	g_assert_cmpstr(two->hidden_by, ==, "decide");
	g_assert_cmpstr(lrs_result_get_extra(two, "relevance"), ==, "0.01");
}

/* Backend names, auto selection and the API key requirement. */
static void
test_decide_backend(void)
{
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *label = NULL;
	GObject *decider;

	g_unsetenv("TYPESAFE_API_KEY");
	g_unsetenv("LAYA_BASE_URL");
	g_assert_cmpstr(lrs_decide_backend_resolve("auto"), ==, "ollama");
	g_assert_cmpstr(lrs_decide_backend_resolve("jev"), ==, "typesafe");
	g_assert_null(lrs_decide_backend_resolve("oracle"));
	g_setenv("LAYA_BASE_URL", "http://127.0.0.1:9", TRUE);
	g_assert_cmpstr(lrs_decide_backend_resolve(""), ==, "laya");
	g_setenv("TYPESAFE_API_KEY", "k", TRUE);
	g_assert_cmpstr(lrs_decide_backend_resolve(NULL), ==, "typesafe");
	g_unsetenv("TYPESAFE_API_KEY");
	g_unsetenv("LAYA_BASE_URL");

	/* TypeSafe refuses to start without a key */
	g_assert_null(lrs_decide_backend_new("jev", "", "", "", 1000, config, NULL, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
	g_assert_nonnull(strstr(error->message, "TYPESAFE_API_KEY"));
	g_clear_error(&error);

	decider = lrs_decide_backend_new("jev", "", "", "secret", 1000, config, &label, &error);
	g_assert_no_error(error);
	g_assert_true(AI_IS_DECIDER(decider));
	g_assert_cmpstr(label, ==, "typesafe / jev-latest");
	g_object_unref(decider);
	g_clear_pointer(&label, g_free);

	decider = lrs_decide_backend_new("ollama", "", "", "", 1000, config, &label, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(label, ==, "ollama / tev1");
	g_object_unref(decider);
	g_clear_pointer(&label, g_free);

	decider = lrs_decide_backend_new("laya", "english", "", "", 1000, config, &label, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(label, ==, "laya / english");
	g_object_unref(decider);
	g_clear_pointer(&label, g_free);

	g_assert_null(lrs_decide_backend_new("oracle", "", "", "", 1000, config, NULL, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
}

/* A decision answer for the fixture's two results: r1 relevant, r2 junk. */
static const gchar *decision_answer =
	"{\"model\":\"tev1\",\"answers\":{\"r1\":{\"type\":\"noul\",\"noul\":0.93},"
	"\"r2\":{\"type\":\"noul\",\"noul\":0.04}}}";

static void
decide_setup(
	Fixture        *f,
	gconstpointer   data
){
	const gchar *module_yaml = data;
	g_autofree gchar *results = NULL;
	g_autofree gchar *ai_yaml = NULL;
	g_autofree gchar *ai_path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *ext_dir = g_build_filename(g_get_user_data_dir(), "decide-modules", NULL);
	g_autofree gchar *target = g_build_filename(LRS_TEST_BUILDDIR, "modules", "decide.so", NULL);
	g_autofree gchar *link = g_build_filename(ext_dir, "decide.so", NULL);
	g_autofree gchar *key_dir = g_build_filename(g_get_home_dir(), ".config", "libresearch", NULL);
	g_autofree gchar *key_path = g_build_filename(key_dir, "typesafe.key", NULL);
	g_auto(GStrv) parts = NULL;
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	f->server = lrs_test_server_new();
	results = g_strdup_printf("{\"results\":[{\"url\":\"%s/article\",\"title\":\"GObject guide\",\"snippet\":\"s1\"},"
	                          "{\"url\":\"https://two.example/\",\"title\":\"Two\"}]}",
	                          lrs_test_server_base(f->server));
	lrs_test_server_add(f->server, "/fake", 200, "application/json", results);
	lrs_test_server_add(f->server, "/v1/systemone", 200, "application/json", decision_answer);
	lrs_test_server_add(f->server, "/broken/v1/systemone", 500, "application/json", "{\"detail\":\"down\"}");
	/* TypeSafe's answer when the account has no credits left */
	lrs_test_server_add(f->server, "/nocredit/v1/systemone", 402, "application/json",
	                    "{\"detail\":{\"error_type\":\"billing_error\",\"message\":"
	                    "\"Your organization has no available TypeSafe API credits.\"}}");

	/* ai-glib: Ollama at the fixture server; a TypeSafe key in ~/.config */
	ai_yaml = g_strdup_printf("providers:\n  ollama:\n    base_url: \"%s\"\n", lrs_test_server_base(f->server));
	ai_path = write_config("ai-glib-decide.yaml", ai_yaml);
	g_assert_cmpint(g_mkdir_with_parents(key_dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(key_path, "test-key\n", -1, NULL));
	g_assert_cmpint(g_mkdir_with_parents(ext_dir, 0700), ==, 0);
	g_assert_true(symlink(target, link) == 0 || errno == EEXIST);

	/* @BASE@ and @AICONFIG@ in the module YAML */
	parts = g_strsplit(module_yaml, "@BASE@", -1);
	{
		g_autofree gchar *with_base = g_strjoinv(lrs_test_server_base(f->server), parts);
		g_auto(GStrv) more = g_strsplit(with_base, "@AICONFIG@", -1);
		g_autofree gchar *module_text = g_strjoinv(ai_path, more);

		yaml = g_strdup_printf(
			"search:\n  autocomplete: none\n  infoboxes: false\n"
			"plugins:\n  dirs: [\"%s\"]\n"
			"engines:\n  fake:\n    categories: [web]\n    format: json\n    url: \"%s/fake?q={query}\"\n"
			"    results: results\n    fields: { url: url, title: title, snippet: snippet }\n"
			"modules:\n  decide:\n    enabled: true\n%s",
			ext_dir, lrs_test_server_base(f->server), module_text);
	}
	path = write_config("decide-test.yaml", yaml);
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

/* The JSON API's results for a search through the module. */
static gchar *
search_json(
	Fixture      *f,
	const gchar  *q
){
	g_autofree gchar *path = g_strdup_printf("/api/v1/search?q=%s&engines=fake", q);
	gchar *body = NULL;

	g_assert_cmpuint(request(f, "GET", path, NULL, &body), ==, 200);
	return body;
}

/* The "results" array of a search document (it comes before "hidden"). */
static gchar *
results_part(
	const gchar  *body
){
	const gchar *end = strstr(body, "\"hidden\" :");

	g_assert_nonnull(end);
	return g_strndup(body, (gsize)(end - body));
}

/* The "hidden" array of a search document (it comes before "infoboxes"). */
static gchar *
hidden_part(
	const gchar  *body
){
	const gchar *start = strstr(body, "\"hidden\" :");
	const gchar *end = start != NULL ? strstr(start, "\"infoboxes\" :") : NULL;

	g_assert_nonnull(end);
	return g_strndup(start, (gsize)(end - start));
}

/* Ollama: the junk result is hidden (disclosed), the answer cached, the probability shown. */
static void
test_decide_ollama(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *first = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *hidden = NULL;
	g_autofree gchar *again_shown = NULL;
	g_autofree gchar *html = NULL;
	const gchar *sent;

	(void)data;
	first = search_json(f, "gobject");
	shown = results_part(first);
	hidden = hidden_part(first);
	g_assert_nonnull(strstr(shown, "/article\""));
	g_assert_null(strstr(shown, "two.example"));
	g_assert_nonnull(strstr(shown, "\"relevance\" : \"0.93\""));
	/* disclosed: in "hidden", marked with the model's name and the score */
	g_assert_nonnull(strstr(hidden, "two.example"));
	g_assert_nonnull(strstr(hidden, "\"hidden_by\" : \"Tev1\""));
	g_assert_nonnull(strstr(hidden, "\"relevance\" : \"0.04\""));
	g_assert_null(strstr(hidden, "/article\""));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/v1/systemone"), ==, 1);
	sent = lrs_test_server_last_body(f->server, "/v1/systemone");
	g_assert_nonnull(strstr(sent, "\"model\":\"tev1\""));
	g_assert_nonnull(strstr(sent, "Search query: gobject"));
	g_assert_nonnull(strstr(sent, "\"r1\""));
	g_assert_nonnull(strstr(sent, "\"r2\""));

	/* the same search again: answered from the cache */
	again = search_json(f, "gobject");
	again_shown = results_part(again);
	g_assert_null(strstr(again_shown, "two.example"));
	g_assert_nonnull(strstr(again, "\"hidden_by\" : \"Tev1\""));
	/* the page: a count in the meta line and the toggle holding the card */
	g_assert_cmpuint(request(f, "GET", "/search?q=gobject&engines=fake", NULL, &html), ==, 200);
	g_assert_nonnull(strstr(html, "<span class=\"hidden-count\">1 hidden by Tev1</span>"));
	g_assert_nonnull(strstr(html, "<details class=\"hidden-results\"><summary>Show the 1 hidden by Tev1</summary>"));
	g_assert_nonnull(strstr(strstr(html, "<details class=\"hidden-results\">"), "two.example"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/v1/systemone"), ==, 1);
	/* another query is a new decision */
	other = search_json(f, "glib");
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/v1/systemone"), ==, 2);

	/* a confidential engine's results (a token's data) are never sent to
	 * the model: nothing is judged, nothing hidden */
	lrs_engine_set_confidential(lrs_context_get_engine(f->app->context, "fake"), TRUE);
	{
		g_autofree gchar *body = search_json(f, "private");
		g_autofree gchar *part = results_part(body);

		g_assert_cmpuint(lrs_test_server_hits(f->server, "/v1/systemone"), ==, 2);
		g_assert_nonnull(strstr(part, "two.example"));
		g_assert_null(strstr(body, "\"hidden_by\""));
	}
}

/* TypeSafe Jev: the key from api_key_file (~ expanded), jev-latest. */
static void
test_decide_jev(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;
	g_autofree gchar *shown = NULL;
	const gchar *sent;

	(void)data;
	body = search_json(f, "gobject");
	shown = results_part(body);
	g_assert_null(strstr(shown, "two.example"));
	g_assert_nonnull(strstr(body, "\"hidden_by\" : \"Jev\""));
	sent = lrs_test_server_last_body(f->server, "/v1/systemone");
	g_assert_nonnull(sent);
	g_assert_nonnull(strstr(sent, "\"model\":\"jev-latest\""));
}

/* A failing decision never fails the search: results go out unfiltered. */
static void
test_decide_fail_open(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;

	(void)data;
	body = search_json(f, "gobject");
	g_assert_nonnull(strstr(body, "two.example"));
	g_assert_nonnull(strstr(body, "/article\""));
	g_assert_null(strstr(body, "hidden_by"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/broken/v1/systemone"), ==, 1);
	/* and says so: the provider's message, one line */
	g_assert_nonnull(strstr(body, "\"warnings\" : [\n    \"relevance filter off: "));
	g_assert_nonnull(strstr(body, " failed: "));
	g_assert_nonnull(strstr(body, "; results are not filtered\"\n  ]"));
}

/* Out of TypeSafe credits (HTTP 402): unfiltered, with a warning that says so. */
static void
test_decide_out_of_credits(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;

	(void)data;
	body = search_json(f, "gobject");
	g_assert_nonnull(strstr(body, "two.example"));
	g_assert_null(strstr(body, "hidden_by"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/nocredit/v1/systemone"), ==, 1);
	g_assert_nonnull(strstr(body, "is out of credits (HTTP 402); add credits with the provider; "
	                              "results are not filtered"));
}

/* The warning's wording for each kind of failure. */
static void
test_decide_failure_warning(void)
{
	static const struct { gint code; const gchar *message; const gchar *expected; } cases[] = {
		{ AI_ERROR_NETWORK_ERROR, "Request failed (HTTP 402): no credits",
		  "relevance filter off: typesafe / jev-latest is out of credits (HTTP 402); add credits with the "
		  "provider; results are not filtered" },
		{ AI_ERROR_INSUFFICIENT_QUOTA, "quota",
		  "relevance filter off: typesafe / jev-latest is out of credits (HTTP 402); add credits with the "
		  "provider; results are not filtered" },
		{ AI_ERROR_INVALID_API_KEY, "Authentication failed (HTTP 401)",
		  "relevance filter off: typesafe / jev-latest rejected the API key; results are not filtered" },
		{ AI_ERROR_RATE_LIMITED, "Rate limited (HTTP 429)",
		  "relevance filter off: typesafe / jev-latest is rate limiting us; results are not filtered" },
		{ AI_ERROR_TIMEOUT, "timed out after 4000 ms",
		  "relevance filter off: typesafe / jev-latest timed out; results are not filtered" },
		{ AI_ERROR_SERVER_ERROR, "Server error (HTTP 500):\ndown",
		  "relevance filter off: typesafe / jev-latest failed: Server error (HTTP 500): down; "
		  "results are not filtered" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GError) error = g_error_new_literal(AI_ERROR, cases[i].code, cases[i].message);
		g_autofree gchar *warning = lrs_decide_failure_warning("typesafe / jev-latest", error);

		g_assert_cmpstr(warning, ==, cases[i].expected);
	}
}

/* Configuration errors keep the module inactive, with a named reason. */
static void
test_decide_refusals(void)
{
	static const struct { const gchar *yaml; const gchar *message; } cases[] = {
		{ "modules:\n  decide:\n    enabled: true\n    colour: 1\n", "unknown key 'colour'" },
		{ "modules:\n  decide:\n    enabled: true\n    backend: oracle\n", "unknown backend 'oracle'" },
		{ "modules:\n  decide:\n    enabled: true\n    drop_below: 2\n", "drop_below" },
		{ "modules:\n  decide:\n    enabled: true\n    categories: [books]\n", "unknown category 'books'" },
		{ "modules:\n  decide:\n    enabled: true\n    categories: web\n", "must be a list" },
		{ "modules:\n  decide:\n    enabled: true\n    backend: jev\n", "TYPESAFE_API_KEY" },
		{ "modules:\n  decide:\n    enabled: true\n    backend: jev\n    api_key_file: /nonexistent/key\n",
		  "api_key_file" },
		{ "server:\n  public: true\nmodules:\n  decide:\n    enabled: true\n", "allow_public" },
	};
	g_autofree gchar *path = g_build_filename(LRS_TEST_BUILDDIR, "modules", "decide.so", NULL);
	guint i;

	g_unsetenv("TYPESAFE_API_KEY");
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LrsConfig) config = lrs_test_config(cases[i].yaml);
		g_autoptr(LrsContext) context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_MODULES, NULL);
		LrsModuleManager *manager = lrs_context_get_modules(context);
		const gchar * const *errors;
		gboolean found = FALSE;
		guint j;

		g_assert_true(lrs_module_manager_load_file(manager, path, NULL));
		lrs_module_manager_activate_all(manager, config, context);
		g_assert_false(lrs_module_is_active(lrs_module_manager_find(manager, "decide")));
		errors = lrs_module_manager_get_errors(manager);
		for (j = 0; errors != NULL && errors[j] != NULL; j++)
			found = found || strstr(errors[j], cases[i].message) != NULL;
		if (!found)
			g_test_message("case %u: no error mentions '%s'", i, cases[i].message);
		g_assert_true(found);
	}
}

/*
 * Both examples in data/default-config.yaml's commented decide block work
 * as written: uncommented it is the Ollama example; swapping the paired
 * "# backend: jev" lines gives the Jev example.
 */
static gboolean
decide_block_activates(
	gboolean  jev
){
	g_autofree gchar *path = g_build_filename(LRS_TEST_SRCDIR, "..", "data", "default-config.yaml", NULL);
	g_autofree gchar *module = g_build_filename(LRS_TEST_BUILDDIR, "modules", "decide.so", NULL);
	g_autofree gchar *key_dir = g_build_filename(g_get_home_dir(), ".config", "libresearch", NULL);
	g_autofree gchar *key_path = g_build_filename(key_dir, "typesafe.key", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GString) yaml = g_string_new("modules:\n");
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(LrsContext) context = NULL;
	g_auto(GStrv) lines = NULL;
	gboolean inside = FALSE;
	guint keys = 0;
	guint i;

	g_assert_cmpint(g_mkdir_with_parents(key_dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(key_path, "test-key\n", -1, NULL));
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		const gchar *line = lines[i];

		if (g_strcmp0(line, "#   decide:") == 0) {
			inside = TRUE;
			g_string_append(yaml, "  decide:\n");
			continue;
		}
		if (!inside)
			continue;
		if (!g_str_has_prefix(line, "#     "))
			break;
		line += 2;
		/* the Jev example: swap each paired line */
		if (jev && (g_str_has_prefix(line, "    backend: ") || g_str_has_prefix(line, "    model: ") ||
		            g_str_has_prefix(line, "    api_key_file: ")))
			continue;
		if (jev && g_str_has_prefix(line, "    # backend: jev"))
			line = "    backend: jev";
		else if (jev && g_str_has_prefix(line, "    # model: jev-latest"))
			line = "    model: jev-latest";
		else if (jev && g_str_has_prefix(line, "    # api_key_file: ~/"))
			line = "    api_key_file: ~/.config/libresearch/typesafe.key";
		if (strstr(line, ": ") != NULL && !g_str_has_prefix(line, "    #"))
			keys++;
		g_string_append_printf(yaml, "%s\n", line);
	}
	g_assert_cmpuint(keys, ==, 16);
	g_unsetenv("TYPESAFE_API_KEY");
	config = lrs_test_config(yaml->str);
	context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_MODULES, NULL);
	g_assert_true(lrs_module_manager_load_file(lrs_context_get_modules(context), module, NULL));
	lrs_module_manager_activate_all(lrs_context_get_modules(context), config, context);
	return lrs_module_is_active(lrs_module_manager_find(lrs_context_get_modules(context), "decide"));
}

static void
test_decide_default_config(void)
{
	g_assert_true(decide_block_activates(FALSE));
	g_assert_true(decide_block_activates(TRUE));
}

/* Live (opt-in): TypeSafe Jev judges an obvious mismatch. */
static void
on_live_decision(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

static void
test_live_jev(void)
{
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(GPtrArray) results = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	g_autoptr(GObject) decider = NULL;
	g_autoptr(AiDecisionRequest) request = NULL;
	g_autoptr(AiDecisionResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	gdouble emacs;
	gdouble video;

	g_ptr_array_add(results, lrs_result_new("https://www.gnu.org/software/emacs/", "GNU Emacs - GNU Project",
	                                        "An extensible, customizable, free/libre text editor"));
	g_ptr_array_add(results, lrs_result_new("https://www.clipfly.ai/", "Clipfly - AI Creative Platform",
	                                        "Generate videos, images and music with AI"));
	decider = lrs_decide_backend_new("jev", "", "", "", 20000, config, NULL, &error);
	g_assert_no_error(error);
	request = lrs_decide_relevance_request("what is emacs", "web", results, &error);
	g_assert_no_error(error);
	ai_decider_decide_async(AI_DECIDER(decider), request, NULL, on_live_decision, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	response = ai_decider_decide_finish(AI_DECIDER(decider), result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	emacs = ai_decision_response_get_probability(response, "r1", NULL);
	video = ai_decision_response_get_probability(response, "r2", NULL);
	g_test_message("jev: emacs %.3f, clipfly %.3f, %.0f ms", emacs, video,
	               ai_decision_response_get_elapsed_ms(response));
	g_assert_cmpfloat(emacs, >, 0.7);
	g_assert_cmpfloat(video, <, 0.3);
}

/*
 * ai.so and decide.so in one process: they share the one copy of ai-glib
 * (libresearch-ai-glib.so). Each linking its own copy registered ai-glib's
 * GObject types twice, and activating the second module deadlocked.
 */
static void
test_both_modules(void)
{
	g_autofree gchar *ai = g_build_filename(LRS_TEST_BUILDDIR, "modules", "ai.so", NULL);
	g_autofree gchar *decide = g_build_filename(LRS_TEST_BUILDDIR, "modules", "decide.so", NULL);
	g_autoptr(LrsConfig) config = lrs_test_config(
		"modules:\n  ai:\n    enabled: true\n    provider: ollama\n"
		"  decide:\n    enabled: true\n    backend: ollama\n");
	g_autoptr(LrsContext) context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_MODULES, NULL);
	LrsModuleManager *manager = lrs_context_get_modules(context);

	g_assert_true(lrs_module_manager_load_file(manager, ai, NULL));
	g_assert_true(lrs_module_manager_load_file(manager, decide, NULL));
	g_assert_cmpuint(lrs_module_manager_activate_all(manager, config, context), ==, 2);
	g_assert_true(lrs_module_is_active(lrs_module_manager_find(manager, "ai")));
	g_assert_true(lrs_module_is_active(lrs_module_manager_find(manager, "decide")));
}

/* ------------------------------------------------------------------------ */
/* LQL functions                                                            */
/* ------------------------------------------------------------------------ */

static gchar *
query_json(
	Fixture      *f,
	const gchar  *lql,
	guint         expect
){
	g_autofree gchar *escaped = g_uri_escape_string(lql, NULL, FALSE);
	g_autofree gchar *path = g_strdup_printf("/api/v1/query?q=%s", escaped);
	gchar *body = NULL;
	guint status = request(f, "GET", path, NULL, &body);

	if (status != expect)
		g_error("%s: HTTP %u, expected %u: %s", lql, status, expect, body);
	return body;
}

/* decide_*: one decision request for every row, the row cap, the
 * confidential refusal, argument checks. */
static void
test_decide_lql(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;
	g_autofree gchar *capped = NULL;
	g_autofree gchar *unknown = NULL;
	g_autofree gchar *labels = NULL;
	g_autofree gchar *secret = NULL;
	const gchar *sent;

	(void)data;
	body = query_json(f, "search \"gobject\", engines: [\"fake\"] | fields url, rel = decide_relevance() "
	                     "| sort rel DESC", 200);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/v1/systemone"), ==, 1);
	g_assert_nonnull(strstr(body, "\"rel\" : 0.93"));
	g_assert_nonnull(strstr(body, "\"rel\" : 0.04"));
	sent = lrs_test_server_last_body(f->server, "/v1/systemone");
	/* the search's text is the topic; every row is an item */
	g_assert_nonnull(strstr(sent, "Search query: gobject"));
	g_assert_nonnull(strstr(sent, "\"r1\""));
	g_assert_nonnull(strstr(sent, "\"r2\""));
	g_assert_nonnull(strstr(sent, "two.example"));

	/* the row cap: lql.max_model_rows is 2 in this fixture */
	capped = query_json(f, "data [{a: 1}, {a: 2}, {a: 3}] | fields p = decide_ask(\"is it one?\")", 422);
	g_assert_nonnull(strstr(capped, "invalid_query"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/v1/systemone"), ==, 1);

	/* the TypeSafe aliases exist only with that backend */
	unknown = query_json(f, "data [{a: 1}] | fields p = jev_ask(\"x?\")", 400);
	g_assert_nonnull(strstr(unknown, "jev_ask"));
	labels = query_json(f, "data [{a: 1}] | fields c = decide_classify([\"only\"])", 400);
	g_assert_nonnull(strstr(labels, "at least two"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/v1/systemone"), ==, 1);

	/* confidential results are never sent */
	lrs_engine_set_confidential(lrs_context_get_engine(f->app->context, "fake"), TRUE);
	secret = query_json(f, "search \"private\", engines: [\"fake\"] | fields rel = decide_relevance()", 400);
	g_assert_nonnull(strstr(secret, "confidential"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/v1/systemone"), ==, 1);
}

/* With the TypeSafe backend the jev_* names answer too. */
static void
test_decide_lql_jev(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;

	(void)data;
	body = query_json(f, "search \"gobject\", engines: [\"fake\"] | fields url, rel = jev_relevance(\"gobject\")", 200);
	g_assert_nonnull(strstr(body, "\"rel\" : 0.93"));
	g_assert_nonnull(strstr(lrs_test_server_last_body(f->server, "/v1/systemone"), "jev-latest"));
}

/* ai_*: one chat request for every row, answered as a JSON array; a
 * wrong-length answer and a non-array answer fail the query. */
static void
test_ai_lql(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;
	g_autofree gchar *wrong = NULL;
	g_autofree gchar *prose = NULL;
	g_autofree gchar *secret = NULL;
	guint before;
	const gchar *sent;

	(void)data;
	lrs_test_server_add(f->server, "/api/chat", 200, "application/json",
		"{\"model\":\"test-model\",\"message\":{\"role\":\"assistant\",\"content\":"
		"\"Sure: [\\\"About GObject.\\\", \\\"About two.\\\"]\"},\"done\":true}");
	before = lrs_test_server_hits(f->server, "/api/chat");
	body = query_json(f, "search \"gobject\", engines: [\"fake\"] | fields url, s = ai_summarize()", 200);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, before + 1);
	g_assert_nonnull(strstr(body, "\"s\" : \"About GObject.\""));
	g_assert_nonnull(strstr(body, "\"s\" : \"About two.\""));
	sent = lrs_test_server_last_body(f->server, "/api/chat");
	g_assert_nonnull(strstr(sent, "Items (2)"));
	g_assert_nonnull(strstr(sent, "two.example"));
	g_assert_nonnull(strstr(sent, "JSON array"));

	/* ai_ask with an explicit text: the text is the item */
	{
		g_autofree gchar *asked = query_json(f, "data [{t: \"red apple\"}, {t: \"blue sky\"}] "
		                                        "| fields a = ai_ask(\"what colour?\", t)", 200);

		g_assert_nonnull(strstr(lrs_test_server_last_body(f->server, "/api/chat"), "Question: what colour?"));
		g_assert_nonnull(strstr(lrs_test_server_last_body(f->server, "/api/chat"), "red apple"));
		g_assert_nonnull(strstr(asked, "\"a\" : \"About GObject.\""));
	}

	/* one row, two answers: an error, not misaligned values */
	wrong = query_json(f, "search \"gobject\", engines: [\"fake\"] | limit 1 | fields s = ai_summarize()", 400);
	g_assert_nonnull(strstr(wrong, "answered 2 items for 1 rows"));
	lrs_test_server_add(f->server, "/api/chat", 200, "application/json",
		"{\"model\":\"test-model\",\"message\":{\"role\":\"assistant\",\"content\":\"I cannot.\"},\"done\":true}");
	prose = query_json(f, "data [{a: 1}] | fields s = ai_summarize()", 400);
	g_assert_nonnull(strstr(prose, "JSON array"));

	/* confidential results are never sent */
	before = lrs_test_server_hits(f->server, "/api/chat");
	lrs_engine_set_confidential(lrs_context_get_engine(f->app->context, "fake"), TRUE);
	secret = query_json(f, "search \"private\", engines: [\"fake\"] | fields s = ai_summarize()", 400);
	g_assert_nonnull(strstr(secret, "confidential"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, before);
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
	g_test_add_func("/ai/research-select", test_research_select);
	g_test_add_func("/ai/policy", test_policy);
	g_test_add_func("/ai/refusals", test_refusals);
	g_test_add_func("/ai/default-config", test_default_config_block);
	g_test_add("/ai/web-flow", Fixture, NULL, fixture_setup, test_web_flow, fixture_teardown);
	g_test_add("/ai/auto-summary", Fixture, "    auto_summary: true\n", fixture_setup, test_auto_summary,
	           fixture_teardown);
	g_test_add("/ai/research", Fixture, NULL, fixture_setup, test_research_flow, fixture_teardown);
	g_test_add("/ai/research-off", Fixture, "    research: false\n", fixture_setup, test_research_off,
	           fixture_teardown);
	g_test_add_func("/ai/both-modules", test_both_modules);
	g_test_add("/ai/lql", Fixture, NULL, fixture_setup, test_ai_lql, fixture_teardown);
	g_test_add("/decide/lql", Fixture,
	           "    backend: ollama\n    ai_config: \"@AICONFIG@\"\n    relevance: false\n"
	           "lql:\n  max_model_rows: 2\n",
	           decide_setup, test_decide_lql, fixture_teardown);
	g_test_add("/decide/lql-jev", Fixture,
	           "    backend: jev\n    base_url: \"@BASE@\"\n    api_key_file: ~/.config/libresearch/typesafe.key\n"
	           "    relevance: false\n",
	           decide_setup, test_decide_lql_jev, fixture_teardown);
	g_test_add_func("/decide/request", test_decide_request);
	g_test_add_func("/decide/apply", test_decide_apply);
	g_test_add_func("/decide/backend", test_decide_backend);
	g_test_add_func("/decide/refusals", test_decide_refusals);
	g_test_add_func("/decide/default-config", test_decide_default_config);
	g_test_add("/decide/ollama", Fixture,
	           "    backend: ollama\n    ai_config: \"@AICONFIG@\"\n    annotate: true\n",
	           decide_setup, test_decide_ollama, fixture_teardown);
	g_test_add("/decide/jev", Fixture,
	           "    backend: jev\n    base_url: \"@BASE@\"\n    api_key_file: ~/.config/libresearch/typesafe.key\n",
	           decide_setup, test_decide_jev, fixture_teardown);
	g_test_add("/decide/fail-open", Fixture,
	           "    backend: ollama\n    base_url: \"@BASE@/broken\"\n",
	           decide_setup, test_decide_fail_open, fixture_teardown);
	g_test_add("/decide/out-of-credits", Fixture,
	           "    backend: jev\n    base_url: \"@BASE@/nocredit\"\n    api_key_file: ~/.config/libresearch/typesafe.key\n",
	           decide_setup, test_decide_out_of_credits, fixture_teardown);
	g_test_add_func("/decide/failure-warning", test_decide_failure_warning);
	if (g_strcmp0(g_getenv("LIBRESEARCH_TEST_LIVE_AI"), "1") == 0) {
		g_test_add_func("/ai/live/grok-canary", test_live_grok_canary);
		g_test_add_func("/decide/live/jev", test_live_jev);
	}
	return g_test_run();
}
