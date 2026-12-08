/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-lql.c - LQL in libresearch: constraints, translation, pushdown, fallback */

#include "support/lrs-test-support.h"

#include <string.h>

/*
 *   /lql/constraint      LrsConstraint matching and printing
 *   /lql/translation     every built-in engine's rendering of every
 *                        operator, against tests/golden/lql-translation.txt
 *                        (LRS_UPDATE_GOLDEN=1 rewrites it)
 *   /lql/detect          the pipe shorthand, "lql:" and normalisation
 *   /lql/pushdown        which filter conjuncts become constraints
 *   /lql/run             queries against fake engines on an LrsTestServer:
 *                        the local fallback, columns, errors, the model
 *                        guard
 *   /lql/serialize       the query document and the other formats
 *   /lql/live            opt-in (make test-live): operators on the real engines
 */

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

static gint64
date_usec(
	const gchar  *iso
){
	g_autoptr(GDateTime) dt = g_date_time_new_from_iso8601(iso, NULL);

	g_assert_nonnull(dt);
	return g_date_time_to_unix_usec(dt);
}

/* Runs @text on the default main context (where the test server lives). */
static LrsLqlResult *
run(
	LrsContext   *context,
	const gchar  *text,
	gboolean      explain,
	GError      **error
){
	GAsyncResult *result = NULL;
	LrsLqlResult *out;

	lrs_lql_run_async(context, text, NULL, NULL, explain, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	out = lrs_lql_run_finish(context, result, error);
	g_object_unref(result);
	return out;
}

static GPtrArray *
column_strings(
	LqlTable     *table,
	const gchar  *column
){
	GPtrArray *out = g_ptr_array_new();
	guint i;

	for (i = 0; i < lql_table_get_n_rows(table); i++) {
		LqlValue *v = lql_record_get(lql_table_get_row(table, i), column);

		g_ptr_array_add(out, v != NULL && lql_value_get_value_type(v) == LQL_VALUE_TYPE_STRING
		                     ? (gpointer)lql_value_get_string(v) : NULL);
	}
	return out;
}

/* ------------------------------------------------------------------------ */
/* Constraints                                                              */
/* ------------------------------------------------------------------------ */

static gboolean
matches(
	LrsConstraint  *c,
	const gchar    *url,
	const gchar    *title,
	const gchar    *snippet,
	gint64          published,
	GHashTable     *extra,
	gboolean       *out_known
){
	gboolean known = FALSE;
	gboolean match = lrs_constraint_matches_fields(c, url, title, snippet, published, extra, &known);

	if (out_known != NULL)
		*out_known = known;
	return match;
}

static void
test_constraint_matches(void)
{
	g_autoptr(GHashTable) extra = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(LrsConstraint) site = lrs_constraint_new(LRS_CONSTRAINT_SITE, "gnome.org");
	g_autoptr(LrsConstraint) host = lrs_constraint_new(LRS_CONSTRAINT_HOST, "docs.gtk.org");
	g_autoptr(LrsConstraint) filetype = lrs_constraint_new(LRS_CONSTRAINT_FILETYPE, "pdf");
	g_autoptr(LrsConstraint) intitle = lrs_constraint_new(LRS_CONSTRAINT_INTITLE, "List View");
	g_autoptr(LrsConstraint) inurl = lrs_constraint_new(LRS_CONSTRAINT_INURL, "gtk4");
	g_autoptr(LrsConstraint) intext = lrs_constraint_new(LRS_CONSTRAINT_INTEXT, "widget");
	g_autoptr(LrsConstraint) phrase = lrs_constraint_new(LRS_CONSTRAINT_PHRASE, "list model");
	g_autoptr(LrsConstraint) after = lrs_constraint_new_time(LRS_CONSTRAINT_AFTER, date_usec("2026-10-01T00:00:00Z"));
	g_autoptr(LrsConstraint) before = lrs_constraint_new_time(LRS_CONSTRAINT_BEFORE, date_usec("2026-10-01T00:00:00Z"));
	g_autoptr(LrsConstraint) stars = lrs_constraint_new_qualifier("stars", ">", "100");
	g_autoptr(LrsConstraint) lang = lrs_constraint_new_qualifier("language", "=", "C");
	gint64 sept = date_usec("2026-09-15T00:00:00Z");
	gint64 oct = date_usec("2026-10-15T00:00:00Z");
	gboolean known;

	/* site: the domain or below it, never a lookalike */
	g_assert_true(matches(site, "https://gnome.org/x", NULL, NULL, G_MININT64, NULL, NULL));
	g_assert_true(matches(site, "https://blogs.GNOME.org/x", NULL, NULL, G_MININT64, NULL, NULL));
	g_assert_false(matches(site, "https://notgnome.org/", NULL, NULL, G_MININT64, NULL, NULL));
	g_assert_false(matches(site, "https://gnome.org.evil.example/", NULL, NULL, G_MININT64, NULL, NULL));
	/* host: exactly */
	g_assert_true(matches(host, "https://docs.gtk.org/gtk4/", NULL, NULL, G_MININT64, NULL, NULL));
	g_assert_false(matches(host, "https://www.docs.gtk.org/", NULL, NULL, G_MININT64, NULL, NULL));
	/* filetype: the path's extension, not the query string */
	g_assert_true(matches(filetype, "https://a.example/paper.PDF", NULL, NULL, G_MININT64, NULL, NULL));
	g_assert_false(matches(filetype, "https://a.example/page?file=x.pdf", NULL, NULL, G_MININT64, NULL, NULL));
	/* text kinds, ignoring case */
	g_assert_true(matches(intitle, "https://a.example/", "Gtk.list view", NULL, G_MININT64, NULL, NULL));
	g_assert_false(matches(intitle, "https://a.example/", "ListView", NULL, G_MININT64, NULL, NULL));
	g_assert_true(matches(inurl, "https://docs.gtk.org/GTK4/", NULL, NULL, G_MININT64, NULL, NULL));
	g_assert_true(matches(intext, "https://a.example/", "A Widget", NULL, G_MININT64, NULL, NULL));
	g_assert_true(matches(intext, "https://a.example/", "t", "some widget here", G_MININT64, NULL, NULL));
	g_assert_true(matches(phrase, "https://a.example/", "t", "a List Model holds items", G_MININT64, NULL, NULL));
	g_assert_false(matches(phrase, "https://a.example/", "t", "a list of models", G_MININT64, NULL, NULL));

	/* dates: unknown when the result has none */
	g_assert_true(matches(after, "https://a.example/", NULL, NULL, oct, NULL, &known) && known);
	g_assert_false(matches(after, "https://a.example/", NULL, NULL, sept, NULL, &known));
	g_assert_true(known);
	g_assert_false(matches(after, "https://a.example/", NULL, NULL, G_MININT64, NULL, &known));
	g_assert_false(known);
	g_assert_true(matches(before, "https://a.example/", NULL, NULL, sept, NULL, NULL));
	g_assert_false(matches(before, "https://a.example/", NULL, NULL, date_usec("2026-10-01T00:00:00Z"), NULL, NULL));

	/* qualifiers: numeric when both sides are numbers; unknown without the extra */
	g_assert_false(matches(stars, "https://a.example/", NULL, NULL, G_MININT64, extra, &known));
	g_assert_false(known);
	g_hash_table_insert(extra, (gpointer)"stars", (gpointer)"1500");
	g_hash_table_insert(extra, (gpointer)"language", (gpointer)"c");
	g_assert_true(matches(stars, "https://a.example/", NULL, NULL, G_MININT64, extra, &known) && known);
	g_hash_table_insert(extra, (gpointer)"stars", (gpointer)"99");
	g_assert_false(matches(stars, "https://a.example/", NULL, NULL, G_MININT64, extra, NULL));
	g_assert_true(matches(lang, "https://a.example/", NULL, NULL, G_MININT64, extra, NULL));

	/* negation flips a known answer */
	lrs_constraint_set_negated(site, TRUE);
	g_assert_false(matches(site, "https://gnome.org/x", NULL, NULL, G_MININT64, NULL, NULL));
	g_assert_true(matches(site, "https://kde.org/", NULL, NULL, G_MININT64, NULL, NULL));
}

static void
test_constraint_strings(void)
{
	static const struct { LrsConstraintKind kind; const gchar *value; gboolean negated; const gchar *text; } cases[] = {
		{ LRS_CONSTRAINT_SITE, "gnome.org", FALSE, "site:gnome.org" },
		{ LRS_CONSTRAINT_SITE, "reddit.com", TRUE, "-site:reddit.com" },
		{ LRS_CONSTRAINT_FILETYPE, "pdf", FALSE, "filetype:pdf" },
		{ LRS_CONSTRAINT_INTITLE, "list", FALSE, "intitle:list" },
		{ LRS_CONSTRAINT_HOST, "docs.gtk.org", FALSE, "host:docs.gtk.org" },
	};
	g_autoptr(LrsConstraint) q = lrs_constraint_new_qualifier("stars", ">=", "10");
	g_autoptr(LrsConstraint) t = lrs_constraint_new_time(LRS_CONSTRAINT_AFTER, date_usec("2026-10-26T12:00:00Z"));
	g_autofree gchar *qt = lrs_constraint_to_string(q);
	g_autofree gchar *tt = lrs_constraint_to_string(t);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LrsConstraint) c = lrs_constraint_new(cases[i].kind, cases[i].value);
		g_autofree gchar *text = NULL;

		lrs_constraint_set_negated(c, cases[i].negated);
		text = lrs_constraint_to_string(c);
		g_assert_cmpstr(text, ==, cases[i].text);
	}
	g_assert_cmpstr(qt, ==, "stars>=10");
	g_assert_cmpstr(tt, ==, "after:2026-10-26");
	g_assert_cmpstr(lrs_constraint_kind_to_string(LRS_CONSTRAINT_PHRASE), ==, "phrase");

	/* a query carries at most LRS_QUERY_MAX_CONSTRAINTS */
	{
		g_autoptr(LrsQuery) query = lrs_query_new("x");
		g_autoptr(GError) error = NULL;

		for (i = 0; i <= LRS_QUERY_MAX_CONSTRAINTS; i++) {
			g_autoptr(LrsConstraint) c = lrs_constraint_new(LRS_CONSTRAINT_INURL, "a");

			lrs_query_add_constraint(query, c);
		}
		g_assert_false(lrs_query_validate(query, &error));
		g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	}
}

/*
 * Operators typed in a plain query's text: which become constraints,
 * what text remains, and what is left alone.
 */
static void
test_extract_operators(void)
{
	static const struct { const gchar *text; const gchar *rest; const gchar *constraints; } cases[] = {
		{ "site:selfh.st weekly", "weekly", "site:selfh.st" },
		{ "weekly site:WWW.Selfh.st", "weekly", "site:selfh.st" },
		{ "gtk -site:reddit.com filetype:.PDF", "gtk", "-site:reddit.com filetype:pdf" },
		{ "lists intitle:\"list view\" inurl:gtk4", "lists", "intitle:list view inurl:gtk4" },
		{ "x inbody:widget ext:md", "x", "intext:widget filetype:md" },
		{ "news after:2026-10-01 before:2026-11-01", "news", "after:2026-10-01 before:2026-11-01" },
		/* quoted phrases and other words stay; so does a quoted operator */
		{ "site:selfh.st \"Self-Host Weekly\" 2026", "\"Self-Host Weekly\" 2026", "site:selfh.st" },
		{ "\"site:selfh.st is a site\" x", "\"site:selfh.st is a site\" x", "" },
		/* not operators: unknown keys, URLs, paths, bad dates, empty values */
		{ "https://example.org/a x", "https://example.org/a x", "" },
		{ "site:github.com/gnome gtk", "site:github.com/gnome gtk", "" },
		{ "site:localhost x", "site:localhost x", "" },
		{ "after:yesterday -after:2026-01-01 x", "after:yesterday -after:2026-01-01 x", "" },
		{ "intitle: x", "intitle: x", "" },
		{ "time 10:30", "time 10:30", "" },
		/* nothing but operators: the text is left as typed */
		{ "site:selfh.st", "site:selfh.st", "" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LrsQuery) query = lrs_query_new(cases[i].text);
		g_autoptr(GString) got = g_string_new(NULL);
		guint n = lrs_query_extract_operators(query);
		guint j;

		for (j = 0; query->constraints != NULL && j < query->constraints->len; j++) {
			g_autofree gchar *text = lrs_constraint_to_string(g_ptr_array_index(query->constraints, j));

			g_string_append_printf(got, "%s%s", got->len > 0 ? " " : "", text);
		}
		g_assert_cmpstr(query->text, ==, cases[i].rest);
		g_assert_cmpstr(got->str, ==, cases[i].constraints);
		g_assert_cmpuint(n, ==, query->constraints != NULL ? query->constraints->len : 0);
		/* a second pass finds nothing more */
		g_assert_cmpuint(lrs_query_extract_operators(query), ==, 0);
	}

	/* never past LRS_QUERY_MAX_CONSTRAINTS: the extra tokens stay text */
	{
		g_autoptr(GString) text = g_string_new("x");
		g_autoptr(LrsQuery) query = NULL;

		for (i = 0; i < LRS_QUERY_MAX_CONSTRAINTS + 2; i++)
			g_string_append_printf(text, " inurl:a%u", i);
		query = lrs_query_new(text->str);
		g_assert_cmpuint(lrs_query_extract_operators(query), ==, LRS_QUERY_MAX_CONSTRAINTS);
		g_assert_cmpstr(query->text, ==, "x inurl:a32 inurl:a33");
		g_assert_true(lrs_query_validate(query, NULL));
	}
}

/* ------------------------------------------------------------------------ */
/* Per-engine translation (golden)                                          */
/* ------------------------------------------------------------------------ */

typedef struct
{
	const gchar  *label;
	void        (*add)(LrsQuery *query);
} TranslationCase;

static void
add_one(
	LrsQuery           *query,
	LrsConstraintKind   kind,
	const gchar        *value,
	gboolean            negated,
	guint               group
){
	g_autoptr(LrsConstraint) c = lrs_constraint_new(kind, value);

	lrs_constraint_set_negated(c, negated);
	lrs_constraint_set_group(c, group);
	lrs_query_add_constraint(query, c);
}

static void add_site(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_SITE, "gnome.org", FALSE, 0); }
static void add_not_site(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_SITE, "reddit.com", TRUE, 0); }
static void add_filetype(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_FILETYPE, "pdf", FALSE, 0); }
static void add_not_filetype(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_FILETYPE, "pdf", TRUE, 0); }
static void add_intitle(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_INTITLE, "list view", FALSE, 0); }
static void add_inurl(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_INURL, "gtk4", FALSE, 0); }
static void add_intext(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_INTEXT, "widget", FALSE, 0); }
static void add_phrase(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_PHRASE, "list model", FALSE, 0); }
static void add_not_phrase(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_PHRASE, "deprecated", TRUE, 0); }
static void add_host(LrsQuery *q) { add_one(q, LRS_CONSTRAINT_HOST, "docs.gtk.org", FALSE, 0); }

static void
add_or(
	LrsQuery  *q
){
	add_one(q, LRS_CONSTRAINT_SITE, "docs.gtk.org", FALSE, 1);
	add_one(q, LRS_CONSTRAINT_SITE, "blogs.gnome.org", FALSE, 1);
}

static void
add_after(
	LrsQuery  *q
){
	g_autoptr(LrsConstraint) c = lrs_constraint_new_time(LRS_CONSTRAINT_AFTER, date_usec("2026-10-01T00:00:00Z"));

	lrs_query_add_constraint(q, c);
}

static void
add_before(
	LrsQuery  *q
){
	g_autoptr(LrsConstraint) c = lrs_constraint_new_time(LRS_CONSTRAINT_BEFORE, date_usec("2026-01-01T00:00:00Z"));

	lrs_query_add_constraint(q, c);
}

static void
add_qualifiers(
	LrsQuery  *q
){
	g_autoptr(LrsConstraint) stars = lrs_constraint_new_qualifier("stars", ">", "100");
	g_autoptr(LrsConstraint) lang = lrs_constraint_new_qualifier("language", "=", "C");

	lrs_query_add_constraint(q, stars);
	lrs_query_add_constraint(q, lang);
}

static void
add_mixed(
	LrsQuery  *q
){
	add_site(q);
	add_not_filetype(q);
	add_intitle(q);
	add_after(q);
}

static const TranslationCase translation_cases[] = {
	{ "site", add_site }, { "not_site", add_not_site }, { "filetype", add_filetype },
	{ "not_filetype", add_not_filetype }, { "intitle", add_intitle }, { "inurl", add_inurl },
	{ "intext", add_intext }, { "phrase", add_phrase }, { "not_phrase", add_not_phrase },
	{ "host", add_host }, { "or", add_or }, { "after", add_after }, { "before", add_before },
	{ "qualifiers", add_qualifiers }, { "mixed", add_mixed },
};

static const gchar * const operator_engines[] = {
	"bing", "brave", "ddg", "github", "google-news", "mojeek", "startpage", "wikipedia", "yahoo", NULL
};

/*
 * One line per engine and case: the rendered {query}, then the
 * constraints the engine leaves to the local check and whether a date
 * constraint is approximated by its time-range parameter.
 */
static void
test_translation_golden(void)
{
	g_autoptr(GString) out = g_string_new(NULL);
	g_autofree gchar *path = g_build_filename(LRS_TEST_SRCDIR, "golden", "lql-translation.txt", NULL);
	g_autofree gchar *expected = NULL;
	guint e;
	guint i;
	guint j;

	g_string_append(out, "# engine\tcase\t{query}\tchecked locally\ttime_range approximates\n");
	for (e = 0; operator_engines[e] != NULL; e++) {
		g_autoptr(LrsEngine) engine = lrs_test_builtin_engine(operator_engines[e]);

		g_assert_true(lrs_declarative_engine_has_operators(LRS_DECLARATIVE_ENGINE(engine)));
		for (i = 0; i < G_N_ELEMENTS(translation_cases); i++) {
			g_autoptr(LrsQuery) query = lrs_query_new("gtk");
			g_autoptr(GString) local = g_string_new(NULL);
			g_autofree gchar *rendered = NULL;

			translation_cases[i].add(query);
			rendered = lrs_declarative_engine_render_query(LRS_DECLARATIVE_ENGINE(engine), query);
			for (j = 0; j < query->constraints->len; j++) {
				LrsConstraint *c = g_ptr_array_index(query->constraints, j);

				if (!lrs_engine_applies_constraint(engine, c)) {
					g_autofree gchar *text = lrs_constraint_to_string(c);

					g_string_append_printf(local, "%s%s", local->len > 0 ? " " : "", text);
				}
			}
			g_string_append_printf(out, "%s\t%s\t%s\t%s\t%s\n", operator_engines[e], translation_cases[i].label,
			                       rendered, local->len > 0 ? local->str : "-",
			                       lrs_declarative_engine_approximates_time(LRS_DECLARATIVE_ENGINE(engine), query)
			                       ? "yes" : "no");
		}
	}

	if (g_strcmp0(g_getenv("LRS_UPDATE_GOLDEN"), "1") == 0) {
		g_assert_true(g_file_set_contents(path, out->str, -1, NULL));
		return;
	}
	if (!g_file_get_contents(path, &expected, NULL, NULL))
		g_error("missing golden file %s (run with LRS_UPDATE_GOLDEN=1)", path);
	g_assert_cmpstr(out->str, ==, expected);
}

/* An engine without an operators block renders the bare text and applies
 * nothing, and an explicit time range is never replaced by a constraint. */
static void
test_translation_plain_engine(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsEngine) engine = NULL;
	g_autoptr(LrsQuery) query = lrs_query_new("gtk");
	g_autofree gchar *rendered = NULL;
	static const gchar *yaml =
		"id: plain\nname: Plain\ncategories: [web]\nformat: json\n"
		"url: \"https://p.example/?q={query}&t={time_range}\"\n"
		"time_range: { day: d, week: w, month: m, year: y }\n"
		"results: r\nfields: { url: u, title: t }\n";

	engine = lrs_declarative_engine_new_from_data(yaml, -1, "plain.yaml", &error);
	g_assert_no_error(error);
	add_mixed(query);
	rendered = lrs_declarative_engine_render_query(LRS_DECLARATIVE_ENGINE(engine), query);
	g_assert_cmpstr(rendered, ==, "gtk");
	g_assert_false(lrs_declarative_engine_has_operators(LRS_DECLARATIVE_ENGINE(engine)));
	g_assert_false(lrs_engine_applies_constraint(engine, g_ptr_array_index(query->constraints, 0)));
	/* an explicit time range always wins over a date constraint */
	query->time_range = LRS_TIME_RANGE_WEEK;
	g_assert_false(lrs_declarative_engine_approximates_time(LRS_DECLARATIVE_ENGINE(engine), query));
}

/* ------------------------------------------------------------------------ */
/* Detection                                                                */
/* ------------------------------------------------------------------------ */

static void
test_detect(void)
{
	static const struct { const gchar *text; const gchar *lql; } cases[] = {
		/* the pipe shorthand */
		{ "gtk docs | filter site(\"docs.gtk.org\")", "search \"gtk docs\" | filter site(\"docs.gtk.org\")" },
		{ "  rust async |limit 3", "search \"rust async\" |limit 3" },
		{ "say \"hi\" | sort title", "search \"say \\\"hi\\\"\" | sort title" },
		{ "!gh yaml | filter extra.stars > 10", "search \"!gh yaml\" | filter extra.stars > 10" },
		/* lql: */
		{ "lql: search \"x\", category: CODE", "search \"x\", category: CODE" },
		{ "LQL:   fetch personal_index, match: \"x\"", "fetch personal_index, match: \"x\"" },
		{ "lql: plain words", "search \"plain words\"" },
		{ "lql: gtk | limit 2", "search \"gtk\" | limit 2" },
		/* plain searches */
		{ "rock | roll", NULL },
		{ "a|b", NULL },
		{ "data science", NULL },
		{ "search engines compared", NULL },
		{ "cats | limited edition", NULL },
		{ "foo | search bar", NULL },
		{ "", NULL },
	};
	g_autoptr(LrsContext) context = lrs_test_context(NULL);
	LqlEnvironment *env = lrs_context_get_lql_environment(context);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *lql = NULL;
		gboolean is_lql = lrs_lql_detect(env, cases[i].text, &lql);

		if (cases[i].lql == NULL) {
			g_assert_false(is_lql);
			g_assert_null(lql);
		} else {
			g_assert_true(is_lql);
			g_assert_cmpstr(lql, ==, cases[i].lql);
		}
	}
	g_assert_false(lrs_lql_detect(env, NULL, NULL));

	/* normalise: a source runs as written, the rest as detect says */
	{
		g_autofree gchar *a = lrs_lql_normalize(env, "search \"x\" | limit 1");
		g_autofree gchar *b = lrs_lql_normalize(env, "x | limit 1");
		g_autofree gchar *c = lrs_lql_normalize(env, "not lql at all");
		g_autofree gchar *d = lrs_lql_normalize(env, "data [{a: 1}]");
		g_autofree gchar *q = lrs_lql_quote("a\"b\\c\nd");

		g_assert_cmpstr(a, ==, "search \"x\" | limit 1");
		g_assert_cmpstr(b, ==, "search \"x\" | limit 1");
		g_assert_cmpstr(c, ==, "not lql at all");
		g_assert_cmpstr(d, ==, "data [{a: 1}]");
		g_assert_cmpstr(q, ==, "\"a\\\"b\\\\c\\nd\"");
	}
}

/* ------------------------------------------------------------------------ */
/* Pushdown                                                                 */
/* ------------------------------------------------------------------------ */

static void
test_pushdown(void)
{
	static const struct { const gchar *filter; gboolean exact; const gchar *constraint; } cases[] = {
		{ "site(\"gnome.org\")", TRUE, "constraint site:gnome.org" },
		{ "not site(\"reddit.com\")", TRUE, "constraint -site:reddit.com" },
		{ "filetype(\"pdf\")", TRUE, "constraint filetype:pdf" },
		{ "intitle(\"list\")", TRUE, "constraint intitle:list" },
		{ "inurl(\"gtk4\")", TRUE, "constraint inurl:gtk4" },
		{ "intext(\"widget\")", TRUE, "constraint intext:widget" },
		{ "phrase(\"list model\")", TRUE, "constraint \"list model\"" },
		{ "host == \"docs.gtk.org\"", TRUE, "constraint host:docs.gtk.org" },
		{ "\"docs.gtk.org\" == host", TRUE, "constraint host:docs.gtk.org" },
		{ "host != \"docs.gtk.org\"", TRUE, "constraint -host:docs.gtk.org" },
		{ "host in [\"a.example\", \"b.example\"]", TRUE, "(or group 1)" },
		{ "site(\"a.example\") or site(\"b.example\")", TRUE, "(or group 1)" },
		{ "published >= timestamp(\"2026-10-01T00:00:00Z\")", TRUE, "constraint after:2026-10-01" },
		{ "published < timestamp(\"2026-01-01T00:00:00Z\")", TRUE, "constraint before:2026-01-01" },
		{ "published >= now() - 7d", TRUE, "constraint after:" },
		{ "extra.stars > 100", TRUE, "constraint stars>100" },
		{ "100 < extra.stars", TRUE, "constraint stars>100" },
		{ "extra.language == \"C\"", TRUE, "constraint language:C" },
		{ "site(concat(\"gnome\", \".org\"))", TRUE, "constraint site:gnome.org" },
		/* these stay local */
		{ "contains(title, \"list\")", FALSE, NULL },
		{ "not (published >= now() - 7d)", FALSE, NULL },
		{ "site(\"a.example\") or contains(title, \"x\")", FALSE, NULL },
		{ "site(title)", FALSE, NULL },
		{ "site(\"a.example\") or published >= now() - 1d", FALSE, NULL },
		{ "score > 0.5", FALSE, NULL },
		{ "extra.a.b > 1", FALSE, NULL },
	};
	g_autoptr(LrsContext) context = lrs_test_context(
		"engines:\n  fake:\n    categories: [web]\n    format: json\n"
		"    url: \"https://f.example/?q={query}\"\n    results: r\n    fields: { url: u, title: t }\n");
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *text = g_strdup_printf("search \"x\", engines: [\"fake\"] | filter %s", cases[i].filter);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *plan = lrs_lql_explain(context, text, NULL, &error);

		g_assert_no_error(error);
		if (cases[i].exact) {
			if (strstr(plan, "pushed down (exact)") == NULL || strstr(plan, cases[i].constraint) == NULL)
				g_error("%s: expected exact pushdown with '%s', got:\n%s", cases[i].filter, cases[i].constraint, plan);
		} else if (strstr(plan, "pushed down (exact)") != NULL) {
			g_error("%s: expected a local filter, got:\n%s", cases[i].filter, plan);
		}
	}

	/* a limit right after pushed filters goes to the search */
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *plan = lrs_lql_explain(context, "search \"x\", engines: [\"fake\"] | filter site(\"a.example\") "
		                                         "| limit 7", NULL, &error);

		g_assert_no_error(error);
		g_assert_nonnull(strstr(plan, "limit 7"));
		g_assert_nonnull(strstr(plan, "[checked locally: site:a.example]"));
	}
}

/* ------------------------------------------------------------------------ */
/* Running against fake engines                                             */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LrsTestServer  *server;
	LrsContext     *context;
} Fixture;

static const gchar *results_json =
	"{\"results\":["
	"{\"url\":\"https://docs.gtk.org/gtk4/class.ListView.html\",\"title\":\"Gtk.ListView\","
	" \"snippet\":\"A list widget\",\"date\":\"2026-10-20T10:00:00Z\",\"stars\":\"1500\",\"lang\":\"C\"},"
	"{\"url\":\"https://blogs.gnome.org/gtk/list-views\",\"title\":\"A primer on list views\","
	" \"snippet\":\"Scrolling lists\",\"date\":\"2026-09-01T10:00:00Z\",\"stars\":\"90\",\"lang\":\"Rust\"},"
	"{\"url\":\"https://www.reddit.com/r/gtk/1\",\"title\":\"ListView help\",\"snippet\":\"A widget question\"},"
	"{\"url\":\"https://example.org/paper.pdf\",\"title\":\"Lists in toolkits\",\"snippet\":\"PDF\","
	" \"date\":\"2026-10-25T00:00:00Z\"}]}";

static void
fixture_setup(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *extra = NULL;

	f->server = lrs_test_server_new();
	/* "@BASE@" in the extra engines: this fixture's server */
	if (data != NULL) {
		g_auto(GStrv) parts = g_strsplit(data, "@BASE@", -1);

		extra = g_strjoinv(lrs_test_server_base(f->server), parts);
	}
	lrs_test_server_add(f->server, "/plain", 200, "application/json", results_json);
	lrs_test_server_add(f->server, "/ops", 200, "application/json", results_json);
	yaml = g_strdup_printf(
		"search:\n  infoboxes: false\n"
		"engines:\n"
		"  plain:\n    categories: [web, code]\n    format: json\n"
		"    url: \"%s/plain?q={query}\"\n    results: results\n"
		"    fields: { url: url, title: title, snippet: snippet, published: date,"
		" extra: { stars: stars, language: lang } }\n"
		/* claims every text operator, so it vouches for snippet words */
		"  ops:\n    categories: [web]\n    format: json\n"
		"    url: \"%s/ops?q={query}\"\n    results: results\n"
		"    operators: { site: \"site:{value}\", intext: \"intext:{value}\" }\n"
		"    fields: { url: url, title: title, snippet: snippet, published: date }\n"
		"%s",
		lrs_test_server_base(f->server), lrs_test_server_base(f->server), extra != NULL ? extra : "");
	f->context = lrs_test_context(yaml);
	g_assert_null(lrs_context_get_warnings(f->context)[0]);
}

static void
fixture_teardown(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	g_clear_object(&f->context);
	lrs_test_server_free(f->server);
}

static LqlTable *
run_table(
	Fixture      *f,
	const gchar  *text
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsLqlResult) result = run(f->context, text, FALSE, &error);

	if (result == NULL)
		g_error("%s: %s", text, error->message);
	return lql_table_ref(result->table);
}

/* What each pushed constraint leaves after the local check. */
static void
test_run_fallback(
	Fixture        *f,
	gconstpointer   data
){
	static const struct { const gchar *filter; const gchar * const want[4]; } cases[] = {
		{ "site(\"gnome.org\")", { "https://blogs.gnome.org/gtk/list-views", NULL } },
		{ "not site(\"reddit.com\") and not site(\"gnome.org\")",
		  { "https://docs.gtk.org/gtk4/class.ListView.html", "https://example.org/paper.pdf", NULL } },
		{ "host == \"docs.gtk.org\"", { "https://docs.gtk.org/gtk4/class.ListView.html", NULL } },
		{ "host in [\"docs.gtk.org\", \"example.org\"]",
		  { "https://docs.gtk.org/gtk4/class.ListView.html", "https://example.org/paper.pdf", NULL } },
		{ "filetype(\"pdf\")", { "https://example.org/paper.pdf", NULL } },
		{ "intitle(\"primer\")", { "https://blogs.gnome.org/gtk/list-views", NULL } },
		{ "inurl(\"gtk4\")", { "https://docs.gtk.org/gtk4/class.ListView.html", NULL } },
		{ "phrase(\"list widget\")", { "https://docs.gtk.org/gtk4/class.ListView.html", NULL } },
		/* undated results are dropped by a date filter */
		{ "published >= timestamp(\"2026-10-01T00:00:00Z\")",
		  { "https://docs.gtk.org/gtk4/class.ListView.html", "https://example.org/paper.pdf", NULL } },
		{ "published < timestamp(\"2026-10-01T00:00:00Z\")", { "https://blogs.gnome.org/gtk/list-views", NULL } },
		{ "extra.stars > 100", { "https://docs.gtk.org/gtk4/class.ListView.html", NULL } },
		{ "extra.language == \"rust\"", { "https://blogs.gnome.org/gtk/list-views", NULL } },
		{ "site(\"docs.gtk.org\") or filetype(\"pdf\")",
		  { "https://docs.gtk.org/gtk4/class.ListView.html", "https://example.org/paper.pdf", NULL } },
	};
	guint i;
	guint j;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *text = g_strdup_printf("search \"lists\", engines: [\"plain\"] | filter %s | sort url",
		                                         cases[i].filter);
		g_autoptr(LqlTable) table = run_table(f, text);
		g_autoptr(GPtrArray) urls = column_strings(table, "url");
		guint n = 0;

		while (cases[i].want[n] != NULL)
			n++;
		if (urls->len != n)
			g_error("%s: %u rows, expected %u", cases[i].filter, urls->len, n);
		for (j = 0; j < n; j++)
			g_assert_cmpstr(g_ptr_array_index(urls, j), ==, cases[i].want[j]);
	}
}

/*
 * An engine that applied a constraint natively vouches only for what a
 * result cannot decide: a snippet lacking the word passes intext from
 * "ops", but a host it got wrong never passes site.
 */
static void
test_run_vouching(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LqlTable) site = run_table(f, "search \"lists\", engines: [\"ops\"] | filter site(\"gnome.org\")");
	g_autoptr(LqlTable) vouched = run_table(f, "search \"lists\", engines: [\"ops\"] | "
	                                           "filter intext(\"nowhere-in-snippets\")");
	g_autoptr(LqlTable) unvouched = run_table(f, "search \"lists\", engines: [\"plain\"] | "
	                                             "filter intext(\"nowhere-in-snippets\")");

	(void)data;
	g_assert_cmpuint(lql_table_get_n_rows(site), ==, 1);
	/* ops applied intext natively: a word missing from short snippets
	 * proves nothing, so every row it returned passes */
	g_assert_cmpuint(lql_table_get_n_rows(vouched), ==, 4);
	g_assert_cmpuint(lql_table_get_n_rows(unvouched), ==, 0);
}

/* A plain (non-LQL) search through the search service. */
static LrsSearchResponse *
plain_search(
	Fixture       *f,
	const gchar   *text,
	const gchar   *engine,
	LrsTimeRange   time_range
){
	g_autoptr(LrsSearchService) service = lrs_search_service_new(f->context);
	g_autoptr(LrsQuery) query = lrs_query_new(text);
	g_autoptr(GError) error = NULL;
	const gchar *ids[] = { engine, NULL };
	GAsyncResult *result = NULL;
	LrsSearchResponse *response;

	lrs_query_set_engines(query, ids);
	query->time_range = time_range;
	lrs_search_service_search_async(service, query, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(service, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	return response;
}

/*
 * Operators typed in a plain search act like the LQL predicates: the
 * engine gets the base text, and results are checked locally.
 */
static void
test_run_plain_operators(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsSearchResponse) site = plain_search(f, "lists site:gnome.org", "plain", LRS_TIME_RANGE_ANY);
	g_autoptr(LrsSearchResponse) not_site = plain_search(f, "lists -site:reddit.com filetype:pdf", "plain",
	                                                     LRS_TIME_RANGE_ANY);
	g_autoptr(LrsSearchResponse) after = plain_search(f, "lists after:2026-10-01", "plain", LRS_TIME_RANGE_ANY);
	g_autoptr(LrsSearchResponse) as_typed = plain_search(f, "site:gnome.org", "plain", LRS_TIME_RANGE_ANY);

	(void)data;
	g_assert_cmpstr(site->query->text, ==, "lists");
	g_assert_cmpuint(site->query->constraints->len, ==, 1);
	g_assert_cmpuint(site->results->len, ==, 1);
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(site->results, 0))->url, ==,
	                "https://blogs.gnome.org/gtk/list-views");
	g_assert_cmpuint(not_site->results->len, ==, 1);
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(not_site->results, 0))->url, ==,
	                "https://example.org/paper.pdf");
	/* dated after the day only; the undated reddit row is dropped */
	g_assert_cmpuint(after->results->len, ==, 2);
	/* nothing but an operator: searched as typed, nothing filtered */
	g_assert_null(as_typed->query->constraints);
	g_assert_cmpuint(as_typed->results->len, ==, 4);
}

/*
 * A time range an engine has no "time_range" value for is reported on
 * its status (and shown as a "~" line), never silently ignored.
 */
static void
test_run_time_range_note(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsSearchResponse) unfiltered = plain_search(f, "lists", "plain", LRS_TIME_RANGE_MONTH);
	g_autoptr(LrsSearchResponse) dated = plain_search(f, "lists", "dated", LRS_TIME_RANGE_MONTH);
	g_autoptr(LrsSearchResponse) any = plain_search(f, "lists", "plain", LRS_TIME_RANGE_ANY);
	LrsEngineStatus *s = g_ptr_array_index(unfiltered->statuses, 0);
	g_autofree gchar *text = lrs_serialize_plain(unfiltered, NULL, FALSE);

	(void)data;
	g_assert_cmpint(s->state, ==, LRS_ENGINE_STATE_OK);
	g_assert_cmpstr(s->message, ==, "time range 'month' not applied: the engine has no date filter");
	g_assert_nonnull(strstr(text, "~ plain: time range 'month' not applied"));
	g_assert_null(((LrsEngineStatus *)g_ptr_array_index(dated->statuses, 0))->message);
	g_assert_null(((LrsEngineStatus *)g_ptr_array_index(any->statuses, 0))->message);
}

/* Explain shows a plain search's typed operators as constraints too. */
static void
test_run_explain_typed_operators(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsLqlResult) result = run(f->context, "search \"lists site:gnome.org\", engines: [\"ops\", \"plain\"]",
	                                     TRUE, &error);

	(void)data;
	g_assert_no_error(error);
	g_assert_nonnull(strstr(result->explain, "search: \"lists\""));
	g_assert_nonnull(strstr(result->explain, "constraint site:gnome.org"));
	g_assert_nonnull(strstr(result->explain, "ops            lists site:gnome.org"));
	g_assert_nonnull(strstr(result->explain, "[checked locally: site:gnome.org]"));
}

/* The search row: column order and types, inferred extras. */
static void
test_run_columns(
	Fixture        *f,
	gconstpointer   data
){
	static const gchar * const names[] = {
		"url", "title", "snippet", "host", "url_path", "category", "engines", "engine_count", "position",
		"score", "published", "author", "thumbnail", "relevance", "extra", "page_content", NULL
	};
	g_autoptr(LqlTable) table = run_table(f, "search \"lists\", engines: [\"plain\"] | filter host == \"docs.gtk.org\"");
	LqlRecord *row;
	LqlValue *extra;
	guint i;

	(void)data;
	g_assert_cmpuint(lql_table_get_n_columns(table), ==, g_strv_length((gchar **)names));
	for (i = 0; names[i] != NULL; i++)
		g_assert_cmpstr(lql_column_get_name(lql_table_get_column(table, i)), ==, names[i]);
	g_assert_cmpint(lql_column_get_column_type(lql_table_find_column(table, "published")), ==, LQL_VALUE_TYPE_TIMESTAMP);
	g_assert_cmpuint(lql_table_get_n_rows(table), ==, 1);
	row = lql_table_get_row(table, 0);
	g_assert_cmpstr(lql_value_get_string(lql_record_get(row, "host")), ==, "docs.gtk.org");
	g_assert_cmpstr(lql_value_get_string(lql_record_get(row, "url_path")), ==, "/gtk4/class.ListView.html");
	g_assert_cmpstr(lql_value_get_string(lql_record_get(row, "category")), ==, "web");
	g_assert_cmpint(lql_value_get_int(lql_record_get(row, "engine_count")), ==, 1);
	g_assert_cmpint(lql_value_get_timestamp(lql_record_get(row, "published")), ==, date_usec("2026-10-20T10:00:00Z"));
	g_assert_true(lql_value_is_null(lql_record_get(row, "author")));
	extra = lql_record_get(row, "extra");
	g_assert_cmpint(lql_value_get_value_type(extra), ==, LQL_VALUE_TYPE_RECORD);
	g_assert_cmpint(lql_value_get_int(lql_record_get(lql_value_get_record(extra), "stars")), ==, 1500);
	g_assert_cmpstr(lql_value_get_string(lql_record_get(lql_value_get_record(extra), "language")), ==, "C");

	/* later stages run in the generic executor */
	{
		g_autoptr(LqlTable) grouped = run_table(f, "search \"lists\", engines: [\"plain\"] "
		                                           "| summarize n = count(), by: {dated = is_not_null(published)} "
		                                           "| sort dated");
		g_assert_cmpuint(lql_table_get_n_rows(grouped), ==, 2);
		g_assert_cmpint(lql_value_get_int(lql_record_get(lql_table_get_row(grouped, 0), "n")), ==, 1);
		g_assert_cmpint(lql_value_get_int(lql_record_get(lql_table_get_row(grouped, 1), "n")), ==, 3);
	}

	/* predicates evaluated locally (inside an expression) agree */
	{
		g_autoptr(LqlTable) flags = run_table(f, "search \"lists\", engines: [\"plain\"] "
		                                         "| fields url, gnome = site(\"gnome.org\") | filter gnome");
		g_assert_cmpuint(lql_table_get_n_rows(flags), ==, 1);
	}

	/* a search's base query gives defaults: category CODE from the base */
	{
		g_autoptr(LrsQuery) base = lrs_query_new("");
		g_autoptr(GError) error = NULL;
		GAsyncResult *result = NULL;
		g_autoptr(LrsLqlResult) out = NULL;

		base->category = LRS_CATEGORY_CODE;
		lrs_lql_run_async(f->context, "search \"lists\" | limit 1 | fields category", base, NULL, FALSE, NULL,
		                  lrs_test_store_result, &result);
		lrs_test_wait(&result);
		out = lrs_lql_run_finish(f->context, result, &error);
		g_object_unref(result);
		g_assert_no_error(error);
		g_assert_cmpstr(lql_value_get_string(lql_record_get(lql_table_get_row(out->table, 0), "category")), ==, "code");
		g_assert_cmpuint(out->responses->len, ==, 1);
	}
}

static void
test_run_errors(
	Fixture        *f,
	gconstpointer   data
){
	static const struct { const gchar *text; gint code; const gchar *message; } cases[] = {
		{ "search \"x\" | filter (", LQL_ERROR_SYNTAX, NULL },
		{ "search", LQL_ERROR_ARGUMENT, "one String" },
		{ "search 42", LQL_ERROR_ARGUMENT, "one String" },
		{ "search \"x\", colour: \"red\"", LQL_ERROR_ARGUMENT, "unknown parameter colour" },
		{ "search \"x\", category: \"music\"", LQL_ERROR_ARGUMENT, "category" },
		{ "search \"x\", page: 0", LQL_ERROR_ARGUMENT, "page" },
		{ "search \"x\", limit: 1000", LQL_ERROR_ARGUMENT, "limit" },
		{ "search \"x\", engines: [1]", LQL_ERROR_ARGUMENT, "engines" },
		{ "search \"x\", safesearch: \"max\"", LQL_ERROR_ARGUMENT, "safesearch" },
		{ "search \"x\", time_range: \"decade\"", LQL_ERROR_ARGUMENT, "time_range" },
		{ "search \"x\", engines: [\"plain\"] | filter nope()", LQL_ERROR_UNKNOWN_FUNCTION, NULL },
		{ "search \"!w GTK\"", LQL_ERROR_SOURCE, "redirecting bang" },
	};
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GError) error = NULL;
		g_autoptr(LrsLqlResult) result = run(f->context, cases[i].text, FALSE, &error);

		g_assert_null(result);
		if (!g_error_matches(error, LQL_ERROR, cases[i].code))
			g_error("%s: expected LQL error %d, got %s", cases[i].text, cases[i].code,
			        error != NULL ? error->message : "none");
		if (cases[i].message != NULL && strstr(error->message, cases[i].message) == NULL)
			g_error("%s: '%s' lacks '%s'", cases[i].text, error->message, cases[i].message);
	}
}

static void
test_run_disabled(void)
{
	g_autoptr(LrsContext) context = lrs_test_context("lql:\n  enabled: false\n");
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsLqlResult) result = run(context, "data [{a: 1}]", FALSE, &error);

	g_assert_null(result);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
}

/* Limits from the lql configuration section reach the environment. */
static void
test_run_limits(void)
{
	g_autoptr(LrsContext) context = lrs_test_context("lql:\n  max_query_chars: 64\n  max_rows: 100\n");
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsLqlResult) result = NULL;
	g_autoptr(GString) text = g_string_new("data [{a: 1}] | filter a == 1");

	while (text->len <= 64)
		g_string_append(text, " and a == 1");
	result = run(context, text->str, FALSE, &error);
	g_assert_null(result);
	g_assert_error(error, LQL_ERROR, LQL_ERROR_LIMIT);
	g_assert_cmpint(lql_environment_get_limit(lrs_context_get_lql_environment(context), LQL_LIMIT_MAX_ROWS), ==, 100);
}

/* ------------------------------------------------------------------------ */
/* The model guard                                                          */
/* ------------------------------------------------------------------------ */

static guint guard_calls;

static void
guard_batch(
	LqlBatchCall  *call,
	gpointer       user_data
){
	g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func((GDestroyNotify)lql_value_unref);
	GError *error = NULL;
	guint i;

	(void)user_data;
	if (!lrs_lql_check_model_call(call, "the test model", &error)) {
		lql_batch_call_return_error(call, error);
		return;
	}
	guard_calls++;
	for (i = 0; i < lql_batch_call_get_n_rows(call); i++) {
		g_autofree gchar *text = lrs_lql_describe_row(lql_batch_call_get_row(call, i), 10);

		g_ptr_array_add(values, lql_value_new_string(text));
	}
	lql_batch_call_return_values(call, values);
}

static void
test_model_guard(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LqlFunction) fn = lql_function_new_batch("fake_model", LQL_VALUE_TYPE_STRING, guard_batch, NULL, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsLqlResult) open = NULL;
	g_autoptr(LrsLqlResult) secret = NULL;
	g_autoptr(LrsLqlResult) capped = NULL;
	const gchar *described;

	(void)data;
	lql_function_set_flags(fn, LQL_FUNCTION_FLAG_NEEDS_ROW);
	lql_function_set_max_rows(fn, 3);
	g_assert_true(lql_environment_register_function(lrs_context_get_lql_environment(f->context), fn, &error));
	g_assert_no_error(error);

	/* an ordinary search: one call for all rows; rows describe themselves */
	guard_calls = 0;
	open = run(f->context, "search \"lists\", engines: [\"plain\"] | limit 2 | fields d = fake_model()", FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(guard_calls, ==, 1);
	g_assert_false(open->confidential);
	described = lql_value_get_string(lql_record_get(lql_table_get_row(open->table, 0), "d"));
	g_assert_true(g_str_has_prefix(described, "url: https://"));
	g_assert_nonnull(strstr(described, "\xe2\x80\xa6"));
	g_assert_null(strstr(described, "engines"));

	/* the row cap */
	capped = run(f->context, "search \"lists\", engines: [\"plain\"] | fields d = fake_model()", FALSE, &error);
	g_assert_null(capped);
	g_assert_error(error, LQL_ERROR, LQL_ERROR_LIMIT);
	g_clear_error(&error);

	/* a confidential engine: refused before any call */
	guard_calls = 0;
	secret = run(f->context, "search \"lists\", engines: [\"secret\"] | limit 2 | fields d = fake_model()", FALSE, &error);
	g_assert_null(secret);
	g_assert_error(error, LQL_ERROR, LQL_ERROR_EVALUATION);
	g_assert_nonnull(strstr(error->message, "confidential"));
	g_assert_cmpuint(guard_calls, ==, 0);
	g_clear_error(&error);

	/* the run still reports confidentiality without a model function */
	{
		g_autoptr(LrsLqlResult) plain = run(f->context, "search \"lists\", engines: [\"secret\"] | limit 1", FALSE, &error);

		g_assert_no_error(error);
		g_assert_true(plain->confidential);
	}
}

/* ------------------------------------------------------------------------ */
/* Serialization                                                            */
/* ------------------------------------------------------------------------ */

static void
test_serialize(
	Fixture        *f,
	gconstpointer   data
){
	static const gchar *text = "search \"lists\", engines: [\"plain\"] | filter is_not_null(published) "
	                           "| sort url | fields url, published, stars = extra.stars, engines";
	static const gchar * const fields[] = { "stars", "url", NULL };
	static const gchar * const bad[] = { "nope", NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsLqlResult) result = run(f->context, text, FALSE, &error);
	g_autoptr(JsonNode) doc = NULL;
	g_autoptr(LrsLqlResult) back = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *jsonl = NULL;
	g_autofree gchar *csv = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *plain = NULL;
	g_autofree gchar *projected = NULL;
	JsonObject *root;
	JsonArray *columns;
	JsonObject *row;

	(void)data;
	g_assert_no_error(error);
	doc = lrs_lql_result_to_json(result, text, NULL, &error);
	g_assert_no_error(error);
	root = json_node_get_object(doc);
	g_assert_cmpstr(json_object_get_string_member(root, "schema"), ==, LRS_QUERY_SCHEMA);
	g_assert_cmpstr(json_object_get_string_member(root, "query"), ==, text);
	columns = json_object_get_array_member(root, "columns");
	g_assert_cmpuint(json_array_get_length(columns), ==, 4);
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(columns, 1), "type"), ==, "Timestamp");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(root, "rows")), ==, 3);
	row = json_array_get_object_element(json_object_get_array_member(root, "rows"), 0);
	g_assert_cmpstr(json_object_get_string_member(row, "published"), ==, "2026-09-01T10:00:00Z");
	g_assert_cmpint(json_object_get_int_member(row, "stars"), ==, 90);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(row, "engines")), ==, 1);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(root, "engines")), ==, 1);
	g_assert_false(json_object_get_boolean_member(root, "confidential"));
	g_assert_true(json_object_get_null_member(root, "explain"));

	/* the document reads back with its types */
	back = lrs_lql_result_from_json(doc, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lql_table_get_n_rows(back->table), ==, 3);
	g_assert_cmpint(lql_value_get_timestamp(lql_record_get(lql_table_get_row(back->table, 0), "published")), ==,
	                date_usec("2026-09-01T10:00:00Z"));
	{
		g_autoptr(JsonNode) junk = json_from_string("{\"schema\":\"libresearch.search/1\"}", NULL);
		g_autoptr(LrsLqlResult) none = lrs_lql_result_from_json(junk, &error);

		g_assert_null(none);
		g_assert_error(error, LRS_ERROR, LRS_ERROR_PARSE);
		g_clear_error(&error);
	}

	/* the other formats */
	json = lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_JSON, NULL, &error);
	g_assert_nonnull(strstr(json, "\"schema\" : \"libresearch.query/1\""));
	yaml = lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_YAML, NULL, &error);
	g_assert_nonnull(strstr(yaml, "schema: libresearch.query/1"));
	jsonl = lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_JSONL, NULL, &error);
	g_assert_true(g_str_has_prefix(jsonl, "{\"url\":\"https://blogs.gnome.org/gtk/list-views\",\"published\":"));
	csv = lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_CSV, NULL, &error);
	g_assert_true(g_str_has_prefix(csv, "url,published,stars,engines\r\n"));
	plain = lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_PLAIN, NULL, &error);
	g_assert_true(g_str_has_prefix(plain, "url "));
	projected = lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_CSV, fields, &error);
	g_assert_true(g_str_has_prefix(projected, "stars,url\r\n90,"));
	g_assert_no_error(error);

	/* unknown fields are refused */
	g_assert_null(lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_CSV, bad, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_assert_nonnull(strstr(error->message, "url, published, stars, engines"));
	g_clear_error(&error);

	/* RSS: one item per row, the url its link and guid, published its date */
	{
		g_autofree gchar *rss = lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_RSS, NULL, &error);
		g_autofree gchar *narrowed = lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_RSS, fields, &error);
		const gchar *p;
		guint items = 0;

		g_assert_no_error(error);
		g_assert_true(g_str_has_prefix(rss, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<rss version=\"2.0\">"));
		for (p = rss; (p = strstr(p, "<item>")) != NULL; p++)
			items++;
		g_assert_cmpuint(items, ==, 3);
		g_assert_nonnull(strstr(rss, "<guid isPermaLink=\"true\">https://blogs.gnome.org/gtk/list-views</guid>"));
		g_assert_nonnull(strstr(rss, "<pubDate>Tue, 01 Sep 2026 10:00:00 +0000</pubDate>"));
		g_assert_nonnull(narrowed);
		g_assert_null(lrs_serialize_table(result, text, LRS_OUTPUT_FORMAT_RSS, bad, &error));
		g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
		g_clear_error(&error);
	}

	/* an explain prints the plan, and an empty table says so */
	{
		g_autoptr(LrsLqlResult) explained = run(f->context, text, TRUE, &error);
		g_autofree gchar *out = NULL;

		g_assert_no_error(error);
		g_assert_cmpuint(lql_table_get_n_rows(explained->table), ==, 0);
		out = lrs_serialize_table(explained, text, LRS_OUTPUT_FORMAT_PLAIN, NULL, &error);
		g_assert_true(g_str_has_prefix(out, "source: search"));
		g_assert_cmpuint(explained->responses->len, ==, 0);
	}
	{
		g_autoptr(LrsLqlResult) empty = run(f->context, "data [{a: 1}] | filter a == 2", FALSE, &error);
		g_autofree gchar *out = lrs_serialize_table(empty, NULL, LRS_OUTPUT_FORMAT_PLAIN, NULL, &error);

		g_assert_cmpstr(out, ==, "(no rows)\n");
	}
}

/* ------------------------------------------------------------------------ */
/* Live (make test-live)                                                    */
/* ------------------------------------------------------------------------ */

/*
 * Every enabled operator engine gets "site:docs.gtk.org" in its own
 * syntax. The report shows how many results the engine returned and how
 * many the local check kept: an engine honouring its operator keeps all.
 * Broken parsers fail; blocks and timeouts depend on the network.
 */
static void
test_live_operators(void)
{
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(LrsSearchService) service = NULL;
	g_autoptr(GString) report = g_string_new(NULL);
	guint failures = 0;
	guint e;

	if (!lrs_test_live()) {
		g_test_skip("live tests need LRS_TEST_LIVE=1 (make test-live)");
		return;
	}
	context = lrs_test_context("cache:\n  enabled: false\nsearch:\n  infoboxes: false\n  timeout_ms: 8000\n");
	service = lrs_search_service_new(context);
	for (e = 0; operator_engines[e] != NULL; e++) {
		LrsEngine *engine = lrs_context_get_engine(context, operator_engines[e]);
		const gchar *ids[] = { operator_engines[e], NULL };
		g_autoptr(LrsQuery) query = lrs_query_new("gtk list view");
		g_autoptr(LrsConstraint) site = lrs_constraint_new(LRS_CONSTRAINT_SITE, "docs.gtk.org");
		g_autoptr(LrsSearchResponse) response = NULL;
		g_autoptr(GError) error = NULL;
		LrsEngineStatus *status;
		guint i;

		if (engine == NULL || !lrs_engine_get_enabled(engine))
			continue;
		if (lrs_engine_supports_category(engine, LRS_CATEGORY_CODE) &&
		    !lrs_engine_supports_category(engine, LRS_CATEGORY_WEB)) {
			g_autoptr(LrsConstraint) stars = lrs_constraint_new_qualifier("stars", ">", "1000");

			query->category = LRS_CATEGORY_CODE;
			lrs_query_set_text(query, "gtk");
			lrs_query_add_constraint(query, stars);
		} else {
			if (lrs_engine_supports_category(engine, LRS_CATEGORY_NEWS) &&
			    !lrs_engine_supports_category(engine, LRS_CATEGORY_WEB))
				query->category = LRS_CATEGORY_NEWS;
			lrs_query_add_constraint(query, site);
		}
		lrs_query_set_engines(query, ids);
		response = lrs_search_service_search_sync(service, query, NULL, NULL, &error);
		g_assert_no_error(error);
		status = g_ptr_array_index(response->statuses, 0);
		g_string_append_printf(report, "%-12s %-15s returned %3u kept %3u  %s\n", operator_engines[e],
		                       lrs_engine_state_to_string(status->state), status->n_results, response->results->len,
		                       status->message != NULL ? status->message : "");
		for (i = 0; i < response->results->len; i++) {
			gboolean known = FALSE;

			g_assert_true(lrs_constraint_matches(g_ptr_array_index(query->constraints, 0),
			                                     g_ptr_array_index(response->results, i), &known) || !known);
		}
		if (status->state == LRS_ENGINE_STATE_PARSE_MISMATCH || status->state == LRS_ENGINE_STATE_FETCH_ERROR)
			failures++;
	}
	g_test_message("live operator report:\n%s", report->str);
	g_printerr("%s", report->str);
	g_assert_cmpuint(failures, ==, 0);
}

/* lrs_lql_split(): the query and how it lines up with the text. */
static void
test_split(void)
{
	static const struct {
		const gchar *text; gboolean expected; gboolean lql; const gchar *query; guint text_start; guint query_start;
	} cases[] = {
		{ "gtk docs | filter si", FALSE, TRUE, "search \"gtk docs\" | filter si", 9, 18 },
		{ "  lql:  search \"x\" | limit 1  ", FALSE, TRUE, "search \"x\" | limit 1", 8, 0 },
		{ "lql: gtk | limit 2", FALSE, TRUE, "search \"gtk\" | limit 2", 9, 13 },
		{ "lql: plain words", FALSE, TRUE, "search \"plain words\"", 16, 20 },
		{ "plain words", FALSE, FALSE, NULL, 0, 0 },
		{ "search \"x\" | limit 1", TRUE, TRUE, "search \"x\" | limit 1", 0, 0 },
		{ "not lql", TRUE, TRUE, "not lql", 0, 0 },
		{ "x | limit 1", TRUE, TRUE, "search \"x\" | limit 1", 2, 11 },
	};
	g_autoptr(LrsContext) context = lrs_test_context(NULL);
	LqlEnvironment *env = lrs_context_get_lql_environment(context);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *query = NULL;
		guint text_start = 99;
		guint query_start = 99;
		gboolean lql = lrs_lql_split(env, cases[i].text, cases[i].expected, &query, &text_start, &query_start);

		g_assert_cmpint(lql, ==, cases[i].lql);
		if (!lql)
			continue;
		g_assert_cmpstr(query, ==, cases[i].query);
		g_assert_cmpuint(text_start, ==, cases[i].text_start);
		g_assert_cmpuint(query_start, ==, cases[i].query_start);
		/* from the starts on, query and text are the same bytes */
		if (query_start < strlen(query))
			g_assert_true(strncmp(query + query_start, cases[i].text + text_start,
			                      strlen(query) - query_start) == 0);
	}
}

/* The search source declares its parameters: completion and descriptions. */
static void
test_search_parameters(void)
{
	g_autoptr(LrsContext) context = lrs_test_context(NULL);
	LqlEnvironment *env = lrs_context_get_lql_environment(context);
	g_autoptr(GPtrArray) params = lql_source_get_parameters(lql_environment_lookup_source_command(env, "search"));
	g_autoptr(GPtrArray) items = lql_assist_complete(env, "search \"x\", ca", 14);
	g_autofree gchar *json = lql_environment_describe(env);

	g_assert_cmpuint(params->len, ==, 7);
	g_assert_cmpstr(lql_column_get_name(g_ptr_array_index(params, 0)), ==, "category");
	g_assert_cmpuint(items->len, >, 0);
	g_assert_cmpstr(((LqlCompletion *)g_ptr_array_index(items, 0))->label, ==, "category");
	g_assert_cmpstr(((LqlCompletion *)g_ptr_array_index(items, 0))->insert_text, ==, "category: ");
	g_assert_nonnull(strstr(json, "{\"name\": \"search\", \"parameters\": [{\"name\": \"category\""));
	g_assert_nonnull(strstr(json, "{\"name\": \"site\", \"kind\": \"scalar\", \"return_type\": \"Boolean\""));
	g_assert_nonnull(strstr(json, "{\"name\": \"CODE\", \"type\": \"String\", \"value\": \"code\"}"));
	/* and the predicates complete first in a filter */
	{
		g_autoptr(GPtrArray) filter = lql_assist_complete(env, "search \"x\" | filter si", 22);

		g_assert_cmpstr(((LqlCompletion *)g_ptr_array_index(filter, 0))->label, ==, "site");
	}
}

/*
 * page_content: read only when the query names it (LQL column demand),
 * for at most reader.max_pages rows a site adapter knows, never for a
 * confidential search; a page that cannot be read is NULL plus a warning.
 * `read "url"` reads any page.
 */
static LrsContext *
page_context(
	LrsTestServer  *server,
	const gchar    *more
){
	g_autofree gchar *base = g_strdup(lrs_test_server_base(server));
	g_autofree gchar *results = NULL;
	g_autofree gchar *yaml = NULL;

	if (g_str_has_suffix(base, "/"))
		base[strlen(base) - 1] = '\0';
	results = g_strdup_printf("{\"results\": [{\"url\": \"%s/r1.html\", \"title\": \"Ribeye\"}, "
	                          "{\"url\": \"%s/r2.html\", \"title\": \"Gone\"}, "
	                          "{\"url\": \"https://example.org/x\", \"title\": \"Elsewhere\"}]}", base, base);
	lrs_test_server_add(server, "/eng", 200, "application/json", results);
	lrs_test_server_add_fixture(server, "/r1.html", 200, "text/html", "reader/recipe.html");
	yaml = g_strdup_printf(
		"search:\n  infoboxes: false\n"
		"safe_fetch:\n  allow_private: true\n"
		"reader:\n  cache_ttl: 0\n  sites: [\"recipe=127.0.0.1\"]\n%s"
		"engines:\n"
		"  eng:\n    categories: [web]\n    format: json\n    url: \"%s/eng?q={query}\"\n"
		"    results: results\n    fields: { url: url, title: title }\n"
		"  secret:\n    categories: [web]\n    format: json\n    url: \"%s/eng?q={query}\"\n"
		"    confidential: true\n    results: results\n    fields: { url: url, title: title }\n",
		more != NULL ? more : "", base, base);
	return lrs_test_context(yaml);
}

static void
test_run_page_content(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsContext) context = page_context(server, NULL);
	g_autoptr(LrsContext) one = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsLqlResult) plain = NULL;
	g_autoptr(LrsLqlResult) wanted = NULL;
	g_autoptr(LrsLqlResult) secret = NULL;
	g_autoptr(LrsLqlResult) capped = NULL;
	g_autoptr(GPtrArray) kinds = NULL;

	/* not named: no page is fetched, the column is NULL */
	plain = run(context, "search \"steak\", engines: [\"eng\"]", FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lql_table_get_n_rows(plain->table), ==, 3);
	g_assert_true(lql_value_is_null(lql_record_get(lql_table_get_row(plain->table, 0), "page_content")));
	g_assert_cmpuint(lrs_test_server_hits(server, "/r1.html"), ==, 0);
	g_assert_cmpuint(plain->warnings->len, ==, 0);

	/* named: the known pages are read; a missing one is a warning */
	wanted = run(context, "search \"steak\", engines: [\"eng\"] | filter is_not_null(page_content) "
	                      "| fields url, kind = page_content.kind, first = page_content.recipe.ingredients[0]",
	             FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lql_table_get_n_rows(wanted->table), ==, 1);
	kinds = column_strings(wanted->table, "kind");
	g_assert_cmpstr(g_ptr_array_index(kinds, 0), ==, "recipe");
	g_assert_cmpstr(lql_value_get_string(lql_record_get(lql_table_get_row(wanted->table, 0), "first")), ==,
	                "1 ribeye (2 inches thick)");
	g_assert_cmpuint(lrs_test_server_hits(server, "/r1.html"), ==, 1);
	g_assert_cmpuint(wanted->warnings->len, ==, 1);
	g_assert_nonnull(strstr(g_ptr_array_index(wanted->warnings, 0), "/r2.html"));
	{
		g_autoptr(JsonNode) doc = lrs_lql_result_to_json(wanted, "q", NULL, NULL);

		g_assert_cmpuint(json_array_get_length(json_object_get_array_member(json_node_get_object(doc), "warnings")),
		                 ==, 1);
	}

	/* a confidential search reads nothing */
	secret = run(context, "search \"steak\", engines: [\"secret\"] | fields url, page_content", FALSE, &error);
	g_assert_no_error(error);
	g_assert_true(secret->confidential);
	g_assert_true(lql_value_is_null(lql_record_get(lql_table_get_row(secret->table, 0), "page_content")));
	g_assert_cmpuint(lrs_test_server_hits(server, "/r1.html"), ==, 1);

	/* reader.max_pages bounds the reads */
	one = page_context(server, "  max_pages: 1\n");
	capped = run(one, "search \"steak\", engines: [\"eng\"] | fields url, page_content", FALSE, &error);
	g_assert_no_error(error);
	/* the first readable row only (page_context() registered the routes
	 * again, which reset their hit counts): r2 is never asked, so no warning */
	g_assert_cmpuint(lrs_test_server_hits(server, "/r1.html"), ==, 1);
	g_assert_false(lql_value_is_null(lql_record_get(lql_table_get_row(capped->table, 0), "page_content")));
	g_assert_cmpuint(capped->warnings->len, ==, 0);
}

static void
test_run_read(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsContext) context = page_context(server, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsLqlResult) result = NULL;
	g_autoptr(LrsLqlResult) failed = NULL;
	g_autoptr(LrsLqlResult) mixed = NULL;
	g_autofree gchar *good = lrs_test_server_url(server, "/r1.html");
	g_autofree gchar *bad = lrs_test_server_url(server, "/missing.html");
	g_autofree gchar *text = g_strdup_printf("read \"%s\" | fields kind, adapter, title", good);
	g_autofree gchar *both = g_strdup_printf("read [\"%s\", \"%s\"] | fields url, kind", good, bad);
	g_autofree gchar *only_bad = g_strdup_printf("read \"%s\"", bad);
	g_autoptr(GPtrArray) kinds = NULL;

	result = run(context, text, FALSE, &error);
	g_assert_no_error(error);
	kinds = column_strings(result->table, "kind");
	g_assert_cmpstr(g_ptr_array_index(kinds, 0), ==, "recipe");

	/* a URL that fails gives a NULL row and a warning; all failing is an error */
	mixed = run(context, both, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lql_table_get_n_rows(mixed->table), ==, 2);
	g_assert_cmpuint(mixed->warnings->len, ==, 1);
	failed = run(context, only_bad, FALSE, &error);
	g_assert_null(failed);
	g_assert_error(error, LQL_ERROR, LQL_ERROR_SOURCE);
	g_clear_error(&error);

	/* arguments are checked */
	g_clear_pointer(&failed, lrs_lql_result_unref);
	failed = run(context, "read 42", FALSE, &error);
	g_assert_error(error, LQL_ERROR, LQL_ERROR_ARGUMENT);
	g_clear_error(&error);
	failed = run(context, "read \"https://a.example/\", nope: 1", FALSE, &error);
	g_assert_error(error, LQL_ERROR, LQL_ERROR_ARGUMENT);
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/lql/constraint/matches", test_constraint_matches);
	g_test_add_func("/lql/constraint/strings", test_constraint_strings);
	g_test_add_func("/lql/constraint/extract-operators", test_extract_operators);
	g_test_add_func("/lql/translation/golden", test_translation_golden);
	g_test_add_func("/lql/translation/plain-engine", test_translation_plain_engine);
	g_test_add_func("/lql/detect", test_detect);
	g_test_add_func("/lql/split", test_split);
	g_test_add_func("/lql/search-parameters", test_search_parameters);
	g_test_add_func("/lql/pushdown", test_pushdown);
	g_test_add("/lql/run/fallback", Fixture, NULL, fixture_setup, test_run_fallback, fixture_teardown);
	g_test_add("/lql/run/vouching", Fixture, NULL, fixture_setup, test_run_vouching, fixture_teardown);
	g_test_add("/lql/run/plain-operators", Fixture, NULL, fixture_setup, test_run_plain_operators,
	           fixture_teardown);
	g_test_add("/lql/run/time-range-note", Fixture,
	           "  dated:\n    categories: [web]\n    format: json\n"
	           "    url: \"@BASE@/plain?q={query}&tf={time_range}\"\n"
	           "    time_range: { day: d, week: w, month: m, year: y }\n"
	           "    results: results\n    fields: { url: url, title: title }\n",
	           fixture_setup, test_run_time_range_note, fixture_teardown);
	g_test_add("/lql/run/explain-typed-operators", Fixture, NULL, fixture_setup, test_run_explain_typed_operators,
	           fixture_teardown);
	g_test_add("/lql/run/columns", Fixture, NULL, fixture_setup, test_run_columns, fixture_teardown);
	g_test_add_func("/lql/run/page-content", test_run_page_content);
	g_test_add_func("/lql/run/read", test_run_read);
	g_test_add("/lql/run/errors", Fixture, NULL, fixture_setup, test_run_errors, fixture_teardown);
	g_test_add_func("/lql/run/disabled", test_run_disabled);
	g_test_add_func("/lql/run/limits", test_run_limits);
	g_test_add("/lql/model-guard", Fixture,
	           "  secret:\n    categories: [web]\n    format: json\n    url: \"@BASE@/plain?q={query}\"\n"
	           "    confidential: true\n    results: results\n    fields: { url: url, title: title }\n",
	           fixture_setup, test_model_guard, fixture_teardown);
	g_test_add("/lql/serialize", Fixture, NULL, fixture_setup, test_serialize, fixture_teardown);
	g_test_add_func("/lql/live/operators", test_live_operators);
	return g_test_run();
}
