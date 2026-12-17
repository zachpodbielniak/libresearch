/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-reader.c - the reader: adapters, the sanitizer, renderers, limits */

#include "support/lrs-test-support.h"

#include <string.h>

/*
 * Every adapter reads a fixture from tests/fixtures/reader/ served by the
 * local mock server: API base URLs (reader.stackexchange_api,
 * reader.github_api, reader.arxiv_api) point at it, and reader.sites maps
 * its address to the page-reading adapters. Records are compared with
 * the files in tests/golden/reader/ after the server's address is replaced by
 * "http://mock" (LRS_UPDATE_GOLDEN=1 rewrites them).
 */

typedef struct
{
	LrsTestServer  *server;
	LrsContext     *context;
	gchar          *base;      /* http://127.0.0.1:PORT */
} Fixture;

static void
fixture_set_up(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *yaml = NULL;

	(void)data;
	f->server = lrs_test_server_new();
	f->base = g_strdup(lrs_test_server_base(f->server));
	if (g_str_has_suffix(f->base, "/"))
		f->base[strlen(f->base) - 1] = '\0';
	yaml = g_strdup_printf(
		"safe_fetch:\n  allow_private: true\n"
		"reader:\n"
		"  cache_ttl: 0\n"
		"  stackexchange_api: %s/se\n"
		"  github_api: %s/gh\n"
		"  arxiv_api: %s/arxiv\n"
		"  sites: [\"mediawiki=127.0.0.1/w/api.php\", \"recipe=127.0.0.1\", \"mdn=127.0.0.1\", "
		"\"man7=127.0.0.1\", \"reddit=127.0.0.1\", \"forgejo=localhost\"]\n",
		f->base, f->base, f->base);
	f->context = lrs_test_context(yaml);
}

static void
fixture_tear_down(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	g_clear_object(&f->context);
	lrs_test_server_free(f->server);
	g_free(f->base);
}

/* Reads @url; returns the record or NULL with @error set. */
static JsonNode *
read_page(
	Fixture         *f,
	const gchar     *url,
	LrsReaderFlags   flags,
	GError         **error
){
	GAsyncResult *result = NULL;
	JsonNode *page;

	lrs_reader_read_async(f->context, url, flags, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	page = lrs_reader_read_finish(f->context, result, error);
	g_object_unref(result);
	return page;
}

static void
check_golden(
	Fixture      *f,
	const gchar  *name,
	JsonNode     *page
){
	g_autofree gchar *raw = lrs_json_to_string(page, TRUE);
	g_auto(GStrv) parts = g_strsplit(raw, f->base, -1);
	g_autofree gchar *text = g_strjoinv("http://mock", parts);
	g_autofree gchar *path = g_build_filename(LRS_TEST_SRCDIR, "golden", "reader", name, NULL);
	g_autofree gchar *expected = NULL;

	if (g_strcmp0(g_getenv("LRS_UPDATE_GOLDEN"), "1") == 0) {
		g_assert_true(g_file_set_contents(path, text, -1, NULL));
		return;
	}
	if (!g_file_get_contents(path, &expected, NULL, NULL))
		g_error("missing golden file %s (run with LRS_UPDATE_GOLDEN=1)", path);
	g_assert_cmpstr(text, ==, expected);
}

static const gchar *
member(
	JsonNode     *page,
	const gchar  *name
){
	JsonObject *o = json_node_get_object(page);

	if (!json_object_has_member(o, name) || json_object_get_null_member(o, name))
		return NULL;
	return json_object_get_string_member(o, name);
}

/* ------------------------------------------------------------------------ */
/* Matching                                                                 */
/* ------------------------------------------------------------------------ */

static void
test_match(void)
{
	g_autoptr(LrsConfig) config = lrs_test_config(NULL);
	g_autoptr(LrsConfig) narrow = lrs_test_config("reader:\n  adapters: [\"arxiv\"]\n");
	g_autoptr(LrsConfig) off = lrs_test_config("reader:\n  enabled: false\n");
	g_autoptr(LrsConfig) public = lrs_test_config("server:\n  public: true\n");
	g_autoptr(LrsConfig) public_ok = lrs_test_config("server:\n  public: true\nreader:\n  allow_public: true\n");
	static const struct { const gchar *url; const gchar *adapter; } cases[] = {
		{ "https://en.wikipedia.org/wiki/Tallow", "mediawiki" },
		{ "https://de.m.wikipedia.org/wiki/Talg", "mediawiki" },
		{ "https://wiki.archlinux.org/title/Systemd", "mediawiki" },
		{ "https://en.wikipedia.org/wiki/Special:Random", NULL },
		{ "https://en.wikipedia.org/wiki/File%3ATallow.jpg", NULL },
		{ "https://en.wikipedia.org/wiki/User_talk:Someone", NULL },
		{ "https://en.wikipedia.org/wiki/2001:_A_Space_Odyssey", "mediawiki" },
		{ "https://en.wikipedia.org/wiki/2001%3A_A_Space_Odyssey", "mediawiki" },
		{ "https://en.wikipedia.org/wiki/Re:Zero", "mediawiki" },
		{ "https://en.wikipedia.org/w/index.php?title=Tallow", "mediawiki" },
		{ "https://en.wikipedia.org/w/index.php?title=Tallow&action=edit", NULL },
		{ "https://stackoverflow.com/questions/1642028/what-is-the-operator", "stackexchange" },
		{ "https://unix.stackexchange.com/q/12345", "stackexchange" },
		{ "https://superuser.com/a/99", "stackexchange" },
		{ "https://stackoverflow.com/tags/c", NULL },
		{ "https://github.com/neovim/neovim", "forge" },
		{ "https://github.com/neovim/neovim/issues/1", "forge" },
		{ "https://github.com/settings/profile", NULL },
		{ "https://github.com/neovim/neovim/blob/master/CONTRIBUTING.md", NULL },
		{ "https://github.com/neovim/neovim/wiki", NULL },
		{ "https://github.com/neovim/neovim/issues", NULL },
		{ "https://gitlab.com/gitlab-org/gitlab-runner", "forge" },
		{ "https://gitlab.com/gitlab-org/gitlab-runner/-/blob/main/README.md", NULL },
		{ "https://gitlab.com/gitlab-org/gitlab-runner/-/issues/5", "forge" },
		{ "https://codeberg.org/forgejo/forgejo", "forge" },
		{ "https://arxiv.org/abs/1706.03762", "arxiv" },
		{ "https://arxiv.org/pdf/1706.03762v7", "arxiv" },
		{ "https://man7.org/linux/man-pages/man2/open.2.html", "man7" },
		{ "https://developer.mozilla.org/en-US/docs/Web/HTTP", "mdn" },
		{ "https://www.reddit.com/r/linux/comments/abc/title/", "reddit" },
		{ "https://old.reddit.com/r/linux/", NULL },
		{ "https://www.seriouseats.com/steak", "recipe" },
		{ "https://example.org/", NULL },
		{ "ftp://en.wikipedia.org/wiki/Tallow", NULL },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
		g_assert_cmpstr(lrs_reader_match(config, cases[i].url), ==, cases[i].adapter);
	/* reader.adapters picks the adapters; reader.enabled turns all off */
	g_assert_null(lrs_reader_match(narrow, "https://en.wikipedia.org/wiki/Tallow"));
	g_assert_cmpstr(lrs_reader_match(narrow, "https://arxiv.org/abs/1"), ==, "arxiv");
	g_assert_null(lrs_reader_match(off, "https://en.wikipedia.org/wiki/Tallow"));
	/* public instances read only with reader.allow_public */
	g_assert_true(lrs_reader_can_read(config, "https://en.wikipedia.org/wiki/Tallow"));
	g_assert_false(lrs_reader_can_read(public, "https://en.wikipedia.org/wiki/Tallow"));
	g_assert_true(lrs_reader_can_read(public_ok, "https://en.wikipedia.org/wiki/Tallow"));
	{
		g_autoptr(GPtrArray) ids = lrs_reader_list_adapters();

		g_assert_cmpuint(ids->len, ==, 9);
		g_assert_cmpstr(g_ptr_array_index(ids, ids->len - 1), ==, "generic");
		g_assert_nonnull(lrs_reader_adapter_describe("recipe"));
		g_assert_null(lrs_reader_adapter_describe("nope"));
	}
}

/* ------------------------------------------------------------------------ */
/* Adapters                                                                 */
/* ------------------------------------------------------------------------ */

static void
test_mediawiki(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *text = NULL;

	(void)data;
	lrs_test_server_add_fixture(f->server, "/w/api.php", 200, "application/json", "reader/mediawiki.json");
	url = g_strdup_printf("%s/wiki/Tallow", f->base);
	page = read_page(f, url, LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(page, "kind"), ==, "article");
	g_assert_cmpstr(member(page, "title"), ==, "Tallow");
	check_golden(f, "mediawiki.json", page);

	/* the furniture and anything active is gone; the infobox is facts */
	text = lrs_json_to_string(page, FALSE);
	g_assert_null(strstr(text, "alert"));
	g_assert_null(strstr(text, "evil"));
	g_assert_null(strstr(text, "javascript:"));
	g_assert_null(strstr(text, "navigation"));
	g_assert_null(strstr(text, "[edit]"));
	g_assert_null(strstr(text, "[1]"));
	g_assert_nonnull(strstr(text, "\"Melting point\":\"40\xe2\x80\x93" "45 \xc2\xb0" "C\""));
	g_assert_nonnull(strstr(text, "Soap: bars; flakes"));
}

static void
test_stackexchange(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	JsonArray *answers;

	(void)data;
	lrs_test_server_add_fixture(f->server, "/se/questions/42", 200, "application/json", "reader/se-question.json");
	lrs_test_server_add_fixture(f->server, "/se/questions/42/answers", 200, "application/json",
	                            "reader/se-answers.json");
	page = read_page(f, "https://stackoverflow.com/questions/42/what-is-the-operator", LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(page, "kind"), ==, "qa");
	g_assert_cmpstr(member(page, "title"), ==, "What is the '-->' operator?");
	g_assert_cmpstr(member(page, "author"), ==, "Asker & Co");
	/* the accepted answer first, though it has fewer votes */
	answers = json_object_get_array_member(json_node_get_object(page), "answers");
	g_assert_cmpuint(json_array_get_length(answers), ==, 2);
	g_assert_true(json_object_get_boolean_member(json_array_get_object_element(answers, 0), "accepted"));
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(answers, 0), "author"), ==, "First");
	check_golden(f, "stackexchange.json", page);

	/* /a/ID asks which question the answer belongs to */
	lrs_test_server_add(f->server, "/se/answers/101", 200, "application/json",
	                    "{\"items\": [{\"answer_id\": 101, \"question_id\": 42}]}");
	g_clear_pointer(&page, json_node_unref);
	page = read_page(f, "https://stackoverflow.com/a/101", LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/se/answers/101"), ==, 1);
	g_assert_cmpstr(member(page, "kind"), ==, "qa");
}

static void
test_recipe(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	g_autofree gchar *url = NULL;
	JsonObject *recipe;

	(void)data;
	lrs_test_server_add_fixture(f->server, "/recipe.html", 200, "text/html; charset=utf-8", "reader/recipe.html");
	url = g_strdup_printf("%s/recipe.html", f->base);
	page = read_page(f, url, LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(page, "kind"), ==, "recipe");
	g_assert_cmpstr(member(page, "site"), ==, "Meat Kitchen");
	recipe = json_object_get_object_member(json_node_get_object(page), "recipe");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(recipe, "ingredients")), ==, 3);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(recipe, "steps")), ==, 3);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(recipe, "times"), "total"), ==,
	                "1 h 30 min");
	/* the page's life story is not the recipe */
	{
		g_autofree gchar *text = lrs_json_to_string(page, FALSE);

		g_assert_null(strstr(text, "grandmother"));
	}
	check_golden(f, "recipe.json", page);
}

static void
test_generic(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *text = NULL;

	(void)data;
	lrs_test_server_add_fixture(f->server, "/post.html", 200, "text/html", "reader/article.html");
	url = g_strdup_printf("%s/post.html", f->base);

	/* search rows never read unknown sites; one asked-for page may */
	page = read_page(f, "https://example.org/post.html", LRS_READER_FLAG_NONE, &error);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_NOT_FOUND);
	g_assert_null(page);
	g_clear_error(&error);
	page = read_page(f, url, LRS_READER_FLAG_ANY_PAGE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(page, "kind"), ==, "article");
	g_assert_cmpstr(member(page, "title"), ==, "Rendering Tallow & Suet at Home");
	g_assert_cmpstr(member(page, "site"), ==, "Fat Blog");
	g_assert_cmpstr(member(page, "author"), ==, "Sam Suet");
	text = lrs_json_to_string(page, FALSE);
	g_assert_null(strstr(text, "tracker"));
	g_assert_null(strstr(text, "Share this"));
	g_assert_null(strstr(text, "Site header"));
	g_assert_nonnull(strstr(text, "/img/jar.jpg"));
	g_assert_null(strstr(text, "data:image"));
}

static void
test_forge(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	g_autoptr(JsonNode) issue = NULL;
	JsonObject *thread;

	(void)data;
	lrs_test_server_add_fixture(f->server, "/gh/repos/o/r", 200, "application/json", "reader/github-repo.json");
	lrs_test_server_add_fixture(f->server, "/gh/repos/o/r/readme", 200, "application/json",
	                            "reader/github-readme.json");
	lrs_test_server_add_fixture(f->server, "/gh/repos/o/r/issues/7", 200, "application/json",
	                            "reader/github-issue.json");
	lrs_test_server_add_fixture(f->server, "/gh/repos/o/r/issues/7/comments", 200, "application/json",
	                            "reader/github-comments.json");
	page = read_page(f, "https://github.com/o/r", LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(page, "kind"), ==, "readme");
	g_assert_cmpstr(member(page, "license"), ==, "AGPL-3.0");
	check_golden(f, "github-readme.json", page);

	issue = read_page(f, "https://github.com/o/r/issues/7", LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(issue, "kind"), ==, "issue");
	thread = json_object_get_object_member(json_node_get_object(issue), "thread");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(thread, "comments")), ==, 2);
	check_golden(f, "github-issue.json", issue);
}

static void
test_arxiv(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;

	(void)data;
	lrs_test_server_add_fixture(f->server, "/arxiv", 200, "application/atom+xml", "reader/arxiv.xml");
	page = read_page(f, "https://arxiv.org/abs/1706.03762", LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(page, "kind"), ==, "paper");
	g_assert_cmpstr(member(page, "title"), ==, "Attention Is All You Need");
	check_golden(f, "arxiv.json", page);

	/* an empty feed is "no such paper" */
	lrs_test_server_add(f->server, "/arxiv", 200, "application/atom+xml",
	                    "<feed xmlns=\"http://www.w3.org/2005/Atom\"></feed>");
	g_clear_pointer(&page, json_node_unref);
	page = read_page(f, "https://arxiv.org/abs/0000.00000", LRS_READER_FLAG_NONE, &error);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_NOT_FOUND);
}

static void
test_mdn_man7_reddit(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) mdn = NULL;
	g_autoptr(JsonNode) man = NULL;
	g_autoptr(JsonNode) thread = NULL;
	g_autofree gchar *mdn_url = g_strdup_printf("%s/en-US/docs/Web/CSP", f->base);
	g_autofree gchar *man_url = g_strdup_printf("%s/linux/man-pages/man2/open.2.html", f->base);
	g_autofree gchar *reddit_url = g_strdup_printf("%s/r/carnivore/comments/abc/tallow/", f->base);
	g_autofree gchar *man_text = NULL;
	JsonArray *comments;

	(void)data;
	lrs_test_server_add_fixture(f->server, "/en-US/docs/Web/CSP/index.json", 200, "application/json", "reader/mdn.json");
	lrs_test_server_add_fixture(f->server, "/linux/man-pages/man2/open.2.html", 200, "text/html", "reader/man7.html");
	lrs_test_server_add_fixture(f->server, "/r/carnivore/comments/abc/tallow/.json", 200, "application/json",
	                            "reader/reddit.json");

	mdn = read_page(f, mdn_url, LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(mdn, "adapter"), ==, "mdn");
	check_golden(f, "mdn.json", mdn);

	man = read_page(f, man_url, LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(man, "title"), ==, "open(2)");
	man_text = lrs_reader_render_text(man);
	g_assert_null(strstr(man_text, "COLOPHON"));
	g_assert_null(strstr(man_text, "training"));
	check_golden(f, "man7.json", man);

	thread = read_page(f, reddit_url, LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(member(thread, "kind"), ==, "thread");
	comments = json_object_get_array_member(
		json_object_get_object_member(json_node_get_object(thread), "thread"), "comments");
	/* reader.reddit_depth (3) keeps all three levels; "more" stubs go */
	g_assert_cmpuint(json_array_get_length(comments), ==, 3);
	g_assert_cmpint(json_object_get_int_member(json_array_get_object_element(comments, 2), "depth"), ==, 2);
	check_golden(f, "reddit.json", thread);
}

/* ------------------------------------------------------------------------ */
/* Limits and failures                                                      */
/* ------------------------------------------------------------------------ */

static void
test_failures(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	g_autoptr(LrsContext) public = lrs_test_context("server:\n  public: true\n");
	g_autoptr(LrsContext) off = lrs_test_context("reader:\n  enabled: false\n");
	GAsyncResult *result = NULL;

	(void)data;
	/* an API error keeps its kind */
	lrs_test_server_add(f->server, "/se/questions/43", 404, "application/json", "{}");
	page = read_page(f, "https://stackoverflow.com/questions/43", LRS_READER_FLAG_NONE, &error);
	g_assert_null(page);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_HTTP);
	g_clear_error(&error);

	/* not a URL */
	page = read_page(f, "javascript:alert(1)", LRS_READER_FLAG_ANY_PAGE, &error);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	/* off, and public without reader.allow_public */
	lrs_reader_read_async(public, "https://en.wikipedia.org/wiki/Tallow", LRS_READER_FLAG_NONE, NULL,
	                      lrs_test_store_result, &result);
	lrs_test_wait(&result);
	page = lrs_reader_read_finish(public, result, &error);
	g_object_unref(result);
	result = NULL;
	g_assert_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
	g_clear_error(&error);
	lrs_reader_read_async(off, "https://en.wikipedia.org/wiki/Tallow", LRS_READER_FLAG_NONE, NULL,
	                      lrs_test_store_result, &result);
	lrs_test_wait(&result);
	page = lrs_reader_read_finish(off, result, &error);
	g_object_unref(result);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
}

static void
test_timeout(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *url = NULL;
	GAsyncResult *result = NULL;

	lrs_test_server_add(server, "/slow.html", 200, "text/html", "<p>late</p>");
	lrs_test_server_set_delay(server, "/slow.html", 3000);
	yaml = g_strdup("safe_fetch:\n  allow_private: true\nreader:\n  cache_ttl: 0\n  timeout_ms: 1000\n");
	context = lrs_test_context(yaml);
	url = lrs_test_server_url(server, "/slow.html");
	lrs_reader_read_async(context, url, LRS_READER_FLAG_ANY_PAGE, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	page = lrs_reader_read_finish(context, result, &error);
	g_object_unref(result);
	g_assert_null(page);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_TIMEOUT);
}

/* the record is cached under the adapter and URL; fresh skips the cache */
static void
test_cache(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *url = NULL;
	guint round;

	lrs_test_server_add_fixture(server, "/p.html", 200, "text/html", "reader/article.html");
	yaml = g_strdup("safe_fetch:\n  allow_private: true\nreader:\n  cache_ttl: 600\n");
	context = lrs_test_context(yaml);
	if (lrs_context_get_cache(context) == NULL) {
		g_test_skip("no cache in this environment");
		return;
	}
	url = lrs_test_server_url(server, "/p.html");
	for (round = 0; round < 3; round++) {
		GAsyncResult *result = NULL;
		g_autoptr(JsonNode) page = NULL;

		lrs_reader_read_async(context, url, LRS_READER_FLAG_ANY_PAGE | (round == 2 ? LRS_READER_FLAG_NO_CACHE : 0),
		                      NULL, lrs_test_store_result, &result);
		lrs_test_wait(&result);
		page = lrs_reader_read_finish(context, result, &error);
		g_object_unref(result);
		g_assert_no_error(error);
		g_assert_nonnull(page);
	}
	g_assert_cmpuint(lrs_test_server_hits(server, "/p.html"), ==, 2);
}

/* ------------------------------------------------------------------------ */
/* Rendering                                                                */
/* ------------------------------------------------------------------------ */

static gchar *
proxy_image(
	const gchar  *url,
	gpointer      user_data
){
	(void)user_data;
	return g_strconcat("/proxy?url=", url, NULL);
}

static JsonNode *
hostile_page(void)
{
	g_autoptr(GError) error = NULL;
	JsonNode *node = json_from_string(
		"{\"schema\": \"libresearch.page/1\", \"kind\": \"article\", \"adapter\": \"generic\", "
		"\"site\": \"<b>Evil</b>\", \"url\": \"javascript:alert(1)\", \"title\": \"<script>x()</script>\", "
		"\"summary\": null, \"author\": \"a\\\"b\", \"published\": \"2025-01-02T03:04:05Z\", \"license\": null, "
		"\"attribution\": null, \"image\": \"https://img.example/a.png\", \"facts\": {\"k<\": \"v>\"}, "
		"\"truncated\": false, \"sections\": [{\"heading\": \"* not a heading\", \"level\": 2, \"blocks\": ["
		"{\"type\": \"paragraph\", \"text\": \"#+begin_src evil\"}, "
		"{\"type\": \"code\", \"lang\": \"sh\", \"text\": \"* star\\n#+end_src\\nok\"}, "
		"{\"type\": \"image\", \"src\": \"javascript:alert(2)\", \"alt\": \"x\"}, "
		"{\"type\": \"table\", \"header\": true, \"rows\": [[\"a|b\", \"c\"], [\"1\", \"2\"]]}, "
		"{\"type\": \"list\", \"ordered\": true, \"items\": [\"one\", \"two\"]}]}]}", &error);

	g_assert_no_error(error);
	return node;
}

static void
test_render(void)
{
	g_autoptr(JsonNode) page = hostile_page();
	g_autofree gchar *html = lrs_reader_render_html(page, proxy_image, NULL);
	g_autofree gchar *org = lrs_reader_render_org(page);
	g_autofree gchar *text = lrs_reader_render_text(page);

	/* HTML: everything escaped, javascript: neither linked nor loaded */
	g_assert_null(strstr(html, "<script>"));
	g_assert_nonnull(strstr(html, "&lt;script&gt;x()&lt;/script&gt;"));
	g_assert_nonnull(strstr(html, "&lt;b&gt;Evil&lt;/b&gt;"));
	g_assert_null(strstr(html, "javascript:"));
	g_assert_nonnull(strstr(html, "src=\"/proxy?url=https://img.example/a.png\""));
	g_assert_nonnull(strstr(html, "<th>a|b</th>"));
	g_assert_nonnull(strstr(html, "<ol><li>one</li><li>two</li></ol>"));
	/* without an image function there are no images at all */
	{
		g_autofree gchar *bare = lrs_reader_render_html(page, NULL, NULL);

		g_assert_null(strstr(bare, "<img"));
	}

	/* org: markup in text cannot start headings, keywords or end blocks */
	g_assert_true(g_str_has_prefix(org, "#+title: <script>x()</script>\n"));
	g_assert_nonnull(strstr(org, "\n* * not a heading\n"));
	g_assert_nonnull(strstr(org, "\xe2\x80\x8b#+begin_src evil"));
	g_assert_nonnull(strstr(org, "#+begin_src sh\n,* star\n,#+end_src\nok\n#+end_src"));
	g_assert_nonnull(strstr(org, "| a/b | c |\n|-\n| 1 | 2 |"));
	g_assert_nonnull(strstr(org, "1. one\n2. two\n"));

	/* text */
	g_assert_true(g_str_has_prefix(text, "<script>x()</script>\n\n* not a heading"));
	g_assert_nonnull(strstr(text, "    * star"));
}

static void
test_markdown(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	g_autofree gchar *org = NULL;

	(void)data;
	lrs_test_server_add_fixture(f->server, "/gh/repos/o/r", 200, "application/json", "reader/github-repo.json");
	lrs_test_server_add_fixture(f->server, "/gh/repos/o/r/readme", 200, "application/json",
	                            "reader/github-readme.json");
	page = read_page(f, "https://github.com/o/r", LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	org = lrs_reader_render_org(page);
	/* ATX and setext headings, references without brackets, fences, lists
	 * with continuations, pipe tables, images on the raw branch */
	g_assert_nonnull(strstr(org, "* demo\n"));
	g_assert_nonnull(strstr(org, "A small library for tallow.\n"));
	g_assert_nonnull(strstr(org, "\n* Usage\n"));
	g_assert_nonnull(strstr(org, "#+begin_src c\nlrs_reader_read_async(ctx, url);\n#+end_src"));
	g_assert_nonnull(strstr(org, "- one\n- two continued\n"));
	g_assert_nonnull(strstr(org, "| a | b |\n|-\n| 1 | 2 |"));
	g_assert_nonnull(strstr(org, "[[https://raw.githubusercontent.com/o/r/main/docs/logo.png][logo]]"));
	g_assert_null(strstr(org, "[tallow]:"));
}

/* ------------------------------------------------------------------------ */
/* Links                                                                    */
/* ------------------------------------------------------------------------ */

/* Checks every link of @blocks: its range of the text it names is its
 * "text". Appends "text -> url" lines to @out. */
static void
collect_links(
	JsonArray  *blocks,
	GString    *out
){
	guint i;
	guint j;

	for (i = 0; i < json_array_get_length(blocks); i++) {
		JsonObject *b = json_array_get_object_element(blocks, i);
		JsonArray *links = json_object_has_member(b, "links") ? json_object_get_array_member(b, "links") : NULL;

		for (j = 0; links != NULL && j < json_array_get_length(links); j++) {
			JsonObject *l = json_array_get_object_element(links, j);
			g_autofree gchar *range = NULL;
			const gchar *text;

			if (json_object_has_member(l, "item"))
				text = json_array_get_string_element(json_object_get_array_member(b, "items"),
				                                     (guint)json_object_get_int_member(l, "item"));
			else if (json_object_has_member(l, "row"))
				text = json_array_get_string_element(
					json_array_get_array_element(json_object_get_array_member(b, "rows"),
					                             (guint)json_object_get_int_member(l, "row")),
					(guint)json_object_get_int_member(l, "cell"));
			else
				text = json_object_get_string_member(b, "text");
			range = g_utf8_substring(text, json_object_get_int_member(l, "start"),
			                         json_object_get_int_member(l, "end"));
			g_assert_cmpstr(range, ==, json_object_get_string_member(l, "text"));
			g_string_append_printf(out, "%s -> %s\n", range, json_object_get_string_member(l, "url"));
		}
	}
}

static gchar *
page_links(
	JsonNode  *page
){
	JsonArray *sections = json_object_get_array_member(json_node_get_object(page), "sections");
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < json_array_get_length(sections); i++)
		collect_links(json_object_get_array_member(json_array_get_object_element(sections, i), "blocks"), out);
	return g_string_free(out, FALSE);
}

/* Links in HTML: every kind of block, text of more than one byte a
 * character, a link around blocks, and the ones that are left out. */
static void
test_links_html(
	Fixture        *f,
	gconstpointer   data
){
	static const gchar *html =
		"<html><head><title>T</title></head><body><main>"
		"<p>Caf\xc3\xa9 \xe2\x80\x94 <a href=\"/wiki/Suet\">  beef <b>suet</b> </a>, then <a href=\"other#part\">more</a>.</p>"
		"<p><a href=\"#here\">here</a> <a href=\"/links.html#x\">self</a> <a href=\"javascript:x()\">js</a> "
		"<a href=\"mailto:a@b.example\">mail</a> <a href=\"/w?title=New&amp;redlink=1\">unwritten</a> "
		"<a href=\"/img\"><img src=\"data:x\"></a>&#1;aHR0cHM6Ly9ldmlsLmV4YW1wbGUv&#2;forged&#3;</p>"
		"<ul><li>none</li><li>an <a href=\"//cdn.example/i\">item</a><ul><li><a href=\"/sub\">sub</a></li></ul></li></ul>"
		"<table><tr><th>a</th><th>b</th></tr><tr><td>1</td><td><a href=\"https://x.example/?a=1&amp;b=2\">cell</a></td></tr></table>"
		"<pre>see  <a href=\"/man/open.2.html\">open(2)</a>\n  end</pre>"
		"<blockquote>so <a href=\"/q\">said</a></blockquote>"
		"<a href=\"/card\"><h4>Card</h4><div>About it</div></a><p>after</p>"
		"<h2><a href=\"/h\">Head</a> line</h2><p>end</p>"
		"</main></body></html>";
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	g_autofree gchar *url = g_strconcat(f->base, "/links.html", NULL);
	g_autofree gchar *links = NULL;
	g_autofree gchar *plain = NULL;
	g_autofree gchar *rendered = NULL;
	g_auto(GStrv) parts = NULL;
	JsonArray *sections;
	JsonObject *last;

	(void)data;
	lrs_test_server_add(f->server, "/links.html", 200, "text/html; charset=utf-8", html);
	page = read_page(f, url, LRS_READER_FLAG_ANY_PAGE, &error);
	g_assert_no_error(error);
	links = page_links(page);
	parts = g_strsplit(links, f->base, -1);
	plain = g_strjoinv("http://mock", parts);
	g_assert_cmpstr(plain, ==,
		"beef suet -> http://mock/wiki/Suet\n"
		"more -> http://mock/other#part\n"
		"item -> https://cdn.example/i\n"
		"sub -> http://mock/sub\n"
		"cell -> https://x.example/?a=1&b=2\n"
		"open(2) -> http://mock/man/open.2.html\n"
		"said -> http://mock/q\n"
		"Card -> http://mock/card\n"
		"About it -> http://mock/card\n");

	/* a section heading keeps its own links */
	sections = json_object_get_array_member(json_node_get_object(page), "sections");
	last = json_array_get_object_element(sections, json_array_get_length(sections) - 1);
	g_assert_cmpstr(json_object_get_string_member(last, "heading"), ==, "Head line");
	g_assert_cmpint(json_array_get_length(json_object_get_array_member(last, "links")), ==, 1);

	/* code keeps its whitespace around a link */
	rendered = lrs_reader_render_html(page, NULL, NULL);
	g_assert_nonnull(strstr(rendered, ">open(2)</a>\n  end</code>"));
	g_assert_nonnull(strstr(rendered, "see  <a "));
	g_assert_null(strstr(rendered, "evil.example/\""));
}

/* Links in Markdown: inline, reference, shortcut, <URL> and bare ones,
 * relative ones to the forge's pages of the repository. */
static void
test_links_markdown(
	Fixture        *f,
	gconstpointer   data
){
	static const gchar *markdown =
		"See [the *docs*](docs/a__b.md \"Title\"), [root](/LICENSE), [top](#usage) and "
		"[fat](https://en.wikipedia.org/wiki/Tallow_(fat)).\n\n"
		"- <https://auto.example/x>\n- at https://bare.example/y_(z), or (https://bare.example/w).\n\n"
		"[Named][ref], [short] and [undefined].\n\n"
		"`https://code.example/`\n\n"
		"| a | b |\n|---|---|\n| 1 | [c](https://cell.example/) |\n\n"
		"[ref]: <https://ref.example/>\n[short]: https://short.example/\n";
	g_autofree gchar *encoded = g_base64_encode((const guchar *)markdown, strlen(markdown));
	g_autofree gchar *readme = g_strdup_printf("{\"path\":\"README.md\",\"name\":\"README.md\",\"encoding\":\"base64\","
	                                           "\"content\":\"%s\"}", encoded);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = NULL;
	g_autofree gchar *links = NULL;

	(void)data;
	lrs_test_server_add_fixture(f->server, "/gh/repos/o/r", 200, "application/json", "reader/github-repo.json");
	lrs_test_server_add(f->server, "/gh/repos/o/r/readme", 200, "application/json", readme);
	page = read_page(f, "https://github.com/o/r", LRS_READER_FLAG_NONE, &error);
	g_assert_no_error(error);
	links = page_links(page);
	g_assert_cmpstr(links, ==,
		"the *docs* -> https://github.com/o/r/blob/main/docs/a__b.md\n"
		"root -> https://github.com/o/r/blob/main/LICENSE\n"
		"fat -> https://en.wikipedia.org/wiki/Tallow_(fat)\n"
		"https://auto.example/x -> https://auto.example/x\n"
		"https://bare.example/y_(z) -> https://bare.example/y_(z)\n"
		"https://bare.example/w -> https://bare.example/w\n"
		"Named -> https://ref.example/\n"
		"short -> https://short.example/\n"
		"c -> https://cell.example/\n");
}

static gchar *
rewrite_link(
	const gchar  *url,
	gpointer      user_data
){
	(void)user_data;
	return strstr(url, "inside.example") != NULL ? g_strconcat("/read?url=", url, NULL) : NULL;
}

/* Rendering links: rewritten or marked as leaving, escaped, and ranges a
 * made-up record got wrong ignored. */
static void
test_links_render(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = json_from_string(
		"{\"url\": \"https://a.example/\", \"title\": \"T\", \"sections\": [{\"heading\": null, \"level\": 0, \"blocks\": ["
		"{\"type\": \"paragraph\", \"text\": \"\xc3\xa9 <in> out bad\", \"links\": ["
		"{\"start\": 2, \"end\": 6, \"url\": \"https://inside.example/?a=\\\"><script>\"}, "
		"{\"start\": 3, \"end\": 5, \"url\": \"https://overlap.example/\"}, "
		"{\"start\": 7, \"end\": 10, \"url\": \"https://outside.example/\"}, "
		"{\"start\": 11, \"end\": 14, \"url\": \"javascript:alert(1)\"}, "
		"{\"start\": 11, \"end\": 99, \"url\": \"https://long.example/\"}, \"nonsense\", {}]}, "
		"{\"type\": \"list\", \"ordered\": false, \"items\": [\"a\", \"b\"], \"links\": ["
		"{\"item\": 1, \"start\": 0, \"end\": 1, \"url\": \"https://inside.example/b\"}]}]}]}", &error);
	g_autofree gchar *html = NULL;
	g_autofree gchar *plain = NULL;

	g_assert_no_error(error);
	html = lrs_reader_render_html_full(page, NULL, rewrite_link, NULL);
	g_assert_nonnull(strstr(html, "<p>\xc3\xa9 <a href=\"/read?url=https://inside.example/?a=&quot;&gt;&lt;script&gt;\">"
	                              "&lt;in&gt;</a> <a class=\"reader-out\" rel=\"noopener noreferrer nofollow\" "
	                              "href=\"https://outside.example/\">out</a> bad</p>"));
	g_assert_nonnull(strstr(html, "<li>a</li><li><a href=\"/read?url=https://inside.example/b\">b</a></li>"));
	g_assert_null(strstr(html, "overlap.example"));
	g_assert_null(strstr(html, "long.example"));
	g_assert_null(strstr(html, "javascript:"));

	/* without a function links lead to the original */
	plain = lrs_reader_render_html(page, NULL, NULL);
	g_assert_nonnull(strstr(plain, "href=\"https://inside.example/b\">b</a>"));
	g_assert_null(strstr(plain, "reader-out"));
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/reader/match", test_match);
	g_test_add("/reader/mediawiki", Fixture, NULL, fixture_set_up, test_mediawiki, fixture_tear_down);
	g_test_add("/reader/stackexchange", Fixture, NULL, fixture_set_up, test_stackexchange, fixture_tear_down);
	g_test_add("/reader/recipe", Fixture, NULL, fixture_set_up, test_recipe, fixture_tear_down);
	g_test_add("/reader/generic", Fixture, NULL, fixture_set_up, test_generic, fixture_tear_down);
	g_test_add("/reader/forge", Fixture, NULL, fixture_set_up, test_forge, fixture_tear_down);
	g_test_add("/reader/arxiv", Fixture, NULL, fixture_set_up, test_arxiv, fixture_tear_down);
	g_test_add("/reader/mdn-man7-reddit", Fixture, NULL, fixture_set_up, test_mdn_man7_reddit, fixture_tear_down);
	g_test_add("/reader/failures", Fixture, NULL, fixture_set_up, test_failures, fixture_tear_down);
	g_test_add_func("/reader/timeout", test_timeout);
	g_test_add_func("/reader/cache", test_cache);
	g_test_add_func("/reader/render", test_render);
	g_test_add("/reader/markdown", Fixture, NULL, fixture_set_up, test_markdown, fixture_tear_down);
	g_test_add("/reader/links-html", Fixture, NULL, fixture_set_up, test_links_html, fixture_tear_down);
	g_test_add("/reader/links-markdown", Fixture, NULL, fixture_set_up, test_links_markdown, fixture_tear_down);
	g_test_add_func("/reader/links-render", test_links_render);
	return g_test_run();
}
