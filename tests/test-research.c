/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-research.c - research mode (built with AI=1): run pieces, LQL, API, web, feeds */

#include "support/lrs-test-support.h"
#include "web-app.h"
#include "research-run.h"
#include "research-render.h"
#include "ai-setup.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

/*
 * The flow tests load the real research.so (and ai.so for the handoff)
 * into a real libresearchd app, with a fake engine, a fixture article and
 * ai-glib's Ollama client pointed at a fixture /api/chat, so a run goes
 * search -> read -> plan -> write -> check without leaving the machine.
 *
 * The canned model answer serves both of a deep run's model calls: it
 * starts with a JSON array (the follow-up searches the planner reads) and
 * goes on with an answer citing [1], [2] and a source that does not
 * exist, [9], which the citation check must remove.
 */

/* ------------------------------------------------------------------------ */
/* The pieces                                                               */
/* ------------------------------------------------------------------------ */

/* Tidying: the model's narration and a repeated sources list go, the
 * answer stays; nothing is removed that would leave the answer empty. */
static void
test_tidy(void)
{
	static const struct {
		const gchar *in;
		gboolean     drop_sources;
		const gchar *out;
	} cases[] = {
		/* the screenshot case: narration first, a "Sources:" line last */
		{ "I'll check the GObject implementation so the rules match the code.\n\n"
		  "- A toggle ref is one strong ref [1][3].\n- Drop it with remove [5].\n\n"
		  "Sources: [1] https://a.example/x [3] https://b.example/y [5] https://c.example/z\n",
		  TRUE, "- A toggle ref is one strong ref [1][3].\n- Drop it with remove [5]." },
		/* two narration paragraphs, a heading and a list of sources */
		{ "Let me look at the pages.\n\nOkay, I have what I need.\n\nThe answer [1].\n\n"
		  "## Sources\n\n1. Title - https://a.example/\n2. Other - https://b.example/\n",
		  TRUE, "The answer [1]." },
		/* kept with drop_sources FALSE */
		{ "Sure, here it is.\n\nThe answer [1].\n\n**Sources:**\n- https://a.example/\n", FALSE,
		  "The answer [1].\n\n**Sources:**\n- https://a.example/" },
		/* a "Sources" heading followed by prose is a section, not a list */
		{ "The answer [1].\n\n## Sources disagree\n\nPage one says yes [1], two says no [2].", TRUE,
		  "The answer [1].\n\n## Sources disagree\n\nPage one says yes [1], two says no [2]." },
		/* an opener that cites something is the answer */
		{ "I'm told by the docs that it works [1].\n\nMore [2].", TRUE,
		  "I'm told by the docs that it works [1].\n\nMore [2]." },
		/* a lone paragraph is never removed */
		{ "I'll check the docs.", TRUE, "I'll check the docs." },
		/* a sources list with no cited answer before it stays */
		{ "Sources:\n- https://a.example/\n", TRUE, "Sources:\n- https://a.example/" },
		{ NULL, TRUE, "" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *tidy = lrs_ai_tidy_answer(cases[i].in, cases[i].drop_sources);

		g_assert_cmpstr(tidy, ==, cases[i].out);
	}
}

/* Citations: groups split, out-of-range numbers dropped and counted. */
static void
test_citations(void)
{
	static const struct
	{
		const gchar  *answer;
		guint         n;
		const gchar  *checked;
		guint         dropped;
		const gchar  *cited;   /* '1' per cited source */
	} cases[] = {
		{ "A [1] and B [2].", 2, "A [1] and B [2].", 0, "11" },
		{ "A [1, 3].", 3, "A [1][3].", 0, "101" },
		{ "A [2,2, 1]", 2, "A [2][1]", 0, "11" },
		{ "Made up [9] here.", 2, "Made up  here.", 1, "00" },
		{ "Mixed [1, 7, 0]", 2, "Mixed [1]", 2, "10" },
		{ "Not a citation: [sic] [a link](https://x.example) [ ] []", 2,
		  "Not a citation: [sic] [a link](https://x.example) [ ] []", 0, "00" },
		{ "Huge [12345678]", 2, "Huge ", 1, "00" },
		{ "", 0, "", 0, "" },
	};
	guint i;
	guint j;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gboolean *cited = g_new0(gboolean, MAX(cases[i].n, 1));
		guint dropped = 99;
		g_autofree gchar *checked = lrs_research_check_citations(cases[i].answer, cases[i].n, cited, &dropped);

		g_assert_cmpstr(checked, ==, cases[i].checked);
		g_assert_cmpuint(dropped, ==, cases[i].dropped);
		for (j = 0; j < cases[i].n; j++)
			g_assert_cmpint(cited[j], ==, cases[i].cited[j] == '1');
	}
}

/* Follow-up searches: a JSON array, or lines; cleaned and bounded. */
static void
test_parse_queries(void)
{
	g_autoptr(GPtrArray) json = lrs_research_parse_queries("Sure: [\"a b\", \"c\", \"a b\", \"\", 3] trailing", 5);
	g_autoptr(GPtrArray) lines = lrs_research_parse_queries("1. first one\n- \"second\"\n\n* third\n", 2);
	g_autofree gchar *long_query = g_strnfill(300, 'x');
	g_autofree gchar *with_long = g_strdup_printf("[\"%s\", \"ok\"]", long_query);
	g_autoptr(GPtrArray) bounded = lrs_research_parse_queries(with_long, 5);
	g_autoptr(GPtrArray) none = lrs_research_parse_queries(NULL, 3);

	g_assert_cmpuint(json->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(json, 0), ==, "a b");
	g_assert_cmpstr(g_ptr_array_index(json, 1), ==, "c");
	g_assert_cmpuint(lines->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(lines, 0), ==, "first one");
	g_assert_cmpstr(g_ptr_array_index(lines, 1), ==, "second");
	g_assert_cmpuint(bounded->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(bounded, 0), ==, "ok");
	g_assert_cmpuint(none->len, ==, 0);
}

/* Sources: no URL twice, at most max_per_domain per host, relevance first. */
static void
test_pick_sources(void)
{
	static const gchar * const urls[] = {
		"https://a.example/1", "https://a.example/2", "https://a.example/3", "https://b.example/1",
		"https://a.example/1", "ftp://c.example/x", "https://c.example/1",
	};
	g_autoptr(GPtrArray) pool = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	g_autoptr(GHashTable) taken = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GHashTable) per_host = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GPtrArray) first = NULL;
	g_autoptr(GPtrArray) second = NULL;
	g_autoptr(GPtrArray) judged = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(urls); i++)
		g_ptr_array_add(pool, lrs_result_new(urls[i], urls[i], NULL));

	/* two per host, no duplicate, http(s) only */
	first = lrs_research_pick_sources(pool, NULL, taken, per_host, 10, 2, 0.7);
	g_assert_cmpuint(first->len, ==, 4);
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(first, 0))->url, ==, "https://a.example/1");
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(first, 1))->url, ==, "https://a.example/2");
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(first, 2))->url, ==, "https://b.example/1");
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(first, 3))->url, ==, "https://c.example/1");

	/* a later round sees what is taken */
	second = lrs_research_pick_sources(pool, NULL, taken, per_host, 10, 2, 0.7);
	g_assert_cmpuint(second->len, ==, 0);

	/* judged results: the relevant ones first, in rank order */
	g_hash_table_remove_all(taken);
	g_hash_table_remove_all(per_host);
	((LrsResult *)g_ptr_array_index(pool, 3))->relevance = 0.9;
	((LrsResult *)g_ptr_array_index(pool, 6))->relevance = 0.8;
	((LrsResult *)g_ptr_array_index(pool, 0))->relevance = 0.1;
	judged = lrs_research_pick_sources(pool, NULL, taken, per_host, 1, 0, 0.7);
	g_assert_cmpuint(judged->len, ==, 1);
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(judged, 0))->url, ==, "https://b.example/1");

	/* unjudged: on-topic results first, front pages and strays only fill */
	{
		g_autoptr(GPtrArray) mixed = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
		g_autoptr(GPtrArray) picked = NULL;

		g_ptr_array_add(mixed, lrs_result_new("https://www.youtube.com/", "YouTube", NULL));
		g_ptr_array_add(mixed, lrs_result_new("https://help.example/account", "Use your account", "sign in"));
		g_ptr_array_add(mixed, lrs_result_new("https://docs.gtk.org/gobject/toggle.html",
		                                      "add_toggle_ref", "Toggle references bind a proxy"));
		g_hash_table_remove_all(taken);
		g_hash_table_remove_all(per_host);
		picked = lrs_research_pick_sources(mixed, "What are GObject toggle references used for?", taken, per_host,
		                                   2, 0, 0.7);
		g_assert_cmpuint(picked->len, ==, 2);
		g_assert_cmpstr(((LrsResult *)g_ptr_array_index(picked, 0))->url, ==,
		                "https://docs.gtk.org/gobject/toggle.html");
		/* the fill keeps rank order */
		g_assert_cmpstr(((LrsResult *)g_ptr_array_index(picked, 1))->url, ==, "https://www.youtube.com/");
	}
}

/* The research document: JSON in, every format out. */
static const gchar *research_document =
	"{\"schema\":\"libresearch.research/1\",\"question\":\"What is GObject?\","
	"\"answer\":\"## Short\\nGObject is **a type system** [1]. See `g_object_new` [2].\\n\\n```c\\nint x;\\n```\","
	"\"model\":\"ollama \xc2\xb7 test-model\",\"elapsed_ms\":1234,\"deep\":true,\"dropped_citations\":1,"
	"\"queries\":[\"What is GObject?\",\"gobject tutorial\"],"
	"\"sources\":[{\"n\":1,\"title\":\"Guide [draft]\",\"url\":\"https://docs.example/g\",\"host\":\"docs.example\","
	"\"excerpt\":\"x\",\"query\":\"What is GObject?\",\"read\":true,\"from_index\":false,\"cited\":true,"
	"\"engines\":[\"fake\"]},"
	"{\"n\":2,\"title\":\"API\",\"url\":\"https://api.example/new\",\"host\":\"api.example\",\"excerpt\":null,"
	"\"query\":\"gobject tutorial\",\"read\":false,\"from_index\":false,\"cited\":false,\"engines\":[],"
	"\"archive_url\":\"https://web.archive.org/web/2026/https://api.example/new\"}],"
	"\"followups\":[{\"question\":\"And GObject.Object?\",\"answer\":\"It is the base class [1].\",\"dropped_citations\":0}]}";

static void
test_formats(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(LqlTable) table = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) again = NULL;
	g_autofree gchar *org = NULL;
	g_autofree gchar *md = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *query = NULL;
	LrsResearchFormat format;

	g_assert_true(json_parser_load_from_data(parser, research_document, -1, NULL));
	table = lrs_lql_research_table_from_json(json_parser_get_root(parser), &error);
	g_assert_no_error(error);
	g_assert_true(lrs_lql_table_is_research(table));
	g_assert_cmpuint(lql_table_get_n_rows(table), ==, 4);

	/* org: a notes-ready header, Markdown made org, [n] as org links */
	org = lrs_lql_research_format(table, LRS_RESEARCH_FORMAT_ORG, &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(org, "#+title: What is GObject?\n#+description: "));
	{
		/* the offset as +hh:mm */
		const gchar *created = strstr(org, "#+created: ");
		const gchar *eol = created != NULL ? strchr(created, '\n') : NULL;

		g_assert_nonnull(eol);
		g_assert_true(eol[-3] == ':');
	}
	g_assert_nonnull(strstr(org, "#+authors: libresearch (ollama \xc2\xb7 test-model)\n"));
	g_assert_nonnull(strstr(org, "#+created: "));
	g_assert_nonnull(strstr(org, "#+version: 1.0.0\n"));
	g_assert_nonnull(strstr(org, "* Answer\n** Short\n"));
	g_assert_nonnull(strstr(org, "*a type system* [[https://docs.example/g][1]]"));
	g_assert_nonnull(strstr(org, "~g_object_new~ [[https://api.example/new][2]]"));
	g_assert_nonnull(strstr(org, "#+begin_src c\nint x;\n#+end_src\n"));
	g_assert_nonnull(strstr(org, "* Sources\n1. [[https://docs.example/g][Guide (draft)]]\n"));
	g_assert_nonnull(strstr(org, "2. [[https://api.example/new][API]] (not cited) ("));
	g_assert_nonnull(strstr(org, "* Searches\n- What is GObject?\n- gobject tutorial\n"));
	g_assert_nonnull(strstr(org, "(not cited) ([[https://web.archive.org/web/2026/https://api.example/new][archived copy]])"));
	g_assert_nonnull(strstr(org, "\n* Follow-up: And GObject.Object?\nIt is the base class [[https://docs.example/g][1]].\n"));

	md = lrs_lql_research_format(table, LRS_RESEARCH_FORMAT_MARKDOWN, NULL);
	g_assert_true(g_str_has_prefix(md, "# What is GObject?\n\n"));
	g_assert_nonnull(strstr(md, "[[1]](https://docs.example/g)"));
	g_assert_nonnull(strstr(md, "2. [API](https://api.example/new) (not cited) ([archived copy]("));
	g_assert_nonnull(strstr(md, "## Follow-up: And GObject.Object?\n\nIt is the base class [[1]](https://docs.example/g)"));

	text = lrs_lql_research_format(table, LRS_RESEARCH_FORMAT_TEXT, NULL);
	g_assert_nonnull(strstr(text, "[1] Guide [draft]\n    https://docs.example/g\n"));

	/* json round-trips; yaml is the same document */
	json = lrs_lql_research_format(table, LRS_RESEARCH_FORMAT_JSON, NULL);
	g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
	again = json_node_copy(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(again), "question"), ==, "What is GObject?");
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(again), "dropped_citations"), ==, 1);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(json_node_get_object(again), "sources")), ==, 2);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(json_node_get_object(again), "followups")), ==, 1);
	g_assert_nonnull(strstr(json, "\"archive_url\" : \"https://web.archive.org/"));
	yaml = lrs_lql_research_format(table, LRS_RESEARCH_FORMAT_YAML, NULL);
	g_assert_nonnull(strstr(yaml, "libresearch.research/1"));

	/* headings start at "**" whatever level the model used; rules stay rules */
	{
		static const gchar *deep_headings =
			"{\"schema\":\"libresearch.research/1\",\"question\":\"q\",\"answer\":"
			"\"### Top\\ntext\\n#### Inner\\n***\\n* item\",\"sources\":[]}";
		g_autoptr(JsonParser) p2 = json_parser_new();
		g_autoptr(LqlTable) t2 = NULL;
		g_autofree gchar *org2 = NULL;

		g_assert_true(json_parser_load_from_data(p2, deep_headings, -1, NULL));
		t2 = lrs_lql_research_table_from_json(json_parser_get_root(p2), NULL);
		org2 = lrs_lql_research_format(t2, LRS_RESEARCH_FORMAT_ORG, NULL);
		g_assert_nonnull(strstr(org2, "* Answer\n** Top\ntext\n*** Inner\n-----\n- item\n"));
	}

	/* names */
	g_assert_true(lrs_research_format_from_string("md", &format) && format == LRS_RESEARCH_FORMAT_MARKDOWN);
	g_assert_true(lrs_research_format_from_string("ORG", &format) && format == LRS_RESEARCH_FORMAT_ORG);
	g_assert_false(lrs_research_format_from_string("csv", &format));

	/* the LQL a question becomes: quoted, parameters only when asked */
	query = lrs_lql_research_build_query("say \"hi\"", 8, TRUE);
	g_assert_cmpstr(query, ==, "research \"say \\\"hi\\\"\", pages: 8, deep: TRUE");

	/* anything else is not a research answer */
	{
		g_autoptr(LqlTable) plain = lql_table_new();
		g_autoptr(GError) not_research = NULL;
		g_autofree gchar *none = lrs_lql_research_format(plain, LRS_RESEARCH_FORMAT_TEXT, &not_research);

		g_assert_null(none);
		g_assert_error(not_research, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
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

/* An Ollama /api/chat stream: follow-up searches, then an answer citing
 * [1], [2] and the nonexistent [9]. */
static const gchar *ollama_stream =
	"{\"model\":\"test-model\",\"message\":{\"role\":\"assistant\",\"content\":"
	"\"[\\\"gobject tutorial\\\", \\\"glib type system\\\"]\\n\\nGObject is a type system [1]. \"},\"done\":false}\n"
	"{\"model\":\"test-model\",\"message\":{\"role\":\"assistant\",\"content\":\"Also [2]. Invented [9]. "
	"<script>x</script>\"},\"done\":false}\n"
	"{\"model\":\"test-model\",\"message\":{\"role\":\"assistant\",\"content\":\"\"},\"done\":true,"
	"\"done_reason\":\"stop\",\"prompt_eval_count\":5,\"eval_count\":7}\n";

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

/* Links @module.so into the test's module directory. */
static void
link_module(
	const gchar  *dir,
	const gchar  *module
){
	g_autofree gchar *file = g_strconcat(module, ".so", NULL);
	g_autofree gchar *target = g_build_filename(LRS_TEST_BUILDDIR, "modules", file, NULL);
	g_autofree gchar *link = g_build_filename(dir, file, NULL);

	g_assert_true(symlink(target, link) == 0 || errno == EEXIST);
}

/* @data: extra YAML after the research module's settings; a first line
 * "+ai" also loads the ai module. */
static void
fixture_setup(
	Fixture        *f,
	gconstpointer   data
){
	const gchar *extra = data != NULL ? data : "";
	gboolean with_ai = g_str_has_prefix(extra, "+ai\n");
	gboolean with_index = g_str_has_prefix(extra, "+index\n");
	g_autofree gchar *results = NULL;
	g_autofree gchar *ai_yaml = NULL;
	g_autofree gchar *ai_path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *ext_dir = g_build_filename(g_get_user_data_dir(), with_ai ? "both-modules" :
	                                             with_index ? "index-modules" : "research-modules", NULL);
	g_autofree gchar *index_db = g_build_filename(g_get_user_data_dir(), "research-index.db", NULL);
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	if (with_ai)
		extra += 4;
	if (with_index)
		extra += 7;
	f->server = lrs_test_server_new();
	results = g_strdup_printf("{\"results\":[{\"url\":\"%s/article\",\"title\":\"GObject <b>guide\",\"snippet\":\"s1\"},"
	                          "{\"url\":\"%s/missing\",\"title\":\"Gone\",\"snippet\":\"only the snippet\"},"
	                          "{\"url\":\"%s/article?again=1\",\"title\":\"Same host\",\"snippet\":\"s3\"}]}",
	                          lrs_test_server_base(f->server), lrs_test_server_base(f->server),
	                          lrs_test_server_base(f->server));
	lrs_test_server_add(f->server, "/fake", 200, "application/json", results);
	lrs_test_server_add_fixture(f->server, "/article", 200, "text/html; charset=utf-8", "pages/article.html");
	lrs_test_server_add(f->server, "/missing", 404, "text/plain", "gone");
	lrs_test_server_add(f->server, "/api/chat", 200, "application/x-ndjson", ollama_stream);
	/* the Wayback Machine, here: no copy unless a test adds one */
	lrs_test_server_add(f->server, "/wayback/available", 200, "application/json", "{\"archived_snapshots\":{}}");

	ai_yaml = g_strdup_printf("providers:\n  ollama:\n    base_url: \"%s\"\n", lrs_test_server_base(f->server));
	ai_path = write_config("ai-glib-research.yaml", ai_yaml);

	g_assert_cmpint(g_mkdir_with_parents(ext_dir, 0700), ==, 0);
	link_module(ext_dir, "research");
	if (with_ai)
		link_module(ext_dir, "ai");
	if (with_index)
		link_module(ext_dir, "index");

	yaml = g_strdup_printf(
		"search:\n  autocomplete: none\n  infoboxes: false\n"
		"safe_fetch:\n  allow_private: true\n"
		"archive:\n  wayback_url: \"%s\"\n  availability_url: \"%s/wayback/available\"\n"
		"plugins:\n  dirs: [\"%s\"]\n"
		"engines:\n  fake:\n    categories: [web]\n    format: json\n    url: \"%s/fake?q={query}\"\n"
		"    results: results\n    fields: { url: url, title: title, snippet: snippet }\n"
		"modules:\n"
		"%s%s%s%s%s%s"
		"  research:\n    enabled: true\n    provider: ollama\n    model: test-model\n"
		"    ai_config: \"%s\"\n    pages: 3\n    max_per_domain: 3\n    timeout: 20\n"
		"    local_only: true\n%s",
		lrs_test_server_base(f->server), lrs_test_server_base(f->server),
		ext_dir, lrs_test_server_base(f->server),
		with_ai ? "  ai:\n    enabled: true\n    provider: ollama\n    model: test-model\n    ai_config: \"" : "",
		with_ai ? ai_path : "", with_ai ? "\"\n" : "",
		with_index ? "  index:\n    enabled: true\n    path: \"" : "", with_index ? index_db : "",
		with_index ? "\"\n" : "",
		ai_path, extra);
	path = write_config("research-test.yaml", yaml);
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

/* GET @path, expecting @expect; the body. */
static gchar *
get(
	Fixture      *f,
	const gchar  *path,
	guint         expect
){
	gchar *body = NULL;
	guint status = request(f, "GET", path, NULL, &body);

	if (status != expect)
		g_error("%s: HTTP %u, expected %u: %s", path, status, expect, body);
	return body;
}

/* /api/v1/research for @question with extra parameters. */
static gchar *
api(
	Fixture      *f,
	const gchar  *question,
	const gchar  *extra,
	guint         expect
){
	g_autofree gchar *escaped = g_uri_escape_string(question, NULL, FALSE);
	/* only the fake engine: the built-in ones would go to the web */
	g_autofree gchar *path = g_strdup_printf("/api/v1/research?q=%s&engines=fake%s", escaped, extra);

	return get(f, path, expect);
}

/* A run through the API: search, read, write, check. */
static void
test_api(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *body = NULL;
	g_autofree gchar *org = NULL;
	g_autofree gchar *missing = NULL;
	g_autofree gchar *bad = NULL;
	JsonObject *doc;
	JsonArray *sources;
	const gchar *sent;

	(void)data;
	body = api(f, "what is gobject", "", 200);
	g_assert_true(json_parser_load_from_data(parser, body, -1, NULL));
	doc = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(doc, "schema"), ==, "libresearch.research/1");
	g_assert_cmpstr(json_object_get_string_member(doc, "question"), ==, "what is gobject");
	/* the invented [9] is gone and counted; the streamed markup is text */
	g_assert_nonnull(strstr(json_object_get_string_member(doc, "answer"), "type system [1]"));
	g_assert_null(strstr(json_object_get_string_member(doc, "answer"), "[9]"));
	g_assert_cmpint(json_object_get_int_member(doc, "dropped_citations"), ==, 1);
	g_assert_false(json_object_get_boolean_member(doc, "deep"));
	g_assert_nonnull(strstr(json_object_get_string_member(doc, "model"), "test-model"));

	/* three sources: the article read, the missing page snippet only */
	sources = json_object_get_array_member(doc, "sources");
	g_assert_cmpuint(json_array_get_length(sources), ==, 3);
	g_assert_true(json_object_get_boolean_member(json_array_get_object_element(sources, 0), "read"));
	g_assert_true(json_object_get_boolean_member(json_array_get_object_element(sources, 0), "cited"));
	g_assert_false(json_object_get_boolean_member(json_array_get_object_element(sources, 1), "read"));
	g_assert_true(json_object_get_boolean_member(json_array_get_object_element(sources, 1), "cited"));
	g_assert_false(json_object_get_boolean_member(json_array_get_object_element(sources, 2), "cited"));

	/* the model saw the page's text and the missing page's snippet */
	sent = lrs_test_server_last_body(f->server, "/api/chat");
	g_assert_nonnull(strstr(sent, "Research question: what is gobject"));
	g_assert_nonnull(strstr(sent, "only the snippet"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, 1);

	/* formats */
	org = api(f, "what is gobject", "&format=org&pages=1", 200);
	g_assert_true(g_str_has_prefix(org, "#+title: what is gobject\n"));
	g_assert_nonnull(strstr(org, "/article][1]]"));

	/* refusals */
	missing = get(f, "/api/v1/research", 400);
	g_assert_nonnull(strstr(missing, "'q'"));
	bad = api(f, "x", "&format=csv", 400);
	g_assert_nonnull(strstr(bad, "format"));
	g_free(api(f, "x", "&pages=99", 400));
}

/* The LQL command, reshaped like any table. */
static void
test_lql(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *escaped = g_uri_escape_string(
		"research \"what is gobject\", pages: 2, engines: [\"fake\"] | filter kind == \"source\" | fields n, url, read, cited", NULL, FALSE);
	g_autofree gchar *path = g_strdup_printf("/api/v1/query?q=%s", escaped);
	g_autofree gchar *body = get(f, path, 200);
	g_autofree gchar *page_path = g_strdup_printf("/query?q=%s",
	                                              "research%20%22what%20is%20gobject%22%2C%20engines%3A%20%22fake%22");
	g_autofree gchar *page = NULL;
	g_autofree gchar *describe = NULL;

	(void)data;
	/* two pages asked for, two source rows */
	g_assert_nonnull(strstr(body, "\"n\" : 1"));
	g_assert_nonnull(strstr(body, "\"n\" : 2"));
	g_assert_null(strstr(body, "\"n\" : 3"));
	g_assert_null(strstr(body, "\"answer\""));

	/* /query shows the answer with its citations linked, escaped */
	page = get(f, page_path, 200);
	g_assert_nonnull(strstr(page, "class=\"research-run\""));
	g_assert_nonnull(strstr(page, "class=\"ai-cite\""));
	g_assert_null(strstr(page, "<script>x"));
	g_assert_nonnull(strstr(page, "&lt;script&gt;"));

	/* the command is part of the environment editors see */
	describe = get(f, "/api/v1/query/environment", 200);
	g_assert_nonnull(strstr(describe, "\"research\""));
	g_assert_nonnull(strstr(describe, "deep"));

	/* a question is required */
	{
		g_autofree gchar *wrong = g_uri_escape_string("research 42", NULL, FALSE);
		g_autofree gchar *wrong_path = g_strdup_printf("/api/v1/query?q=%s", wrong);

		g_free(get(f, wrong_path, 400));
	}
}

/* A deep run: the model plans follow-ups, which are searched too. */
static void
test_deep(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *body = NULL;
	guint chats = lrs_test_server_hits(f->server, "/api/chat");
	guint searches = lrs_test_server_hits(f->server, "/fake");
	JsonArray *queries;

	(void)data;
	body = api(f, "what is gobject", "&deep=1", 200);
	g_assert_true(json_parser_load_from_data(parser, body, -1, NULL));
	queries = json_object_get_array_member(json_node_get_object(json_parser_get_root(parser)), "queries");
	g_assert_cmpuint(json_array_get_length(queries), ==, 3);
	g_assert_cmpstr(json_array_get_string_element(queries, 1), ==, "gobject tutorial");
	g_assert_cmpstr(json_array_get_string_element(queries, 2), ==, "glib type system");
	g_assert_true(json_object_get_boolean_member(json_node_get_object(json_parser_get_root(parser)), "deep"));
	/* planning and writing; the question and two follow-ups searched */
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, chats + 2);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/fake"), ==, searches + 3);
}

/* A model that answers with no text (a thinking model out of tokens)
 * fails the run cleanly, in planning and in writing. */
static void
test_empty_answer(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;

	(void)data;
	lrs_test_server_add(f->server, "/api/chat", 200, "application/x-ndjson",
		"{\"model\":\"test-model\",\"message\":{\"role\":\"assistant\",\"content\":\"\"},\"done\":true,"
		"\"done_reason\":\"length\"}\n");
	body = api(f, "what is gobject", "&deep=1", 502);
	g_assert_nonnull(strstr(body, "no text"));
}

/* Confidential results never reach the model. */
static void
test_confidential(
	Fixture        *f,
	gconstpointer   data
){
	guint before = lrs_test_server_hits(f->server, "/api/chat");
	g_autofree gchar *body = NULL;

	(void)data;
	lrs_engine_set_confidential(lrs_context_get_engine(f->app->context, "fake"), TRUE);
	body = api(f, "private plans", "", 403);
	g_assert_nonnull(strstr(body, "confidential"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, before);
	lrs_engine_set_confidential(lrs_context_get_engine(f->app->context, "fake"), FALSE);
}

/* The page and its fragments: start, poll until written, export. */
static void
test_web_flow(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *start = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *poll_path = NULL;
	g_autofree gchar *done = NULL;
	g_autofree gchar *export_path = NULL;
	g_autofree gchar *org = NULL;
	g_autofree gchar *results = NULL;
	const gchar *p;
	guint i;

	(void)data;
	/* the page prefills the question and starts nothing */
	page = get(f, "/research?q=what%20is%20%3Cgobject%3E", 200);
	g_assert_nonnull(strstr(page, "hx-post=\"/x/research/start\""));
	g_assert_nonnull(strstr(page, ">what is &lt;gobject&gt;</textarea>"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, 0);

	/* a results page links to it */
	results = get(f, "/search?q=gobject&engines=fake", 200);
	g_assert_nonnull(strstr(results, "href=\"/research?q=gobject\""));

	/* start: a fragment that polls itself */
	g_assert_cmpuint(request(f, "GET", "/x/research/start?q=x", NULL, NULL), ==, 405);
	g_assert_cmpuint(request(f, "POST", "/x/research/start", "q=what+is+gobject&engines=fake", &start), ==, 200);
	p = strstr(start, "id=\"research-");
	g_assert_nonnull(p);
	id = g_strndup(p + 13, 32);
	g_assert_nonnull(strstr(start, "hx-get=\"/x/research/poll?r="));

	poll_path = g_strdup_printf("/x/research/poll?r=%s", id);
	for (i = 0; i < 400; i++) {
		gint64 until = g_get_monotonic_time() + 20 * G_TIME_SPAN_MILLISECOND;

		g_clear_pointer(&done, g_free);
		done = get(f, poll_path, 200);
		if (strstr(done, "hx-get=") == NULL)
			break;
		while (g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, FALSE);
	}
	g_assert_null(strstr(done, "hx-get="));
	g_assert_nonnull(strstr(done, "class=\"ai-cite\""));
	g_assert_nonnull(strstr(done, "snippet only"));
	g_assert_nonnull(strstr(done, "page read"));
	g_assert_nonnull(strstr(done, "1 citation removed"));
	g_assert_nonnull(strstr(done, "not cited"));
	g_assert_null(strstr(done, "<script>x"));

	/* export */
	export_path = g_strdup_printf("/x/research/export?r=%s&format=org", id);
	org = get(f, export_path, 200);
	g_assert_true(g_str_has_prefix(org, "#+title: what is gobject\n"));

	/* expired or unknown runs */
	g_free(get(f, "/x/research/poll?r=00000000000000000000000000000000", 404));
}

/* A dead page is read from its newest Wayback copy and marked so. */
static void
test_wayback(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *body = NULL;
	g_autofree gchar *missing = lrs_test_server_url(f->server, "/missing");
	g_autofree gchar *snapshot = g_strdup_printf("/web/20260101000000id_/%s", missing);
	JsonArray *sources;
	JsonObject *gone;

	(void)data;
	lrs_test_server_add(f->server, "/wayback/available", 200, "application/json",
		"{\"archived_snapshots\":{\"closest\":{\"available\":true,\"timestamp\":\"20260101000000\"}}}");
	lrs_test_server_add_fixture(f->server, snapshot, 200, "text/html; charset=utf-8", "pages/article.html");
	body = api(f, "what is gobject", "&format=json", 200);
	g_assert_true(json_parser_load_from_data(parser, body, -1, NULL));
	sources = json_object_get_array_member(json_node_get_object(json_parser_get_root(parser)), "sources");
	gone = json_array_get_object_element(sources, 1);
	g_assert_true(g_str_has_suffix(json_object_get_string_member(gone, "url"), "/missing"));
	g_assert_true(json_object_get_boolean_member(gone, "read"));
	g_assert_nonnull(strstr(json_object_get_string_member(gone, "archive_url"), "/web/20260101000000"));
	/* the live page that worked was not archived */
	g_assert_true(JSON_NODE_HOLDS_NULL(json_object_get_member(json_array_get_object_element(sources, 0), "archive_url")));
	g_assert_cmpuint(lrs_test_server_hits(f->server, snapshot), ==, 1);
}

/* With archive_fallback off, a dead page stays snippet only. */
static void
test_wayback_off(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;

	(void)data;
	lrs_test_server_add(f->server, "/wayback/available", 200, "application/json",
		"{\"archived_snapshots\":{\"closest\":{\"available\":true,\"timestamp\":\"20260101000000\"}}}");
	body = api(f, "what is gobject", "", 200);
	g_assert_null(strstr(body, "/web/2026"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/wayback/available"), ==, 0);
}

/* Starts a run on the page and polls it until nothing is being written;
 * returns the run id, and the last fragment in @out_body. */
static gchar *
web_run(
	Fixture       *f,
	const gchar   *form,
	gchar        **out_body
){
	g_autofree gchar *start = NULL;
	g_autofree gchar *poll_path = NULL;
	gchar *id;
	gchar *done = NULL;
	const gchar *p;
	guint i;

	g_assert_cmpuint(request(f, "POST", "/x/research/start", form, &start), ==, 200);
	p = strstr(start, "id=\"research-");
	g_assert_nonnull(p);
	id = g_strndup(p + 13, 32);
	poll_path = g_strdup_printf("/x/research/poll?r=%s", id);
	for (i = 0; i < 400; i++) {
		gint64 until = g_get_monotonic_time() + 20 * G_TIME_SPAN_MILLISECOND;

		g_free(done);
		done = get(f, poll_path, 200);
		if (strstr(done, "hx-get=") == NULL)
			break;
		while (g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, FALSE);
	}
	*out_body = done;
	return id;
}

/* Follow-up questions: the whole conversation goes to the model, the
 * answer streams into the page, the limit holds, exports carry them. */
static void
test_follow_up(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *first = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *asked = NULL;
	g_autofree gchar *after = NULL;
	g_autofree gchar *poll_path = NULL;
	g_autofree gchar *export_path = NULL;
	g_autofree gchar *org = NULL;
	g_autofree gchar *json_path = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *again = NULL;
	const gchar *sent;
	guint chats;
	guint i;

	(void)data;
	id = web_run(f, "q=what+is+gobject&engines=fake", &first);
	g_assert_nonnull(strstr(first, "hx-post=\"/x/research/ask\""));
	chats = lrs_test_server_hits(f->server, "/api/chat");

	/* refusals before anything is sent */
	form = g_strdup_printf("r=%s&message=", id);
	g_assert_cmpuint(request(f, "POST", "/x/research/ask", form, NULL), ==, 400);
	g_free(form);
	g_assert_cmpuint(request(f, "GET", "/x/research/ask?r=x&message=hi", NULL, NULL), ==, 404);

	/* the question */
	form = g_strdup_printf("r=%s&message=and+what+about+signals%%3F", id);
	g_assert_cmpuint(request(f, "POST", "/x/research/ask", form, &asked), ==, 200);
	g_assert_nonnull(strstr(asked, "and what about signals?"));
	poll_path = g_strdup_printf("/x/research/poll?r=%s", id);
	for (i = 0; i < 400; i++) {
		gint64 until = g_get_monotonic_time() + 20 * G_TIME_SPAN_MILLISECOND;

		g_clear_pointer(&after, g_free);
		after = get(f, poll_path, 200);
		if (strstr(after, "hx-get=") == NULL)
			break;
		while (g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, FALSE);
	}
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, chats + 1);
	g_assert_nonnull(strstr(after, "research-followup-q"));
	g_assert_nonnull(strstr(after, "research-followup-a"));
	g_assert_nonnull(strstr(after, "class=\"ai-cite\""));
	g_assert_null(strstr(after, "<script>x"));

	/* the model saw the sources, the answer, then the question */
	sent = lrs_test_server_last_body(f->server, "/api/chat");
	g_assert_nonnull(strstr(sent, "Research question: what is gobject"));
	g_assert_nonnull(strstr(sent, "GObject is a type system [1]"));
	g_assert_nonnull(strstr(sent, "and what about signals?"));

	/* max_turns: 1 */
	g_assert_null(strstr(after, "hx-post=\"/x/research/ask\""));
	g_assert_nonnull(strstr(after, "follow-up limit"));
	g_assert_cmpuint(request(f, "POST", "/x/research/ask", form, &again), ==, 429);

	/* exports carry the conversation */
	export_path = g_strdup_printf("/x/research/export?r=%s&format=org", id);
	org = get(f, export_path, 200);
	g_assert_nonnull(strstr(org, "\n* Follow-up: and what about signals?\n"));
	json_path = g_strdup_printf("/x/research/export?r=%s&format=json", id);
	json = get(f, json_path, 200);
	g_assert_nonnull(strstr(json, "\"followups\""));
	g_assert_nonnull(strstr(json, "and what about signals?"));
}

/* local_only on the ai module too (shared ai-setup). */
static void
test_local_only_ai(void)
{
	g_autofree gchar *path = g_build_filename(LRS_TEST_BUILDDIR, "modules", "ai.so", NULL);
	g_autoptr(LrsConfig) config = lrs_test_config(
		"modules:\n  ai:\n    enabled: true\n    provider: claude\n    local_only: true\n");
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
		found = found || strstr(errors[j], "modules.ai.local_only") != NULL;
	g_assert_true(found);
}

/* A saved research query's feed: one item, served again for a while. */
static void
test_feed(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *saved_path = g_build_filename(g_get_user_data_dir(), "libresearch", "saved.yaml", NULL);
	g_autoptr(LrsSavedQuery) saved = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	guint chats;
	const gchar *p;
	guint items = 0;

	(void)data;
	saved = lrs_saved_add(saved_path, "gobject-research", "research \"what is gobject\", pages: 1, engines: [\"fake\"]", NULL, TRUE, 100,
	                      &error);
	g_assert_no_error(error);
	path = g_strdup_printf("/feeds/gobject-research?key=%s", saved->key);
	chats = lrs_test_server_hits(f->server, "/api/chat");
	first = get(f, path, 200);
	for (p = first; (p = strstr(p, "<item>")) != NULL; p++)
		items++;
	g_assert_cmpuint(items, ==, 1);
	g_assert_nonnull(strstr(first, "<title>what is gobject</title>"));
	g_assert_nonnull(strstr(first, "Sources:"));
	g_assert_nonnull(strstr(first, "urn:sha256:"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, chats + 1);

	/* within saved.research_min_interval: the same feed, no model run */
	second = get(f, path, 200);
	g_assert_cmpstr(second, ==, first);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/api/chat"), ==, chats + 1);
}

/* With the personal index, a page read once is read from it next time. */
static void
test_index_cache(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	guint reads;
	JsonObject *source;

	(void)data;
	first = api(f, "what is gobject", "&pages=1", 200);
	reads = lrs_test_server_hits(f->server, "/article");
	g_assert_cmpuint(reads, >=, 1);
	second = api(f, "what is gobject", "&pages=1", 200);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/article"), ==, reads);
	g_assert_true(json_parser_load_from_data(parser, second, -1, NULL));
	source = json_array_get_object_element(json_object_get_array_member(
		json_node_get_object(json_parser_get_root(parser)), "sources"), 0);
	g_assert_true(json_object_get_boolean_member(source, "read"));
	g_assert_true(json_object_get_boolean_member(source, "from_index"));
}

/* With the ai module active, its panel hands deep research to /research. */
static void
test_handoff(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *results = NULL;

	(void)data;
	results = get(f, "/search?q=gobject&engines=fake", 200);
	g_assert_nonnull(strstr(results, "class=\"ai-research-link\" href=\"/research?q=gobject\""));
	g_assert_null(strstr(results, "hx-post=\"/x/ai/research\""));
	/* one link, in the ai panel */
	g_assert_null(strstr(results, "class=\"research-panel\""));
}

/* Settings the module refuses. */
static void
test_refusals(void)
{
	static const struct { const gchar *yaml; const gchar *message; } cases[] = {
		{ "modules:\n  research:\n    enabled: true\n    provider: ollama\n    colour: blue\n", "unknown key 'colour'" },
		{ "modules:\n  research:\n    enabled: true\n    provider: ollama\n    pages: 99\n", "pages" },
		{ "modules:\n  research:\n    enabled: true\n    provider: ollama\n    pages: 9\n    max_pages: 4\n",
		  "above max_pages" },
		{ "modules:\n  research:\n    enabled: true\n    provider: ollama\n    deep: maybe\n", "deep" },
		{ "server:\n  public: true\nmodules:\n  research:\n    enabled: true\n    provider: ollama\n", "allow_public" },
		{ "modules:\n  research:\n    enabled: true\n    provider: codex-cli\n", "allow_files: true" },
		/* local_only: hosted APIs, a public Ollama, an Ollama cloud model */
		{ "modules:\n  research:\n    enabled: true\n    provider: claude\n    local_only: true\n",
		  "local_only: refusing claude" },
		{ "modules:\n  research:\n    enabled: true\n    provider: ollama\n    local_only: true\n"
		  "    ai_config: \"@PUBLIC@\"\n", "not on this machine or a private network" },
		{ "modules:\n  research:\n    enabled: true\n    provider: ollama\n    model: kimi-k3:cloud\n"
		  "    local_only: true\n    ai_config: \"@LOCAL@\"\n", "Ollama cloud model" },
		{ "modules:\n  research:\n    enabled: true\n    provider: ollama\n    local_only: maybe\n", "local_only" },
	};
	g_autofree gchar *path = g_build_filename(LRS_TEST_BUILDDIR, "modules", "research.so", NULL);
	g_autofree gchar *public_ai = write_config("ai-glib-public.yaml",
		"providers:\n  ollama:\n    base_url: \"https://ollama.com\"\n");
	g_autofree gchar *local_ai = write_config("ai-glib-local.yaml",
		"providers:\n  ollama:\n    base_url: \"http://127.0.0.1:11434\"\n");
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GString) yaml = g_string_new(cases[i].yaml);
		g_autoptr(LrsConfig) config = NULL;
		g_autoptr(LrsContext) context = NULL;
		LrsModuleManager *manager;
		const gchar * const *errors;
		gboolean found = FALSE;
		guint j;

		g_string_replace(yaml, "@PUBLIC@", public_ai, 0);
		g_string_replace(yaml, "@LOCAL@", local_ai, 0);
		config = lrs_test_config(yaml->str);
		context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_MODULES, NULL);
		manager = lrs_context_get_modules(context);
		g_assert_true(lrs_module_manager_load_file(manager, path, NULL));
		lrs_module_manager_activate_all(manager, config, context);
		g_assert_false(lrs_module_is_active(lrs_module_manager_find(manager, "research")));
		errors = lrs_module_manager_get_errors(manager);
		for (j = 0; errors != NULL && errors[j] != NULL; j++)
			found = found || strstr(errors[j], cases[i].message) != NULL;
		if (!found)
			g_test_message("case %u: no error mentions '%s'", i, cases[i].message);
		g_assert_true(found);
	}
}

/* The commented research block of data/default-config.yaml, uncommented,
 * is accepted: the documented keys are the real ones. */
static void
test_default_config_block(void)
{
	g_autofree gchar *path = g_build_filename(LRS_TEST_SRCDIR, "..", "data", "default-config.yaml", NULL);
	g_autofree gchar *module = g_build_filename(LRS_TEST_BUILDDIR, "modules", "research.so", NULL);
	g_autofree gchar *ai_path = write_config("ai-glib-default.yaml",
	                                         "providers:\n  ollama:\n    base_url: \"http://127.0.0.1:9\"\n");
	g_autofree gchar *text = NULL;
	g_autoptr(GString) yaml = g_string_new("modules:\n  research:\n");
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(LrsContext) context = NULL;
	g_auto(GStrv) lines = NULL;
	LrsModuleManager *manager;
	gboolean inside = FALSE;
	guint keys = 0;
	guint i;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (g_strcmp0(lines[i], "#   research:") == 0) {
			inside = TRUE;
			continue;
		}
		if (!inside)
			continue;
		if (!g_str_has_prefix(lines[i], "#     "))
			break;
		/* pin a provider that needs no login, so only the keys are tested */
		if (g_str_has_prefix(lines[i], "#     provider:") || g_str_has_prefix(lines[i], "#     ai_config:"))
			continue;
		g_string_append_printf(yaml, "%s\n", lines[i] + 2);
		keys++;
	}
	g_assert_cmpuint(keys, ==, 25);
	g_string_append_printf(yaml, "    provider: ollama\n    ai_config: \"%s\"\n", ai_path);
	config = lrs_test_config(yaml->str);
	context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_MODULES, NULL);
	manager = lrs_context_get_modules(context);
	g_assert_true(lrs_module_manager_load_file(manager, module, NULL));
	lrs_module_manager_activate_all(manager, config, context);
	g_assert_true(lrs_module_is_active(lrs_module_manager_find(manager, "research")));
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	/* refusals and failed page reads are logged by design */
	lrs_test_allow_warnings();
	g_test_add_func("/research/citations", test_citations);
	g_test_add_func("/research/tidy", test_tidy);
	g_test_add_func("/research/parse-queries", test_parse_queries);
	g_test_add_func("/research/pick-sources", test_pick_sources);
	g_test_add_func("/research/formats", test_formats);
	g_test_add_func("/research/refusals", test_refusals);
	g_test_add_func("/research/default-config", test_default_config_block);
	g_test_add("/research/api", Fixture, NULL, fixture_setup, test_api, fixture_teardown);
	g_test_add("/research/lql", Fixture, NULL, fixture_setup, test_lql, fixture_teardown);
	g_test_add("/research/deep", Fixture, NULL, fixture_setup, test_deep, fixture_teardown);
	g_test_add("/research/empty-answer", Fixture, NULL, fixture_setup, test_empty_answer, fixture_teardown);
	g_test_add("/research/confidential", Fixture, NULL, fixture_setup, test_confidential, fixture_teardown);
	g_test_add("/research/web-flow", Fixture, NULL, fixture_setup, test_web_flow, fixture_teardown);
	g_test_add("/research/feed", Fixture, NULL, fixture_setup, test_feed, fixture_teardown);
	g_test_add("/research/wayback", Fixture, NULL, fixture_setup, test_wayback, fixture_teardown);
	g_test_add("/research/wayback-off", Fixture, "    archive_fallback: false\n", fixture_setup, test_wayback_off,
	           fixture_teardown);
	g_test_add("/research/follow-up", Fixture, "    max_turns: 1\n", fixture_setup, test_follow_up, fixture_teardown);
	g_test_add_func("/research/local-only-ai", test_local_only_ai);
	g_test_add("/research/handoff", Fixture, "+ai\n", fixture_setup, test_handoff, fixture_teardown);
	{
		g_autofree gchar *index = g_build_filename(LRS_TEST_BUILDDIR, "modules", "index.so", NULL);

		/* the personal index is built only with INDEX=1 */
		if (g_file_test(index, G_FILE_TEST_EXISTS))
			g_test_add("/research/index-cache", Fixture, "+index\n", fixture_setup, test_index_cache,
			           fixture_teardown);
	}
	return g_test_run();
}
