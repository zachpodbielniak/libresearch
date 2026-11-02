/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-index.c - the personal index module (built with INDEX=1) */

#include "support/lrs-test-support.h"
#include "web-app.h"
#include "index-store.h"

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>
#include <sys/wait.h>

/*
 * The store is tested directly (it is linked in); the module is loaded
 * as index.so from the build tree by a real context and a real
 * libresearchd app, with a fixture server for the pages and the engine,
 * so capture (page-read), the engine, the action signals and the save
 * button all run hermetically.
 */

/* A fresh database path in the isolated data directory. */
static gchar *
db_path(
	const gchar  *name
){
	return g_build_filename(g_get_user_data_dir(), "index-tests", name, NULL);
}

/* Sets a document's updated_at directly, to test pruning by age. */
static void
age_document(
	const gchar  *path,
	const gchar  *uri,
	gint64        when
){
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;

	g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_prepare_v2(db, "UPDATE documents SET updated_at = ?1 WHERE uri = ?2", -1, &stmt,
	                                   NULL), ==, SQLITE_OK);
	sqlite3_bind_int64(stmt, 1, when);
	sqlite3_bind_text(stmt, 2, uri, -1, SQLITE_STATIC);
	g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_DONE);
	sqlite3_finalize(stmt);
	sqlite3_close(db);
}

/* The match expression: folded words, quoted, never FTS5 syntax. */
static void
test_match_query(void)
{
	g_autofree gchar *plain = lrs_index_store_match_query("GObject  Signals");
	g_autofree gchar *syntax = lrs_index_store_match_query("title:x NEAR(a b) \"quoted\" -not *");
	g_autofree gchar *none = lrs_index_store_match_query(" !? ");

	g_assert_cmpstr(plain, ==, "\"gobject\" \"signals\"");
	g_assert_nonnull(syntax);
	g_assert_null(strchr(syntax, ':'));
	g_assert_null(strchr(syntax, '('));
	g_assert_null(strchr(syntax, '*'));
	g_assert_true(g_str_has_prefix(syntax, "\"title\" \"x\" \"near\""));
	g_assert_null(none);
	g_assert_null(lrs_index_store_match_query(NULL));
}

/* Saving, ranking, snippets, origins, forgetting, pruning, purging. */
static void
test_store(void)
{
	g_autofree gchar *path = db_path("store.db");
	g_autoptr(LrsIndexStore) store = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) error = NULL;
	GStatBuf st;
	gint64 saved = 0;
	LrsResult *first;

	store = lrs_index_store_open(path, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);

	g_assert_true(lrs_index_store_put(store, "web", "https://a.example/signals", "GObject signals",
	                                  "How signals work", "Signals are emitted and connected.",
	                                  LRS_INDEX_ORIGIN_AUTO, &error));
	g_assert_true(lrs_index_store_put(store, "web", "https://b.example/misc", "Miscellany", NULL,
	                                  "A long page that mentions gobject signals once among many other words.",
	                                  LRS_INDEX_ORIGIN_AUTO, &error));
	g_assert_true(lrs_index_store_put(store, "web", "https://c.example/other", "Cooking", NULL,
	                                  "Beef, butter and eggs.", LRS_INDEX_ORIGIN_AUTO, &error));
	g_assert_no_error(error);
	g_assert_cmpint(lrs_index_store_count(store, &saved), ==, 3);
	g_assert_cmpint(saved, ==, 0);
	g_assert_true(lrs_index_store_has(store, "https://a.example/signals"));
	g_assert_false(lrs_index_store_has(store, "https://nowhere.example/"));

	/* the title match ranks first; the unrelated page is not found */
	results = lrs_index_store_search(store, "gobject signals", 10, 0, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(results->len, ==, 2);
	first = g_ptr_array_index(results, 0);
	g_assert_cmpstr(first->url, ==, "https://a.example/signals");
	g_assert_cmpstr(first->title, ==, "GObject signals");
	g_assert_nonnull(first->snippet);
	g_assert_nonnull(lrs_result_get_extra(first, "indexed"));
	g_assert_null(lrs_result_get_extra(first, "saved"));
	g_clear_pointer(&results, g_ptr_array_unref);
	/* stemming (porter): "emit" finds "emitted"; paging skips */
	results = lrs_index_store_search(store, "emit", 10, 0, &error);
	g_assert_cmpuint(results->len, ==, 1);
	g_clear_pointer(&results, g_ptr_array_unref);
	results = lrs_index_store_search(store, "gobject signals", 10, 1, &error);
	g_assert_cmpuint(results->len, ==, 1);
	g_clear_pointer(&results, g_ptr_array_unref);
	/* FTS5 syntax in a query is just words */
	results = lrs_index_store_search(store, "\"signals\" OR title:(x", 10, 0, &error);
	g_assert_no_error(error);
	g_clear_pointer(&results, g_ptr_array_unref);

	/* saving again updates; a page saved on purpose stays so */
	g_assert_true(lrs_index_store_put(store, "web", "https://c.example/other", "Cooking", NULL,
	                                  "Beef and bacon.", LRS_INDEX_ORIGIN_SAVE, &error));
	g_assert_true(lrs_index_store_put(store, "web", "https://c.example/other", "Cooking", NULL,
	                                  "Beef, bacon and tallow.", LRS_INDEX_ORIGIN_AUTO, &error));
	g_assert_cmpint(lrs_index_store_count(store, &saved), ==, 3);
	g_assert_cmpint(saved, ==, 1);
	results = lrs_index_store_search(store, "tallow", 10, 0, &error);
	g_assert_cmpuint(results->len, ==, 1);
	g_assert_cmpstr(lrs_result_get_extra(g_ptr_array_index(results, 0), "saved"), ==, "yes");
	g_clear_pointer(&results, g_ptr_array_unref);
	results = lrs_index_store_search(store, "butter", 10, 0, &error);
	g_assert_cmpuint(results->len, ==, 0);
	g_clear_pointer(&results, g_ptr_array_unref);

	/* pruning by age and count touches automatic saves only */
	age_document(path, "https://a.example/signals", 1000);
	age_document(path, "https://c.example/other", 1000);
	g_assert_cmpint(lrs_index_store_prune(store, 86400, 0, &error), ==, 1);
	g_assert_false(lrs_index_store_has(store, "https://a.example/signals"));
	g_assert_true(lrs_index_store_has(store, "https://c.example/other"));
	g_assert_true(lrs_index_store_put(store, "web", "https://d.example/new", "New", NULL, "fresh",
	                                  LRS_INDEX_ORIGIN_AUTO, &error));
	age_document(path, "https://b.example/misc", 2000);
	g_assert_cmpint(lrs_index_store_prune(store, 0, 1, &error), ==, 1);
	g_assert_false(lrs_index_store_has(store, "https://b.example/misc"));
	g_assert_true(lrs_index_store_has(store, "https://d.example/new"));
	g_assert_no_error(error);

	/* forget: one URL, or a host with its subdomains (never by path) */
	g_assert_true(lrs_index_store_put(store, "web", "https://docs.example.org/x", "x", NULL, "x",
	                                  LRS_INDEX_ORIGIN_AUTO, &error));
	g_assert_true(lrs_index_store_put(store, "web", "https://example.org:8443/y", "y", NULL, "y",
	                                  LRS_INDEX_ORIGIN_SAVE, &error));
	g_assert_true(lrs_index_store_put(store, "web", "https://other.test/example.org/z", "z", NULL, "z",
	                                  LRS_INDEX_ORIGIN_AUTO, &error));
	g_assert_true(lrs_index_store_put(store, "web", "https://notexample.org/w", "w", NULL, "w",
	                                  LRS_INDEX_ORIGIN_AUTO, &error));
	g_assert_cmpint(lrs_index_store_forget(store, "Example.org", &error), ==, 2);
	g_assert_true(lrs_index_store_has(store, "https://other.test/example.org/z"));
	g_assert_true(lrs_index_store_has(store, "https://notexample.org/w"));
	g_assert_cmpint(lrs_index_store_forget(store, "https://d.example/new", &error), ==, 1);
	g_assert_cmpint(lrs_index_store_forget(store, "https://d.example/new", &error), ==, 0);
	g_assert_no_error(error);
	g_assert_cmpint(lrs_index_store_forget(store, "a/b", &error), ==, -1);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	/* purge: everything, and the text is gone from the file */
	g_assert_cmpint(lrs_index_store_purge(store, &error), ==, 3);
	g_assert_no_error(error);
	g_assert_cmpint(lrs_index_store_count(store, NULL), ==, 0);
	results = lrs_index_store_search(store, "tallow", 10, 0, &error);
	g_assert_cmpuint(results->len, ==, 0);
	{
		g_autofree gchar *bytes = NULL;
		gsize len = 0;

		g_assert_true(g_file_get_contents(path, &bytes, &len, NULL));
		g_assert_null(g_strstr_len(bytes, (gssize)len, "tallow"));
	}
}

/* A database from a newer libresearch is refused, not rewritten. */
static void
test_store_newer_schema(void)
{
	g_autofree gchar *path = db_path("newer.db");
	g_autoptr(LrsIndexStore) store = lrs_index_store_open(path, NULL);
	g_autoptr(GError) error = NULL;
	sqlite3 *db = NULL;

	g_assert_nonnull(store);
	g_clear_object(&store);
	g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_exec(db, "PRAGMA user_version=99", NULL, NULL, NULL), ==, SQLITE_OK);
	sqlite3_close(db);
	g_assert_null(lrs_index_store_open(path, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
	g_assert_nonnull(strstr(error->message, "newer"));
}

/* ------------------------------------------------------------------------ */
/* The module in a context                                                  */
/* ------------------------------------------------------------------------ */

/* Config text for the module with @extra lines under modules.index. */
static gchar *
module_yaml(
	LrsTestServer  *server,
	const gchar    *db,
	const gchar    *extra
){
	return g_strdup_printf(
		"search:\n  autocomplete: none\n  infoboxes: false\n"
		"safe_fetch:\n  allow_private: true\n"
		"engines:\n  fake:\n    categories: [web]\n    format: json\n    url: \"%s/fake?q={query}\"\n"
		"    results: results\n    fields: { url: url, title: title, snippet: snippet }\n"
		"modules:\n  index:\n    enabled: true\n    path: \"%s\"\n%s",
		lrs_test_server_base(server), db, extra != NULL ? extra : "");
}

static LrsTestServer *
page_server(void)
{
	LrsTestServer *server = lrs_test_server_new();
	g_autofree gchar *results = g_strdup_printf(
		"{\"results\":[{\"url\":\"%s/article\",\"title\":\"Understanding GObject\",\"snippet\":\"s\"}]}",
		lrs_test_server_base(server));

	lrs_test_server_add(server, "/fake", 200, "application/json", results);
	lrs_test_server_add_fixture(server, "/article", 200, "text/html; charset=utf-8", "pages/article.html");
	return server;
}

static LrsContext *
module_context(
	const gchar  *yaml
){
	g_autoptr(LrsConfig) config = lrs_test_config(yaml);
	g_autoptr(GError) error = NULL;
	LrsContext *context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_USER_ENGINES, &error);

	g_assert_no_error(error);
	return context;
}

/* Reads @url through the context (and so through page-read). */
static void
fetch_page(
	LrsContext   *context,
	const gchar  *url
){
	g_autoptr(LrsExtractResult) page = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	lrs_context_fetch_async(context, url, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	page = lrs_context_fetch_finish(context, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
}

/* Searches only the engine "index". */
static LrsSearchResponse *
search_index(
	LrsContext   *context,
	const gchar  *text
){
	g_autoptr(LrsSearchService) service = lrs_search_service_new(context);
	g_autoptr(LrsQuery) query = lrs_query_new(text);
	g_autoptr(GError) error = NULL;
	const gchar *ids[] = { "index", NULL };
	GAsyncResult *result = NULL;
	LrsSearchResponse *response;

	lrs_query_set_engines(query, ids);
	query->no_cache = TRUE;
	lrs_search_service_search_async(service, query, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(service, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	return response;
}

static gchar *
stats(
	LrsModule  *module
){
	gchar *text = NULL;

	g_signal_emit_by_name(module, "stats", &text);
	return text;
}

/* Capture, the engine and the action signals, end to end. */
static void
test_module_flow(void)
{
	g_autoptr(LrsTestServer) server = page_server();
	g_autofree gchar *db = db_path("module.db");
	g_autofree gchar *yaml = module_yaml(server, db, NULL);
	g_autoptr(LrsContext) context = module_context(yaml);
	g_autofree gchar *article = lrs_test_server_url(server, "/article");
	LrsModule *module = lrs_module_manager_find(lrs_context_get_modules(context), "index");
	LrsEngine *engine = lrs_context_get_engine(context, "index");
	g_autoptr(LrsSearchResponse) found = NULL;
	g_autoptr(LrsSearchResponse) gone = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	g_autofree gchar *on_purpose = NULL;
	LrsResult *hit;
	gint removed = -1;
	gboolean saved = FALSE;

	g_assert_nonnull(module);
	g_assert_true(lrs_module_is_active(module));
	g_assert_nonnull(engine);
	g_assert_true(lrs_engine_is_local(engine));
	g_assert_cmpstr(lrs_engine_get_source(engine), ==, "index");
	before = stats(module);
	g_assert_true(g_str_has_prefix(before, "0 pages (0 saved on purpose) in "));

	/* auto_save: reading the page saves it */
	fetch_page(context, article);
	after = stats(module);
	g_assert_true(g_str_has_prefix(after, "1 page (0 saved on purpose)"));

	/* the engine finds it, tagged "index", through the search service */
	found = search_index(context, "object system");
	g_assert_cmpuint(found->results->len, ==, 1);
	hit = g_ptr_array_index(found->results, 0);
	g_assert_cmpstr(hit->url, ==, article);
	g_assert_cmpstr(hit->title, ==, "Understanding GObject");
	g_assert_true(lrs_result_has_engine(hit, "index"));
	g_assert_cmpint(((LrsEngineStatus *)g_ptr_array_index(found->statuses, 0))->state, ==,
	                LRS_ENGINE_STATE_OK);

	/* forget, then nothing; save-page saves on purpose */
	g_signal_emit_by_name(module, "forget", article, &removed);
	g_assert_cmpint(removed, ==, 1);
	gone = search_index(context, "object system");
	g_assert_cmpuint(gone->results->len, ==, 0);
	g_assert_cmpint(((LrsEngineStatus *)g_ptr_array_index(gone->statuses, 0))->state, ==,
	                LRS_ENGINE_STATE_EMPTY);
	{
		g_autoptr(LrsExtractResult) page = NULL;
		GAsyncResult *result = NULL;

		lrs_context_fetch_async(context, article, NULL, lrs_test_store_result, &result);
		lrs_test_wait(&result);
		page = lrs_context_fetch_finish(context, result, NULL);
		g_object_unref(result);
		g_signal_emit_by_name(module, "save-page", page, &saved);
	}
	g_assert_true(saved);
	on_purpose = stats(module);
	g_assert_true(g_str_has_prefix(on_purpose, "1 page (1 saved on purpose)"));
	g_signal_emit_by_name(module, "purge", &removed);
	g_assert_cmpint(removed, ==, 1);
}

/* LQL: fetch personal_index and in_personal_index(). */
static void
test_module_lql(void)
{
	g_autoptr(LrsTestServer) server = page_server();
	g_autofree gchar *db = db_path("lql.db");
	g_autofree gchar *yaml = module_yaml(server, db, NULL);
	g_autoptr(LrsContext) context = module_context(yaml);
	g_autofree gchar *article = lrs_test_server_url(server, "/article");
	g_autofree gchar *text = NULL;
	g_autoptr(LrsLqlResult) found = NULL;
	g_autoptr(LrsLqlResult) flags = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	static const gchar * const bad[] = {
		"fetch personal_index",
		"fetch personal_index, match: \"\"",
		"fetch personal_index, match: \"x\", limit: 0",
		"fetch personal_index, match: \"x\", colour: 1",
		NULL
	};
	guint i;

	fetch_page(context, article);

	/* the index's matches as search rows */
	lrs_lql_run_async(context, "fetch personal_index, match: \"object system\" | fields url, title, saved = extra.saved",
	                  NULL, NULL, FALSE, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	found = lrs_lql_run_finish(context, result, &error);
	g_clear_object(&result);
	g_assert_no_error(error);
	g_assert_cmpuint(lql_table_get_n_rows(found->table), ==, 1);
	g_assert_cmpstr(lql_value_get_string(lql_record_get(lql_table_get_row(found->table, 0), "url")), ==, article);
	g_assert_cmpstr(lql_value_get_string(lql_record_get(lql_table_get_row(found->table, 0), "title")), ==,
	                "Understanding GObject");

	/* in_personal_index: the row's url, or an argument */
	text = g_strdup_printf("data [{url: \"%s\"}, {url: \"https://nowhere.example/\"}] "
	                       "| fields here = in_personal_index(), there = in_personal_index(\"https://x.example/\")",
	                       article);
	lrs_lql_run_async(context, text, NULL, NULL, FALSE, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	flags = lrs_lql_run_finish(context, result, &error);
	g_clear_object(&result);
	g_assert_no_error(error);
	g_assert_true(lql_value_get_boolean(lql_record_get(lql_table_get_row(flags->table, 0), "here")));
	g_assert_false(lql_value_get_boolean(lql_record_get(lql_table_get_row(flags->table, 1), "here")));
	g_assert_false(lql_value_get_boolean(lql_record_get(lql_table_get_row(flags->table, 0), "there")));

	/* parameters are checked */
	for (i = 0; bad[i] != NULL; i++) {
		g_autoptr(LrsLqlResult) none = NULL;
		g_autoptr(GError) bad_error = NULL;

		lrs_lql_run_async(context, bad[i], NULL, NULL, FALSE, NULL, lrs_test_store_result, &result);
		lrs_test_wait(&result);
		none = lrs_lql_run_finish(context, result, &bad_error);
		g_clear_object(&result);
		g_assert_null(none);
		g_assert_error(bad_error, LQL_ERROR, LQL_ERROR_ARGUMENT);
	}
}

/* auto_save: false and exclude keep pages out. */
static void
test_module_not_saved(void)
{
	g_autoptr(LrsTestServer) server = page_server();
	g_autofree gchar *article = lrs_test_server_url(server, "/article");
	g_autofree gchar *db_off = db_path("off.db");
	g_autofree gchar *db_ex = db_path("excluded.db");
	g_autofree gchar *yaml_off = module_yaml(server, db_off, "    auto_save: false\n");
	g_autofree gchar *yaml_ex = module_yaml(server, db_ex, "    exclude: [127.0.0.1]\n");
	g_autoptr(LrsContext) off = module_context(yaml_off);
	g_autoptr(LrsContext) ex = module_context(yaml_ex);
	g_autofree gchar *off_stats = NULL;
	g_autofree gchar *ex_stats = NULL;

	fetch_page(off, article);
	fetch_page(ex, article);
	off_stats = stats(lrs_module_manager_find(lrs_context_get_modules(off), "index"));
	ex_stats = stats(lrs_module_manager_find(lrs_context_get_modules(ex), "index"));
	g_assert_true(g_str_has_prefix(off_stats, "0 pages"));
	g_assert_true(g_str_has_prefix(ex_stats, "0 pages"));
}

/* Bad configuration and public instances keep the module inactive. */
static void
test_module_refusals(void)
{
	static const struct { const gchar *yaml; const gchar *message; } cases[] = {
		{ "modules:\n  index:\n    enabled: true\n    colour: 1\n", "unknown key 'colour'" },
		{ "modules:\n  index:\n    enabled: true\n    exclude: example.org\n", "must be a list" },
		{ "modules:\n  index:\n    enabled: true\n    exclude: [\"a/b\"]\n", "not a host name" },
		{ "modules:\n  index:\n    enabled: true\n    results: 0\n", "results" },
		{ "server:\n  public: true\nmodules:\n  index:\n    enabled: true\n", "allow_public" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LrsContext) context = module_context(cases[i].yaml);
		LrsModule *module = lrs_module_manager_find(lrs_context_get_modules(context), "index");
		const gchar * const *errors = lrs_module_manager_get_errors(lrs_context_get_modules(context));
		gboolean named = FALSE;
		guint j;

		g_assert_nonnull(module);
		g_assert_false(lrs_module_is_active(module));
		g_assert_null(lrs_context_get_engine(context, "index"));
		for (j = 0; errors[j] != NULL; j++)
			named |= strstr(errors[j], cases[i].message) != NULL;
		if (!named)
			g_error("case %u: no error naming '%s'", i, cases[i].message);
	}
	/* not enabled: not loaded as active, and nothing is created */
	{
		g_autoptr(LrsContext) context = module_context(NULL);
		LrsModule *module = lrs_module_manager_find(lrs_context_get_modules(context), "index");

		g_assert_true(module == NULL || !lrs_module_is_active(module));
		g_assert_null(lrs_context_get_engine(context, "index"));
	}
}

/* `libresearch index`: stats, add, forget and purge, as a subprocess. */
static void
test_cli(void)
{
	g_autoptr(LrsTestServer) server = page_server();
	g_autofree gchar *article = lrs_test_server_url(server, "/article");
	g_autofree gchar *db = db_path("cli.db");
	g_autofree gchar *yaml = module_yaml(server, db, NULL);
	g_autofree gchar *config = g_build_filename(g_get_user_config_dir(), "index-cli.yaml", NULL);
	g_autofree gchar *cli = g_build_filename(LRS_TEST_BUILDDIR, "libresearch", NULL);
	static const struct { const gchar *action; const gchar *expect; gint status; } steps[] = {
		{ "stats", "0 pages (0 saved on purpose)", 0 },
		{ "add", "saved http", 0 },
		{ "stats", "1 page (1 saved on purpose)", 0 },
		{ "forget", "removed 1 page", 0 },
		{ "purge", "removed 0 pages", 0 },
		{ "explode", "unknown index action", 2 },
	};
	guint i;

	g_assert_cmpint(g_mkdir_with_parents(g_get_user_config_dir(), 0700), ==, 0);
	g_assert_true(g_file_set_contents(config, yaml, -1, NULL));
	for (i = 0; i < G_N_ELEMENTS(steps); i++) {
		const gchar *argv[] = { cli, "-c", config, "index", steps[i].action, NULL, NULL };
		g_autofree gchar *out = NULL;
		g_autofree gchar *err = NULL;
		gint status = -1;
		GMainContext *ctx = g_main_context_default();
		GPid pid;
		gint out_fd;
		gint err_fd;
		g_autoptr(GError) error = NULL;

		if (g_strcmp0(steps[i].action, "add") == 0 || g_strcmp0(steps[i].action, "forget") == 0)
			argv[5] = article;
		/* the fixture server runs on this process's main context: spawn
		 * asynchronously and iterate it while the CLI works */
		g_assert_true(g_spawn_async_with_pipes(NULL, (gchar **)argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL,
		                                       &pid, NULL, &out_fd, &err_fd, &error));
		g_assert_no_error(error);
		{
			g_autoptr(GIOChannel) out_ch = g_io_channel_unix_new(out_fd);
			g_autoptr(GIOChannel) err_ch = g_io_channel_unix_new(err_fd);
			gboolean exited = FALSE;
			gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

			g_io_channel_set_close_on_unref(out_ch, TRUE);
			g_io_channel_set_close_on_unref(err_ch, TRUE);
			while (!exited) {
				gint wstatus = 0;

				g_assert_cmpint(g_get_monotonic_time(), <, deadline);
				if (waitpid(pid, &wstatus, WNOHANG) == pid) {
					exited = TRUE;
					status = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1;
				} else {
					g_main_context_iteration(ctx, FALSE);
					g_usleep(2000);
				}
			}
			g_io_channel_read_to_end(out_ch, &out, NULL, NULL);
			g_io_channel_read_to_end(err_ch, &err, NULL, NULL);
			g_spawn_close_pid(pid);
		}
		if (status != steps[i].status ||
		    (strstr(out != NULL ? out : "", steps[i].expect) == NULL &&
		     strstr(err != NULL ? err : "", steps[i].expect) == NULL))
			g_error("index %s: status %d, out '%s', err '%s'", steps[i].action, status, out, err);
	}
}

/* ------------------------------------------------------------------------ */
/* The save button                                                          */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LrsTestServer  *server;
	WebApp         *app;
	gchar          *base;
} Fixture;

static void
fixture_setup(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *db = db_path(data != NULL ? "web-button.db" : "web-plain.db");
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *path = g_build_filename(g_get_user_config_dir(), "index-test.yaml", NULL);
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	f->server = page_server();
	yaml = module_yaml(f->server, db, data);
	g_assert_cmpint(g_mkdir_with_parents(g_get_user_config_dir(), 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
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

/* save_button: a form per result; saving reads the page; then "saved". */
static void
test_save_button(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *saved = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *bad = NULL;
	g_autofree gchar *css = NULL;
	g_autofree gchar *api = NULL;
	g_autofree gchar *article = lrs_test_server_url(f->server, "/article");
	g_autofree gchar *encoded = g_uri_escape_string(article, NULL, FALSE);
	g_autofree gchar *form = g_strdup_printf("url=%s", encoded);

	(void)data;
	g_assert_cmpuint(request(f, "GET", "/search?q=gobject&engines=fake", NULL, &page), ==, 200);
	g_assert_nonnull(strstr(page, "<form class=\"index-save\" method=\"post\" action=\"/x/index/save\" "
	                              "hx-post=\"/x/index/save\" hx-swap=\"outerHTML\">"));
	g_assert_null(strstr(page, "class=\"index-saved\""));
	g_assert_cmpuint(request(f, "GET", "/static/themes.css", NULL, &css), ==, 200);
	g_assert_nonnull(strstr(css, "/* from module index */"));

	g_assert_cmpuint(request(f, "POST", "/x/index/save", form, &saved), ==, 200);
	g_assert_nonnull(strstr(saved, "class=\"index-saved\""));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/article"), ==, 1);

	/* the result now reads "saved", and the index answers the search too */
	g_assert_cmpuint(request(f, "GET", "/search?q=gobject&engines=fake,index", NULL, &again), ==, 200);
	g_assert_nonnull(strstr(again, "class=\"index-saved\""));
	g_assert_null(strstr(again, "class=\"index-save\""));
	g_assert_cmpuint(request(f, "GET", "/api/v1/search?q=object+system&engines=index", NULL, &api), ==, 200);
	g_assert_nonnull(strstr(api, "\"saved\" : \"yes\""));

	/* refusals: no URL, not http(s), GET */
	g_assert_cmpuint(request(f, "POST", "/x/index/save", "url=javascript%3Aalert(1)", &bad), ==, 400);
	g_assert_nonnull(strstr(bad, "not saved"));
	g_assert_cmpuint(request(f, "POST", "/x/index/save", "x=1", NULL), ==, 400);
	g_assert_cmpuint(request(f, "GET", "/x/index/save?url=x", NULL, NULL), ==, 405);
}

/* Without save_button: no form, and the action is refused. */
static void
test_no_save_button(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;

	(void)data;
	g_assert_cmpuint(request(f, "GET", "/search?q=gobject&engines=fake", NULL, &page), ==, 200);
	g_assert_null(strstr(page, "index-save"));
	g_assert_cmpuint(request(f, "POST", "/x/index/save", "url=https%3A%2F%2Fa.example%2F", NULL), ==, 404);
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	/* the refusal cases are logged as module warnings by design */
	lrs_test_allow_warnings();
	g_test_add_func("/index/match-query", test_match_query);
	g_test_add_func("/index/store", test_store);
	g_test_add_func("/index/store-newer-schema", test_store_newer_schema);
	g_test_add_func("/index/module-flow", test_module_flow);
	g_test_add_func("/index/module-lql", test_module_lql);
	g_test_add_func("/index/module-not-saved", test_module_not_saved);
	g_test_add_func("/index/module-refusals", test_module_refusals);
	g_test_add_func("/index/cli", test_cli);
	g_test_add("/index/save-button", Fixture, "    save_button: true\n", fixture_setup, test_save_button,
	           fixture_teardown);
	g_test_add("/index/no-save-button", Fixture, NULL, fixture_setup, test_no_save_button, fixture_teardown);
	return g_test_run();
}
