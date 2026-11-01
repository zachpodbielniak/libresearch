/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-features.c - infoboxes, ranking, lenses, bangs and engine health */

#include "support/lrs-test-support.h"

#include <math.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Calculator                                                               */
/* ------------------------------------------------------------------------ */

static void
test_calculator_values(void)
{
	static const struct { const gchar *expr; gdouble value; } cases[] = {
		{ "1 + 2 * 3", 7 }, { "(1 + 2) * 3", 9 }, { "2 ^ 3 ^ 2", 512 }, { "-2^2", -4 },
		{ "(-2)^2", 4 }, { "10 / 4", 2.5 }, { "10 % 4", 2 }, { "5!", 120 }, { "0!", 1 },
		{ "sqrt(144) + abs(-3)", 15 }, { "2 * pi", 2 * G_PI }, { "e", G_E },
		{ "3 \xc3\x97 4 \xc3\xb7 2", 6 }, { "8 \xe2\x88\x92 3", 5 }, { "--3", 3 }, { "+4", 4 },
		{ "1e3 + .5", 1000.5 }, { "log(1000)", 3 }, { "ln(e)", 1 }, { "floor(2.7) + ceil(2.1)", 5 },
		{ "2**10", 1024 }, { "\xcf\x80", G_PI },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GError) error = NULL;
		gdouble value = 0;

		if (!lrs_calculator_evaluate(cases[i].expr, &value, NULL, &error))
			g_error("%s: %s", cases[i].expr, error->message);
		if (fabs(value - cases[i].value) > 1e-9)
			g_error("%s = %g, expected %g", cases[i].expr, value, cases[i].value);
	}
}

static void
test_calculator_errors(void)
{
	static const gchar * const bad[] = {
		"1 / 0", "5 % 0", "1 +", "(1 + 2", "1 + 2)", "foo(3)", "2 $ 3", "", "sqrt 4",
		"(-1)!", "171!", "2.5!", "sqrt(-1)", "10^1000", "1 2",
	};
	g_autofree gchar *deep = NULL;
	GString *nested = g_string_new(NULL);
	gdouble value;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++) {
		g_autoptr(GError) error = NULL;

		if (lrs_calculator_evaluate(bad[i], &value, NULL, &error))
			g_error("'%s' should fail, got %g", bad[i], value);
		g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	}
	/* deep nesting is refused, not a stack overflow */
	for (i = 0; i < 200; i++)
		g_string_append_c(nested, '(');
	g_string_append_c(nested, '1');
	for (i = 0; i < 200; i++)
		g_string_append_c(nested, ')');
	deep = g_string_free(nested, FALSE);
	g_assert_false(lrs_calculator_evaluate(deep, &value, NULL, NULL));
}

static void
test_calculator_steps_and_format(void)
{
	g_autoptr(GPtrArray) steps = NULL;
	g_autofree gchar *integral = lrs_calculator_format(1024.0);
	g_autofree gchar *fraction = lrs_calculator_format(1.0 / 3.0);
	gdouble value;

	g_assert_true(lrs_calculator_evaluate("2^10 + 12", &value, &steps, NULL));
	g_assert_cmpuint(steps->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(steps, 0), ==, "2 ^ 10 = 1024");
	g_assert_cmpstr(g_ptr_array_index(steps, 1), ==, "1024 + 12 = 1036");
	g_assert_cmpstr(integral, ==, "1024");
	g_assert_cmpstr(fraction, ==, "0.333333333333");

	g_assert_true(lrs_calculator_looks_like_expression("2+2"));
	g_assert_true(lrs_calculator_looks_like_expression("sqrt(2)"));
	g_assert_false(lrs_calculator_looks_like_expression("2024"));
	g_assert_false(lrs_calculator_looks_like_expression("glib tutorial"));
	g_assert_false(lrs_calculator_looks_like_expression("a=b;"));
}

/* The step log is per call: concurrent evaluations never interleave. */
static gpointer
calc_thread(
	gpointer  data
){
	guint seed = GPOINTER_TO_UINT(data);
	guint i;

	for (i = 0; i < 2000; i++) {
		g_autoptr(GPtrArray) steps = NULL;
		g_autofree gchar *expr = g_strdup_printf("%u + %u * 2", seed, i);
		g_autofree gchar *expected = g_strdup_printf("%u \xc3\x97 2 = %u", i, i * 2);
		gdouble value;

		g_assert_true(lrs_calculator_evaluate(expr, &value, &steps, NULL));
		g_assert_cmpfloat(value, ==, (gdouble)(seed + i * 2));
		g_assert_cmpstr(g_ptr_array_index(steps, 0), ==, expected);
	}
	return NULL;
}

static void
test_calculator_threads(void)
{
	GThread *threads[4];
	guint i;

	for (i = 0; i < G_N_ELEMENTS(threads); i++)
		threads[i] = g_thread_new("calc", calc_thread, GUINT_TO_POINTER(i * 1000));
	for (i = 0; i < G_N_ELEMENTS(threads); i++)
		g_thread_join(threads[i]);
}

/* ------------------------------------------------------------------------ */
/* Other built-in infoboxes                                                 */
/* ------------------------------------------------------------------------ */

static LrsInfoboxProvider *
provider(
	GPtrArray    *all,
	const gchar  *id
){
	guint i;

	for (i = 0; i < all->len; i++) {
		if (g_strcmp0(lrs_infobox_provider_get_id(g_ptr_array_index(all, i)), id) == 0)
			return g_ptr_array_index(all, i);
	}
	g_error("no provider %s", id);
	return NULL;
}

static LrsInfobox *
compute(
	LrsInfoboxProvider  *p,
	const gchar         *text
){
	g_autoptr(LrsQuery) query = lrs_query_new(text);
	g_autoptr(LrsHttpClient) http = lrs_http_client_new(NULL, NULL);
	GAsyncResult *result = NULL;
	LrsInfobox *box;

	if (!lrs_infobox_provider_matches(p, query))
		return NULL;
	lrs_infobox_provider_fetch_async(p, http, NULL, query, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	box = lrs_infobox_provider_fetch_finish(p, result, NULL);
	g_object_unref(result);
	return box;
}

static void
test_infobox_local(void)
{
	g_autoptr(GPtrArray) all = lrs_infobox_builtin_new_all();
	g_autoptr(LrsInfobox) calc = compute(provider(all, "calculator"), "calc 6*7");
	g_autoptr(LrsInfobox) km = compute(provider(all, "units"), "10 km to mi");
	g_autoptr(LrsInfobox) temp = compute(provider(all, "units"), "100 F in C");
	g_autoptr(LrsInfobox) bytes = compute(provider(all, "units"), "1 GiB in MB");
	g_autoptr(LrsInfobox) colour = compute(provider(all, "colour"), "#3af");
	g_autoptr(LrsInfobox) rgb = compute(provider(all, "colour"), "rgb(255, 0, 128)");
	g_autoptr(LrsInfobox) ts = compute(provider(all, "timestamp"), "unix 1700000000");
	g_autoptr(LrsInfobox) ms = compute(provider(all, "timestamp"), "epoch 1700000000000");
	g_autoptr(LrsQuery) mixed = lrs_query_new("10 km to kg");
	g_autoptr(LrsQuery) plain = lrs_query_new("how to make bread");
	gdouble value;

	g_assert_cmpstr(calc->title, ==, "42");
	g_assert_cmpstr(km->title, ==, "6.213712 mi");
	g_assert_cmpstr(temp->title, ==, "37.777778 C");
	g_assert_cmpstr(bytes->title, ==, "1073.741824 MB");
	g_assert_cmpstr(colour->swatch, ==, "#33aaff");
	g_assert_cmpstr(rgb->title, ==, "#ff0080");
	g_assert_cmpstr(g_ptr_array_index(rgb->fact_values, 2), ==, "hsl(330, 100%, 50%)");
	g_assert_cmpstr(ts->title, ==, "2023-11-14T22:13:20Z");
	g_assert_cmpstr(ms->title, ==, ts->title);
	g_assert_false(lrs_infobox_provider_matches(provider(all, "units"), mixed));
	g_assert_false(lrs_infobox_provider_matches(provider(all, "calculator"), plain));
	g_assert_true(lrs_units_convert(0, "C", "K", &value, NULL, NULL, NULL));
	g_assert_cmpfloat(value, ==, 273.15);
	g_assert_false(lrs_units_convert(1, "parsec", "m", &value, NULL, NULL, NULL));
}

static void
test_infobox_matching(void)
{
	g_autoptr(GPtrArray) all = lrs_infobox_builtin_new_all();
	static const struct { const gchar *provider; const gchar *text; gboolean match; } cases[] = {
		{ "currency", "100 usd to eur", TRUE }, { "currency", "1,000.50 GBP in JPY", TRUE },
		{ "currency", "100 usd to doubloons", FALSE }, { "currency", "usd to eur", FALSE },
		{ "dictionary", "define serendipity", TRUE }, { "dictionary", "serendipity meaning", TRUE },
		{ "dictionary", "define two words", FALSE }, { "dictionary", "serendipity", FALSE },
		{ "wikipedia", "GObject", TRUE }, { "wikipedia", "2+2", FALSE }, { "wikipedia", "x", FALSE },
		{ "timestamp", "unix time", TRUE }, { "timestamp", "unix 17x", FALSE },
		{ "colour", "#12345", FALSE }, { "colour", "rgb(1,2)", FALSE }, { "colour", "rgb(1,2,300)", FALSE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LrsQuery) query = lrs_query_new(cases[i].text);

		if (lrs_infobox_provider_matches(provider(all, cases[i].provider), query) != cases[i].match)
			g_error("%s('%s') should %smatch", cases[i].provider, cases[i].text, cases[i].match ? "" : "not ");
	}
}

/* ------------------------------------------------------------------------ */
/* Ranking                                                                  */
/* ------------------------------------------------------------------------ */

static LrsResult *
mk(
	const gchar  *url,
	const gchar  *engine,
	guint         position
){
	LrsResult *r = lrs_result_new(url, url, NULL);

	lrs_result_add_engine(r, engine);
	r->position = position;
	return r;
}

static void
test_ranker(void)
{
	g_autoptr(GPtrArray) a = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	g_autoptr(GPtrArray) b = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	g_autoptr(GPtrArray) lists = g_ptr_array_new();
	g_autoptr(GHashTable) weights = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
	g_autoptr(GPtrArray) merged = NULL;
	gdouble *w = g_new(gdouble, 1);
	LrsResult *first;

	g_ptr_array_add(a, mk("https://one.example/", "a", 1));
	g_ptr_array_add(a, mk("https://both.example/", "a", 2));
	g_ptr_array_add(b, mk("https://www.both.example", "b", 3));
	g_ptr_array_add(b, mk("https://two.example/", "b", 1));
	g_ptr_array_add(lists, a);
	g_ptr_array_add(lists, b);

	merged = lrs_ranker_merge(lists, NULL, 60);
	g_assert_cmpuint(merged->len, ==, 3);
	first = g_ptr_array_index(merged, 0);
	g_assert_cmpstr(first->url, ==, "https://both.example/");
	g_assert_cmpuint(first->engines->len, ==, 2);
	g_assert_cmpfloat_with_epsilon(first->score, 1.0 / 62 + 1.0 / 63, 1e-12);
	/* inputs are untouched */
	g_assert_cmpuint(((LrsResult *)g_ptr_array_index(a, 1))->engines->len, ==, 1);

	/* unweighted, a's first result beats b's; a heavy weight on b flips that */
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(merged, 1))->url, ==, "https://one.example/");
	*w = 5.0;
	g_hash_table_insert(weights, (gpointer)"b", w);
	g_clear_pointer(&merged, g_ptr_array_unref);
	merged = lrs_ranker_merge(lists, weights, 60);
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(merged, 1))->url, ==, "https://two.example/");
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(merged, 2))->url, ==, "https://one.example/");

	/* ties keep engine order */
	g_clear_pointer(&merged, g_ptr_array_unref);
	g_ptr_array_set_size(lists, 0);
	g_ptr_array_add(lists, a);
	merged = lrs_ranker_merge(lists, NULL, 60);
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(merged, 0))->url, ==, "https://one.example/");
}

/* ------------------------------------------------------------------------ */
/* Lenses                                                                   */
/* ------------------------------------------------------------------------ */

static void
test_lens(void)
{
	g_autoptr(LrsLens) lens = lrs_lens_new();
	g_autoptr(LrsLens) copy = NULL;
	g_autoptr(LrsConfig) config = lrs_config_new();
	g_autoptr(GPtrArray) results = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) blocked = NULL;
	g_autofree gchar *norm = lrs_lens_normalize_domain("*.WWW.Example.org/");
	LrsResult *r;

	g_assert_cmpstr(norm, ==, "example.org");
	g_assert_null(lrs_lens_normalize_domain("localhost"));
	g_assert_null(lrs_lens_normalize_domain("bad domain.com"));

	lrs_config_load_data(config, "lenses:\n  block: [pinterest.com]\n  boost:\n    wikipedia.org: 2\n"
	                     "    en.wikipedia.org: 3\n  rewrite:\n    reddit.com: old.reddit.com\n", -1, "t", NULL);
	g_assert_true(lrs_lens_load_mapping(lens, lrs_config_get_section(config, "lenses"), &error));
	g_assert_no_error(error);

	g_assert_true(lrs_lens_is_blocked(lens, "https://www.pinterest.com/pin/1"));
	g_assert_true(lrs_lens_is_blocked(lens, "https://uk.pinterest.com/x"));
	g_assert_false(lrs_lens_is_blocked(lens, "https://notpinterest.com/"));
	/* the most specific boost wins */
	g_assert_cmpfloat(lrs_lens_get_boost(lens, "https://en.wikipedia.org/wiki/X"), ==, 3.0);
	g_assert_cmpfloat(lrs_lens_get_boost(lens, "https://de.wikipedia.org/wiki/X"), ==, 2.0);
	g_assert_cmpfloat(lrs_lens_get_boost(lens, "https://example.org"), ==, 1.0);

	g_ptr_array_add(results, lrs_result_new("https://www.reddit.com/r/linux", "r", NULL));
	g_ptr_array_add(results, lrs_result_new("https://i.reddit.com/x", "i", NULL));
	g_ptr_array_add(results, lrs_result_new("https://pinterest.com/p", "p", NULL));
	g_ptr_array_add(results, lrs_result_new("https://en.wikipedia.org/wiki/Y", "w", NULL));
	((LrsResult *)g_ptr_array_index(results, 3))->score = 0.5;
	g_assert_cmpuint(lrs_lens_apply(lens, results), ==, 1);
	g_assert_cmpuint(results->len, ==, 3);
	r = g_ptr_array_index(results, 0);
	g_assert_cmpstr(r->url, ==, "https://old.reddit.com/r/linux");
	g_assert_cmpstr(r->normalized_url, ==, "old.reddit.com/r/linux");
	/* only exact (or www.) hosts are rewritten */
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(results, 1))->url, ==, "https://i.reddit.com/x");
	g_assert_cmpfloat(((LrsResult *)g_ptr_array_index(results, 2))->score, ==, 1.5);

	/* per-visitor additions never leak into the shared lens */
	copy = lrs_lens_copy(lens);
	g_assert_true(lrs_lens_add_block(copy, "example.org"));
	g_assert_false(lrs_lens_is_blocked(lens, "https://example.org"));
	blocked = lrs_lens_get_blocked(copy);
	g_assert_cmpuint(g_strv_length(blocked), ==, 2);
	g_assert_false(lrs_lens_add_boost(copy, "x.org", 0));
	g_assert_false(lrs_lens_add_boost(copy, "x.org", 11));

	/* no lenses section is a valid, empty lens */
	g_assert_true(lrs_lens_load_mapping(lens, NULL, NULL));
	{
		g_autoptr(LrsConfig) bad = lrs_config_new();
		g_autoptr(LrsLens) fresh = lrs_lens_new();

		lrs_config_load_data(bad, "lenses:\n  boost:\n    x.org: lots\n", -1, "t", NULL);
		g_assert_false(lrs_lens_load_mapping(fresh, lrs_config_get_section(bad, "lenses"), &error));
		g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
	}
}

/* ------------------------------------------------------------------------ */
/* Bangs                                                                    */
/* ------------------------------------------------------------------------ */

static void
test_bangs(void)
{
	g_autoptr(LrsBangTable) table = lrs_bang_table_new();
	g_autoptr(GBytes) builtin = g_resources_lookup_data("/org/libresearch/bangs.yaml", 0, NULL);
	g_autoptr(GPtrArray) list = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *rest = NULL;
	g_autofree gchar *rest2 = NULL;
	g_autofree gchar *url = NULL;
	const LrsBang *bang;
	gboolean lucky;

	g_assert_true(lrs_bang_table_load_data(table, g_bytes_get_data(builtin, NULL),
	                                       (gssize)g_bytes_get_size(builtin), "builtin", &error));
	g_assert_no_error(error);
	list = lrs_bang_table_list(table);
	g_assert_cmpuint(list->len, >=, 30);

	bang = lrs_bang_table_extract(table, "Tor network !W", &rest, &lucky);
	g_assert_nonnull(bang);
	g_assert_cmpstr(bang->trigger, ==, "w");
	g_assert_cmpstr(rest, ==, "Tor network");
	g_assert_false(lucky);
	url = lrs_bang_build_url(bang, "a&b c");
	g_assert_cmpstr(url, ==, "https://en.wikipedia.org/wiki/Special:Search?search=a%26b%20c");

	/* !github and !gitlab are aliases of !gh and !gl: the same redirect */
	{
		static const gchar * const aliases[][2] = { { "!github", "!gh" }, { "!gitlab", "!gl" } };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(aliases); i++) {
			const LrsBang *alias = lrs_bang_table_lookup(table, aliases[i][0]);
			const LrsBang *bang_short = lrs_bang_table_lookup(table, aliases[i][1]);

			g_assert_nonnull(alias);
			g_assert_nonnull(alias->url);
			g_assert_cmpstr(alias->url, ==, bang_short->url);
		}
	}
	/* !codeberg searches Codeberg inside libresearch; !cb redirects there */
	bang = lrs_bang_table_lookup(table, "!codeberg");
	g_assert_nonnull(bang);
	g_assert_null(bang->url);
	g_assert_cmpint(bang->category, ==, LRS_CATEGORY_CODE);
	g_assert_cmpstr(bang->engines[0], ==, "codeberg");
	g_assert_nonnull(lrs_bang_table_lookup(table, "!cb")->url);

	bang = lrs_bang_table_extract(table, "! !img cats", &rest2, &lucky);
	g_assert_true(lucky);
	g_assert_cmpint(bang->category, ==, LRS_CATEGORY_IMAGES);
	g_assert_cmpstr(rest2, ==, "cats");

	/* user bangs override built-in ones */
	g_assert_true(lrs_bang_table_load_data(table, "- { trigger: w, name: Mine, url: \"https://mine.example/?q={query}\" }\n",
	                                       -1, "config", &error));
	g_assert_cmpstr(lrs_bang_table_lookup(table, "!w")->name, ==, "Mine");

	g_assert_false(lrs_bang_table_load_data(table, "- { trigger: x }\n", -1, "bad", &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
	g_clear_error(&error);
	g_assert_false(lrs_bang_table_load_data(table, "- { trigger: x, url: \"javascript:{query}\" }\n", -1, "bad", &error));
	g_clear_error(&error);
	g_assert_false(lrs_bang_table_load_data(table, "- { trigger: \"a b\", category: web }\n", -1, "bad", &error));
	g_clear_error(&error);
	g_assert_false(lrs_bang_table_load_data(table, "- { trigger: y, category: books }\n", -1, "bad", &error));
}

/* ------------------------------------------------------------------------ */
/* Health                                                                   */
/* ------------------------------------------------------------------------ */

static gint64 fake_now = 1000000;

static gint64
fake_clock(void)
{
	return fake_now;
}

static void
test_health(void)
{
	g_autoptr(LrsEngineHealth) health = lrs_engine_health_new(60, 300, 3);
	g_autoptr(LrsEngineStats) stats = NULL;
	g_autoptr(JsonNode) json = NULL;
	gint64 remaining;

	lrs_engine_health_set_clock(health, fake_clock);

	/* blocked: immediate suspension, doubling up to the cap */
	lrs_engine_health_record(health, "e", LRS_ENGINE_STATE_BLOCKED, 10, "HTTP 429");
	g_assert_true(lrs_engine_health_is_suspended(health, "e", &remaining));
	g_assert_cmpint(remaining, ==, 60);
	fake_now += 61;
	g_assert_false(lrs_engine_health_is_suspended(health, "e", NULL));
	lrs_engine_health_record(health, "e", LRS_ENGINE_STATE_BLOCKED, 10, NULL);
	g_assert_true(lrs_engine_health_is_suspended(health, "e", &remaining));
	g_assert_cmpint(remaining, ==, 120);
	fake_now += 121;
	lrs_engine_health_record(health, "e", LRS_ENGINE_STATE_BLOCKED, 10, NULL);
	fake_now += 241;
	lrs_engine_health_record(health, "e", LRS_ENGINE_STATE_BLOCKED, 10, NULL);
	lrs_engine_health_is_suspended(health, "e", &remaining);
	g_assert_cmpint(remaining, ==, 300);

	/* success clears everything */
	fake_now += 301;
	lrs_engine_health_record(health, "e", LRS_ENGINE_STATE_OK, 100, NULL);
	g_assert_false(lrs_engine_health_is_suspended(health, "e", NULL));

	/* soft failures need several in a row */
	lrs_engine_health_record(health, "t", LRS_ENGINE_STATE_TIMEOUT, 4000, "timed out");
	lrs_engine_health_record(health, "t", LRS_ENGINE_STATE_TIMEOUT, 4000, "timed out");
	g_assert_false(lrs_engine_health_is_suspended(health, "t", NULL));
	lrs_engine_health_record(health, "t", LRS_ENGINE_STATE_EMPTY, 50, NULL);
	lrs_engine_health_record(health, "t", LRS_ENGINE_STATE_TIMEOUT, 4000, NULL);
	lrs_engine_health_record(health, "t", LRS_ENGINE_STATE_TIMEOUT, 4000, NULL);
	g_assert_false(lrs_engine_health_is_suspended(health, "t", NULL));
	lrs_engine_health_record(health, "t", LRS_ENGINE_STATE_PARSE_MISMATCH, 10, NULL);
	g_assert_true(lrs_engine_health_is_suspended(health, "t", NULL));

	/* not attempts */
	lrs_engine_health_record(health, "c", LRS_ENGINE_STATE_CANCELLED, 1, NULL);
	lrs_engine_health_record(health, "c", LRS_ENGINE_STATE_SUSPENDED, 1, NULL);
	stats = lrs_engine_health_get_stats(health, "c");
	g_assert_cmpuint(stats->attempts, ==, 0);
	g_clear_pointer(&stats, lrs_engine_stats_free);

	stats = lrs_engine_health_get_stats(health, "e");
	g_assert_cmpuint(stats->attempts, ==, 5);
	g_assert_cmpuint(stats->successes, ==, 1);
	g_assert_cmpfloat(stats->avg_latency_ms, ==, 100.0);
	json = lrs_engine_stats_to_json(stats);
	g_assert_cmpfloat(json_object_get_double_member(json_node_get_object(json), "success_rate"), ==, 0.2);

	lrs_engine_health_reset(health, "t");
	g_assert_false(lrs_engine_health_is_suspended(health, "t", NULL));
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/calculator/values", test_calculator_values);
	g_test_add_func("/calculator/errors", test_calculator_errors);
	g_test_add_func("/calculator/steps-format", test_calculator_steps_and_format);
	g_test_add_func("/calculator/threads", test_calculator_threads);
	g_test_add_func("/infobox/local", test_infobox_local);
	g_test_add_func("/infobox/matching", test_infobox_matching);
	g_test_add_func("/ranker/rrf", test_ranker);
	g_test_add_func("/lens/rules", test_lens);
	g_test_add_func("/bangs/table", test_bangs);
	g_test_add_func("/health/suspension", test_health);
	return g_test_run();
}
