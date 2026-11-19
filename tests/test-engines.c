/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-engines.c - built-in engine definitions against stored fixtures */

#include "support/lrs-test-support.h"

#include <string.h>

/*
 * Every built-in engine is exercised against a response captured from the
 * real service (tests/fixtures/engines/). When an engine changes its
 * markup, `make test-live` fails for it; refresh the fixture (see
 * docs/testing.org), fix the selectors, and this suite pins the fix.
 */

typedef struct
{
	const gchar   *engine;
	const gchar   *fixture;
	const gchar   *base_uri;
	LrsCategory    category;
	guint          min_results;
	const gchar   *expect_url;     /* a URL that must appear, or NULL */
	gboolean       need_snippet;
	gboolean       need_thumbnail;
} ParseCase;

static const ParseCase parse_cases[] = {
	{ "ddg", "engines/ddg.html", "https://lite.duckduckgo.com/lite/", LRS_CATEGORY_WEB, 8,
	  "https://docs.gtk.org/gobject/concepts.html", TRUE, FALSE },
	{ "brave", "engines/brave.html", "https://search.brave.com/search", LRS_CATEGORY_WEB, 8,
	  "https://en.wikipedia.org/wiki/GObject", TRUE, FALSE },
	{ "bing", "engines/bing.html", "https://www.bing.com/search", LRS_CATEGORY_WEB, 8,
	  "https://docs.gtk.org/gobject/concepts.html", TRUE, FALSE },
	{ "yahoo", "engines/yahoo.html", "https://search.yahoo.com/search", LRS_CATEGORY_WEB, 2,
	  "https://docs.gtk.org/gobject/", TRUE, FALSE },
	{ "wikipedia", "engines/wikipedia.json", "https://en.wikipedia.org/w/api.php", LRS_CATEGORY_WEB, 5,
	  "https://en.wikipedia.org/wiki/GLib", TRUE, FALSE },
	{ "yacy", "engines/yacy.xml", "https://yacy.searchlab.eu/yacysearch.rss", LRS_CATEGORY_WEB, 5,
	  NULL, FALSE, FALSE },
	{ "searxng", "engines/searxng.json", "https://searx.example/search", LRS_CATEGORY_WEB, 2,
	  "https://docs.gtk.org/gobject/", TRUE, FALSE },
	{ "bing-images", "engines/bing-images.html", "https://www.bing.com/images/async", LRS_CATEGORY_IMAGES, 20,
	  "https://serenityinthegarden.blogspot.com/2013/10/garden-gnomes-anyone.html", FALSE, TRUE },
	{ "openverse", "engines/openverse.json", "https://api.openverse.org/v1/images/", LRS_CATEGORY_IMAGES, 2,
	  "https://www.flickr.com/photos/example/1", FALSE, TRUE },
	{ "wikimedia-commons", "engines/wikimedia-commons.json", "https://commons.wikimedia.org/w/api.php",
	  LRS_CATEGORY_IMAGES, 5, NULL, FALSE, TRUE },
	{ "sepiasearch", "engines/sepiasearch.json", "https://sepiasearch.org/api/v1/search/videos",
	  LRS_CATEGORY_VIDEOS, 5, NULL, FALSE, TRUE },
	{ "invidious", "engines/invidious.json", "https://invidious.example/api/v1/search", LRS_CATEGORY_VIDEOS, 2,
	  "https://www.youtube.com/watch?v=rrB13utjYV4", TRUE, FALSE },
	{ "bing-news", "engines/bing-news.xml", "https://www.bing.com/news/search", LRS_CATEGORY_NEWS, 3,
	  NULL, TRUE, FALSE },
	{ "google-news", "engines/google-news.xml", "https://news.google.com/rss/search", LRS_CATEGORY_NEWS, 10,
	  NULL, FALSE, FALSE },
	{ "hackernews", "engines/hackernews.json", "https://hn.algolia.com/api/v1/search", LRS_CATEGORY_NEWS, 10,
	  "https://www.thirtythreeforty.net/posts/2019/12/my-business-card-runs-linux/", FALSE, FALSE },
	{ "github-trending", "engines/github-trending.html", "https://github.com/trending/?since=weekly",
	  LRS_CATEGORY_CODE, 3, "https://github.com/Nutlope/hallmark", TRUE, FALSE },
	{ "github", "engines/github.json", "https://api.github.com/search/repositories", LRS_CATEGORY_CODE, 5,
	  NULL, TRUE, FALSE },
	{ "gitlab", "engines/gitlab.json", "https://gitlab.com/api/v4/projects", LRS_CATEGORY_CODE, 3,
	  NULL, TRUE, FALSE },
	{ "codeberg", "engines/codeberg.json", "https://codeberg.org/api/v1/repos/search", LRS_CATEGORY_CODE, 3,
	  NULL, FALSE, FALSE },
	/* the same API as Codeberg, which runs Forgejo */
	{ "forgejo", "engines/codeberg.json", "https://forge.example/api/v1/repos/search", LRS_CATEGORY_CODE, 3,
	  NULL, FALSE, FALSE },
	/* captured from a `make demo` instance; links resolve against the instance */
	{ "venture", "engines/venture.json", "https://venture.example/api/v1/palette", LRS_CATEGORY_WEB, 5,
	  "https://venture.example/e/arbitrage_strategy/4", TRUE, FALSE },
	{ "crates", "engines/crates.json", "https://crates.io/api/v1/crates", LRS_CATEGORY_CODE, 3,
	  "https://crates.io/crates/glib", TRUE, FALSE },
	{ "npm", "engines/npm.json", "https://registry.npmjs.org/-/v1/search", LRS_CATEGORY_CODE, 3,
	  NULL, FALSE, FALSE },
	{ "pypi", "engines/pypi.json", "https://pypi.org/pypi/pygobject/json", LRS_CATEGORY_CODE, 1,
	  "https://pypi.org/project/PyGObject/", TRUE, FALSE },
	{ "archlinux", "engines/archlinux.json", "https://archlinux.org/packages/search/json/", LRS_CATEGORY_CODE, 5,
	  NULL, TRUE, FALSE },
	{ "fedora", "engines/fedora.json", "https://src.fedoraproject.org/api/0/projects", LRS_CATEGORY_CODE, 3,
	  NULL, FALSE, FALSE },
	{ "stackoverflow", "engines/stackoverflow.json", "https://api.stackexchange.com/2.3/search/advanced",
	  LRS_CATEGORY_CODE, 3, NULL, FALSE, FALSE },
	{ "imdb", "engines/imdb.json", "https://v3.sg.media-imdb.com/suggestion/titles/x/the%20matrix.json",
	  LRS_CATEGORY_VIDEOS, 5, "https://www.imdb.com/title/tt0133093/", TRUE, TRUE },
	{ "tvmaze", "engines/tvmaze.json", "https://api.tvmaze.com/search/shows", LRS_CATEGORY_VIDEOS, 5,
	  "https://www.tvmaze.com/shows/1825/the-expanse", FALSE, TRUE },
	{ "reddit", "engines/reddit.xml", "https://www.reddit.com/search.rss", LRS_CATEGORY_WEB, 10,
	  NULL, FALSE, FALSE },
	{ "genius", "engines/genius.json", "https://genius.com/api/search/song", LRS_CATEGORY_WEB, 5,
	  "https://genius.com/Sabaton-primo-victoria-lyrics", TRUE, TRUE },
	{ "genius-lyrics", "engines/genius-lyrics.json", "https://genius.com/api/search/lyrics", LRS_CATEGORY_WEB, 5,
	  NULL, TRUE, TRUE },
	{ "lrclib", "engines/lrclib.json", "https://lrclib.net/api/search", LRS_CATEGORY_WEB, 3,
	  "https://lrclib.net/api/get/34693064", TRUE, FALSE },
	{ "openlibrary", "engines/openlibrary.json", "https://openlibrary.org/search.json", LRS_CATEGORY_WEB, 5,
	  "https://openlibrary.org/works/OL893414W", TRUE, TRUE },
	{ "musicbrainz", "engines/musicbrainz.json", "https://musicbrainz.org/ws/2/recording", LRS_CATEGORY_WEB, 3,
	  "https://musicbrainz.org/recording/ffd23545-efa7-4470-9279-46101271dc78", TRUE, FALSE },
};

/* Every built-in definition is valid and has a parse case. */
static void
test_all_definitions_load(void)
{
	g_auto(GStrv) names = g_resources_enumerate_children("/org/libresearch/engines", 0, NULL);
	guint i;
	guint j;

	g_assert_nonnull(names);
	g_assert_cmpuint(g_strv_length(names), >=, 20);
	for (i = 0; names[i] != NULL; i++) {
		g_autofree gchar *id = g_strndup(names[i], strlen(names[i]) - 5);
		g_autoptr(LrsEngine) engine = lrs_test_builtin_engine(id);
		gboolean covered = g_strcmp0(id, "mojeek") == 0 || g_strcmp0(id, "startpage") == 0;

		g_assert_cmpstr(lrs_engine_get_id(engine), ==, id);
		g_assert_cmpuint(lrs_engine_get_categories(engine), !=, 0);
		g_assert_nonnull(lrs_engine_get_homepage(engine));
		for (j = 0; j < G_N_ELEMENTS(parse_cases) && !covered; j++)
			covered = g_strcmp0(parse_cases[j].engine, id) == 0;
		if (!covered)
			g_error("engine '%s' has no fixture parse case", id);
	}
}

static void
run_parse_case(
	gconstpointer  data
){
	const ParseCase *pc = data;
	g_autoptr(LrsEngine) engine = lrs_test_builtin_engine(pc->engine);
	g_autoptr(GBytes) body = lrs_test_fixture_bytes(pc->fixture);
	g_autoptr(LrsQuery) query = lrs_query_new("glib gobject");
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) error = NULL;
	gboolean found_url = pc->expect_url == NULL;
	gboolean any_snippet = FALSE;
	gboolean any_thumb = FALSE;
	guint i;

	query->category = pc->category;
	results = lrs_engine_parse(engine, query, pc->base_uri, body, &error);
	g_assert_no_error(error);
	g_assert_nonnull(results);
	if (results->len < pc->min_results)
		g_error("%s: %u results, expected at least %u", pc->engine, results->len, pc->min_results);
	g_assert_cmpint(lrs_engine_classify(engine, 200, body, results->len), ==, LRS_ENGINE_STATE_OK);

	for (i = 0; i < results->len; i++) {
		LrsResult *r = g_ptr_array_index(results, i);

		/* invariants every consumer relies on */
		g_assert_true(lrs_url_is_http(r->url));
		g_assert_true(r->title != NULL && r->title[0] != '\0');
		g_assert_true(g_utf8_validate(r->title, -1, NULL));
		g_assert_null(strchr(r->title, '<'));
		g_assert_cmpint(r->category, ==, pc->category);
		g_assert_true(lrs_result_has_engine(r, pc->engine));
		g_assert_cmpuint(r->position, ==, i + 1);
		g_assert_nonnull(r->normalized_url);
		/* no engine click-trackers survive */
		g_assert_null(strstr(r->url, "duckduckgo.com/l/"));
		g_assert_null(strstr(r->url, "bing.com/ck/a"));
		g_assert_null(strstr(r->url, "r.search.yahoo.com"));
		if (r->thumbnail != NULL)
			g_assert_true(lrs_url_is_http(r->thumbnail));
		if (g_strcmp0(r->url, pc->expect_url) == 0)
			found_url = TRUE;
		any_snippet = any_snippet || r->snippet != NULL;
		any_thumb = any_thumb || r->thumbnail != NULL;
	}
	if (!found_url)
		g_error("%s: expected result %s not found", pc->engine, pc->expect_url);
	if (pc->need_snippet)
		g_assert_true(any_snippet);
	if (pc->need_thumbnail)
		g_assert_true(any_thumb);
}

static void
test_blocked_pages(void)
{
	static const struct { const gchar *engine; const gchar *fixture; guint status; } cases[] = {
		{ "mojeek", "engines/mojeek-captcha.html", 403 },
		{ "mojeek", "engines/mojeek-captcha.html", 200 },
		{ "startpage", "engines/startpage-captcha.html", 200 },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LrsEngine) engine = lrs_test_builtin_engine(cases[i].engine);
		g_autoptr(GBytes) body = lrs_test_fixture_bytes(cases[i].fixture);
		g_autoptr(LrsQuery) query = lrs_query_new("q");
		g_autoptr(GPtrArray) results = lrs_engine_parse(engine, query, "https://x/", body, NULL);

		g_assert_cmpuint(results->len, ==, 0);
		g_assert_cmpint(lrs_engine_classify(engine, cases[i].status, body, 0), ==, LRS_ENGINE_STATE_BLOCKED);
	}
}

static void
test_empty_mismatch_and_malformed(void)
{
	g_autoptr(LrsEngine) ddg = lrs_test_builtin_engine("ddg");
	g_autoptr(LrsEngine) github = lrs_test_builtin_engine("github");
	g_autoptr(GBytes) empty = lrs_test_fixture_bytes("engines/ddg-empty.html");
	g_autoptr(GBytes) changed = lrs_test_fixture_bytes("engines/ddg-layout-changed.html");
	g_autoptr(GBytes) truncated = lrs_test_fixture_bytes("engines/github-truncated.json");
	g_autoptr(GBytes) nothing = g_bytes_new_static("", 0);
	g_autoptr(GBytes) no_data = g_bytes_new(NULL, 0);  /* what an empty HTTP body arrives as */
	g_autoptr(LrsQuery) query = lrs_query_new("q");
	g_autoptr(GPtrArray) a = NULL;
	g_autoptr(GPtrArray) b = NULL;
	g_autoptr(GError) error = NULL;

	a = lrs_engine_parse(ddg, query, "https://lite.duckduckgo.com/", empty, NULL);
	g_assert_cmpuint(a->len, ==, 0);
	g_assert_cmpint(lrs_engine_classify(ddg, 200, empty, 0), ==, LRS_ENGINE_STATE_EMPTY);

	/* the page is clearly a results page, but nothing parsed: selectors broke */
	b = lrs_engine_parse(ddg, query, "https://lite.duckduckgo.com/", changed, NULL);
	g_assert_cmpuint(b->len, ==, 0);
	g_assert_cmpint(lrs_engine_classify(ddg, 200, changed, 0), ==, LRS_ENGINE_STATE_PARSE_MISMATCH);

	g_assert_null(lrs_engine_parse(github, query, "https://api.github.com/", truncated, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_PARSE);
	g_clear_error(&error);
	g_assert_null(lrs_engine_parse(ddg, query, "https://x/", nothing, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_PARSE);

	/* status classification */
	g_assert_cmpint(lrs_engine_classify(github, 429, NULL, 0), ==, LRS_ENGINE_STATE_BLOCKED);
	g_assert_cmpint(lrs_engine_classify(github, 503, NULL, 0), ==, LRS_ENGINE_STATE_BLOCKED);
	g_assert_cmpint(lrs_engine_classify(github, 500, NULL, 0), ==, LRS_ENGINE_STATE_FETCH_ERROR);
	g_assert_cmpint(lrs_engine_classify(github, 404, NULL, 0), ==, LRS_ENGINE_STATE_EMPTY);

	/* an empty body with an error status (Yahoo's bare HTTP 500) is
	 * classified by status, not crashed on while looking for markers */
	g_assert_cmpint(lrs_engine_classify(ddg, 500, no_data, 0), ==, LRS_ENGINE_STATE_FETCH_ERROR);
	g_assert_cmpint(lrs_engine_classify(ddg, 200, no_data, 0), ==, LRS_ENGINE_STATE_EMPTY);
	g_assert_cmpint(lrs_engine_classify(ddg, 429, no_data, 0), ==, LRS_ENGINE_STATE_BLOCKED);
}

/* Hostile values: non-http URLs dropped, markup stripped, relative resolved. */
static void
test_hostile_results(void)
{
	g_autoptr(LrsEngine) engine = NULL;
	g_autoptr(GBytes) body = lrs_test_fixture_bytes("engines/hostile.json");
	g_autoptr(LrsQuery) query = lrs_query_new("q");
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) error = NULL;
	LrsResult *r;

	engine = lrs_declarative_engine_new_from_data(
		"id: hostile\ncategories: [web]\nformat: json\nurl: \"https://engine.example/s?q={query}\"\n"
		"results: results\nfields:\n  url: url\n  title: title\n  snippet: snippet\n  thumbnail: thumbnail\n",
		-1, "test", &error);
	g_assert_no_error(error);
	results = lrs_engine_parse(engine, query, "https://engine.example/s?q=q", body, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(results->len, ==, 3);
	r = g_ptr_array_index(results, 0);
	g_assert_cmpstr(r->url, ==, "https://ok.example/1");
	g_assert_null(strchr(r->title, '<'));
	g_assert_cmpstr(r->title, ==, "Title & \"quotes\"");
	g_assert_null(strstr(r->snippet, "onerror"));
	r = g_ptr_array_index(results, 1);
	g_assert_cmpstr(r->url, ==, "https://engine.example/relative/path");
	r = g_ptr_array_index(results, 2);
	g_assert_null(r->thumbnail);
}

static void
test_definition_errors(void)
{
	static const struct { const gchar *yaml; const gchar *fragment; } bad[] = {
		{ "name: x\ncategories: [web]\nurl: https://x/\nresults: //a\nfields: { url: '@href' }\n", "without an id" },
		{ "id: \"bad id\"\ncategories: [web]\n", "may only contain" },
		{ "id: x\ncategories: [web]\nurl: https://x/\nresults: //a\nfields: { url: '@href' }\nbogus: 1\n", "unknown definition key 'bogus'" },
		{ "id: x\nurl: https://x/\nresults: //a\nfields: { url: '@href' }\n", "categories" },
		{ "id: x\ncategories: [books]\nurl: https://x/\n", "unknown category" },
		{ "id: x\ncategories: [web]\nresults: //a\nfields: { url: '@href' }\n", "'url' is required" },
		{ "id: x\ncategories: [web]\nurl: \"https://x/{q|nope}\"\nresults: //a\nfields: { url: '@href' }\n", "unknown filter" },
		{ "id: x\ncategories: [web]\nurl: https://x/\nresults: \"//a[\"\nfields: { url: '@href' }\n", "invalid results XPath" },
		{ "id: x\ncategories: [web]\nurl: https://x/\nresults: //a\nfields: { url: \"./[[\" }\n", "invalid XPath" },
		{ "id: x\ncategories: [web]\nurl: https://x/\nresults: //a\nfields: { title: x }\n", "fields.url is required" },
		{ "id: x\ncategories: [web]\nurl: https://x/\nresults: //a\nfields: { url: '@href', price: x }\n", "unknown field 'price'" },
		{ "id: x\ncategories: [web]\nformat: csv\nurl: https://x/\n", "format must be" },
		{ "id: x\ncategories: [web]\nmethod: PUT\nurl: https://x/\n", "GET or POST" },
		{ "id: x\ncategories: [web]\nurl: https://x/\nresults: //a\nfields: { url: '@href' }\nmax_results: 0\n", "max_results" },
		{ "id: x\ncategories: [web]\nurl: https://x/\nresults: //a\nfields: { url: '@href' }\nunwrap: [ { regex: \"(\" } ]\n", "unwrap[0]" },
		{ "id: x\ncategories: [web]\nurl: https://x/\nresults: //a\nfields: { url: '@href' }\nweight: -1\n", "weight" },
		{ "id: x\ncategories: [web]\nformat: json\nurl: https://x/\nfields: { url: { xpath: '@a' } }\n", "xpath is not available" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++) {
		g_autoptr(GError) error = NULL;
		g_autoptr(LrsEngine) engine = lrs_declarative_engine_new_from_data(bad[i].yaml, -1, "test", &error);

		g_assert_null(engine);
		g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
		if (strstr(error->message, bad[i].fragment) == NULL)
			g_error("case %u: '%s' does not mention '%s'", i, error->message, bad[i].fragment);
	}
}

static void
test_request_building(void)
{
	g_autoptr(LrsEngine) ddg = lrs_test_builtin_engine("ddg");
	g_autoptr(LrsEngine) wiki = lrs_test_builtin_engine("wikipedia");
	g_autoptr(LrsEngine) post = NULL;
	g_autoptr(LrsQuery) query = lrs_query_new("c++ & glib");
	g_autoptr(SoupMessage) m1 = NULL;
	g_autoptr(SoupMessage) m2 = NULL;
	g_autoptr(SoupMessage) m3 = NULL;
	g_autofree gchar *u1 = NULL;
	g_autofree gchar *u2 = NULL;

	query->page = 3;
	query->time_range = LRS_TIME_RANGE_WEEK;
	query->safesearch = LRS_SAFESEARCH_OFF;
	lrs_query_set_language(query, "de-DE");
	m1 = lrs_engine_build_message(ddg, query, NULL);
	u1 = g_uri_to_string(soup_message_get_uri(m1));
	g_assert_nonnull(strstr(u1, "q=c%2B%2B%20%26%20glib"));
	g_assert_nonnull(strstr(u1, "s=60"));
	g_assert_nonnull(strstr(u1, "kl=de-de"));
	g_assert_nonnull(strstr(u1, "df=w"));
	g_assert_nonnull(strstr(u1, "kp=-2"));
	g_assert_cmpstr(soup_message_headers_get_one(soup_message_get_request_headers(m1), "Referer"),
	                ==, "https://lite.duckduckgo.com/");

	m2 = lrs_engine_build_message(wiki, query, NULL);
	u2 = g_uri_to_string(soup_message_get_uri(m2));
	g_assert_true(g_str_has_prefix(u2, "https://de.wikipedia.org/"));
	g_assert_nonnull(strstr(soup_message_headers_get_one(soup_message_get_request_headers(m2), "User-Agent"),
	                        "libresearch/"));

	post = lrs_declarative_engine_new_from_data(
		"id: p\ncategories: [web]\nmethod: POST\nurl: https://x.example/s\nbody: \"q={query}&page={page}\"\n"
		"results: //a\nfields: { url: '@href' }\n", -1, "test", NULL);
	m3 = lrs_engine_build_message(post, query, NULL);
	g_assert_cmpstr(soup_message_get_method(m3), ==, "POST");
	g_assert_cmpstr(soup_message_headers_get_content_type(soup_message_get_request_headers(m3), NULL),
	                ==, "application/x-www-form-urlencoded");
}

static void
test_overrides_and_instances(void)
{
	g_autoptr(LrsEngine) inv = lrs_test_builtin_engine("invidious");
	g_autoptr(LrsEngine) ddg = lrs_test_builtin_engine("ddg");
	g_autoptr(LrsConfig) config = lrs_config_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsQuery) query = lrs_query_new("q");
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *uri = NULL;

	/* an engine needing an instance is unavailable until it has one */
	g_assert_false(lrs_engine_get_enabled(inv));
	g_assert_nonnull(strstr(lrs_engine_get_disabled_reason(inv), "engines.invidious.instance"));
	lrs_config_load_data(config, "engines:\n  invidious:\n    instance: https://inv.example/\n"
	                     "  ddg:\n    weight: 2.5\n    timeout_ms: 1500\n    enabled: false\n"
	                     "  bad:\n    colour: red\n", -1, "t", NULL);
	g_assert_true(lrs_engine_configure(inv, lrs_config_get_engine_config(config, "invidious"), &error));
	g_assert_no_error(error);
	g_assert_null(lrs_engine_get_disabled_reason(inv));
	lrs_engine_set_enabled(inv, TRUE);
	message = lrs_engine_build_message(inv, query, NULL);
	uri = g_uri_to_string(soup_message_get_uri(message));
	g_assert_true(g_str_has_prefix(uri, "https://inv.example/api/v1/search"));

	g_assert_true(lrs_engine_configure(ddg, lrs_config_get_engine_config(config, "ddg"), &error));
	g_assert_cmpfloat(lrs_engine_get_weight(ddg), ==, 2.5);
	g_assert_cmpuint(lrs_engine_get_timeout_ms(ddg), ==, 1500);
	g_assert_false(lrs_engine_get_enabled(ddg));

	g_assert_false(lrs_engine_configure(ddg, lrs_config_get_engine_config(config, "bad"), &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
}

/* Opt-in (make test-live): every enabled engine must still answer. */
static void
test_live(void)
{
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(LrsSearchService) service = NULL;
	g_autoptr(GPtrArray) engines = NULL;
	GString *report = g_string_new(NULL);
	guint failures = 0;
	guint i;

	if (!lrs_test_live()) {
		g_test_skip("live tests need LRS_TEST_LIVE=1 (make test-live)");
		g_string_free(report, TRUE);
		return;
	}
	context = lrs_test_context("cache:\n  enabled: false\nsearch:\n  infoboxes: false\n  timeout_ms: 8000\n");
	service = lrs_search_service_new(context);
	engines = lrs_context_list_engines(context);
	for (i = 0; i < engines->len; i++) {
		LrsEngine *engine = g_ptr_array_index(engines, i);
		const gchar *ids[] = { lrs_engine_get_id(engine), NULL };
		g_autoptr(LrsQuery) query = lrs_query_new("linux");
		g_autoptr(LrsSearchResponse) response = NULL;
		g_autoptr(GError) error = NULL;
		LrsEngineStatus *status;
		gint c;

		if (!lrs_engine_get_enabled(engine))
			continue;
		for (c = 0; c < LRS_CATEGORY_COUNT; c++) {
			if (lrs_engine_supports_category(engine, (LrsCategory)c)) {
				query->category = (LrsCategory)c;
				break;
			}
		}
		if (g_strcmp0(ids[0], "pypi") == 0)
			lrs_query_set_text(query, "requests");
		lrs_query_set_engines(query, ids);
		response = lrs_search_service_search_sync(service, query, NULL, NULL, &error);
		g_assert_no_error(error);
		status = g_ptr_array_index(response->statuses, 0);
		g_string_append_printf(report, "%-18s %-15s %3u results %5" G_GINT64_FORMAT " ms %s\n",
		                       status->engine_id, lrs_engine_state_to_string(status->state),
		                       status->n_results, status->elapsed_ms,
		                       status->message != NULL ? status->message : "");
		if (status->state == LRS_ENGINE_STATE_PARSE_MISMATCH ||
		    status->state == LRS_ENGINE_STATE_FETCH_ERROR)
			failures++;
	}
	g_test_message("live engine report:\n%s", report->str);
	g_printerr("%s", report->str);
	g_string_free(report, TRUE);
	/* blocked/timeouts depend on the network; broken parsers do not */
	g_assert_cmpuint(failures, ==, 0);
}

/* GitHub trending: the page's rows with numeric extras, and the URL a
 * language (or "any") and a time range make. */
static void
test_github_trending(void)
{
	g_autoptr(LrsEngine) engine = lrs_test_builtin_engine("github-trending");
	g_autoptr(GBytes) body = lrs_test_fixture_bytes("engines/github-trending.html");
	g_autoptr(LrsQuery) query = lrs_query_new("any");
	g_autoptr(LrsQuery) rust = lrs_query_new("C++");
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(SoupMessage) all = NULL;
	g_autoptr(SoupMessage) lang = NULL;
	g_autofree gchar *all_url = NULL;
	g_autofree gchar *lang_url = NULL;
	LrsResult *first;

	g_assert_false(lrs_engine_get_enabled(engine));
	query->category = LRS_CATEGORY_CODE;
	query->time_range = LRS_TIME_RANGE_WEEK;
	results = lrs_engine_parse(engine, query, "https://github.com/trending/?since=weekly", body, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(results->len, ==, 3);
	first = g_ptr_array_index(results, 0);
	g_assert_cmpstr(first->url, ==, "https://github.com/Nutlope/hallmark");
	g_assert_cmpstr(first->title, ==, "Nutlope/hallmark");
	g_assert_cmpstr(first->snippet, ==, "Anti-AI-slop design skill for Claude Code, Cursor, and Codex.");
	g_assert_cmpstr(lrs_result_get_extra(first, "language"), ==, "CSS");
	g_assert_cmpstr(lrs_result_get_extra(first, "stars"), ==, "45118");
	g_assert_cmpstr(lrs_result_get_extra(first, "forks"), ==, "2396");
	g_assert_cmpstr(lrs_result_get_extra(first, "stars_period"), ==, "11566");

	all = lrs_engine_build_message(engine, query, NULL);
	all_url = g_uri_to_string(soup_message_get_uri(all));
	g_assert_cmpstr(all_url, ==, "https://github.com/trending/?since=weekly");
	rust->time_range = LRS_TIME_RANGE_DAY;
	lang = lrs_engine_build_message(engine, rust, NULL);
	lang_url = g_uri_to_string(soup_message_get_uri(lang));
	g_assert_cmpstr(lang_url, ==, "https://github.com/trending/c%2B%2B?since=daily");

	/* the filter on its own */
	{
		g_autofree gchar *a = lrs_template_apply_filter("wildcard", " All ");
		g_autofree gchar *b = lrs_template_apply_filter("wildcard", "*");
		g_autofree gchar *c = lrs_template_apply_filter("wildcard", " rust ");

		g_assert_cmpstr(a, ==, "");
		g_assert_cmpstr(b, ==, "");
		g_assert_cmpstr(c, ==, "rust");
	}
}

/* Parses @fixture with the built-in @id and returns result @index. */
static LrsResult *
media_result(
	const gchar  *id,
	const gchar  *fixture,
	const gchar  *url,
	LrsCategory   category,
	guint         index
){
	g_autoptr(LrsEngine) engine = lrs_test_builtin_engine(id);
	g_autoptr(GBytes) body = lrs_test_fixture_bytes(fixture);
	g_autoptr(LrsQuery) query = lrs_query_new("sample");
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) error = NULL;

	/* media engines answer only when asked for: bangs or engines: [...] */
	g_assert_false(lrs_engine_get_enabled(engine));
	query->category = category;
	results = lrs_engine_parse(engine, query, url, body, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(results->len, >, index);
	return lrs_result_ref(g_ptr_array_index(results, index));
}

/* Builds the request URL @id makes for @text in @time_range. */
static gchar *
media_request_url(
	const gchar   *id,
	const gchar   *text,
	LrsTimeRange   time_range
){
	g_autoptr(LrsEngine) engine = lrs_test_builtin_engine(id);
	g_autoptr(LrsQuery) query = lrs_query_new(text);
	g_autoptr(SoupMessage) message = NULL;

	query->time_range = time_range;
	message = lrs_engine_build_message(engine, query, NULL);
	g_assert_nonnull(message);
	return g_uri_to_string(soup_message_get_uri(message));
}

/* Media, social and lyrics engines: the fields each one fills from its
 * fixture, and the requests they make. */
static void
test_media_engines(void)
{
	g_autoptr(LrsResult) imdb = NULL;
	g_autoptr(LrsResult) tv = NULL;
	g_autoptr(LrsResult) post = NULL;
	g_autoptr(LrsResult) song = NULL;
	g_autoptr(LrsResult) line = NULL;
	g_autoptr(LrsResult) lrc = NULL;
	g_autoptr(LrsResult) book = NULL;
	g_autoptr(LrsResult) recording = NULL;
	g_autofree gchar *imdb_url = NULL;
	g_autofree gchar *reddit_url = NULL;
	g_autofree gchar *reddit_all_url = NULL;
	g_autofree gchar *mb_url = NULL;

	/* IMDb: "title (year)", type and cast, the poster */
	imdb = media_result("imdb", "engines/imdb.json", "https://v3.sg.media-imdb.com/suggestion/titles/x/m.json",
	                    LRS_CATEGORY_VIDEOS, 0);
	g_assert_cmpstr(imdb->url, ==, "https://www.imdb.com/title/tt0133093/");
	g_assert_cmpstr(imdb->title, ==, "The Matrix (1999)");
	g_assert_cmpstr(imdb->snippet, ==, "feature · Keanu Reeves, Laurence Fishburne");
	g_assert_true(g_str_has_prefix(imdb->thumbnail, "https://m.media-amazon.com/"));
	g_assert_cmpstr(lrs_result_get_extra(imdb, "imdb_id"), ==, "tt0133093");
	g_assert_cmpstr(lrs_result_get_extra(imdb, "year"), ==, "1999");

	/* TVmaze: a streaming show's network falls back to its web channel */
	tv = media_result("tvmaze", "engines/tvmaze.json", "https://api.tvmaze.com/search/shows", LRS_CATEGORY_VIDEOS, 0);
	g_assert_cmpstr(tv->title, ==, "The Expanse");
	g_assert_true(g_str_has_prefix(tv->snippet, "A thriller set two hundred years in the future"));
	g_assert_cmpstr(lrs_result_get_extra(tv, "network"), ==, "Prime Video");
	g_assert_cmpstr(lrs_result_get_extra(tv, "imdb"), ==, "https://www.imdb.com/title/tt3230854/");
	g_assert_cmpstr(lrs_result_get_extra(tv, "status"), ==, "Ended");

	/* Reddit: only posts (t3_), the author without "/u/", the subreddit */
	post = media_result("reddit", "engines/reddit.xml", "https://www.reddit.com/search.rss", LRS_CATEGORY_WEB, 0);
	g_assert_cmpstr(post->url, ==,
	                "https://www.reddit.com/r/emacs/comments/1xizk5m/why_is_there_a_difference_between_the_orgbabel/");
	g_assert_cmpstr(post->title, ==,
	                "Why is there a difference between the org-babel and in file version of this function?");
	g_assert_cmpstr(post->author, ==, "vfclists");
	g_assert_nonnull(post->published);
	g_assert_cmpstr(lrs_result_get_extra(post, "subreddit"), ==, "r/emacs");
	g_assert_cmpstr(lrs_result_get_extra(post, "post_id"), ==, "1xizk5m");

	/* Genius by title, and by a line of the lyrics */
	song = media_result("genius", "engines/genius.json", "https://genius.com/api/search/song", LRS_CATEGORY_WEB, 0);
	g_assert_cmpstr(song->url, ==, "https://genius.com/Sabaton-primo-victoria-lyrics");
	g_assert_cmpstr(song->author, ==, "Sabaton");
	g_assert_cmpstr(lrs_result_get_extra(song, "year"), ==, "2005");
	line = media_result("genius-lyrics", "engines/genius-lyrics.json", "https://genius.com/api/search/lyrics",
	                    LRS_CATEGORY_WEB, 0);
	g_assert_nonnull(strstr(line->snippet, "gates of hell"));
	g_assert_true(g_str_has_prefix(line->url, "https://genius.com/"));

	/* LRCLIB: the plain lyrics, the record link, whether it is synced */
	lrc = media_result("lrclib", "engines/lrclib.json", "https://lrclib.net/api/search", LRS_CATEGORY_WEB, 0);
	g_assert_cmpstr(lrc->url, ==, "https://lrclib.net/api/get/34693064");
	g_assert_cmpstr(lrc->title, ==, "Sabaton — Primo Victoria");
	g_assert_true(g_str_has_prefix(lrc->snippet, "Through the gates of Hell"));
	g_assert_cmpstr(lrs_result_get_extra(lrc, "album"), ==, "Primo Victoria");

	/* Open Library: the work, its author, cover and first year */
	book = media_result("openlibrary", "engines/openlibrary.json", "https://openlibrary.org/search.json",
	                    LRS_CATEGORY_WEB, 0);
	g_assert_cmpstr(book->url, ==, "https://openlibrary.org/works/OL893414W");
	g_assert_cmpstr(book->title, ==, "Dune");
	g_assert_cmpstr(book->author, ==, "Frank Herbert");
	g_assert_cmpstr(book->thumbnail, ==, "https://covers.openlibrary.org/b/id/11481354-M.jpg");
	g_assert_cmpstr(lrs_result_get_extra(book, "year"), ==, "1965");

	/* MusicBrainz: "artist — title" and the release it is on */
	recording = media_result("musicbrainz", "engines/musicbrainz.json", "https://musicbrainz.org/ws/2/recording",
	                         LRS_CATEGORY_WEB, 0);
	g_assert_cmpstr(recording->title, ==, "Sabaton — Primo Victoria");
	g_assert_cmpstr(lrs_result_get_extra(recording, "album"), ==, "2007-10-27: FMM Arena, Mora, Sweden");

	/* requests: the IMDb text is a path segment; Reddit maps time ranges */
	imdb_url = media_request_url("imdb", "the matrix", LRS_TIME_RANGE_ANY);
	g_assert_cmpstr(imdb_url, ==, "https://v3.sg.media-imdb.com/suggestion/titles/x/the%20matrix.json");
	reddit_url = media_request_url("reddit", "subreddit:emacs org babel", LRS_TIME_RANGE_WEEK);
	g_assert_cmpstr(reddit_url, ==,
	                "https://www.reddit.com/search.rss?q=subreddit%3Aemacs%20org%20babel&type=link&sort=relevance&t=week&limit=25");
	reddit_all_url = media_request_url("reddit", "gnome", LRS_TIME_RANGE_ANY);
	g_assert_nonnull(strstr(reddit_all_url, "&t=&"));
	mb_url = media_request_url("musicbrainz", "primo victoria", LRS_TIME_RANGE_ANY);
	g_assert_cmpstr(mb_url, ==,
	                "https://musicbrainz.org/ws/2/recording?query=primo%20victoria&fmt=json&limit=20&offset=0");
}

int
main(
	int     argc,
	char  **argv
){
	guint i;

	lrs_test_init(&argc, &argv);
	g_test_add_func("/engines/definitions-load", test_all_definitions_load);
	for (i = 0; i < G_N_ELEMENTS(parse_cases); i++) {
		g_autofree gchar *path = g_strdup_printf("/engines/parse/%s", parse_cases[i].engine);

		g_test_add_data_func(path, &parse_cases[i], run_parse_case);
	}
	g_test_add_func("/engines/blocked", test_blocked_pages);
	g_test_add_func("/engines/empty-mismatch-malformed", test_empty_mismatch_and_malformed);
	g_test_add_func("/engines/hostile-results", test_hostile_results);
	g_test_add_func("/engines/definition-errors", test_definition_errors);
	g_test_add_func("/engines/request-building", test_request_building);
	g_test_add_func("/engines/github-trending", test_github_trending);
	g_test_add_func("/engines/media", test_media_engines);
	g_test_add_func("/engines/overrides-instances", test_overrides_and_instances);
	g_test_add_func("/engines/live", test_live);
	return g_test_run();
}
