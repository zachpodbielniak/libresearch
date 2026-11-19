/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-output.c - serializers (golden files) and page extraction */

#include "support/lrs-test-support.h"

#include <string.h>

/*
 * Golden files pin the machine-readable formats agents and tools depend
 * on. After an intentional format change regenerate them with
 *   LRS_UPDATE_GOLDEN=1 build/release/tests/test-output
 * and review the diff before committing.
 */

static LrsSearchResponse *
sample_response(void)
{
	g_autoptr(LrsQuery) query = lrs_query_new("gobject \"signals\" & <tags>");
	LrsSearchResponse *response;
	LrsResult *r;
	LrsInfobox *box;
	LrsEngineStatus *s;

	query->category = LRS_CATEGORY_CODE;
	query->page = 2;
	lrs_query_set_language(query, "en-US");
	response = lrs_search_response_new(query);
	response->elapsed_ms = 812;
	response->created = 1700000000;

	r = lrs_result_new("https://docs.gtk.org/gobject/concepts.html", "Type System Concepts",
	                   "Signals, \"properties\", and <types>; commas, too.");
	lrs_result_add_engine(r, "ddg");
	lrs_result_add_engine(r, "bing");
	r->position = 1;
	r->score = 0.0322580645;
	r->category = LRS_CATEGORY_CODE;
	lrs_result_set_extra(r, "stars", "42");
	lrs_result_set_extra(r, "language", "C");
	g_ptr_array_add(response->results, r);

	r = lrs_result_new("https://example.org/a?b=1&c=2", "Second\nline", NULL);
	lrs_result_add_engine(r, "mojeek");
	r->position = 2;
	r->score = 0.0161290323;
	r->category = LRS_CATEGORY_CODE;
	r->published = g_strdup("2026-01-02");
	r->thumbnail = g_strdup("https://example.org/t.png");
	g_ptr_array_add(response->results, r);

	box = lrs_infobox_new("calculator", "4");
	box->subtitle = g_strdup("2+2 =");
	lrs_infobox_add_fact(box, "Steps", "2 + 2 = 4");
	g_ptr_array_add(response->infoboxes, box);

	s = lrs_engine_status_new("ddg", LRS_ENGINE_STATE_OK);
	s->engine_name = g_strdup("DuckDuckGo");
	s->http_status = 200;
	s->n_results = 10;
	s->elapsed_ms = 300;
	g_ptr_array_add(response->statuses, s);
	s = lrs_engine_status_new("startpage", LRS_ENGINE_STATE_BLOCKED);
	s->engine_name = g_strdup("Startpage");
	s->http_status = 200;
	s->elapsed_ms = 120;
	s->message = g_strdup("HTTP 200");
	g_ptr_array_add(response->statuses, s);
	g_ptr_array_add(response->suggestions, g_strdup("gobject tutorial"));
	return response;
}

static void
check_golden(
	const gchar  *name,
	const gchar  *actual
){
	g_autofree gchar *path = g_build_filename(LRS_TEST_SRCDIR, "golden", name, NULL);
	g_autofree gchar *expected = NULL;

	if (g_strcmp0(g_getenv("LRS_UPDATE_GOLDEN"), "1") == 0) {
		g_assert_true(g_file_set_contents(path, actual, -1, NULL));
		return;
	}
	if (!g_file_get_contents(path, &expected, NULL, NULL))
		g_error("missing golden file %s (run with LRS_UPDATE_GOLDEN=1)", path);
	g_assert_cmpstr(actual, ==, expected);
}

static void
test_formats_golden(void)
{
	g_autoptr(LrsSearchResponse) response = sample_response();
	static const struct { LrsOutputFormat format; const gchar *file; } formats[] = {
		{ LRS_OUTPUT_FORMAT_JSON, "search.json" },
		{ LRS_OUTPUT_FORMAT_JSONL, "search.jsonl" },
		{ LRS_OUTPUT_FORMAT_YAML, "search.yaml" },
		{ LRS_OUTPUT_FORMAT_CSV, "search.csv" },
		{ LRS_OUTPUT_FORMAT_RSS, "search.rss" },
		{ LRS_OUTPUT_FORMAT_PLAIN, "search.txt" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(formats); i++) {
		g_autofree gchar *text = lrs_serialize_response(response, formats[i].format, NULL,
		                                                "https://search.example/search?q=gobject");

		check_golden(formats[i].file, text);
	}
	{
		g_autoptr(JsonNode) node = lrs_search_response_to_searxng_json(response);
		g_autofree gchar *text = lrs_json_to_string(node, TRUE);

		check_golden("searxng.json", text);
	}
}

/* Removes every "ESC [ ... m" sequence from @text. */
static gchar *
strip_sgr(
	const gchar  *text
){
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = text; *p != '\0'; p++) {
		if (p[0] == '\033' && p[1] == '[') {
			p += 2;
			while (*p != '\0' && *p != 'm')
				p++;
			if (*p == '\0')
				break;
			continue;
		}
		g_string_append_c(out, *p);
	}
	return g_string_free(out, FALSE);
}

/* Colour only paints: stripped, it is exactly the plain text, and the
 * response's own text cannot smuggle in escape sequences. */
static void
test_plain_color(void)
{
	g_autoptr(LrsSearchResponse) response = sample_response();
	g_autofree gchar *plain = lrs_serialize_response(response, LRS_OUTPUT_FORMAT_PLAIN, NULL, NULL);
	g_autofree gchar *uncoloured = lrs_serialize_plain(response, NULL, FALSE);
	g_autofree gchar *coloured = NULL;
	g_autofree gchar *stripped = NULL;
	g_autofree gchar *hostile = NULL;
	LrsResult *first = g_ptr_array_index(response->results, 0);

	g_assert_cmpstr(plain, ==, uncoloured);
	g_assert_null(strchr(uncoloured, '\033'));
	coloured = lrs_serialize_plain(response, NULL, TRUE);
	g_assert_nonnull(strstr(coloured, "\033[1;34mType System Concepts\033[0m"));
	g_assert_nonnull(strstr(coloured, "\033[32mhttps://docs.gtk.org/gobject/concepts.html\033[0m"));
	g_assert_nonnull(strstr(coloured, "\033[2m[ddg, bing]\033[0m"));
	stripped = strip_sgr(coloured);
	g_assert_cmpstr(stripped, ==, uncoloured);

	/* a title carrying its own escape loses it: ESC becomes a space */
	g_free(first->title);
	first->title = g_strdup("evil \033[2J title");
	hostile = lrs_serialize_plain(response, NULL, TRUE);
	g_assert_nonnull(strstr(hostile, "evil  [2J title"));
	g_assert_null(strstr(hostile, "\033[2J"));
}

static void
test_json_roundtrip(void)
{
	g_autoptr(LrsSearchResponse) response = sample_response();
	g_autoptr(JsonNode) first = lrs_search_response_to_json(response, NULL);
	g_autoptr(LrsSearchResponse) parsed = NULL;
	g_autoptr(JsonNode) second = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) not_ours = json_from_string("{\"schema\":\"other/1\"}", NULL);

	parsed = lrs_search_response_from_json(first, &error);
	g_assert_no_error(error);
	second = lrs_search_response_to_json(parsed, NULL);
	a = lrs_json_to_string(first, FALSE);
	b = lrs_json_to_string(second, FALSE);
	/* remote (--server) and local runs print the identical document */
	g_assert_cmpstr(a, ==, b);

	g_assert_null(lrs_search_response_from_json(not_ours, &error));
	g_clear_error(&error);
	g_assert_null(lrs_search_response_from_json(NULL, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_PARSE);
}

/* Warnings: in JSON (round trip) and under the plain-text header; none, no line. */
static void
test_warnings(void)
{
	g_autoptr(LrsSearchResponse) response = sample_response();
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(LrsSearchResponse) parsed = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *plain = NULL;
	g_autofree gchar *json = NULL;
	const gchar *text = "relevance filter off: typesafe / jev-latest is out of credits (HTTP 402); "
	                    "add credits with the provider; results are not filtered";

	before = lrs_serialize_plain(response, NULL, FALSE);
	g_assert_null(strstr(before, "! warning:"));

	lrs_search_response_add_warning(response, text);
	node = lrs_search_response_to_json(response, NULL);
	json = lrs_json_to_string(node, FALSE);
	g_assert_nonnull(strstr(json, "\"warnings\":[\"relevance filter off: typesafe / jev-latest is out of credits"));
	parsed = lrs_search_response_from_json(node, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(parsed->warnings->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(parsed->warnings, 0), ==, text);

	plain = lrs_serialize_plain(response, NULL, FALSE);
	g_assert_nonnull(strstr(plain, "\n! warning: relevance filter off: typesafe / jev-latest is out of credits"));
}

/* Hidden results: disclosed in JSON (round trip) and plain text, never in results. */
static void
test_hidden_results(void)
{
	g_autoptr(LrsSearchResponse) response = sample_response();
	g_autoptr(LrsResult) junk = lrs_result_new("https://junk.example/", "Junk", NULL);
	g_autoptr(LrsResult) other = lrs_result_new("https://other.example/", "Other", NULL);
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) second = NULL;
	g_autoptr(LrsSearchResponse) parsed = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *plain = NULL;
	g_autofree gchar *one = NULL;
	g_autofree gchar *mixed = NULL;

	g_assert_null(lrs_search_response_describe_hidden(response));
	lrs_result_hide(junk, "Jev");
	lrs_result_set_extra(junk, "relevance", "0.04");
	g_ptr_array_add(response->hidden, lrs_result_ref(junk));
	one = lrs_search_response_describe_hidden(response);
	g_assert_cmpstr(one, ==, "1 hidden by Jev");

	first = lrs_search_response_to_json(response, NULL);
	parsed = lrs_search_response_from_json(first, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(parsed->hidden->len, ==, 1);
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(parsed->hidden, 0))->hidden_by, ==, "Jev");
	second = lrs_search_response_to_json(parsed, NULL);
	a = lrs_json_to_string(first, FALSE);
	b = lrs_json_to_string(second, FALSE);
	g_assert_cmpstr(a, ==, b);
	g_assert_nonnull(strstr(a, "\"hidden_by\":\"Jev\""));

	plain = lrs_serialize_plain(response, NULL, FALSE);
	g_assert_nonnull(strstr(plain, " results, 1 hidden by Jev, "));
	g_assert_nonnull(strstr(plain, "- hidden by Jev (relevance 0.04): Junk  https://junk.example/"));

	/* two filters: no single name to give */
	lrs_result_hide(other, "lens");
	g_ptr_array_add(response->hidden, lrs_result_ref(other));
	mixed = lrs_search_response_describe_hidden(response);
	g_assert_cmpstr(mixed, ==, "2 hidden by filters");

	/* lrs_result_copy keeps the mark; NULL clears it */
	{
		g_autoptr(LrsResult) copy = lrs_result_copy(junk);

		g_assert_cmpstr(copy->hidden_by, ==, "Jev");
		lrs_result_hide(copy, NULL);
		g_assert_null(copy->hidden_by);
	}
}

static void
test_fields_and_yaml(void)
{
	g_autoptr(LrsSearchResponse) response = sample_response();
	const gchar *fields[] = { "url", "title", NULL };
	const gchar *bad[] = { "url", "password", NULL };
	g_autofree gchar *jsonl = lrs_serialize_response(response, LRS_OUTPUT_FORMAT_JSONL, fields, NULL);
	g_autofree gchar *yaml = lrs_serialize_response(response, LRS_OUTPUT_FORMAT_YAML, NULL, NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) lines = g_strsplit(jsonl, "\n", -1);
	YamlNode *root;

	g_assert_cmpstr(lines[0], ==, "{\"url\":\"https://docs.gtk.org/gobject/concepts.html\",\"title\":\"Type System Concepts\"}");
	g_assert_true(lrs_serialize_validate_fields(fields, NULL));
	g_assert_false(lrs_serialize_validate_fields(bad, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	/* the YAML rendering is the same document */
	g_assert_true(yaml_parser_load_from_data(parser, yaml, -1, &error));
	root = yaml_parser_get_root(parser);
	g_assert_cmpstr(yaml_mapping_get_string_member(yaml_node_get_mapping(root), "schema"), ==,
	                LRS_SEARCH_SCHEMA);
}

static void
test_error_document(void)
{
	g_autoptr(GError) error = g_error_new(LRS_ERROR, LRS_ERROR_NO_ENGINES, "none here");
	g_autoptr(GError) cancelled = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "stop");
	g_autoptr(JsonNode) a = lrs_error_to_json(error);
	g_autoptr(JsonNode) b = lrs_error_to_json(cancelled);
	g_autofree gchar *ta = lrs_json_to_string(a, FALSE);
	g_autofree gchar *tb = lrs_json_to_string(b, FALSE);

	g_assert_cmpstr(ta, ==, "{\"error\":{\"code\":\"no_engines\",\"message\":\"none here\"}}");
	g_assert_cmpstr(tb, ==, "{\"error\":{\"code\":\"cancelled\",\"message\":\"stop\"}}");
}

/* ------------------------------------------------------------------------ */
/* Extraction                                                               */
/* ------------------------------------------------------------------------ */

static void
test_extract_article(void)
{
	g_autoptr(GBytes) body = lrs_test_fixture_bytes("pages/article.html");
	g_autoptr(LrsExtractResult) page = NULL;
	g_autoptr(JsonNode) json = NULL;
	g_autoptr(GError) error = NULL;

	page = lrs_extractor_extract("https://blog.example/gobject", body, "text/html; charset=utf-8", 10000, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(page->title, ==, "Understanding GObject");
	g_assert_cmpstr(page->description, ==, "A short article about the GLib type system.");
	g_assert_cmpstr(page->text, ==,
	                "Understanding GObject\n\n"
	                "GObject is the object system of GLib.\n\n"
	                "It provides classes, interfaces and signals.\n\n"
	                "- Types\n\n"
	                "- Properties");
	g_assert_false(page->truncated);
	/* chrome, scripts, forms and hidden elements are gone */
	g_assert_null(strstr(page->text, "Subscribe"));
	g_assert_null(strstr(page->text, "tracking"));
	g_assert_null(strstr(page->text, "Sign up"));
	g_assert_null(strstr(page->text, "hidden decoration"));
	g_assert_null(strstr(page->text, "Copyright"));
	json = lrs_extract_result_to_json(page);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(json), "schema"), ==,
	                "libresearch.fetch/1");
}

static void
test_extract_variants(void)
{
	g_autoptr(GBytes) latin1 = lrs_test_fixture_bytes("pages/latin1.html");
	g_autoptr(GBytes) plain = lrs_test_fixture_bytes("pages/plain.txt");
	g_autoptr(GBytes) article = lrs_test_fixture_bytes("pages/article.html");
	g_autoptr(GBytes) image = g_bytes_new_static("\x89PNG", 4);
	g_autoptr(LrsExtractResult) a = NULL;
	g_autoptr(LrsExtractResult) b = NULL;
	g_autoptr(LrsExtractResult) c = NULL;
	g_autoptr(GError) error = NULL;

	/* charset from the document's meta tag */
	a = lrs_extractor_extract("https://x/", latin1, "text/html", 1000, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(a->title, ==, "Caf\xc3\xa9");
	g_assert_cmpstr(a->text, ==, "Cr\xc3\xa8me br\xc3\xbbl\xc3\xa9" "e");

	b = lrs_extractor_extract("https://x/a.txt", plain, "text/plain", 1000, &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(b->text, "Plain text line one."));

	c = lrs_extractor_extract("https://x/", article, "text/html", 30, &error);
	g_assert_true(c->truncated);
	g_assert_cmpint(c->length, ==, 30);
	g_assert_cmpint(g_utf8_strlen(c->text, -1), ==, 30);

	g_assert_null(lrs_extractor_extract("https://x/i.png", image, "image/png", 1000, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/serialize/golden", test_formats_golden);
	g_test_add_func("/serialize/json-roundtrip", test_json_roundtrip);
	g_test_add_func("/serialize/plain-color", test_plain_color);
	g_test_add_func("/serialize/hidden", test_hidden_results);
	g_test_add_func("/serialize/warnings", test_warnings);
	g_test_add_func("/serialize/fields-yaml", test_fields_and_yaml);
	g_test_add_func("/serialize/error-document", test_error_document);
	g_test_add_func("/extract/article", test_extract_article);
	g_test_add_func("/extract/variants", test_extract_variants);
	return g_test_run();
}
