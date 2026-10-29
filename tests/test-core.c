/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-core.c - URL, text, template, JSON-path and model helpers */

#include "support/lrs-test-support.h"

#include <string.h>

/* ------------------------------------------------------------------------ */
/* URLs                                                                     */
/* ------------------------------------------------------------------------ */

/* Secret tokens: hex of the requested length, never repeating. */
static void
test_random_token(void)
{
	g_autofree gchar *a = lrs_random_token(16);
	g_autofree gchar *b = lrs_random_token(16);
	g_autofree gchar *one = lrs_random_token(1);
	const gchar *p;

	g_assert_cmpuint(strlen(a), ==, 32);
	g_assert_cmpuint(strlen(one), ==, 2);
	g_assert_cmpstr(a, !=, b);
	for (p = a; *p != '\0'; p++)
		g_assert_true(g_ascii_isxdigit(*p) && !g_ascii_isupper(*p));
}

static void
test_url_normalize(void)
{
	static const struct { const gchar *in; const gchar *out; } cases[] = {
		{ "https://www.Example.org/", "example.org" },
		{ "http://example.org", "example.org" },
		{ "https://example.org/a/b/", "example.org/a/b" },
		{ "https://example.org:443/x", "example.org/x" },
		{ "http://example.org:80/x", "example.org/x" },
		{ "https://example.org:8443/x", "example.org:8443/x" },
		{ "https://example.org/x#section", "example.org/x" },
		{ "https://example.org/x?utm_source=a&b=2&a=1&fbclid=zz", "example.org/x?a=1&b=2" },
		{ "https://example.org/x?gclid=1", "example.org/x" },
		{ "https://en.m.wikipedia.org/wiki/GLib", "en.wikipedia.org/wiki/GLib" },
		{ "https://m.example.org/page", "example.org/page" },
		{ "https://example.org./x", "example.org/x" },
		{ "NOT A URL", "not a url" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *got = lrs_url_normalize(cases[i].in);

		g_assert_cmpstr(got, ==, cases[i].out);
	}
}

static void
test_url_unwrap(void)
{
	static const struct { const gchar *in; const gchar *out; } cases[] = {
		{ "//duckduckgo.com/l/?uddg=https%3A%2F%2Fdocs.gtk.org%2Fgobject%2F&rut=abc",
		  "https://docs.gtk.org/gobject/" },
		{ "/l/?uddg=https%3A%2F%2Fexample.org%2Fa%3Fb%3Dc", "https://example.org/a?b=c" },
		{ "https://r.search.yahoo.com/_ylt=x/RV=2/RE=1/RO=10/RU=https%3a%2f%2fexample.org%2fpage/RK=2/RS=x-",
		  "https://example.org/page" },
		{ "https://www.bing.com/ck/a?!&&p=abc&u=a1aHR0cHM6Ly9kb2NzLmd0ay5vcmcvZ29iamVjdC9jb25jZXB0cy5odG1s&ntb=1",
		  "https://docs.gtk.org/gobject/concepts.html" },
		{ "https://www.google.com/url?q=https://example.org/x&sa=U", "https://example.org/x" },
		{ "https://www.bing.com/news/apiclick.aspx?ref=FexRss&url=https%3a%2f%2fnews.example%2fa",
		  "https://news.example/a" },
		{ "https://example.org/untouched?u=a1zzz", "https://example.org/untouched?u=a1zzz" },
		/* a wrapper pointing at a non-http target is not unwrapped */
		{ "https://duckduckgo.com/l/?uddg=javascript%3Aalert(1)",
		  "https://duckduckgo.com/l/?uddg=javascript%3Aalert(1)" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *got = lrs_url_unwrap_known(cases[i].in);

		g_assert_cmpstr(got, ==, cases[i].out);
	}
}

static void
test_url_archive(void)
{
	g_autofree gchar *newest = lrs_url_wayback("https://web.archive.org/", "https://example.org/a?b=1#frag", NULL);
	g_autofree gchar *dated = lrs_url_wayback("https://web.archive.org", "http://example.org/", "20200102030405id_");
	g_autofree gchar *today = lrs_url_archive_today("https://archive.ph", "https://example.org/a?b=1");

	g_assert_cmpstr(newest, ==, "https://web.archive.org/web/https://example.org/a?b=1");
	g_assert_cmpstr(dated, ==, "https://web.archive.org/web/20200102030405id_/http://example.org/");
	g_assert_cmpstr(today, ==, "https://archive.ph/newest/https://example.org/a?b=1");
	g_assert_null(lrs_url_wayback("", "https://example.org/", NULL));
	g_assert_null(lrs_url_wayback(NULL, "https://example.org/", NULL));
	g_assert_null(lrs_url_archive_today("https://archive.ph", "javascript:alert(1)"));
	g_assert_null(lrs_url_archive_today("https://archive.ph", "ftp://example.org/"));
}

static void
test_fetch_archive_names(void)
{
	LrsFetchArchive mode = LRS_FETCH_ARCHIVE_ONLY;

	g_assert_true(lrs_fetch_archive_from_string("fallback", &mode));
	g_assert_cmpint(mode, ==, LRS_FETCH_ARCHIVE_FALLBACK);
	g_assert_true(lrs_fetch_archive_from_string("only", &mode));
	g_assert_cmpint(mode, ==, LRS_FETCH_ARCHIVE_ONLY);
	g_assert_true(lrs_fetch_archive_from_string("0", &mode));
	g_assert_cmpint(mode, ==, LRS_FETCH_ARCHIVE_NEVER);
	g_assert_true(lrs_fetch_archive_from_string("true", &mode));
	g_assert_cmpint(mode, ==, LRS_FETCH_ARCHIVE_FALLBACK);
	g_assert_false(lrs_fetch_archive_from_string("sometimes", &mode));
	g_assert_false(lrs_fetch_archive_from_string(NULL, &mode));
	g_assert_cmpstr(lrs_fetch_archive_to_string(LRS_FETCH_ARCHIVE_ONLY), ==, "only");
}

static void
test_url_misc(void)
{
	g_autofree gchar *display = lrs_url_display("https://www.example.org/docs/api/v1/thing?x=1");
	g_autofree gchar *short_display = lrs_url_display("https://example.org/a%20b");
	g_autofree gchar *resolved = lrs_url_resolve("https://example.org/a/b", "../c");
	g_autofree gchar *protocol_relative = lrs_url_resolve("https://example.org/", "//cdn.example/x.png");
	g_autofree gchar *rewritten = lrs_url_replace_host("https://reddit.com/r/linux?x=1", "old.reddit.com");
	g_autofree gchar *param = lrs_url_get_query_param("https://x.example/?a=1&b=two+words&c=%26", "b");
	g_autofree gchar *amp = lrs_url_get_query_param("https://x.example/?a=1&b=two+words&c=%26", "c");
	g_autofree gchar *missing = lrs_url_get_query_param("https://x.example/?a=1", "zz");
	g_autofree gchar *host = lrs_url_get_host("https://Sub.Example.ORG:8080/x");

	g_assert_cmpstr(display, ==, "example.org \xe2\x80\xba docs \xe2\x80\xba api \xe2\x80\xba v1 \xe2\x80\xba \xe2\x80\xa6");
	g_assert_cmpstr(short_display, ==, "example.org \xe2\x80\xba a b");
	g_assert_cmpstr(resolved, ==, "https://example.org/c");
	g_assert_cmpstr(protocol_relative, ==, "https://cdn.example/x.png");
	g_assert_cmpstr(rewritten, ==, "https://old.reddit.com/r/linux?x=1");
	g_assert_cmpstr(param, ==, "two words");
	g_assert_cmpstr(amp, ==, "&");
	g_assert_null(missing);
	g_assert_cmpstr(host, ==, "sub.example.org");

	g_assert_true(lrs_url_is_http("https://example.org"));
	g_assert_true(lrs_url_is_http("HTTP://example.org/x"));
	g_assert_false(lrs_url_is_http("javascript:alert(1)"));
	g_assert_false(lrs_url_is_http("data:text/html,x"));
	g_assert_false(lrs_url_is_http("ftp://example.org"));
	g_assert_false(lrs_url_is_http("https://"));
	g_assert_false(lrs_url_is_http(NULL));

	g_assert_true(lrs_url_host_matches("example.org", "example.org"));
	g_assert_true(lrs_url_host_matches("a.b.example.org", "example.org"));
	g_assert_false(lrs_url_host_matches("notexample.org", "example.org"));
	g_assert_false(lrs_url_host_matches("example.org.evil", "example.org"));
}

/* ------------------------------------------------------------------------ */
/* Text                                                                     */
/* ------------------------------------------------------------------------ */

static void
test_text(void)
{
	g_autofree gchar *space = lrs_text_normalize_space("  a \t b\n\xc2\xa0 c  ");
	g_autofree gchar *entities = lrs_text_decode_entities("&lt;b&gt; &amp;amp; &#39;x&#x27; &copy; &bogus; &#0; &#xD800;");
	g_autofree gchar *stripped = lrs_text_strip_html("<p>Hello <b>world</b></p><script>evil()</script><style>p{}</style>&amp; done");
	g_autofree gchar *lt = lrs_text_strip_html("a < b and c > d");
	g_autofree gchar *truncated = lrs_text_truncate("The quick brown fox jumps over the lazy dog", 20);
	g_autofree gchar *unchanged = lrs_text_truncate("short", 20);
	g_autofree gchar *escaped = lrs_text_escape_html("<a href=\"x\">'&'</a>");
	g_autofree gchar *invalid = lrs_text_normalize_space("ok\xff\xfe end");

	g_assert_cmpstr(space, ==, "a b c");
	g_assert_cmpstr(entities, ==, "<b> &amp; 'x' \xc2\xa9 &bogus; \xef\xbf\xbd \xef\xbf\xbd");
	g_assert_cmpstr(stripped, ==, "Hello world & done");
	g_assert_cmpstr(lt, ==, "a < b and c > d");
	g_assert_cmpstr(truncated, ==, "The quick brown fox\xe2\x80\xa6");
	g_assert_cmpint(g_utf8_strlen(truncated, -1), <=, 20);
	g_assert_cmpstr(unchanged, ==, "short");
	g_assert_cmpstr(escaped, ==, "&lt;a href=&quot;x&quot;&gt;&apos;&amp;&apos;&lt;/a&gt;");
	g_assert_true(g_utf8_validate(invalid, -1, NULL));
}

/* ------------------------------------------------------------------------ */
/* Templates                                                                */
/* ------------------------------------------------------------------------ */

static gchar *
lookup(
	const gchar  *name,
	gpointer      user_data
){
	(void)user_data;
	if (g_strcmp0(name, "q") == 0)
		return g_strdup("a b&c");
	if (g_strcmp0(name, "title") == 0)
		return g_strdup("GObject Type System");
	if (g_strcmp0(name, "secs") == 0)
		return g_strdup("3725");
	if (g_strcmp0(name, "ts") == 0)
		return g_strdup("1700000000");
	if (g_strcmp0(name, "html") == 0)
		return g_strdup("<b>bold</b> &amp; more");
	return NULL;
}

static void
test_template(void)
{
	g_autoptr(GError) error = NULL;
	gboolean complete;
	g_autofree gchar *a = lrs_template_render("https://x/?q={q|urlencode}", lookup, NULL, &complete);
	g_autofree gchar *b = lrs_template_render("/wiki/{title|underscore}", lookup, NULL, NULL);
	g_autofree gchar *c = lrs_template_render("{secs|seconds} {ts|date} {html|strip_html|lower}", lookup, NULL, NULL);
	g_autofree gchar *d = lrs_template_render("{{literal}} {missing}", lookup, NULL, &complete);

	g_assert_cmpstr(a, ==, "https://x/?q=a%20b%26c");
	g_assert_cmpstr(b, ==, "/wiki/GObject_Type_System");
	g_assert_cmpstr(c, ==, "1:02:05 2023-11-14 bold & more");
	g_assert_cmpstr(d, ==, "{literal} ");
	g_assert_false(complete);

	g_assert_true(lrs_template_validate("plain text", NULL));
	g_assert_true(lrs_template_validate("{a|urlencode|lower}", NULL));
	g_assert_false(lrs_template_validate("{a|nope}", &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
	g_clear_error(&error);
	g_assert_false(lrs_template_validate("{unterminated", &error));
	g_clear_error(&error);
	g_assert_false(lrs_template_validate("stray }", &error));
	g_clear_error(&error);
	g_assert_false(lrs_template_validate("{}", &error));
	g_assert_true(lrs_template_has_placeholders("x{y}"));
	g_assert_false(lrs_template_has_placeholders("x{{y}}"));
}

/* ------------------------------------------------------------------------ */
/* JSON paths                                                               */
/* ------------------------------------------------------------------------ */

static void
test_json_path(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GPtrArray) all = NULL;
	g_autoptr(GPtrArray) values = NULL;
	JsonNode *root;
	g_autofree gchar *name = NULL;
	g_autofree gchar *last = NULL;
	g_autofree gchar *number = NULL;
	g_autofree gchar *flag = NULL;
	g_autofree gchar *tags = NULL;
	g_autofree gchar *integral = NULL;
	g_autofree gchar *missing = NULL;

	json_parser_load_from_data(parser,
		"{\"a\":{\"items\":[{\"name\":\"x\",\"n\":3,\"ok\":true,\"tags\":[\"t1\",\"t2\"]},"
		"{\"name\":\"y\",\"d\":2.0}]},\"pages\":{\"9\":{\"t\":1},\"7\":{\"t\":2}}}", -1, NULL);
	root = json_parser_get_root(parser);

	name = lrs_json_path_get_text(root, "a.items[0].name");
	last = lrs_json_path_get_text(root, "a.items[-1].name");
	number = lrs_json_path_get_text(root, "a.items[0].n");
	flag = lrs_json_path_get_text(root, "a.items[0].ok");
	tags = lrs_json_path_get_text(root, "a.items[0].tags");
	integral = lrs_json_path_get_text(root, "a.items[1].d");
	missing = lrs_json_path_get_text(root, "a.items[5].name");
	all = lrs_json_path_select(root, "a.items");
	values = lrs_json_path_select(root, "pages.*");

	g_assert_cmpstr(name, ==, "x");
	g_assert_cmpstr(last, ==, "y");
	g_assert_cmpstr(number, ==, "3");
	g_assert_cmpstr(flag, ==, "true");
	g_assert_cmpstr(tags, ==, "t1, t2");
	g_assert_cmpstr(integral, ==, "2");
	g_assert_null(missing);
	g_assert_cmpuint(all->len, ==, 1);
	g_assert_true(JSON_NODE_HOLDS_ARRAY((JsonNode *)g_ptr_array_index(all, 0)));
	g_assert_cmpuint(values->len, ==, 2);
	g_assert_true(lrs_json_path_lookup(root, "") == root);
	g_assert_true(lrs_json_path_lookup(root, "$") == root);
	g_assert_null(lrs_json_path_lookup(root, "a.items[x]"));
}

/* ------------------------------------------------------------------------ */
/* Models and enums                                                         */
/* ------------------------------------------------------------------------ */

static void
test_query(void)
{
	g_autoptr(LrsQuery) query = lrs_query_new("  gobject  ");
	g_autoptr(LrsQuery) copy = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *long_text = g_strnfill(LRS_QUERY_MAX_LENGTH + 1, 'x');
	const gchar *engines[] = { "ddg", "", "ddg", " bing ", NULL };
	const gchar *off[] = { "bing", NULL };

	g_assert_true(lrs_query_validate(query, NULL));
	lrs_query_set_engines(query, engines);
	g_assert_cmpuint(g_strv_length(query->engines), ==, 2);
	g_assert_true(lrs_query_wants_engine(query, "bing"));
	g_assert_false(lrs_query_wants_engine(query, "mojeek"));
	lrs_query_set_engines(query, NULL);
	lrs_query_set_disabled_engines(query, off);
	g_assert_false(lrs_query_wants_engine(query, "bing"));
	g_assert_true(lrs_query_wants_engine(query, "ddg"));

	copy = lrs_query_copy(query);
	lrs_query_set_text(query, "changed");
	g_assert_cmpstr(copy->text, ==, "  gobject  ");
	g_assert_true(g_strv_contains((const gchar * const *)copy->disabled_engines, "bing"));

	lrs_query_set_text(copy, "   ");
	g_assert_false(lrs_query_validate(copy, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	lrs_query_set_text(copy, long_text);
	g_assert_false(lrs_query_validate(copy, &error));
	g_clear_error(&error);
	lrs_query_set_text(copy, "ok");
	copy->page = 0;
	g_assert_false(lrs_query_validate(copy, &error));
	g_clear_error(&error);
	copy->page = LRS_QUERY_MAX_PAGE + 1;
	g_assert_false(lrs_query_validate(copy, &error));
	g_clear_error(&error);
	copy->page = 1;
	lrs_query_set_language(copy, "en-US&evil=1");
	g_assert_false(lrs_query_validate(copy, &error));
	g_clear_error(&error);
	lrs_query_set_language(copy, "");
	g_assert_null(copy->language);
	lrs_query_set_text(copy, "\xff\xfe");
	g_assert_false(lrs_query_validate(copy, &error));
}

static void
test_result_and_response(void)
{
	g_autoptr(LrsResult) result = lrs_result_new("https://x.example", "T", NULL);
	g_autoptr(LrsResult) copy = NULL;
	g_autoptr(LrsQuery) query = lrs_query_new("q");
	g_autoptr(LrsSearchResponse) response = lrs_search_response_new(query);

	lrs_result_add_engine(result, "a");
	lrs_result_add_engine(result, "a");
	lrs_result_add_engine(result, "b");
	lrs_result_set_extra(result, "stars", "5");
	lrs_result_set_extra(result, "empty", "");
	g_assert_cmpuint(result->engines->len, ==, 2);
	g_assert_cmpstr(lrs_result_get_extra(result, "stars"), ==, "5");
	g_assert_null(lrs_result_get_extra(result, "empty"));
	copy = lrs_result_copy(result);
	lrs_result_set_extra(result, "stars", "6");
	g_assert_cmpstr(lrs_result_get_extra(copy, "stars"), ==, "5");
	g_assert_true(lrs_result_has_engine(copy, "b"));

	/* no statuses: not a failure (bang redirect) */
	g_assert_false(lrs_search_response_all_failed(response));
	g_ptr_array_add(response->statuses, lrs_engine_status_new("a", LRS_ENGINE_STATE_BLOCKED));
	g_ptr_array_add(response->statuses, lrs_engine_status_new("b", LRS_ENGINE_STATE_SUSPENDED));
	g_assert_true(lrs_search_response_all_failed(response));
	g_assert_cmpuint(lrs_search_response_count_failed(response), ==, 1);
	g_ptr_array_add(response->statuses, lrs_engine_status_new("c", LRS_ENGINE_STATE_EMPTY));
	g_assert_false(lrs_search_response_all_failed(response));
}

static void
test_enums(void)
{
	LrsCategory category;
	LrsSafesearch safe;
	LrsTimeRange range;
	LrsOutputFormat format;
	LrsEngineState state;

	g_assert_cmpstr(lrs_category_to_string(LRS_CATEGORY_CODE), ==, "code");
	g_assert_true(lrs_category_from_string("IMAGES", &category));
	g_assert_cmpint(category, ==, LRS_CATEGORY_IMAGES);
	g_assert_true(lrs_category_from_string("general", &category));
	g_assert_cmpint(category, ==, LRS_CATEGORY_WEB);
	g_assert_true(lrs_category_from_string("it", &category));
	g_assert_cmpint(category, ==, LRS_CATEGORY_CODE);
	g_assert_false(lrs_category_from_string("bogus", &category));
	g_assert_false(lrs_category_from_string(NULL, &category));
	g_assert_true(lrs_safesearch_from_string("2", &safe));
	g_assert_cmpint(safe, ==, LRS_SAFESEARCH_STRICT);
	g_assert_false(lrs_safesearch_from_string("3", &safe));
	g_assert_true(lrs_time_range_from_string("", &range));
	g_assert_cmpint(range, ==, LRS_TIME_RANGE_ANY);
	g_assert_true(lrs_output_format_from_string("text", &format));
	g_assert_cmpint(format, ==, LRS_OUTPUT_FORMAT_PLAIN);
	g_assert_true(lrs_engine_state_from_string("parse-mismatch", &state));
	g_assert_true(lrs_engine_state_is_failure(state));
	g_assert_false(lrs_engine_state_is_failure(LRS_ENGINE_STATE_SUSPENDED));
	g_assert_cmpstr(lrs_error_code_to_string(LRS_ERROR_NO_ENGINES), ==, "no_engines");
	g_assert_cmpstr(lrs_error_code_to_string(9999), ==, "unknown");
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/text/random-token", test_random_token);
	g_test_add_func("/url/normalize", test_url_normalize);
	g_test_add_func("/url/unwrap", test_url_unwrap);
	g_test_add_func("/url/misc", test_url_misc);
	g_test_add_func("/url/archive", test_url_archive);
	g_test_add_func("/types/fetch-archive", test_fetch_archive_names);
	g_test_add_func("/text/cleanup", test_text);
	g_test_add_func("/template/render", test_template);
	g_test_add_func("/json-path/select", test_json_path);
	g_test_add_func("/model/query", test_query);
	g_test_add_func("/model/result-response", test_result_and_response);
	g_test_add_func("/model/enums", test_enums);
	return g_test_run();
}
