/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-web.c - libresearchd routes, middleware and pages over real HTTP */

#include "support/lrs-test-support.h"
#include "web-app.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

/*
 * Each test runs the real WebApp (the same routes and middleware that
 * ship) on an ephemeral port, with fake engines served by an
 * LrsTestServer. Requests go through a real HTTP client while the test
 * iterates the main context.
 */

typedef struct
{
	LrsTestServer  *engines;
	WebApp         *app;
	gchar          *base;
	gchar          *config_path;
} Fixture;

static const gchar *hostile_json =
	"{\"results\":["
	"{\"url\":\"https://safe.example/1\",\"title\":\"<script>alert('t')</script>Title\","
	" \"snippet\":\"<img src=x onerror=alert(1)> \\\"quoted\\\" & 'single'\"},"
	"{\"url\":\"javascript:alert(2)\",\"title\":\"dropped\"},"
	"{\"url\":\"https://www.pinterest.com/p/1\",\"title\":\"Blocked by lens\"},"
	"{\"url\":\"https://safe.example/2\",\"title\":\"Second\"}]}";

static void
fixture_setup(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *extra_owned = NULL;
	const gchar *extra = data;
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	GSList *uris;

	/* "@EXTDIR@": a module directory holding only web-ext.so (tests/modules
	 * also has deliberately broken modules), in this test's isolated dirs */
	if (extra != NULL && strstr(extra, "@EXTDIR@") != NULL) {
		g_auto(GStrv) parts = g_strsplit(extra, "@EXTDIR@", -1);
		g_autofree gchar *ext_dir = g_build_filename(g_get_user_data_dir(), "ext-modules", NULL);
		g_autofree gchar *target = g_build_filename(LRS_TEST_BUILDDIR, "tests", "modules", "web-ext.so", NULL);
		g_autofree gchar *link = g_build_filename(ext_dir, "web-ext.so", NULL);

		g_assert_cmpint(g_mkdir_with_parents(ext_dir, 0700), ==, 0);
		g_assert_true(symlink(target, link) == 0 || errno == EEXIST);
		extra_owned = g_strjoinv(ext_dir, parts);
		extra = extra_owned;
	}
	/* "@TESTMODDIR@": a module directory holding only test-module.so (its
	 * result filter fails for the query "filter fails") */
	if (extra != NULL && strstr(extra, "@TESTMODDIR@") != NULL) {
		g_auto(GStrv) parts = g_strsplit(extra, "@TESTMODDIR@", -1);
		g_autofree gchar *mod_dir = g_build_filename(g_get_user_data_dir(), "test-modules", NULL);
		g_autofree gchar *target = g_build_filename(LRS_TEST_BUILDDIR, "tests", "modules", "test-module.so", NULL);
		g_autofree gchar *link = g_build_filename(mod_dir, "test-module.so", NULL);
		gchar *joined;

		g_assert_cmpint(g_mkdir_with_parents(mod_dir, 0700), ==, 0);
		g_assert_true(symlink(target, link) == 0 || errno == EEXIST);
		joined = g_strjoinv(mod_dir, parts);
		g_free(extra_owned);
		extra_owned = joined;
		extra = extra_owned;
	}
	f->engines = lrs_test_server_new();
	/* "@BASE@": this fixture's engine server */
	if (extra != NULL && strstr(extra, "@BASE@") != NULL) {
		g_auto(GStrv) parts = g_strsplit(extra, "@BASE@", -1);
		gchar *joined = g_strjoinv(lrs_test_server_base(f->engines), parts);

		g_free(extra_owned);
		extra_owned = joined;
		extra = extra_owned;
	}
	lrs_test_server_add(f->engines, "/fake", 200, "application/json", hostile_json);
	lrs_test_server_add_fixture(f->engines, "/article", 200, "text/html; charset=utf-8", "pages/article.html");
	lrs_test_server_add(f->engines, "/img", 200, "image/png", "PNG");
	lrs_test_server_add(f->engines, "/news", 200, "application/json",
		"{\"results\":[{\"url\":\"https://news.example/modern-life/"
		"avowed-racist-h-p-lovecraft-no-longer-representing-world-fantasy-award-and-more-words\","
		"\"title\":\"A very long news headline\",\"thumb\":\"https://news.example/t.jpg\"}]}");
	lrs_test_server_add(f->engines, "/not-an-image", 200, "text/html", "<html>an app shell</html>");
	lrs_test_server_add(f->engines, "/slow-img", 200, "image/png", "PNG");
	lrs_test_server_set_delay(f->engines, "/slow-img", 1500);
	lrs_test_server_add(f->engines, "/shared-img", 200, "image/png", "PNG");
	lrs_test_server_set_delay(f->engines, "/shared-img", 300);
	lrs_test_server_add(f->engines, "/gone", 404, "text/html", "<html><body>gone</body></html>");
	lrs_test_server_add(f->engines, "/wayback/available", 200, "application/json",
		"{\"archived_snapshots\":{\"closest\":{\"available\":true,\"timestamp\":\"20200102030405\"}}}");
	{
		g_autofree gchar *gone = lrs_test_server_url(f->engines, "/gone");
		g_autofree gchar *snapshot = g_strdup_printf("/web/20200102030405id_/%s", gone);

		lrs_test_server_add_fixture(f->engines, snapshot, 200, "text/html; charset=utf-8", "pages/article.html");
	}

	yaml = g_strdup_printf(
		"search:\n  autocomplete: none\n"
		"archive:\n  wayback_url: \"%s\"\n  availability_url: \"%s/wayback/available\"\n"
		"lenses:\n  block: [pinterest.com]\n"
		"engines:\n  fake:\n    categories: [web, images]\n    format: json\n"
		"    url: \"%s/fake?q={query}&p={page}\"\n    results: results\n"
		"    fields: { url: url, title: title, snippet: snippet }\n%s",
		lrs_test_server_base(f->engines), lrs_test_server_base(f->engines),
		lrs_test_server_base(f->engines), extra != NULL ? extra : "");
	f->config_path = g_build_filename(g_get_user_config_dir(), "web-test.yaml", NULL);
	g_mkdir_with_parents(g_get_user_config_dir(), 0700);
	g_assert_true(g_file_set_contents(f->config_path, yaml, -1, NULL));
	config = lrs_context_load_config(f->config_path, NULL, &error);
	g_assert_no_error(error);
	/* fixtures that configure plugins load the test modules; others load none */
	f->app = web_app_new(config, f->config_path, NULL,
	                     (extra != NULL && strstr(extra, "plugins:") != NULL ? 0 : LRS_CONTEXT_NO_MODULES) |
	                     LRS_CONTEXT_NO_USER_ENGINES,
	                     &error);
	g_assert_no_error(error);
	g_assert_true(web_app_listen(f->app, "127.0.0.1", 0, &error));
	g_assert_no_error(error);
	/* listen URIs come back as strings, e.g. "http://127.0.0.1:41234/" */
	uris = htmx_server_get_listen_uris(f->app->server);
	g_assert_nonnull(uris);
	{
		g_autoptr(GUri) uri = g_uri_parse(uris->data, G_URI_FLAGS_NONE, NULL);

		g_assert_nonnull(uri);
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
	lrs_test_server_free(f->engines);
	g_free(f->base);
	g_free(f->config_path);
}

static guint
get(
	Fixture               *f,
	const gchar           *path,
	const gchar * const   *headers,
	gchar                **out_body,
	SoupMessageHeaders   **out_headers
){
	g_autofree gchar *url = g_strconcat(f->base, path, NULL);

	return lrs_test_http("GET", url, headers, NULL, NULL, out_body, out_headers);
}

static JsonObject *
parse_object(
	JsonParser   *parser,
	const gchar  *body
){
	g_autoptr(GError) error = NULL;

	json_parser_load_from_data(parser, body, -1, &error);
	g_assert_no_error(error);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)));
	return json_node_get_object(json_parser_get_root(parser));
}

static const gchar *
header(
	SoupMessageHeaders  *headers,
	const gchar         *name
){
	return soup_message_headers_get_one(headers, name);
}

/* ------------------------------------------------------------------------ */

static void
test_home_and_security_headers(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;
	g_autoptr(SoupMessageHeaders) headers = NULL;
	const gchar *p;

	(void)data;
	g_assert_cmpuint(get(f, "/", NULL, &body, &headers), ==, 200);
	g_assert_nonnull(strstr(header(headers, "Content-Security-Policy"), "script-src 'self'"));
	g_assert_null(strstr(header(headers, "Content-Security-Policy"), "unsafe-inline"));
	g_assert_cmpstr(header(headers, "Referrer-Policy"), ==, "no-referrer");
	g_assert_cmpstr(header(headers, "X-Content-Type-Options"), ==, "nosniff");
	g_assert_cmpstr(header(headers, "X-Frame-Options"), ==, "DENY");
	g_assert_null(header(headers, "Strict-Transport-Security"));
	g_assert_nonnull(strstr(body, "data-theme=\"catppuccin-mocha\""));
	g_assert_nonnull(strstr(body, "data-accent=\"mauve\""));
	/* no inline script and no inline style attributes */
	for (p = strstr(body, "<script"); p != NULL; p = strstr(p + 1, "<script"))
		g_assert_true(g_str_has_prefix(p, "<script src="));
	g_assert_null(strstr(body, " style="));
}

static void
test_help_page(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;
	g_autofree gchar *home = NULL;
	g_autoptr(SoupMessageHeaders) headers = NULL;
	const gchar *p;

	(void)data;
	g_assert_cmpuint(get(f, "/help", NULL, &body, &headers), ==, 200);
	g_assert_cmpstr(header(headers, "Content-Type"), ==, "text/html; charset=utf-8");
	g_assert_nonnull(strstr(body, "<title>Help"));
	/* every section is in the table of contents */
	g_assert_nonnull(strstr(body, "href=\"#bangs\""));
	g_assert_nonnull(strstr(body, "id=\"configure\""));
	g_assert_nonnull(strstr(body, "id=\"lql\""));
	g_assert_nonnull(strstr(body, "<kbd>Shift</kbd>+<kbd>Enter</kbd>"));
	g_assert_nonnull(strstr(body, "<a href=\"/query\">query page</a>"));
	/* built-in bangs from both groups, and the operator's own, escaped */
	g_assert_nonnull(strstr(body, "<code class=\"bang\">!w</code>"));
	g_assert_nonnull(strstr(body, "<code class=\"bang\">!img</code>"));
	g_assert_nonnull(strstr(body, "<code class=\"bang\">!zz</code><span class=\"bang-name\">Zed &lt;b&gt;&amp; co</span>"));
	g_assert_nonnull(strstr(body, "<small>zz.example</small>"));
	g_assert_null(strstr(body, "Zed <b>"));
	/* the configured engine is listed under its categories */
	g_assert_nonnull(strstr(body, "<code>fake</code>"));
	/* themes, instant-answer examples link to real searches */
	g_assert_nonnull(strstr(body, "<li class=\"current\">catppuccin-mocha</li>"));
	g_assert_nonnull(strstr(body, "href=\"/search?q=10%20km%20to%20mi\""));
	g_assert_nonnull(strstr(body, "Queries are not logged"));
	/* the instance's own URL in the API examples */
	g_assert_nonnull(strstr(body, f->base));
	/* help is linked from the footer and the top bar */
	g_assert_nonnull(strstr(body, "<a href=\"/help\">help</a>"));
	g_assert_nonnull(strstr(body, "<a href=\"/help\">Help</a>"));
	/* CSP: no inline scripts or style attributes */
	for (p = strstr(body, "<script"); p != NULL; p = strstr(p + 1, "<script"))
		g_assert_true(g_str_has_prefix(p, "<script src="));
	g_assert_null(strstr(body, " style="));

	g_assert_cmpuint(get(f, "/", NULL, &home, NULL), ==, 200);
	g_assert_nonnull(strstr(home, "<a href=\"/help\">help</a>"));
}

static void
test_search_page_escaping(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *fragment = NULL;
	g_autofree gchar *hostile_query = NULL;

	(void)data;
	g_assert_cmpuint(get(f, "/search?q=hello&engines=fake", NULL, &page, NULL), ==, 200);
	/* engines strip markup from titles; what remains is escaped */
	g_assert_nonnull(strstr(page, "rel=\"noreferrer\">Title</a>"));
	g_assert_nonnull(strstr(page, "&quot;quoted&quot; &amp; &apos;single&apos;"));
	g_assert_null(strstr(page, "<script>alert"));
	g_assert_null(strstr(page, "onerror=alert(1)>"));
	g_assert_null(strstr(page, "javascript:"));
	g_assert_null(strstr(page, "pinterest"));
	g_assert_nonnull(strstr(page, "href=\"https://safe.example/1\""));
	g_assert_nonnull(strstr(page, "hx-get=\"/search?q=hello&amp;category=web&amp;p=2&amp;fragment=1\""));
	g_assert_nonnull(strstr(page, "engines-status"));
	/* the search box is a one-row textarea holding the query, escaped */
	g_assert_nonnull(strstr(page, "<textarea name=\"q\" rows=\"1\""));
	g_assert_nonnull(strstr(page, ">hello</textarea>"));
	{
		g_autofree gchar *multi = NULL;

		g_assert_cmpuint(get(f, "/search?q=a%3C%2Ftextarea%3E%3Cb%3E%0Ab&engines=fake", NULL, &multi, NULL), ==, 200);
		g_assert_nonnull(strstr(multi, ">a&lt;/textarea&gt;&lt;b&gt;\nb</textarea>"));
	}
	/* archive links: the Wayback Machine (here the fixture server) and archive.today */
	{
		g_autofree gchar *wayback = g_strdup_printf("<a href=\"%s/web/https://safe.example/1\" rel=\"noreferrer\"",
		                                            lrs_test_server_base(f->engines));
		const gchar *no_archive[] = { "Cookie", "lrs_prefs=arc=0", NULL };
		g_autofree gchar *plain = NULL;

		g_assert_nonnull(strstr(page, wayback));
		g_assert_nonnull(strstr(page, "href=\"https://archive.ph/newest/https://safe.example/1\""));
		/* a visitor who turned them off sees none */
		g_assert_cmpuint(get(f, "/search?q=hello&engines=fake", no_archive, &plain, NULL), ==, 200);
		g_assert_null(strstr(plain, "class=\"archive\""));
		g_assert_nonnull(strstr(plain, "href=\"https://safe.example/1\""));
	}

	/* result card: host and path apart, single-engine chips untinted,
	 * the query's words marked in the (escaped) snippet */
	g_assert_nonnull(strstr(page, "<span class=\"site\">safe.example</span><span class=\"path\">"));
	g_assert_nonnull(strstr(page, "<span class=\"engines\" title=\"Found by 1 engine\">"));
	g_assert_nonnull(strstr(page, "<p class=\"meta\"><span><strong>2</strong> results</span>"));
	{
		g_autofree gchar *marked = NULL;

		g_assert_cmpuint(get(f, "/search?q=QUOTED+single&engines=fake", NULL, &marked, NULL), ==, 200);
		g_assert_nonnull(strstr(marked, "&quot;<mark>quoted</mark>&quot; &amp; &apos;<mark>single</mark>&apos;"));
		g_assert_null(strstr(marked, "<mark>QUOTED"));
	}

	/* the htmx fragment is only the results body */
	g_assert_cmpuint(get(f, "/search?q=hello&engines=fake&p=2&fragment=1", NULL, &fragment, NULL), ==, 200);
	g_assert_null(strstr(fragment, "<html"));
	g_assert_nonnull(strstr(fragment, "<article class=\"result"));

	/* the query is reflected escaped, in the box and the title */
	g_assert_cmpuint(get(f, "/search?q=%22%3E%3Cimg%20src%3Dx%3E&engines=fake", NULL, &hostile_query, NULL), ==, 200);
	g_assert_null(strstr(hostile_query, "\"><img src=x>"));
	g_assert_nonnull(strstr(hostile_query, "&quot;&gt;&lt;img src=x&gt;"));
}

/* Snippet highlighting and readable dates. */
static void
test_highlight_and_dates(void)
{
	static const struct { const gchar *text; const gchar *query; const gchar *html; } cases[] = {
		{ "Emacs is an emacs editor", "emacs", "<mark>Emacs</mark> is an <mark>emacs</mark> editor" },
		/* the longer word wins; bangs, operators and exclusions are not words */
		{ "<b>gobject</b> & go", "go \"gobject\" !w site:x.org -b", "&lt;b&gt;<mark>gobject</mark>&lt;/b&gt; &amp; <mark>go</mark>" },
		/* a query word that is markup is escaped inside the mark */
		{ "a <b> c", "<b>", "a <mark>&lt;b&gt;</mark> c" },
		/* one-letter words are left alone */
		{ "a b c", "a b", "a b c" },
		{ "\xc3\xbc" "ber emacs", "emacs", "\xc3\xbc" "ber <mark>emacs</mark>" },
		{ "no match here", NULL, "no match here" },
	};
	g_autofree gchar *empty = web_highlight(NULL, "x");
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *html = web_highlight(cases[i].text, cases[i].query);

		g_assert_cmpstr(html, ==, cases[i].html);
	}
	g_assert_cmpstr(empty, ==, "");

	{
		g_autofree gchar *full = web_friendly_date("2026-10-17T14:24:49Z");
		g_autofree gchar *bare = web_friendly_date("2026-01-02");
		g_autofree gchar *offset = web_friendly_date("2026-03-09T23:30:00-05:00");

		g_assert_cmpstr(full, ==, "Oct 17, 2026");
		g_assert_cmpstr(bare, ==, "Jan 2, 2026");
		g_assert_cmpstr(offset, ==, "Mar 9, 2026");
		g_assert_null(web_friendly_date("yesterday"));
		g_assert_null(web_friendly_date("2026-02-30"));
		g_assert_null(web_friendly_date(NULL));
	}
}

static void
test_search_redirects_and_errors(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(SoupMessageHeaders) a = NULL;
	g_autoptr(SoupMessageHeaders) b = NULL;
	g_autofree gchar *body = NULL;

	(void)data;
	g_assert_cmpuint(get(f, "/search?q=%21w+Tor", NULL, NULL, &a), ==, 303);
	g_assert_cmpstr(header(a, "Location"), ==, "https://en.wikipedia.org/wiki/Special:Search?search=Tor");
	g_assert_cmpuint(get(f, "/search?q=+", NULL, NULL, &b), ==, 303);
	g_assert_cmpstr(header(b, "Location"), ==, "/");
	g_assert_cmpuint(get(f, "/search?q=x&p=999", NULL, &body, NULL), ==, 400);
	g_assert_nonnull(strstr(body, "page must be an integer between 1 and 50"));
}

static void
test_api_search(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(SoupMessageHeaders) headers = NULL;
	g_autofree gchar *body = NULL;
	JsonObject *root;
	JsonArray *results;
	static const struct { const gchar *format; const gchar *type; const gchar *marker; } formats[] = {
		{ "yaml", "application/yaml", "schema: libresearch.search/1" },
		{ "csv", "text/csv", "position,url,title" },
		{ "rss", "application/rss+xml", "<rss version=\"2.0\">" },
		{ "jsonl", "application/jsonl", "{\"url\":" },
		{ "plain", "text/plain", "# \"q\"" },
	};
	guint i;

	(void)data;
	g_assert_cmpuint(get(f, "/api/v1/search?q=q&engines=fake&limit=5", NULL, &body, &headers), ==, 200);
	g_assert_true(g_str_has_prefix(header(headers, "Content-Type"), "application/json"));
	g_assert_cmpstr(header(headers, "Cache-Control"), ==, "no-store");
	root = parse_object(parser, body);
	g_assert_cmpstr(json_object_get_string_member(root, "schema"), ==, "libresearch.search/1");
	results = json_object_get_array_member(root, "results");
	g_assert_cmpuint(json_array_get_length(results), ==, 2);
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(results, 0), "title"),
	                ==, "Title");

	for (i = 0; i < G_N_ELEMENTS(formats); i++) {
		g_autofree gchar *path = g_strdup_printf("/api/v1/search?q=q&engines=fake&format=%s", formats[i].format);
		g_autofree gchar *text = NULL;
		g_autoptr(SoupMessageHeaders) h = NULL;

		g_assert_cmpuint(get(f, path, NULL, &text, &h), ==, 200);
		g_assert_true(g_str_has_prefix(header(h, "Content-Type"), formats[i].type));
		g_assert_nonnull(strstr(text, formats[i].marker));
	}

	{
		g_autofree gchar *fields = NULL;

		g_assert_cmpuint(get(f, "/api/v1/search?q=q&engines=fake&format=jsonl&fields=url", NULL, &fields, NULL),
		                 ==, 200);
		g_assert_true(g_str_has_prefix(fields, "{\"url\":\"https://safe.example/1\"}\n"));
	}
}

static void
test_api_errors(
	Fixture        *f,
	gconstpointer   data
){
	static const struct { const gchar *path; guint status; const gchar *code; } cases[] = {
		{ "/api/v1/search", 400, "invalid_argument" },
		{ "/api/v1/search?q=x&page=0", 400, "invalid_argument" },
		{ "/api/v1/search?q=x&category=books", 400, "invalid_argument" },
		{ "/api/v1/search?q=x&format=docx", 400, "invalid_argument" },
		{ "/api/v1/search?q=x&fields=secret", 400, "invalid_argument" },
		{ "/api/v1/search?q=x&engines=nope", 400, "no_engines" },
		{ "/api/v1/search?q=x&engines=bad%3Bid", 400, "invalid_argument" },
		{ "/api/v1/fetch?url=file:///etc/passwd", 403, "forbidden" },
		{ "/api/v1/fetch?url=x", 400, "invalid_argument" },
		{ "/api/v1/fetch?url=https://example.org/&max_chars=1", 400, "invalid_argument" },
		{ "/api/v1/nope", 404, "not_found" },
		{ "/api/v1/config", 403, "forbidden" },
	};
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *body = NULL;
		guint status = get(f, cases[i].path, NULL, &body, NULL);
		JsonObject *err;

		if (status != cases[i].status)
			g_error("%s: status %u, expected %u (%s)", cases[i].path, status, cases[i].status, body);
		err = json_object_get_object_member(parse_object(parser, body), "error");
		g_assert_cmpstr(json_object_get_string_member(err, "code"), ==, cases[i].code);
	}
}

static void
test_searxng_compat(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *body = NULL;
	JsonObject *root;

	(void)data;
	g_assert_cmpuint(get(f, "/search?q=q&format=json&engines=fake&categories=general", NULL, &body, NULL), ==, 200);
	root = parse_object(parser, body);
	g_assert_cmpstr(json_object_get_string_member(root, "query"), ==, "q");
	g_assert_cmpint(json_object_get_int_member(root, "number_of_results"), ==, 2);
	g_assert_true(json_object_has_member(root, "unresponsive_engines"));
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(json_object_get_array_member(root, "results"), 0), "content"),
		==, "\"quoted\" & 'single'");
}

static void
test_api_introspection(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) p1 = json_parser_new();
	g_autoptr(JsonParser) p2 = json_parser_new();
	g_autoptr(JsonParser) p3 = json_parser_new();
	g_autoptr(JsonParser) p4 = json_parser_new();
	g_autofree gchar *engines = NULL;
	g_autofree gchar *stats = NULL;
	g_autofree gchar *bangs = NULL;
	g_autofree gchar *infobox = NULL;
	g_autofree gchar *healthz = NULL;
	g_autofree gchar *openapi = NULL;
	g_autofree gchar *opensearch = NULL;
	JsonObject *box;

	(void)data;
	g_assert_cmpuint(get(f, "/api/v1/engines", NULL, &engines, NULL), ==, 200);
	g_assert_cmpstr(json_object_get_string_member(parse_object(p1, engines), "schema"), ==, "libresearch.engines/1");
	g_assert_cmpuint(get(f, "/api/v1/stats", NULL, &stats, NULL), ==, 200);
	g_assert_true(json_object_has_member(parse_object(p2, stats), "uptime_s"));
	g_assert_cmpuint(get(f, "/api/v1/bangs", NULL, &bangs, NULL), ==, 200);
	g_assert_nonnull(strstr(bangs, "\"trigger\":\"w\""));
	g_assert_cmpuint(get(f, "/api/v1/infobox?q=2%2B2", NULL, &infobox, NULL), ==, 200);
	box = json_array_get_object_element(json_object_get_array_member(parse_object(p3, infobox), "infoboxes"), 0);
	g_assert_cmpstr(json_object_get_string_member(box, "title"), ==, "4");
	g_assert_cmpuint(get(f, "/healthz", NULL, &healthz, NULL), ==, 200);
	g_assert_cmpstr(json_object_get_string_member(parse_object(p4, healthz), "status"), ==, "ok");
	g_assert_cmpuint(get(f, "/api/v1/openapi.yaml", NULL, &openapi, NULL), ==, 200);
	g_assert_nonnull(strstr(openapi, "openapi:"));
	g_assert_cmpuint(get(f, "/opensearch.xml", NULL, &opensearch, NULL), ==, 200);
	g_assert_nonnull(strstr(opensearch, "/search?q={searchTerms}"));
}

static void
test_fetch_api(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *encoded = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *article = lrs_test_server_url(f->engines, "/article");
	g_autofree gchar *body = NULL;
	JsonObject *root;

	encoded = g_uri_escape_string(article, NULL, FALSE);
	path = g_strdup_printf("/api/v1/fetch?url=%s&max_chars=100", encoded);
	if (data == NULL) {
		/* default policy: the fixture server is on loopback, so it is refused */
		g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 403);
		g_assert_nonnull(strstr(body, "non-public"));
		return;
	}
	g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 200);
	root = parse_object(parser, body);
	g_assert_cmpstr(json_object_get_string_member(root, "title"), ==, "Understanding GObject");
	g_assert_true(json_object_get_boolean_member(root, "truncated"));
	g_assert_cmpint(json_object_get_int_member(root, "length"), ==, 100);
	g_assert_true(json_object_get_null_member(root, "archive_url"));

	/* a dead page with archive=fallback is read from the Wayback Machine */
	{
		g_autoptr(JsonParser) archived_parser = json_parser_new();
		g_autofree gchar *gone = lrs_test_server_url(f->engines, "/gone");
		g_autofree gchar *gone_encoded = g_uri_escape_string(gone, NULL, FALSE);
		g_autofree gchar *dead = g_strdup_printf("/api/v1/fetch?url=%s", gone_encoded);
		g_autofree gchar *fallback = g_strdup_printf("/api/v1/fetch?url=%s&archive=fallback", gone_encoded);
		g_autofree gchar *bogus = g_strdup_printf("/api/v1/fetch?url=%s&archive=maybe", gone_encoded);
		g_autofree gchar *dead_body = NULL;
		g_autofree gchar *archived_body = NULL;
		JsonObject *archived;

		g_assert_cmpuint(get(f, dead, NULL, &dead_body, NULL), >=, 400);
		g_assert_cmpuint(get(f, bogus, NULL, NULL, NULL), ==, 400);
		g_assert_cmpuint(get(f, fallback, NULL, &archived_body, NULL), ==, 200);
		archived = parse_object(archived_parser, archived_body);
		g_assert_cmpstr(json_object_get_string_member(archived, "url"), ==, gone);
		g_assert_cmpstr(json_object_get_string_member(archived, "archived_at"), ==, "2020-01-02T03:04:05Z");
		g_assert_nonnull(strstr(json_object_get_string_member(archived, "archive_url"), "/web/20200102030405/"));
	}
}

static void
test_auth(
	Fixture        *f,
	gconstpointer   data
){
	const gchar *wrong[] = { "Authorization", "Bearer nope", NULL };
	const gchar *right[] = { "Authorization", "Bearer t0ken-one", NULL };
	g_autoptr(SoupMessageHeaders) h = NULL;
	g_autofree gchar *config = NULL;

	(void)data;
	g_assert_cmpuint(get(f, "/api/v1/engines", NULL, NULL, &h), ==, 401);
	g_assert_cmpstr(header(h, "WWW-Authenticate"), ==, "Bearer");
	g_assert_cmpuint(get(f, "/api/v1/engines", wrong, NULL, NULL), ==, 403);
	g_assert_cmpuint(get(f, "/api/v1/engines", right, NULL, NULL), ==, 200);
	/* the SearXNG-compatible endpoint is API too */
	g_assert_cmpuint(get(f, "/search?q=x&format=json&engines=fake", NULL, NULL, NULL), ==, 401);
	/* pages stay public */
	g_assert_cmpuint(get(f, "/", NULL, NULL, NULL), ==, 200);
	/* the config dump never shows secrets */
	g_assert_cmpuint(get(f, "/api/v1/config", right, &config, NULL), ==, 200);
	g_assert_null(strstr(config, "t0ken-one"));
	g_assert_nonnull(strstr(config, "<redacted>"));
}

static void
test_cors(
	Fixture        *f,
	gconstpointer   data
){
	const gchar *good[] = { "Origin", "https://ok.example", NULL };
	const gchar *bad[] = { "Origin", "https://evil.example", NULL };
	g_autoptr(SoupMessageHeaders) a = NULL;
	g_autoptr(SoupMessageHeaders) b = NULL;
	g_autoptr(SoupMessageHeaders) c = NULL;
	g_autofree gchar *url = g_strconcat(f->base, "/api/v1/engines", NULL);

	(void)data;
	g_assert_cmpuint(get(f, "/api/v1/engines", good, NULL, &a), ==, 200);
	g_assert_cmpstr(header(a, "Access-Control-Allow-Origin"), ==, "https://ok.example");
	g_assert_cmpuint(get(f, "/api/v1/engines", bad, NULL, &b), ==, 200);
	g_assert_null(header(b, "Access-Control-Allow-Origin"));
	g_assert_cmpuint(lrs_test_http("OPTIONS", url, good, NULL, NULL, NULL, &c), ==, 204);
	g_assert_nonnull(strstr(header(c, "Access-Control-Allow-Methods"), "GET"));
	g_assert_cmpuint(lrs_test_http("OPTIONS", url, bad, NULL, NULL, NULL, NULL), ==, 403);
}

static void
test_rate_limit(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(SoupMessageHeaders) h = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *body = NULL;
	guint ok = 0;
	guint i;

	(void)data;
	for (i = 0; i < 3; i++) {
		if (get(f, "/api/v1/engines", NULL, NULL, NULL) == 200)
			ok++;
	}
	g_assert_cmpuint(ok, ==, 2);
	g_assert_cmpuint(get(f, "/api/v1/engines", NULL, &body, &h), ==, 429);
	g_assert_cmpstr(header(h, "Retry-After"), ==, "60");
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(parse_object(parser, body), "error"), "code"), ==, "rate_limited");
	/* static assets and pages other than search are not limited */
	g_assert_cmpuint(get(f, "/static/main.css", NULL, NULL, NULL), ==, 200);
}

/* Extracts "name=value" from a Set-Cookie header list. */
static gchar *
set_cookie_value(
	SoupMessageHeaders  *headers,
	const gchar         *name
){
	const gchar *all = soup_message_headers_get_list(headers, "Set-Cookie");
	g_autofree gchar *prefix = g_strconcat(name, "=", NULL);
	const gchar *p;

	if (all == NULL || (p = strstr(all, prefix)) == NULL)
		return NULL;
	p += strlen(prefix);
	return g_strndup(p, strcspn(p, ";,"));
}

/* The feed key in a /saved page for @name: the 32 hex digits after
 * "/feeds/NAME?key=". */
static gchar *
feed_key_in(
	const gchar  *page,
	const gchar  *name
){
	g_autofree gchar *needle = g_strdup_printf("/feeds/%s?key=", name);
	const gchar *p = strstr(page, needle);

	if (p == NULL)
		return NULL;
	return g_strndup(p + strlen(needle), 32);
}

/* /saved, /feeds/NAME and /api/v1/saved: CSRF, keys, the feed history */
static void
test_saved_routes(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(SoupMessageHeaders) first = NULL;
	g_autoptr(SoupMessageHeaders) after = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *page = NULL;
	g_autofree gchar *csrf = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *url = g_strconcat(f->base, "/saved", NULL);
	g_autofree gchar *api = g_strconcat(f->base, "/api/v1/saved", NULL);
	g_autofree gchar *form = NULL;
	g_autofree gchar *feed = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *q = g_uri_escape_string("data [{t: \"first <row>\", n: 1}]", NULL, FALSE);

	(void)data;
	/* the empty page sets the CSRF cookie */
	g_assert_cmpuint(get(f, "/saved", NULL, &page, &first), ==, 200);
	g_assert_nonnull(strstr(page, "Nothing saved yet"));
	csrf = set_cookie_value(first, "lrs_csrf");
	g_assert_nonnull(csrf);
	g_assert_nonnull(strstr(page, csrf));
	g_clear_pointer(&page, g_free);
	cookie = g_strconcat("lrs_csrf=", csrf, NULL);

	{
		const gchar *no_cookie[] = { NULL };
		const gchar *with_cookie[] = { "Cookie", cookie, NULL };
		const gchar *cross_site[] = { "Cookie", cookie, "Origin", "https://evil.example", NULL };
		g_autofree gchar *bad = g_strconcat("csrf=", csrf, "&name=broken&q=data%20%5B%5D%20%7C%20filter%20(", NULL);
		g_autofree gchar *bad_name = g_strconcat("csrf=", csrf, "&name=..%2Fx&q=", q, NULL);

		form = g_strconcat("csrf=", csrf, "&name=demo&description=a%20note&q=", q, NULL);

		/* no token, or another site: refused */
		g_assert_cmpuint(lrs_test_http("POST", url, no_cookie, form, "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 403);
		g_assert_cmpuint(lrs_test_http("POST", url, cross_site, form, "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 403);
		/* a query that does not parse, and a bad name, are reported on the page */
		g_assert_cmpuint(lrs_test_http("POST", url, with_cookie, bad, "application/x-www-form-urlencoded",
		                               &page, NULL), ==, 400);
		g_assert_nonnull(strstr(page, "class=\"lql-error\""));
		g_assert_nonnull(strstr(page, "value=\"broken\""));
		g_clear_pointer(&page, g_free);
		g_assert_cmpuint(lrs_test_http("POST", url, with_cookie, bad_name, "application/x-www-form-urlencoded",
		                               &page, NULL), ==, 400);
		g_assert_nonnull(strstr(page, "not a valid name"));
		g_clear_pointer(&page, g_free);
		/* saved: back to the list */
		g_assert_cmpuint(lrs_test_http("POST", url, with_cookie, form, "application/x-www-form-urlencoded",
		                               NULL, &after), ==, 303);
		g_assert_cmpstr(header(after, "Location"), ==, "/saved#saved-demo");
		/* twice without replace: refused */
		g_assert_cmpuint(lrs_test_http("POST", url, with_cookie, form, "application/x-www-form-urlencoded",
		                               &page, NULL), ==, 400);
		g_assert_nonnull(strstr(page, "already exists"));
		g_clear_pointer(&page, g_free);
	}

	/* the list shows it, escaped, with its feed link */
	g_assert_cmpuint(get(f, "/saved", NULL, &page, NULL), ==, 200);
	g_assert_nonnull(strstr(page, "id=\"saved-demo\""));
	g_assert_nonnull(strstr(page, "a note"));
	g_assert_null(strstr(page, "<row>"));
	key = feed_key_in(page, "demo");
	g_assert_nonnull(key);
	g_assert_cmpuint(strspn(key, "0123456789abcdef"), ==, 32);
	g_clear_pointer(&page, g_free);
	/* ?edit= fills the form to replace it; ?q= to save a new one */
	g_assert_cmpuint(get(f, "/saved?edit=demo", NULL, &page, NULL), ==, 200);
	g_assert_nonnull(strstr(page, "name=\"replace\" value=\"1\" checked"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(get(f, "/saved?q=data%20%5B%5D", NULL, &page, NULL), ==, 200);
	g_assert_nonnull(strstr(page, ">data []</textarea>"));
	g_clear_pointer(&page, g_free);

	/* the feed: a wrong key, no key and an unknown name are the same 404 */
	g_assert_cmpuint(get(f, "/feeds/demo?key=00000000000000000000000000000000", NULL, NULL, NULL), ==, 404);
	g_assert_cmpuint(get(f, "/feeds/demo", NULL, NULL, NULL), ==, 404);
	feed = g_strdup_printf("/feeds/nope?key=%s", key);
	g_assert_cmpuint(get(f, feed, NULL, NULL, NULL), ==, 404);
	g_clear_pointer(&feed, g_free);
	feed = g_strdup_printf("/feeds/demo?key=%s", key);
	{
		g_autoptr(SoupMessageHeaders) feed_headers = NULL;

		g_assert_cmpuint(get(f, feed, NULL, &body, &feed_headers), ==, 200);
		g_assert_true(g_str_has_prefix(header(feed_headers, "Content-Type"), "application/rss+xml"));
	}
	g_assert_nonnull(strstr(body, "<title>libresearch: demo</title>"));
	g_assert_nonnull(strstr(body, "<description>a note</description>"));
	g_assert_nonnull(strstr(body, "<title>first &lt;row&gt;</title>"));
	g_assert_nonnull(strstr(body, "<pubDate>"));
	g_assert_nonnull(strstr(body, "/saved#saved-demo</link>"));
	g_clear_pointer(&body, g_free);
	/* the page now counts the row */
	g_assert_cmpuint(get(f, "/saved", NULL, &page, NULL), ==, 200);
	g_assert_nonnull(strstr(page, "1 row seen"));
	g_clear_pointer(&page, g_free);

	/* the API: list, create, get, delete; cross-site refused */
	g_assert_cmpuint(get(f, "/api/v1/saved", NULL, &body, NULL), ==, 200);
	{
		JsonObject *root = parse_object(parser, body);
		JsonArray *queries = json_object_get_array_member(root, "queries");
		JsonObject *one = json_array_get_object_element(queries, 0);

		g_assert_cmpstr(json_object_get_string_member(root, "schema"), ==, "libresearch.saved-list/1");
		g_assert_cmpuint(json_array_get_length(queries), ==, 1);
		g_assert_cmpstr(json_object_get_string_member(one, "name"), ==, "demo");
		g_assert_cmpint(json_object_get_int_member(one, "seen"), ==, 1);
		g_assert_true(g_str_has_suffix(json_object_get_string_member(one, "feed_url"), feed));
		g_assert_false(json_object_has_member(one, "key"));
	}
	g_clear_pointer(&body, g_free);
	{
		const gchar *none[] = { NULL };
		const gchar *cross[] = { "Sec-Fetch-Site", "cross-site", NULL };
		g_autofree gchar *create = g_strconcat("name=from-api&q=", q, NULL);
		g_autofree gchar *one = g_strconcat(f->base, "/api/v1/saved/from-api", NULL);

		g_assert_cmpuint(lrs_test_http("POST", api, cross, create, "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 403);
		{
			/* an Origin naming another host, as a rebound or older browser sends it */
			const gchar *elsewhere[] = { "Origin", "http://evil.example:8087", NULL };
			const gchar *null_origin[] = { "Origin", "null", NULL };

			g_assert_cmpuint(lrs_test_http("POST", api, elsewhere, create, "application/x-www-form-urlencoded",
			                               NULL, NULL), ==, 403);
			g_assert_cmpuint(lrs_test_http("POST", api, null_origin, create,
			                               "application/x-www-form-urlencoded", NULL, NULL), ==, 403);
			g_assert_cmpuint(lrs_test_http("DELETE", one, elsewhere, NULL, NULL, NULL, NULL), ==, 403);
		}
		g_assert_cmpuint(lrs_test_http("POST", api, none, "name=Bad&q=x", "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 400);
		g_assert_cmpuint(lrs_test_http("POST", api, none, "name=nothing", "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 400);
		g_assert_cmpuint(lrs_test_http("POST", api, none, create, "application/x-www-form-urlencoded",
		                               &body, NULL), ==, 201);
		g_assert_cmpstr(json_object_get_string_member(parse_object(parser, body), "name"), ==, "from-api");
		g_clear_pointer(&body, g_free);
		g_assert_cmpuint(get(f, "/api/v1/saved/from-api", NULL, NULL, NULL), ==, 200);
		g_assert_cmpuint(lrs_test_http("DELETE", one, cross, NULL, NULL, NULL, NULL), ==, 403);
		g_assert_cmpuint(lrs_test_http("DELETE", one, none, NULL, NULL, NULL, NULL), ==, 200);
		g_assert_cmpuint(get(f, "/api/v1/saved/from-api", NULL, NULL, NULL), ==, 404);
		g_assert_cmpuint(lrs_test_http("DELETE", one, none, NULL, NULL, NULL, NULL), ==, 404);
	}

	/* /query offers to save what ran */
	g_assert_cmpuint(get(f, "/query?q=data%20%5B%7Ba%3A%201%7D%5D", NULL, &page, NULL), ==, 200);
	g_assert_nonnull(strstr(page, "class=\"lql-save\" href=\"/saved?q=data%20%5B%7Ba%3A%201%7D%5D#new\""));
	g_clear_pointer(&page, g_free);

	/* delete from the page: the feed is gone with it */
	{
		const gchar *with_cookie[] = { "Cookie", cookie, NULL };
		const gchar *no_cookie[] = { NULL };
		g_autofree gchar *del_url = g_strconcat(f->base, "/saved/demo/delete", NULL);
		g_autofree gchar *del = g_strconcat("csrf=", csrf, NULL);

		g_assert_cmpuint(lrs_test_http("POST", del_url, no_cookie, del, "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 403);
		g_assert_cmpuint(lrs_test_http("POST", del_url, with_cookie, del, "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 303);
	}
	g_assert_cmpuint(get(f, feed, NULL, NULL, NULL), ==, 404);
}

/* off: saved.enabled false, or a public instance without allow_public */
static void
test_saved_off(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;

	(void)data;
	g_assert_cmpuint(get(f, "/saved", NULL, NULL, NULL), ==, 404);
	g_assert_cmpuint(get(f, "/feeds/x?key=00000000000000000000000000000000", NULL, NULL, NULL), ==, 404);
	g_assert_cmpuint(get(f, "/api/v1/saved", NULL, NULL, NULL), ==, 404);
	g_assert_cmpuint(get(f, "/query?q=data%20%5B%7Ba%3A%201%7D%5D", NULL, &page, NULL), ==, 200);
	g_assert_null(strstr(page, "lql-save"));
}

/* a public instance that opts in serves them */
static void
test_saved_public_opt_in(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	g_assert_cmpuint(get(f, "/saved", NULL, NULL, NULL), ==, 200);
	g_assert_cmpuint(get(f, "/api/v1/saved", NULL, NULL, NULL), ==, 200);
}

static void
test_settings_csrf_and_cookies(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(SoupMessageHeaders) first = NULL;
	g_autoptr(SoupMessageHeaders) saved = NULL;
	g_autofree gchar *page = NULL;
	g_autofree gchar *csrf = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *url = g_strconcat(f->base, "/settings", NULL);
	g_autofree gchar *prefs = NULL;
	g_autofree gchar *themed = NULL;
	g_autofree gchar *bogus_theme = NULL;
	const gchar *set_cookie;

	(void)data;
	g_assert_cmpuint(get(f, "/settings", NULL, &page, &first), ==, 200);
	csrf = set_cookie_value(first, "lrs_csrf");
	g_assert_nonnull(csrf);
	g_assert_cmpuint(strlen(csrf), ==, 48);
	g_assert_nonnull(strstr(soup_message_headers_get_list(first, "Set-Cookie"), "HttpOnly"));
	g_assert_nonnull(strstr(soup_message_headers_get_list(first, "Set-Cookie"), "SameSite=Strict"));
	g_assert_nonnull(strstr(page, csrf));
	g_assert_nonnull(strstr(page, "<option value=\"catppuccin-mocha\" selected>"));

	cookie = g_strconcat("lrs_csrf=", csrf, NULL);
	form = g_strconcat("csrf=", csrf, "&theme=nord&accent=green&cat=code&safe=strict&engines_present=1"
	                   "&block=example.com%0Apinterest.com", NULL);
	{
		const gchar *no_cookie[] = { NULL };
		const gchar *with_cookie[] = { "Cookie", cookie, NULL };
		const gchar *cross_site[] = { "Cookie", cookie, "Origin", "https://evil.example", NULL };

		/* no matching cookie: refused */
		g_assert_cmpuint(lrs_test_http("POST", url, no_cookie, form, "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 403);
		/* cross-origin: refused even with the cookie */
		g_assert_cmpuint(lrs_test_http("POST", url, cross_site, form, "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 403);
		g_assert_cmpuint(lrs_test_http("POST", url, with_cookie, form, "application/x-www-form-urlencoded",
		                               NULL, &saved), ==, 303);
	}
	g_assert_cmpstr(header(saved, "Location"), ==, "/settings?saved=1");
	set_cookie = soup_message_headers_get_list(saved, "Set-Cookie");
	g_assert_nonnull(strstr(set_cookie, "HttpOnly"));
	g_assert_nonnull(strstr(set_cookie, "SameSite=Lax"));
	g_assert_null(strstr(set_cookie, "Secure"));
	prefs = set_cookie_value(saved, "lrs_prefs");
	g_assert_nonnull(prefs);

	{
		g_autofree gchar *jar = g_strconcat("lrs_prefs=", prefs, NULL);
		const gchar *with_prefs[] = { "Cookie", jar, NULL };
		const gchar *bad_prefs[] = { "Cookie", "lrs_prefs=theme%3D%22%3E%3Cscript%3E%26accent%3Dnope", NULL };
		g_autofree gchar *blocked = NULL;

		g_assert_cmpuint(get(f, "/", with_prefs, &themed, NULL), ==, 200);
		g_assert_nonnull(strstr(themed, "data-theme=\"nord\""));
		g_assert_nonnull(strstr(themed, "data-accent=\"green\""));
		/* the visitor's block list applies to their searches */
		g_assert_cmpuint(get(f, "/api/v1/search?q=q&engines=fake&category=web&fields=url", with_prefs, &blocked, NULL), ==, 200);
		g_assert_null(strstr(blocked, "pinterest"));
		/* invalid cookie values fall back to the defaults, never into the page */
		g_assert_cmpuint(get(f, "/", bad_prefs, &bogus_theme, NULL), ==, 200);
		g_assert_nonnull(strstr(bogus_theme, "data-theme=\"catppuccin-mocha\""));
		g_assert_nonnull(strstr(bogus_theme, "data-accent=\"mauve\""));
	}
}

/* A /proxy path for a fixture server path. */
static gchar *
proxy_path(
	Fixture      *f,
	const gchar  *path
){
	g_autofree gchar *url = lrs_test_server_url(f->engines, path);
	g_autofree gchar *encoded = g_uri_escape_string(url, NULL, FALSE);

	return g_strconcat("/proxy?url=", encoded, NULL);
}

static void
on_proxied(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	guint *done = user_data;
	g_autoptr(GBytes) body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, NULL);

	(void)body;
	(*done)++;
}

/*
 * The image proxy's speed rules: images are cached; a refusal is
 * remembered (and cacheable by the browser) instead of fetched again;
 * a slow image host is cut at safe_fetch.media_timeout_ms; simultaneous
 * requests for one image share one fetch.
 */
static void
test_proxy_speed(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *img = proxy_path(f, "/img");
	g_autofree gchar *page = proxy_path(f, "/not-an-image");
	g_autofree gchar *slow = proxy_path(f, "/slow-img");
	g_autofree gchar *shared = proxy_path(f, "/shared-img");
	g_autoptr(SoupMessageHeaders) h = NULL;
	g_autoptr(SoupMessageHeaders) h2 = NULL;
	gint64 started;
	guint i;

	(void)data;
	/* an image: fetched once, then from the cache */
	g_assert_cmpuint(get(f, img, NULL, NULL, &h), ==, 200);
	g_assert_cmpstr(header(h, "Cache-Control"), ==, "public, max-age=86400");
	g_assert_cmpuint(get(f, img, NULL, NULL, NULL), ==, 200);
	g_assert_cmpuint(lrs_test_server_hits(f->engines, "/img"), ==, 1);

	/* not an image: refused, remembered, and cacheable for ttl_media_miss */
	g_assert_cmpuint(get(f, page, NULL, NULL, &h2), ==, 403);
	g_assert_cmpstr(header(h2, "Cache-Control"), ==, "public, max-age=1800");
	g_clear_pointer(&h2, soup_message_headers_unref);
	g_assert_cmpuint(get(f, page, NULL, NULL, &h2), ==, 403);
	g_assert_cmpstr(header(h2, "Cache-Control"), ==, "public, max-age=1800");
	g_assert_cmpuint(lrs_test_server_hits(f->engines, "/not-an-image"), ==, 1);

	/* a slow host: given up after media_timeout_ms (500), not 10 s */
	started = g_get_monotonic_time();
	g_assert_cmpuint(get(f, slow, NULL, NULL, NULL), >=, 500);
	g_assert_cmpint(g_get_monotonic_time() - started, <, 1300 * 1000);

	/* four browsers asking at once: one fetch, four images */
	{
		g_autoptr(SoupSession) session = soup_session_new();
		g_autoptr(GProxyResolver) direct = g_simple_proxy_resolver_new(NULL, NULL);
		g_autofree gchar *url = g_strconcat(f->base, shared, NULL);
		GPtrArray *messages = g_ptr_array_new_with_free_func(g_object_unref);
		guint done = 0;
		gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

		soup_session_set_proxy_resolver(session, direct);
		for (i = 0; i < 4; i++) {
			SoupMessage *message = soup_message_new("GET", url);

			g_ptr_array_add(messages, message);
			soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, on_proxied, &done);
		}
		while (done < 4) {
			g_assert_cmpint(g_get_monotonic_time(), <, deadline);
			g_main_context_iteration(NULL, TRUE);
		}
		for (i = 0; i < 4; i++)
			g_assert_cmpuint(soup_message_get_status(g_ptr_array_index(messages, i)), ==, 200);
		g_assert_cmpuint(lrs_test_server_hits(f->engines, "/shared-img"), ==, 1);
		g_ptr_array_unref(messages);
	}
}

/*
 * A result with a thumbnail (news, videos) is a flex row; its text column
 * must be allowed to shrink, or a long unbroken breadcrumb or title pushes
 * it past the results column and under the sidebar (v0.4.2).
 */
static void
test_media_result_layout(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *css = NULL;
	const gchar *article;

	(void)data;
	g_assert_cmpuint(get(f, "/search?q=lovecraft&category=news&engines=fake-news", NULL, &page, NULL), ==, 200);
	article = strstr(page, "<article class=\"result media\">");
	g_assert_nonnull(article);
	g_assert_nonnull(strstr(article, "</a><div class=\"media-body\"><div class=\"crumb\">"));
	g_assert_cmpuint(get(f, "/static/main.css", NULL, &css, NULL), ==, 200);
	g_assert_nonnull(strstr(css, ".result.media .media-body { flex: 1 1 auto; min-width: 0; }"));
	g_assert_nonnull(strstr(css, ".result .crumb .path { color: var(--overlay1); white-space: nowrap; overflow: hidden;"
	                             " text-overflow: ellipsis; }"));
}

static void
test_proxy_and_static(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *img = lrs_test_server_url(f->engines, "/img");
	g_autofree gchar *encoded = g_uri_escape_string(img, NULL, FALSE);
	g_autofree gchar *path = g_strconcat("/proxy?url=", encoded, NULL);
	g_autofree gchar *themes = NULL;
	g_autoptr(SoupMessageHeaders) h = NULL;

	(void)data;
	g_assert_cmpuint(get(f, path, NULL, NULL, NULL), ==, 403);
	g_assert_cmpuint(get(f, "/proxy?url=javascript:alert(1)", NULL, NULL, NULL), ==, 403);
	g_assert_cmpuint(get(f, "/proxy", NULL, NULL, NULL), ==, 400);
	g_assert_cmpuint(lrs_test_server_hits(f->engines, "/img"), ==, 0);

	g_assert_cmpuint(get(f, "/static/themes.css", NULL, &themes, &h), ==, 200);
	g_assert_nonnull(strstr(themes, ":root[data-theme=\"catppuccin-mocha\"]"));
	g_assert_nonnull(strstr(themes, ":root[data-theme=\"catppuccin-latte\"]"));
	g_assert_true(g_str_has_prefix(header(h, "Content-Type"), "text/css"));
	g_assert_cmpuint(get(f, "/static/htmx.min.js", NULL, NULL, NULL), ==, 200);
	/* refused either by libsoup (400) or by the handler (404), never served */
	g_assert_cmpuint(get(f, "/static/..%2Fbangs.yaml", NULL, NULL, NULL), >=, 400);
	g_assert_cmpuint(get(f, "/static/.hidden", NULL, NULL, NULL), ==, 404);
	g_assert_cmpuint(get(f, "/static/nope.css", NULL, NULL, NULL), ==, 404);
	g_assert_cmpuint(get(f, "/favicon.ico", NULL, NULL, NULL), ==, 200);

	/* pages link assets with the current ?v= token: those are cached for
	 * good; a bare or stale URL must be revalidated so upgrades show */
	{
		g_autofree gchar *home = NULL;
		g_autofree gchar *link = NULL;
		g_autoptr(SoupMessageHeaders) versioned = NULL;
		g_autoptr(SoupMessageHeaders) bare = NULL;
		g_autoptr(SoupMessageHeaders) stale = NULL;
		const gchar *version = f->app->asset_version;

		g_assert_nonnull(version);
		g_assert_cmpuint(strlen(version), ==, 16);
		g_assert_cmpuint(get(f, "/", NULL, &home, NULL), ==, 200);
		link = g_strdup_printf("href=\"/static/main.css?v=%s\"", version);
		g_assert_nonnull(strstr(home, link));
		g_free(link);
		link = g_strdup_printf("/static/main.css?v=%s", version);
		g_assert_cmpuint(get(f, link, NULL, NULL, &versioned), ==, 200);
		g_assert_cmpstr(header(versioned, "Cache-Control"), ==, "public, max-age=31536000, immutable");
		g_assert_cmpuint(get(f, "/static/main.css", NULL, NULL, &bare), ==, 200);
		g_assert_cmpstr(header(bare, "Cache-Control"), ==, "no-cache");
		g_assert_cmpuint(get(f, "/static/themes.css?v=0000000000000000", NULL, NULL, &stale), ==, 200);
		g_assert_cmpstr(header(stale, "Cache-Control"), ==, "no-cache");
	}
}

/* LrsWebExtension modules: opt-in, routes, panel, CSS, refusals. */
/*
 * A result filter that could not run (the relevance model out of credits)
 * shows as a warning notice above the results, escaped, and in the JSON
 * API's "warnings"; a search whose filters ran shows none.
 */
static void
test_filter_warning(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *fine = NULL;
	g_autofree gchar *json = NULL;

	(void)data;
	g_assert_cmpuint(get(f, "/search?q=filter%20fails&engines=fake", NULL, &page, NULL), ==, 200);
	g_assert_nonnull(strstr(page, "<div class=\"notice warning\" role=\"status\">test filter off: "
	                              "its backend is unavailable; results are not filtered</div>"));
	/* the results are still there, unfiltered */
	g_assert_nonnull(strstr(page, "https://safe.example/2"));

	g_assert_cmpuint(get(f, "/search?q=hello&engines=fake", NULL, &fine, NULL), ==, 200);
	g_assert_null(strstr(fine, "notice warning"));

	g_assert_cmpuint(get(f, "/api/v1/search?q=filter%20fails&engines=fake", NULL, &json, NULL), ==, 200);
	g_assert_nonnull(strstr(json, "\"warnings\" : [\n    \"test filter off: its backend is unavailable; "
	                              "results are not filtered\"\n  ]"));
}

static void
test_web_extension(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;
	g_autofree gchar *themes = NULL;
	g_autofree gchar *echo = NULL;
	g_autofree gchar *failed = NULL;
	g_autoptr(SoupMessageHeaders) h = NULL;

	(void)data;
	g_assert_cmpuint(get(f, "/search?q=hello&engines=fake", NULL, &page, NULL), ==, 200);
	g_assert_nonnull(strstr(page, "<aside><section class=\"demo-panel\" data-mount=\"/x/demo\">2 results for hello</section>"));
	g_assert_cmpuint(get(f, "/static/themes.css", NULL, &themes, NULL), ==, 200);
	g_assert_nonnull(strstr(themes, "/* from module demo */\n.demo-panel"));

	g_assert_cmpuint(get(f, "/x/demo/echo?q=%3Cb%3E", NULL, &echo, &h), ==, 201);
	g_assert_cmpstr(echo, ==, "GET echo q=&lt;b&gt; x= client=127.0.0.1");
	g_assert_cmpstr(header(h, "Cache-Control"), ==, "no-store");
	g_assert_cmpuint(get(f, "/x/demo/fail", NULL, &failed, NULL), ==, 403);
	g_assert_nonnull(strstr(failed, "&lt;b&gt;no&lt;/b&gt; way"));
	g_assert_cmpuint(get(f, "/x/nope/echo", NULL, NULL, NULL), ==, 404);

	/* POST: form fields arrive; a cross-site POST never reaches the module */
	{
		g_autofree gchar *url = g_strconcat(f->base, "/x/demo/echo", NULL);
		const gchar *cross_site[] = { "Sec-Fetch-Site", "cross-site", NULL };
		g_autofree gchar *posted = NULL;

		g_assert_cmpuint(lrs_test_http("POST", url, NULL, "x=1%262", "application/x-www-form-urlencoded",
		                               &posted, NULL), ==, 201);
		g_assert_cmpstr(posted, ==, "POST echo q= x=1&amp;2 client=127.0.0.1");
		g_assert_cmpuint(lrs_test_http("POST", url, cross_site, "x=1", "application/x-www-form-urlencoded",
		                               NULL, NULL), ==, 403);
		{
			const gchar *elsewhere[] = { "Origin", "http://evil.example", NULL };

			g_assert_cmpuint(lrs_test_http("POST", url, elsewhere, "x=1", "application/x-www-form-urlencoded",
			                               NULL, NULL), ==, 403);
		}
	}
}

/* Installed but not enabled: an opt-in extension contributes nothing. */
static void
test_web_extension_opt_in(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page = NULL;

	(void)data;
	g_assert_cmpuint(get(f, "/search?q=hello&engines=fake", NULL, &page, NULL), ==, 200);
	g_assert_null(strstr(page, "demo-panel"));
	g_assert_cmpuint(get(f, "/x/demo/echo", NULL, NULL, NULL), ==, 404);
}

static void
test_reload(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	LrsContext *old;

	(void)data;
	old = f->app->context;
	g_assert_true(g_file_set_contents(f->config_path, "server:\n  prot: 1\n", -1, NULL));
	g_assert_false(web_app_reload(f->app, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
	g_clear_error(&error);
	g_assert_true(f->app->context == old);
	g_assert_cmpuint(get(f, "/", NULL, &before, NULL), ==, 200);
	g_assert_nonnull(strstr(before, "<title>libresearch</title>"));

	g_assert_true(g_file_set_contents(f->config_path, "ui:\n  title: renamed\n", -1, NULL));
	g_assert_true(web_app_reload(f->app, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(get(f, "/", NULL, &after, NULL), ==, 200);
	g_assert_nonnull(strstr(after, "<title>renamed</title>"));
}

static void
test_systemd_unit(void)
{
	const gchar *args[] = { "--port", "9000", "--set", "ui.title=100% $HOME \"q\"", NULL };
	g_autofree gchar *plain = web_systemd_quote("--port");
	g_autofree gchar *spaced = web_systemd_quote("a b");
	g_autofree gchar *special = web_systemd_quote("50%$x");
	g_autofree gchar *empty = web_systemd_quote("");
	g_autofree gchar *user = web_systemd_unit("/opt/lrs bin/libresearchd", args,
	                                          "/home/me/.local/bin:/opt/my tools/bin:/usr/bin", FALSE);
	g_autofree gchar *sys = web_systemd_unit("/usr/bin/libresearchd", NULL, NULL, TRUE);
	g_autofree gchar *env = web_systemd_environment("PATH", "/a b:/100%:/$x:/q\"t\\");

	g_assert_cmpstr(plain, ==, "--port");
	g_assert_cmpstr(spaced, ==, "\"a b\"");
	/* systemd expands % specifiers and $ variables: both are doubled */
	g_assert_cmpstr(special, ==, "50%%$$x");
	g_assert_cmpstr(empty, ==, "\"\"");

	g_assert_nonnull(strstr(user, "~/.config/systemd/user/libresearchd.service"));
	g_assert_nonnull(strstr(user, "systemctl --user enable --now libresearchd"));
	g_assert_nonnull(strstr(user,
		"ExecStart=\"/opt/lrs bin/libresearchd\" --port 9000 --set \"ui.title=100%% $$HOME \\\"q\\\"\"\n"));
	g_assert_nonnull(strstr(user, "ExecReload=/bin/kill -HUP $MAINPID\n"));
	g_assert_nonnull(strstr(user, "WantedBy=default.target\n"));
	/* the generating shell's PATH, so agent CLIs are found */
	g_assert_nonnull(strstr(user, "Environment=\"PATH=/home/me/.local/bin:/opt/my tools/bin:/usr/bin\"\n"));
	/* % is a specifier in Environment= (doubled); $ is not expanded there (kept) */
	g_assert_cmpstr(env, ==, "Environment=\"PATH=/a b:/100%%:/$x:/q\\\"t\\\\\"\n");
	g_assert_null(strstr(sys, "PATH="));
	g_assert_null(strstr(user, "DynamicUser"));
	g_assert_true(g_str_has_suffix(user, "\n"));

	g_assert_nonnull(strstr(sys, "/etc/systemd/system/libresearchd.service"));
	g_assert_nonnull(strstr(sys, "ExecStart=/usr/bin/libresearchd\n"));
	g_assert_nonnull(strstr(sys, "DynamicUser=true\n"));
	g_assert_nonnull(strstr(sys, "CacheDirectory=libresearch\n"));
	g_assert_nonnull(strstr(sys, "WantedBy=multi-user.target\n"));
	/* every line that is not a comment is section, key=value, or blank */
	{
		g_auto(GStrv) lines = g_strsplit(sys, "\n", -1);
		guint i;

		for (i = 0; lines[i] != NULL; i++) {
			const gchar *l = lines[i];

			g_assert_true(l[0] == '\0' || l[0] == '#' || l[0] == '[' || strchr(l, '=') != NULL);
		}
	}
}

/* The real binary: prints the unit for its own path and the given options. */
static void
test_systemd_binary(void)
{
	g_autofree gchar *exe = g_build_filename(LRS_TEST_BUILDDIR, "libresearchd", NULL);
	g_autofree gchar *config = g_build_filename(g_get_user_config_dir(), "x.yaml", NULL);
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	g_autofree gchar *expected = NULL;
	g_autofree gchar *real_exe = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { exe, "--generate-systemd-service", "-p", "9123", "-c", config,
	                        "-s", "ui.title=t", NULL };
	const gchar *bad[] = { exe, "--system", NULL };
	gint status = 0;

	g_assert_true(g_file_test(exe, G_FILE_TEST_IS_EXECUTABLE));
	g_assert_true(g_spawn_sync(NULL, (gchar **)argv, NULL, G_SPAWN_DEFAULT, NULL, NULL,
	                           &out, &err, &status, &error));
	g_assert_no_error(error);
	g_assert_true(g_spawn_check_wait_status(status, NULL));
	real_exe = g_canonicalize_filename(exe, NULL);
	expected = g_strdup_printf("ExecStart=%s --config %s --port 9123 --set ui.title=t\n", real_exe, config);
	g_assert_nonnull(strstr(out, expected));
	/* it carries the PATH it was generated with */
	{
		g_autofree gchar *path_line = web_systemd_environment("PATH", g_getenv("PATH"));

		g_assert_nonnull(strstr(out, path_line));
	}
	g_assert_true(g_str_has_prefix(out, "# libresearchd user service"));
	g_assert_cmpstr(err, ==, "");

	g_clear_pointer(&out, g_free);
	g_clear_pointer(&err, g_free);
	g_assert_true(g_spawn_sync(NULL, (gchar **)bad, NULL, G_SPAWN_DEFAULT, NULL, NULL,
	                           &out, &err, &status, NULL));
	g_assert_false(g_spawn_check_wait_status(status, NULL));
	g_assert_nonnull(strstr(err, "--system only applies"));
}

/* LQL over HTTP: /api/v1/query in its formats and errors, the /query
 * page (cards, a table, the plan, errors) and the search box redirect. */
static void
test_query_routes(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(SoupMessageHeaders) headers = NULL;
	g_autofree gchar *body = NULL;
	JsonObject *root;
	JsonObject *err;

	(void)data;
	/* the document */
	g_assert_cmpuint(get(f, "/api/v1/query?q=search%20%22q%22%2C%20engines%3A%20%5B%22fake%22%5D%20%7C%20"
	                        "fields%20url%2C%20title", NULL, &body, &headers), ==, 200);
	g_assert_true(g_str_has_prefix(header(headers, "Content-Type"), "application/json"));
	root = parse_object(parser, body);
	g_assert_cmpstr(json_object_get_string_member(root, "schema"), ==, "libresearch.query/1");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(root, "columns")), ==, 2);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(root, "rows")), ==, 2);
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&headers, soup_message_headers_unref);

	/* the shorthand, csv and fields */
	g_assert_cmpuint(get(f, "/api/v1/query?engines=fake&format=csv&fields=url&q=q%20%7C%20filter%20"
	                        "inurl(%222%22)", NULL, &body, &headers), ==, 200);
	g_assert_true(g_str_has_prefix(header(headers, "Content-Type"), "text/csv"));
	g_assert_cmpstr(body, ==, "url\r\nhttps://safe.example/2\r\n");
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&headers, soup_message_headers_unref);

	/* explain */
	g_assert_cmpuint(get(f, "/api/v1/query?explain=1&format=plain&q=search%20%22q%22%2C%20engines%3A%20"
	                        "%5B%22fake%22%5D%20%7C%20filter%20site(%22safe.example%22)", NULL, &body, NULL), ==, 200);
	g_assert_true(g_str_has_prefix(body, "source: search"));
	g_assert_nonnull(strstr(body, "[checked locally: site:safe.example]"));
	g_clear_pointer(&body, g_free);

	/* errors: position and caret; missing q; rss refused; unknown field */
	g_assert_cmpuint(get(f, "/api/v1/query?q=search%20%22q%22%20%7C%20filter%20(", NULL, &body, NULL), ==, 400);
	err = json_object_get_object_member(parse_object(parser, body), "error");
	g_assert_cmpstr(json_object_get_string_member(err, "code"), ==, "invalid_query");
	g_assert_cmpint(json_object_get_int_member(err, "line"), ==, 1);
	g_assert_nonnull(strstr(json_object_get_string_member(err, "detail"), "^"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/api/v1/query", NULL, NULL, NULL), ==, 400);
	{
		g_autoptr(SoupMessageHeaders) rss_headers = NULL;

		/* RSS of any query: one item per row, the channel links to /query */
		g_assert_cmpuint(get(f, "/api/v1/query?format=rss&q=data%20%5B%7Ba%3A%201%7D%5D", NULL, &body, &rss_headers),
		                 ==, 200);
		g_assert_true(g_str_has_prefix(header(rss_headers, "Content-Type"), "application/rss+xml"));
		g_assert_nonnull(strstr(body, "<description>a: 1</description>"));
		g_assert_nonnull(strstr(body, "/query?q=data%20%5B%7Ba%3A%201%7D%5D</link>"));
		g_clear_pointer(&body, g_free);
	}
	g_assert_cmpuint(get(f, "/api/v1/query?format=atom&q=data%20%5B%7Ba%3A%201%7D%5D", NULL, NULL, NULL), ==, 400);
	g_assert_cmpuint(get(f, "/api/v1/query?fields=b&q=data%20%5B%7Ba%3A%201%7D%5D", NULL, NULL, NULL), ==, 400);

	/* the page: the editor alone, cards, a table, the plan, an error */
	g_assert_cmpuint(get(f, "/query", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "class=\"lql-editor\""));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/query?engines=fake&q=search%20%22q%22", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<article class=\"result\">"));
	/* hostile markup never reaches the page */
	g_assert_null(strstr(body, "<script>alert"));
	g_assert_null(strstr(body, "<img src=x"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/query?engines=fake&q=search%20%22q%22%20%7C%20summarize%20n%20%3D%20count()%2C%20"
	                        "by%3A%20%7Bhost%7D", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<table class=\"lql-table\">"));
	g_assert_nonnull(strstr(body, "<td class=\"num\">2</td>"));
	g_clear_pointer(&body, g_free);

	/* ?preview folds long or multi-line cells behind <details>, keeps
	 * short ones as they are, and leaves cells whole without it */
	{
		g_autofree gchar *q = g_uri_escape_string(
			"data [{t: \"first <line> of the song\\nsecond line\", s: \"short\"}]", NULL, FALSE);
		g_autofree gchar *path = g_strdup_printf("/query?preview=8&q=%s", q);
		g_autofree gchar *whole = g_strdup_printf("/query?q=%s", q);

		g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 200);
		g_assert_nonnull(strstr(body, "<details class=\"lql-fold\"><summary><span class=\"lql-fold-head\">"
		                              "first &lt;l…</span></summary>"
		                              "<div class=\"lql-fold-body\">first &lt;line&gt; of the song\nsecond line</div></details>"));
		g_assert_nonnull(strstr(body, "<td>short</td>"));
		g_assert_nonnull(strstr(body, "name=\"preview\" value=\"8\" checked"));
		g_assert_null(strstr(body, "<line>"));
		g_clear_pointer(&body, g_free);
		g_assert_cmpuint(get(f, whole, NULL, &body, NULL), ==, 200);
		g_assert_null(strstr(body, "lql-fold-body"));
		g_assert_nonnull(strstr(body, "name=\"preview\" value=\"80\">"));
		g_clear_pointer(&body, g_free);
	}
	g_assert_cmpuint(get(f, "/query?explain=1&q=search%20%22q%22", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "class=\"lql-explain\""));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/query?q=search%20%22q%22%20%7C%20filter%20(", NULL, &body, NULL), ==, 400);
	g_assert_nonnull(strstr(body, "class=\"lql-error\""));
	g_clear_pointer(&body, g_free);

	/* the search box: LQL goes to /query, plain text with a bar does not */
	g_assert_cmpuint(get(f, "/search?q=q%20%7C%20limit%201", NULL, NULL, &headers), ==, 303);
	g_assert_cmpstr(header(headers, "Location"), ==, "/query?q=q%20%7C%20limit%201");
	g_clear_pointer(&headers, soup_message_headers_unref);
	g_assert_cmpuint(get(f, "/search?q=rock%20%7C%20roll&engines=fake", NULL, NULL, NULL), ==, 200);
}

static void
test_query_disabled(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	g_assert_cmpuint(get(f, "/api/v1/query?q=data%20%5B%7Ba%3A%201%7D%5D", NULL, NULL, NULL), ==, 403);
	g_assert_cmpuint(get(f, "/query?q=data%20%5B%7Ba%3A%201%7D%5D", NULL, NULL, NULL), ==, 403);
	g_assert_cmpuint(get(f, "/query/assist?q=x%20%7C%20limit%201", NULL, NULL, NULL), ==, 403);
	g_assert_cmpuint(get(f, "/api/v1/query/environment", NULL, NULL, NULL), ==, 403);
	/* the search box searches the text as written */
	g_assert_cmpuint(get(f, "/search?q=q%20%7C%20limit%201&engines=fake", NULL, NULL, NULL), ==, 200);
}

static void
test_query_rate_limit(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	g_assert_cmpuint(get(f, "/api/v1/query?q=data%20%5B%7Ba%3A%201%7D%5D", NULL, NULL, NULL), ==, 200);
	g_assert_cmpuint(get(f, "/query?q=data%20%5B%7Ba%3A%201%7D%5D", NULL, NULL, NULL), ==, 429);
	/* searches have their own budget */
	g_assert_cmpuint(get(f, "/api/v1/search?q=q&engines=fake", NULL, NULL, NULL), ==, 200);
}

/* Editing LQL in the browser: /query/assist, the description, the overlay
 * markup, highlighted examples, the theme mapping. */
static void
test_query_assist(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *body = NULL;
	JsonObject *root;
	JsonArray *completions;

	(void)data;
	/* a plain search: nothing to do */
	g_assert_cmpuint(get(f, "/query/assist?mode=search&pos=3&q=gtk%20docs", NULL, &body, NULL), ==, 200);
	g_assert_false(json_object_get_boolean_member(parse_object(parser, body), "lql"));
	g_clear_pointer(&body, g_free);

	/* the shorthand: the analysis runs on the search query, positions in
	 * the typed text ("é" is one UTF-16 unit) */
	g_assert_cmpuint(get(f, "/query/assist?mode=search&pos=21&q=caf%C3%A9%20docs%20%7C%20filter%20si", NULL, &body,
	                     NULL), ==, 200);
	root = parse_object(parser, body);
	g_assert_true(json_object_get_boolean_member(root, "lql"));
	g_assert_cmpstr(json_object_get_string_member(root, "html"), ==,
	                "<span class=\"lql-text\">caf\xc3\xa9 docs </span><span class=\"lql-pipe\">|</span> "
	                "<span class=\"lql-command\">filter</span> <span class=\"lql-field\">si</span>");
	completions = json_object_get_array_member(root, "completions");
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(completions, 0), "label"), ==, "site");
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(completions, 0), "insert"), ==, "site(");
	g_assert_cmpint(json_object_get_int_member(root, "from"), ==, 19);
	g_assert_cmpint(json_object_get_int_member(root, "to"), ==, 21);
	g_clear_pointer(&body, g_free);

	/* a command half typed after "|" completes in the search box */
	g_assert_cmpuint(get(f, "/query/assist?mode=search&pos=9&q=gtk%20%7C%20fil", NULL, &body, NULL), ==, 200);
	root = parse_object(parser, body);
	g_assert_true(json_object_get_boolean_member(root, "lql"));
	completions = json_object_get_array_member(root, "completions");
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(completions, 0), "label"), ==, "filter");
	g_clear_pointer(&body, g_free);

	/* the editor: a signature inside a call, and a diagnostic with a range */
	g_assert_cmpuint(get(f, "/query/assist?mode=query&pos=25&q=search%20%22x%22%20%7C%20filter%20site(", NULL, &body,
	                     NULL), ==, 200);
	root = parse_object(parser, body);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(root, "signature"), "label"), ==,
	                "site(text: String) -> Boolean");
	g_assert_cmpint(json_object_get_int_member(json_object_get_object_member(root, "signature"), "active"), ==, 0);
	g_assert_true(json_object_get_boolean_member(json_object_get_object_member(root, "diagnostic"), "at_end"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/query/assist?mode=query&pos=0&q=search%20%22x%22%20%7C%20nope%201", NULL, &body, NULL),
	                 ==, 200);
	root = parse_object(parser, body);
	{
		JsonObject *diagnostic = json_object_get_object_member(root, "diagnostic");

		g_assert_nonnull(strstr(json_object_get_string_member(diagnostic, "message"), "nope"));
		g_assert_cmpint(json_object_get_int_member(diagnostic, "from"), ==, 13);
		g_assert_cmpint(json_object_get_int_member(diagnostic, "to"), ==, 17);
		g_assert_false(json_object_get_boolean_member(diagnostic, "at_end"));
		g_assert_nonnull(strstr(json_object_get_string_member(root, "html"), "<span class=\"lql-command lql-diag\">nope</span>"));
	}
	g_clear_pointer(&body, g_free);

	/* the description, for editors */
	g_assert_cmpuint(get(f, "/api/v1/query/environment", NULL, &body, NULL), ==, 200);
	g_assert_true(g_str_has_prefix(body, "{\n  \"schema\": \"lql-environment/1\""));
	g_assert_nonnull(strstr(body, "{\"name\": \"search\", \"parameters\": [{\"name\": \"category\""));
	g_clear_pointer(&body, g_free);

	/* the pages: the overlay, the server-highlighted editor and examples */
	g_assert_cmpuint(get(f, "/", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<div class=\"lql-input\"><textarea name=\"q\""));
	g_assert_nonnull(strstr(body, "<pre class=\"lql-code lql-overlay\" aria-hidden=\"true\"></pre></div>"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/query?q=search%20%22x%22%20%7C%20limit%201&explain=1", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<pre class=\"lql-code lql-overlay\" aria-hidden=\"true\"><span class=\"lql-command\">"
	                              "search</span> <span class=\"lql-string\">&quot;x&quot;</span>"));
	g_assert_nonnull(strstr(body, "<div id=\"lql-status\" class=\"lql-status\""));
	g_assert_nonnull(strstr(body, "<code class=\"lql-code\"><span class=\"lql-command\">search</span>"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/help", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<code class=\"lql-code\"><span class=\"lql-text\">gtk4 list view </span>"));
	g_clear_pointer(&body, g_free);

	/* liblql's rules in themes.css, mapped onto the palette in main.css */
	g_assert_cmpuint(get(f, "/static/themes.css", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, ".lql-command { color: var(--lql-command, #cba6f7); font-weight: 600; }"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/static/main.css", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "--lql-command: var(--mauve);"));
	g_clear_pointer(&body, g_free);

	/* LQL never goes to the suggestion service */
	g_assert_cmpuint(get(f, "/autocomplete?q=gtk%20%7C%20limit%201", NULL, &body, NULL), ==, 200);
	g_assert_true(body == NULL || body[0] == '\0');
}

/* link() values render as anchors: http(s) only, text escaped */
static void
test_query_links(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *table = NULL;
	g_autofree gchar *cards = NULL;
	g_autofree gchar *q = g_uri_escape_string(
		"data {n: \"a <b>\", u: \"https://x.example/a\"}, {n: \"evil\", u: \"javascript:alert(1)\"} "
		"| fields repo = link(n, u), raw = \"[x](https://y.example)\"", NULL, FALSE);
	g_autofree gchar *path = g_strdup_printf("/query?q=%s", q);

	(void)data;
	g_assert_cmpuint(get(f, path, NULL, &table, NULL), ==, 200);
	g_assert_nonnull(strstr(table, "<td><a href=\"https://x.example/a\" rel=\"noreferrer\">a &lt;b&gt;</a></td>"));
	g_assert_nonnull(strstr(table, "<td>[evil](javascript:alert%281%29)</td>"));
	g_assert_null(strstr(table, "href=\"javascript"));
	g_assert_nonnull(strstr(table, "<a href=\"https://y.example\" rel=\"noreferrer\">x</a>"));

	/* chips on result cards too */
	g_assert_cmpuint(get(f, "/query?engines=fake&q=search%20%22q%22%20%7C%20fields_add%20home%20%3D%20"
	                        "link(%22site%22%2C%20%22https%3A%2F%2Fsafe.example%2F%22)", NULL, &cards, NULL), ==, 200);
	g_assert_nonnull(strstr(cards, "<span><b>home</b> <a href=\"https://safe.example/\" rel=\"noreferrer\">site</a></span>"));
}

static void
test_query_assist_limits(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GString) long_query = g_string_new("/query/assist?mode=query&pos=0&q=");

	(void)data;
	while (long_query->len < 200)
		g_string_append(long_query, "aaaa");
	g_assert_cmpuint(get(f, long_query->str, NULL, NULL, NULL), ==, 413);
}

/* ------------------------------------------------------------------------ */
/* The Host check (DNS rebinding)                                           */
/* ------------------------------------------------------------------------ */

/* GET @path with the Host header @host; returns the status. */
static guint
get_as_host(
	Fixture      *f,
	const gchar  *path,
	const gchar  *host
){
	const gchar *headers[] = { "Host", host, NULL };

	return get(f, path, headers, NULL, NULL);
}

/* A private instance only answers to names a page cannot rebind. */
static void
test_host_check(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *machine = g_ascii_strdown(g_get_host_name(), -1);
	g_autofree gchar *machine_port = g_strconcat(machine, ":8087", NULL);
	g_autofree gchar *body = NULL;
	const gchar *rebound[] = { "Host", "evil.example:8087", NULL };

	(void)data;
	/* addresses, localhost names and this machine's name */
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "127.0.0.1:8087"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "[::1]:8087"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "192.168.1.20"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "localhost:8087"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "search.localhost"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", machine_port), ==, 200);

	/* any other name is refused, for pages and the API alike */
	g_assert_cmpuint(get(f, "/api/v1/saved", rebound, &body, NULL), ==, 421);
	g_assert_nonnull(strstr(body, "server.allowed_hosts"));
	g_assert_cmpuint(get_as_host(f, "/", "evil.example"), ==, 421);
	g_assert_cmpuint(get_as_host(f, "/saved", "EVIL.example."), ==, 421);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "localhost.evil.example"), ==, 421);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "127.0.0.1.evil.example"), ==, 421);
}

/* server.allowed_hosts and server.base_url's host extend the list. */
static void
test_host_check_allowed(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "search.lan:8087"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "Search.LAN"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "home.example"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "nas.home.example"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "search.example.org"), ==, 200);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "notahome.example"), ==, 421);
	g_assert_cmpuint(get_as_host(f, "/api/v1/saved", "evil.example"), ==, 421);
}

/* A public instance answers to any name (and has no secrets to rebind to). */
static void
test_host_check_public(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	g_assert_cmpuint(get_as_host(f, "/", "anything.example"), ==, 200);
}

/* "*" turns the check off. */
static void
test_host_check_any(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	g_assert_cmpuint(get_as_host(f, "/", "anything.example"), ==, 200);
}

/* ------------------------------------------------------------------------ */
/* The reader: /read, /api/v1/read, Reader links, page_content and charts   */
/* ------------------------------------------------------------------------ */

static void
test_reader(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page_url = NULL;
	g_autofree gchar *encoded = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;

	(void)data;
	lrs_test_server_add_fixture(f->engines, "/recipe.html", 200, "text/html; charset=utf-8", "reader/recipe.html");
	page_url = lrs_test_server_url(f->engines, "/recipe.html");
	encoded = g_uri_escape_string(page_url, NULL, FALSE);

	/* the reader view: the record rendered, images through /proxy */
	path = g_strdup_printf("/read?url=%s", encoded);
	g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<article class=\"reader reader-kind-recipe\">"));
	g_assert_nonnull(strstr(body, "Butter-Basted Ribeye"));
	/* the button that copies the original's address, not this view's */
	{
		g_autofree gchar *copy = g_strdup_printf("data-copy=\"%s\"", page_url);

		g_assert_nonnull(strstr(body, copy));
	}
	g_assert_nonnull(strstr(body, "src=\"/proxy?url=http"));
	g_assert_nonnull(strstr(body, "<li>Sear in a hot pan.</li>"));
	g_assert_null(strstr(body, "grandmother"));
	g_clear_pointer(&body, g_free);

	/* the form, and a URL that cannot be read */
	g_assert_cmpuint(get(f, "/read", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "class=\"reader-form\""));
	g_assert_nonnull(strstr(body, "<strong>stackexchange</strong>"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/read?url=javascript%3Aalert(1)", NULL, &body, NULL), ==, 400);
	g_assert_nonnull(strstr(body, "could not be read"));
	g_assert_null(strstr(body, "data-copy"));
	g_assert_null(strstr(body, "href=\"javascript:"));
	g_clear_pointer(&body, g_free);

	/* the API: json (the record), org, and bad arguments */
	g_free(path);
	path = g_strdup_printf("/api/v1/read?url=%s", encoded);
	g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "\"schema\" : \"libresearch.page/1\""));
	g_clear_pointer(&body, g_free);
	g_free(path);
	path = g_strdup_printf("/api/v1/read?url=%s&format=org", encoded);
	g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 200);
	g_assert_true(g_str_has_prefix(body, "#+title: Butter-Basted Ribeye\n"));
	g_clear_pointer(&body, g_free);
	g_free(path);
	path = g_strdup_printf("/api/v1/read?url=%s&format=pdf", encoded);
	g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 400);
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/api/v1/read", NULL, &body, NULL), ==, 400);
	g_clear_pointer(&body, g_free);

	/* /query: page_content folded under "Read it here" */
	g_free(path);
	{
		g_autofree gchar *q = g_strdup_printf("read \"%s\"", page_url);
		g_autofree gchar *q_encoded = g_uri_escape_string(q, NULL, FALSE);

		path = g_strdup_printf("/query?q=%s", q_encoded);
	}
	g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<details class=\"reader-inline\"><summary>Read it here"));
	g_clear_pointer(&body, g_free);
}

/* Results from a site the reader knows get a Reader link, except from a
 * confidential engine. */
static void
test_reader_links(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;

	(void)data;
	lrs_test_server_add(f->engines, "/known", 200, "application/json",
	                    "{\"results\":[{\"url\":\"https://en.wikipedia.org/wiki/Tallow\",\"title\":\"Tallow\"},"
	                    "{\"url\":\"https://unknown.example/x\",\"title\":\"Other\"}]}");
	g_assert_cmpuint(get(f, "/search?q=tallow&engines=known", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "class=\"reader-link\" href=\"/read?url=https%3A%2F%2Fen.wikipedia.org%2Fwiki%2FTallow\""));
	g_assert_null(strstr(body, "/read?url=https%3A%2F%2Funknown.example"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/search?q=tallow&engines=secret", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "Tallow"));
	g_assert_null(strstr(body, "reader-link"));
}

/* Links in the reader lead back into it: to pages a site adapter knows and
 * to other pages of a site without one; the rest lead out. */
static void
test_reader_rewrites_links(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *page_url = NULL;
	g_autofree gchar *encoded = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *same = NULL;

	(void)data;
	lrs_test_server_add(f->engines, "/page.html", 200, "text/html; charset=utf-8",
	                    "<html><body><main><p><a href=\"/next.html#part\">next</a> "
	                    "<a href=\"https://en.wikipedia.org/wiki/Tallow#Uses\">tallow</a> "
	                    "<a href=\"https://en.wikipedia.org/wiki/Special:Random\">random</a> "
	                    "<a href=\"https://other.example/\">other</a></p></main></body></html>");
	page_url = lrs_test_server_url(f->engines, "/page.html");
	encoded = g_uri_escape_string(page_url, NULL, FALSE);
	path = g_strdup_printf("/read?url=%s", encoded);
	g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 200);
	same = g_strdup_printf("<a href=\"/read?url=%.*snext.html\">next</a>",
	                       (gint)(strlen(encoded) - strlen("page.html")), encoded);
	g_assert_nonnull(strstr(body, same));
	g_assert_nonnull(strstr(body, "<a href=\"/read?url=https%3A%2F%2Fen.wikipedia.org%2Fwiki%2FTallow\">tallow</a>"));
	g_assert_nonnull(strstr(body, "href=\"https://en.wikipedia.org/wiki/Special:Random\">random</a>"));
	g_assert_nonnull(strstr(body, "<a class=\"reader-out\" rel=\"noopener noreferrer nofollow\" "
	                              "href=\"https://other.example/\">other</a>"));
}

/* two engines for /wiki, under the fixture's engines: */
#define WIKI_ENGINES \
	"  known:\n    categories: [web]\n    format: json\n    url: \"@BASE@/known?q={query}\"\n" \
	"    paging: { start: 1, step: 1 }\n    results: results\n    fields: { url: url, title: title }\n" \
	"  secret:\n    categories: [web]\n    format: json\n    url: \"@BASE@/secret?q={query}\"\n" \
	"    confidential: true\n    results: results\n    fields: { url: url, title: title }\n"

/* /wiki searches the engines in wiki.engines only, and opens articles in
 * the reader */
static void
test_wiki(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;

	(void)data;
	lrs_test_server_add(f->engines, "/known", 200, "application/json",
	                    "{\"results\":[{\"url\":\"https://en.wikipedia.org/wiki/Tallow\",\"title\":\"Tallow & suet\"},"
	                    "{\"url\":\"https://unknown.example/x\",\"title\":\"Other\"}]}");
	lrs_test_server_add(f->engines, "/secret", 200, "application/json",
	                    "{\"results\":[{\"url\":\"https://en.wikipedia.org/wiki/Suet\",\"title\":\"Suet\"}]}");

	/* the form, also for a search that is only a bang */
	g_assert_cmpuint(get(f, "/wiki", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "action=\"/wiki\""));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(get(f, "/wiki?q=%21gh", NULL, &body, NULL), ==, 200);
	g_assert_null(strstr(body, "class=\"result\""));
	g_clear_pointer(&body, g_free);

	/* articles: readable ones open here, with the original beside them;
	 * neither engines= nor a bang changes what is searched */
	g_assert_cmpuint(get(f, "/wiki?q=%21gh+tallow&engines=secret&lang=de", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<h3><a href=\"/read?url=https%3A%2F%2Fen.wikipedia.org%2Fwiki%2FTallow\">"
	                              "Tallow &amp; suet</a></h3>"));
	g_assert_nonnull(strstr(body, "href=\"https://en.wikipedia.org/wiki/Tallow\" rel=\"noreferrer\">Original</a>"));
	g_assert_nonnull(strstr(body, "<h3><a href=\"https://unknown.example/x\" rel=\"noreferrer\">Other</a></h3>"));
	g_assert_null(strstr(body, "Suet"));
	g_assert_nonnull(strstr(body, "/wiki?q=tallow&amp;p=2&amp;lang=de"));
	g_assert_nonnull(strstr(body, "value=\"tallow\""));
	g_clear_pointer(&body, g_free);

	g_assert_cmpuint(get(f, "/wiki?q=tallow&p=x", NULL, &body, NULL), ==, 400);
}

/* A confidential engine's articles are never fetched: they link out. */
static void
test_wiki_confidential(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;

	(void)data;
	lrs_test_server_add(f->engines, "/secret", 200, "application/json",
	                    "{\"results\":[{\"url\":\"https://en.wikipedia.org/wiki/Suet\",\"title\":\"Suet\"}]}");
	g_assert_cmpuint(get(f, "/wiki?q=suet", NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<h3><a href=\"https://en.wikipedia.org/wiki/Suet\" rel=\"noreferrer\">Suet</a></h3>"));
	g_assert_null(strstr(body, "/read?url="));
}

static void
test_wiki_off(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;

	(void)data;
	g_assert_cmpuint(get(f, "/wiki?q=tallow", NULL, &body, NULL), ==, 404);
	g_assert_nonnull(strstr(body, "wiki.engines"));
}

/* the chart command draws inline SVG on /query, without a <style> the CSP
 * would refuse */
static void
test_query_chart(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *body = NULL;
	g_autofree gchar *q = g_uri_escape_string("data {h: \"a\", n: 3}, {h: \"b\", n: 5} | chart bar, x: h, y: n",
	                                          NULL, FALSE);
	g_autofree gchar *path = g_strdup_printf("/query?q=%s", q);

	(void)data;
	g_assert_cmpuint(get(f, path, NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "<figure class=\"lql-chart-figure\"><svg"));
	g_assert_null(strstr(body, "<style>"));
	g_assert_nonnull(strstr(body, "class=\"lql-table\""));
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add("/web/home-headers", Fixture, NULL, fixture_setup, test_home_and_security_headers, fixture_teardown);
	g_test_add("/web/reader", Fixture,
	           "safe_fetch:\n  allow_private: true\nreader:\n  cache_ttl: 0\n  sites: [\"recipe=127.0.0.1\"]\n",
	           fixture_setup, test_reader, fixture_teardown);
	g_test_add("/web/reader-links", Fixture,
	           "  known:\n    categories: [web]\n    format: json\n    url: \"@BASE@/known?q={query}\"\n"
	           "    results: results\n    fields: { url: url, title: title }\n"
	           "  secret:\n    categories: [web]\n    format: json\n    url: \"@BASE@/known?q={query}\"\n"
	           "    confidential: true\n    results: results\n    fields: { url: url, title: title }\n",
	           fixture_setup, test_reader_links, fixture_teardown);
	g_test_add("/web/reader-rewrites-links", Fixture,
	           "safe_fetch:\n  allow_private: true\nreader:\n  cache_ttl: 0\n",
	           fixture_setup, test_reader_rewrites_links, fixture_teardown);
	g_test_add("/web/wiki", Fixture, WIKI_ENGINES "wiki:\n  engines: [known]\n",
	           fixture_setup, test_wiki, fixture_teardown);
	g_test_add("/web/wiki-confidential", Fixture, WIKI_ENGINES "wiki:\n  engines: [secret]\n",
	           fixture_setup, test_wiki_confidential, fixture_teardown);
	g_test_add("/web/wiki-off", Fixture, "wiki:\n  engines: []\n", fixture_setup, test_wiki_off, fixture_teardown);
	g_test_add("/web/query-chart", Fixture, NULL, fixture_setup, test_query_chart, fixture_teardown);
	g_test_add("/web/help", Fixture,
	           "bangs:\n  - { trigger: zz, name: \"Zed <b>& co\", url: \"https://zz.example/?q={query}\" }\n"
	           "privacy:\n  log_queries: false\n",
	           fixture_setup, test_help_page, fixture_teardown);
	g_test_add_func("/web/highlight-dates", test_highlight_and_dates);
	g_test_add("/web/search-escaping", Fixture, NULL, fixture_setup, test_search_page_escaping, fixture_teardown);
	g_test_add("/web/search-redirects", Fixture, NULL, fixture_setup, test_search_redirects_and_errors,
	           fixture_teardown);
	g_test_add("/web/api-search", Fixture, NULL, fixture_setup, test_api_search, fixture_teardown);
	g_test_add("/web/api-errors", Fixture, NULL, fixture_setup, test_api_errors, fixture_teardown);
	g_test_add("/web/searxng", Fixture, NULL, fixture_setup, test_searxng_compat, fixture_teardown);
	g_test_add("/web/api-introspection", Fixture, NULL, fixture_setup, test_api_introspection, fixture_teardown);
	g_test_add("/web/fetch-refused", Fixture, NULL, fixture_setup, test_fetch_api, fixture_teardown);
	g_test_add("/web/fetch-allowed", Fixture, "safe_fetch:\n  allow_private: true\n", fixture_setup,
	           test_fetch_api, fixture_teardown);
	g_test_add("/web/auth", Fixture, "api:\n  require_token: true\n  tokens: [t0ken-one]\n", fixture_setup,
	           test_auth, fixture_teardown);
	g_test_add("/web/cors", Fixture, "api:\n  cors_origins: [\"https://ok.example\"]\n", fixture_setup,
	           test_cors, fixture_teardown);
	g_test_add("/web/rate-limit", Fixture, "rate_limit:\n  enabled: true\n  api_per_minute: 2\n", fixture_setup,
	           test_rate_limit, fixture_teardown);
	g_test_add("/web/settings", Fixture, NULL, fixture_setup, test_settings_csrf_and_cookies, fixture_teardown);
	g_test_add("/web/saved", Fixture, NULL, fixture_setup, test_saved_routes, fixture_teardown);
	g_test_add("/web/host-check", Fixture, NULL, fixture_setup, test_host_check, fixture_teardown);
	g_test_add("/web/host-check-allowed", Fixture,
	           "server:\n  base_url: https://search.example.org/\n  allowed_hosts: [search.lan, .home.example]\n",
	           fixture_setup, test_host_check_allowed, fixture_teardown);
	g_test_add("/web/host-check-public", Fixture, "server:\n  public: true\n", fixture_setup,
	           test_host_check_public, fixture_teardown);
	g_test_add("/web/host-check-any", Fixture, "server:\n  allowed_hosts: [\"*\"]\n", fixture_setup,
	           test_host_check_any, fixture_teardown);
	g_test_add("/web/saved-disabled", Fixture, "saved:\n  enabled: false\n", fixture_setup, test_saved_off,
	           fixture_teardown);
	g_test_add("/web/saved-public", Fixture, "server:\n  public: true\n", fixture_setup, test_saved_off,
	           fixture_teardown);
	g_test_add("/web/saved-public-opt-in", Fixture, "server:\n  public: true\nsaved:\n  allow_public: true\n",
	           fixture_setup, test_saved_public_opt_in, fixture_teardown);
	g_test_add("/web/proxy-static", Fixture, NULL, fixture_setup, test_proxy_and_static, fixture_teardown);
	g_test_add("/web/media-result-layout", Fixture,
	           "  fake-news:\n    categories: [news]\n    format: json\n    url: \"@BASE@/news?q={query}\"\n"
	           "    results: results\n    fields: { url: url, title: title, thumbnail: thumb }\n",
	           fixture_setup, test_media_result_layout, fixture_teardown);
	g_test_add("/web/proxy-speed", Fixture, "safe_fetch:\n  allow_private: true\n  media_timeout_ms: 500\n",
	           fixture_setup, test_proxy_speed, fixture_teardown);
	g_test_add_func("/web/systemd-unit", test_systemd_unit);
	g_test_add_func("/web/systemd-binary", test_systemd_binary);
	g_test_add("/web/extension", Fixture,
	           "plugins:\n  dirs: [\"@EXTDIR@\"]\n"
	           "modules:\n  web-ext:\n    enabled: true\n", fixture_setup, test_web_extension, fixture_teardown);
	g_test_add("/web/extension-opt-in", Fixture,
	           "plugins:\n  dirs: [\"@EXTDIR@\"]\n",
	           fixture_setup, test_web_extension_opt_in, fixture_teardown);
	g_test_add("/web/filter-warning", Fixture,
	           "plugins:\n  dirs: [\"@TESTMODDIR@\"]\n", fixture_setup, test_filter_warning, fixture_teardown);
	g_test_add("/web/reload", Fixture, NULL, fixture_setup, test_reload, fixture_teardown);
	g_test_add("/web/query", Fixture, NULL, fixture_setup, test_query_routes, fixture_teardown);
	g_test_add("/web/query-disabled", Fixture, "lql:\n  enabled: false\n", fixture_setup, test_query_disabled,
	           fixture_teardown);
	g_test_add("/web/query-assist", Fixture, NULL, fixture_setup, test_query_assist, fixture_teardown);
	g_test_add("/web/query-links", Fixture, NULL, fixture_setup, test_query_links, fixture_teardown);
	g_test_add("/web/query-assist-limits", Fixture, "lql:\n  max_query_chars: 64\n", fixture_setup,
	           test_query_assist_limits, fixture_teardown);
	g_test_add("/web/query-rate-limit", Fixture, "rate_limit:\n  enabled: true\n  query_per_minute: 1\n",
	           fixture_setup, test_query_rate_limit, fixture_teardown);
	return g_test_run();
}
