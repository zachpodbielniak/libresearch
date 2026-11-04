/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lql-research.c - the research command's table as a document */

#define G_LOG_DOMAIN "libresearch"

#include "libresearch.h"
#include <string.h>

/*
 * The research module (an opt-in AI module) answers the LQL command
 * `research "question", pages: N, deep: TRUE` with one table: an answer
 * row (kind "answer") and one row per numbered source (kind "source"); the
 * columns are listed in modules/research/research-render.c. The core
 * knows that shape, not the module, so the CLI, the REST API, the /query
 * page and feeds can present an answer whichever module wrote it:
 *
 *   text      the answer, then "[n] title / url" lines
 *   markdown  "# question", the answer with [n] linked, "## Sources"
 *   org       a notes-ready org file (title/description/authors/
 *             categories/created/updated/version header), the answer
 *             under "* Answer" with Markdown turned into org, [n] as
 *             [[url][n]], "* Sources" and a deep run's "* Searches"
 *   json      "libresearch.research/1": question, answer, model,
 *             elapsed_ms, deep, queries, dropped_citations, sources[],
 *             followups[] (question, answer) asked on the web page
 *
 * Follow-up rows (kind "followup": the question in title, the answer in
 * text) come after the sources; every format writes them after the
 * answer's sources, as "Follow-up: question" sections.
 *   yaml      the same document as YAML
 *
 * Every value is data from the web or a model: renderers escape it.
 */

/* ------------------------------------------------------------------------ */
/* Formats                                                                  */
/* ------------------------------------------------------------------------ */

static const struct
{
	const gchar        *name;
	LrsResearchFormat   format;
	const gchar        *content_type;
} formats[] = {
	{ "text", LRS_RESEARCH_FORMAT_TEXT, "text/plain; charset=utf-8" },
	{ "markdown", LRS_RESEARCH_FORMAT_MARKDOWN, "text/markdown; charset=utf-8" },
	{ "org", LRS_RESEARCH_FORMAT_ORG, "text/org; charset=utf-8" },
	{ "json", LRS_RESEARCH_FORMAT_JSON, "application/json; charset=utf-8" },
	{ "yaml", LRS_RESEARCH_FORMAT_YAML, "application/yaml; charset=utf-8" },
};

/**
 * lrs_research_format_from_string:
 * @text: "text", "markdown" (or "md"), "org", "json" or "yaml"
 * @out: (out): the format
 *
 * Returns: %TRUE if @text names a format
 */
gboolean
lrs_research_format_from_string(
	const gchar        *text,
	LrsResearchFormat  *out
){
	guint i;

	if (g_strcmp0(text, "md") == 0) {
		*out = LRS_RESEARCH_FORMAT_MARKDOWN;
		return TRUE;
	}
	for (i = 0; text != NULL && i < G_N_ELEMENTS(formats); i++) {
		if (g_ascii_strcasecmp(text, formats[i].name) == 0) {
			*out = formats[i].format;
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * lrs_research_format_content_type:
 * @format: a format
 *
 * Returns: (transfer none): its media type, with the charset
 */
const gchar *
lrs_research_format_content_type(
	LrsResearchFormat  format
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(formats); i++)
		if (formats[i].format == format)
			return formats[i].content_type;
	return "text/plain; charset=utf-8";
}

/* ------------------------------------------------------------------------ */
/* Reading the table                                                        */
/* ------------------------------------------------------------------------ */

static const gchar *
row_string(
	LqlRecord    *row,
	const gchar  *name
){
	LqlValue *value = lql_record_get(row, name);

	if (value == NULL || lql_value_get_value_type(value) != LQL_VALUE_TYPE_STRING)
		return NULL;
	return lql_value_get_string(value);
}

static gint64
row_int(
	LqlRecord    *row,
	const gchar  *name
){
	LqlValue *value = lql_record_get(row, name);

	if (value == NULL || lql_value_get_value_type(value) != LQL_VALUE_TYPE_INT)
		return 0;
	return lql_value_get_int(value);
}

static gboolean
row_bool(
	LqlRecord    *row,
	const gchar  *name
){
	LqlValue *value = lql_record_get(row, name);

	return value != NULL && lql_value_get_value_type(value) == LQL_VALUE_TYPE_BOOLEAN &&
	       lql_value_get_boolean(value);
}

/* The strings of an Array column, or an empty array. */
static GPtrArray *
row_strings(
	LqlRecord    *row,
	const gchar  *name
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	LqlValue *value = lql_record_get(row, name);
	GPtrArray *items;
	guint i;

	if (value == NULL || lql_value_get_value_type(value) != LQL_VALUE_TYPE_ARRAY)
		return out;
	items = lql_value_get_array(value);
	for (i = 0; items != NULL && i < items->len; i++) {
		LqlValue *item = g_ptr_array_index(items, i);

		if (lql_value_get_value_type(item) == LQL_VALUE_TYPE_STRING)
			g_ptr_array_add(out, g_strdup(lql_value_get_string(item)));
	}
	return out;
}

/**
 * lrs_lql_table_is_research:
 * @table: an LQL result
 *
 * Whether @table is (still) a research answer: its first row has kind
 * "answer" and a text. A query may reshape the table (`| filter kind ==
 * "source"`); then it is an ordinary table again.
 *
 * Returns: %TRUE for a research answer
 */
gboolean
lrs_lql_table_is_research(
	LqlTable  *table
){
	LqlRecord *first;

	if (table == NULL || lql_table_get_n_rows(table) == 0)
		return FALSE;
	first = lql_table_get_row(table, 0);
	return g_strcmp0(row_string(first, "kind"), "answer") == 0 && row_string(first, "text") != NULL;
}

/* The URL of source @n, or NULL. */
static const gchar *
source_url(
	LqlTable  *table,
	guint64    n
){
	guint i;

	for (i = 1; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);

		if (g_strcmp0(row_string(row, "kind"), "source") == 0 && (guint64)row_int(row, "n") == n)
			return row_string(row, "url");
	}
	return NULL;
}

/**
 * lrs_lql_research_build_query:
 * @question: the question
 * @pages: pages to read; 0 for the module's default
 * @deep: run follow-up searches
 *
 * Returns: (transfer full): the LQL that researches @question
 */
gchar *
lrs_lql_research_build_query(
	const gchar  *question,
	gint          pages,
	gboolean      deep
){
	g_autofree gchar *quoted = lrs_lql_quote(question != NULL ? question : "");
	GString *out = g_string_new(NULL);

	g_string_append_printf(out, "%s %s", LRS_LQL_RESEARCH_COMMAND, quoted);
	if (pages > 0)
		g_string_append_printf(out, ", pages: %d", pages);
	if (deep)
		g_string_append(out, ", deep: TRUE");
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* Writing                                                                  */
/* ------------------------------------------------------------------------ */

/**
 * lrs_lql_research_to_json:
 * @table: a research table (lrs_lql_table_is_research())
 *
 * Returns: (transfer full): the "libresearch.research/1" document
 */
JsonNode *
lrs_lql_research_to_json(
	LqlTable  *table
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	LqlRecord *answer = lql_table_get_row(table, 0);
	g_autoptr(GPtrArray) queries = row_strings(answer, "queries");
	const gchar *model = row_string(answer, "model");
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "schema");
	json_builder_add_string_value(b, "libresearch.research/1");
	json_builder_set_member_name(b, "question");
	json_builder_add_string_value(b, row_string(answer, "title"));
	json_builder_set_member_name(b, "answer");
	json_builder_add_string_value(b, row_string(answer, "text"));
	json_builder_set_member_name(b, "model");
	if (model != NULL)
		json_builder_add_string_value(b, model);
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "elapsed_ms");
	json_builder_add_int_value(b, row_int(answer, "elapsed_ms"));
	json_builder_set_member_name(b, "deep");
	json_builder_add_boolean_value(b, row_bool(answer, "deep"));
	json_builder_set_member_name(b, "dropped_citations");
	json_builder_add_int_value(b, row_int(answer, "dropped_citations"));
	json_builder_set_member_name(b, "queries");
	json_builder_begin_array(b);
	for (i = 0; i < queries->len; i++)
		json_builder_add_string_value(b, g_ptr_array_index(queries, i));
	json_builder_end_array(b);

	json_builder_set_member_name(b, "sources");
	json_builder_begin_array(b);
	for (i = 1; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);
		g_autoptr(GPtrArray) engines = row_strings(row, "engines");
		static const gchar * const strings[] = { "title", "url", "host", "excerpt", "query", "archive_url", NULL };
		static const gchar * const flags[] = { "read", "from_index", "cited", NULL };
		guint k;

		if (g_strcmp0(row_string(row, "kind"), "source") != 0)
			continue;
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "n");
		json_builder_add_int_value(b, row_int(row, "n"));
		for (k = 0; strings[k] != NULL; k++) {
			json_builder_set_member_name(b, strings[k]);
			if (row_string(row, strings[k]) != NULL)
				json_builder_add_string_value(b, row_string(row, strings[k]));
			else
				json_builder_add_null_value(b);
		}
		for (k = 0; flags[k] != NULL; k++) {
			json_builder_set_member_name(b, flags[k]);
			json_builder_add_boolean_value(b, row_bool(row, flags[k]));
		}
		json_builder_set_member_name(b, "engines");
		json_builder_begin_array(b);
		for (k = 0; k < engines->len; k++)
			json_builder_add_string_value(b, g_ptr_array_index(engines, k));
		json_builder_end_array(b);
		json_builder_end_object(b);
	}
	json_builder_end_array(b);

	json_builder_set_member_name(b, "followups");
	json_builder_begin_array(b);
	for (i = 1; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);

		if (g_strcmp0(row_string(row, "kind"), "followup") != 0)
			continue;
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "question");
		json_builder_add_string_value(b, row_string(row, "title") != NULL ? row_string(row, "title") : "");
		json_builder_set_member_name(b, "answer");
		json_builder_add_string_value(b, row_string(row, "text") != NULL ? row_string(row, "text") : "");
		json_builder_set_member_name(b, "dropped_citations");
		json_builder_add_int_value(b, row_int(row, "dropped_citations"));
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/* A member of @object as an LQL String, or NULL. */
static LqlValue *
json_string_value(
	JsonObject   *object,
	const gchar  *name
){
	JsonNode *node = json_object_get_member(object, name);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return lql_value_new_null();
	return lql_value_new_string(json_node_get_string(node));
}

/* The strings of an array member as an LQL Array. */
static LqlValue *
json_strings_value(
	JsonObject   *object,
	const gchar  *name
){
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func((GDestroyNotify)lql_value_unref);
	JsonNode *node = json_object_get_member(object, name);
	guint i;

	if (node != NULL && JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *array = json_node_get_array(node);

		for (i = 0; i < json_array_get_length(array); i++) {
			JsonNode *item = json_array_get_element(array, i);

			if (JSON_NODE_HOLDS_VALUE(item) && json_node_get_value_type(item) == G_TYPE_STRING)
				g_ptr_array_add(items, lql_value_new_string(json_node_get_string(item)));
		}
	}
	return lql_value_new_array(items);
}

/**
 * lrs_lql_research_table_from_json:
 * @node: a "libresearch.research/1" document (from /api/v1/research)
 * @error: return location for a #GError
 *
 * The research table again, so a remote answer is written out in any
 * format exactly like a local one.
 *
 * Returns: (transfer full) (nullable): the table
 */
LqlTable *
lrs_lql_research_table_from_json(
	JsonNode  *node,
	GError   **error
){
	g_autoptr(LqlTable) table = NULL;
	JsonObject *doc;
	JsonArray *sources;
	LqlRecord *answer;
	guint i;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node) ||
	    g_strcmp0(json_object_get_string_member_with_default(json_node_get_object(node), "schema", ""),
	              "libresearch.research/1") != 0) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_PARSE, "not a libresearch.research/1 document");
		return NULL;
	}
	doc = json_node_get_object(node);
	table = lql_table_new();
	answer = lql_record_new();
	lql_record_take(answer, "kind", lql_value_new_string("answer"));
	lql_record_take(answer, "title", json_string_value(doc, "question"));
	lql_record_take(answer, "text", json_string_value(doc, "answer"));
	lql_record_take(answer, "model", json_string_value(doc, "model"));
	lql_record_take(answer, "elapsed_ms", lql_value_new_int(json_object_get_int_member_with_default(doc, "elapsed_ms", 0)));
	lql_record_take(answer, "deep", lql_value_new_boolean(json_object_get_boolean_member_with_default(doc, "deep", FALSE)));
	lql_record_take(answer, "queries", json_strings_value(doc, "queries"));
	lql_record_take(answer, "dropped_citations",
	                lql_value_new_int(json_object_get_int_member_with_default(doc, "dropped_citations", 0)));
	lql_table_take_row(table, answer);

	sources = json_object_has_member(doc, "sources") ? json_object_get_array_member(doc, "sources") : NULL;
	for (i = 0; sources != NULL && i < json_array_get_length(sources); i++) {
		JsonObject *source = json_array_get_object_element(sources, i);
		LqlRecord *row;

		if (source == NULL)
			continue;
		row = lql_record_new();
		lql_record_take(row, "kind", lql_value_new_string("source"));
		lql_record_take(row, "n", lql_value_new_int(json_object_get_int_member_with_default(source, "n", i + 1)));
		lql_record_take(row, "title", json_string_value(source, "title"));
		lql_record_take(row, "url", json_string_value(source, "url"));
		lql_record_take(row, "host", json_string_value(source, "host"));
		lql_record_take(row, "excerpt", json_string_value(source, "excerpt"));
		lql_record_take(row, "query", json_string_value(source, "query"));
		lql_record_take(row, "archive_url", json_string_value(source, "archive_url"));
		lql_record_take(row, "read", lql_value_new_boolean(json_object_get_boolean_member_with_default(source, "read", FALSE)));
		lql_record_take(row, "from_index",
		                lql_value_new_boolean(json_object_get_boolean_member_with_default(source, "from_index", FALSE)));
		lql_record_take(row, "cited", lql_value_new_boolean(json_object_get_boolean_member_with_default(source, "cited", FALSE)));
		lql_record_take(row, "engines", json_strings_value(source, "engines"));
		lql_table_take_row(table, row);
	}
	sources = json_object_has_member(doc, "followups") ? json_object_get_array_member(doc, "followups") : NULL;
	for (i = 0; sources != NULL && i < json_array_get_length(sources); i++) {
		JsonObject *follow_up = json_array_get_object_element(sources, i);
		LqlRecord *row;

		if (follow_up == NULL)
			continue;
		row = lql_record_new();
		lql_record_take(row, "kind", lql_value_new_string("followup"));
		lql_record_take(row, "title", json_string_value(follow_up, "question"));
		lql_record_take(row, "text", json_string_value(follow_up, "answer"));
		lql_record_take(row, "dropped_citations",
		                lql_value_new_int(json_object_get_int_member_with_default(follow_up, "dropped_citations", 0)));
		lql_table_take_row(table, row);
	}
	if (!lrs_lql_table_is_research(table)) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_PARSE, "the research document has no answer");
		return NULL;
	}
	return g_steal_pointer(&table);
}

/*
 * Copies @answer to @out, writing each citation "[n]" with @cite (which
 * gets the number and the source's URL, NULL when unknown).
 */
typedef void (*CiteFunc) (GString *out, guint64 n, const gchar *url);

static void
copy_citing(
	GString      *out,
	const gchar  *text,
	LqlTable     *table,
	CiteFunc      cite
){
	const gchar *p = text;

	while (*p != '\0') {
		if (p[0] == '[' && g_ascii_isdigit(p[1])) {
			const gchar *q = p + 1;

			while (g_ascii_isdigit(*q) && q - p < 6)
				q++;
			if (*q == ']') {
				guint64 n = g_ascii_strtoull(p + 1, NULL, 10);

				cite(out, n, source_url(table, n));
				p = q + 1;
				continue;
			}
		}
		g_string_append_c(out, *p++);
	}
}

static void
cite_markdown(
	GString      *out,
	guint64       n,
	const gchar  *url
){
	if (url != NULL)
		g_string_append_printf(out, "[[%" G_GUINT64_FORMAT "]](%s)", n, url);
	else
		g_string_append_printf(out, "[%" G_GUINT64_FORMAT "]", n);
}

static void
cite_org(
	GString      *out,
	guint64       n,
	const gchar  *url
){
	if (url != NULL)
		g_string_append_printf(out, "[[%s][%" G_GUINT64_FORMAT "]]", url, n);
	else
		g_string_append_printf(out, "[%" G_GUINT64_FORMAT "]", n);
}

/* Org link text may not hold "]": the title with brackets made round. */
static gchar *
org_link_text(
	const gchar  *text
){
	gchar *out = g_strdup(text != NULL ? text : "");

	g_strdelimit(out, "[", '(');
	g_strdelimit(out, "]", ')');
	return out;
}

/* One line of Markdown inline markup as org: **b** -> *b*, `c` -> ~c~. */
static void
org_inline(
	GString      *out,
	const gchar  *line,
	LqlTable     *table
){
	g_autoptr(GString) cited = g_string_new(NULL);
	const gchar *p;

	copy_citing(cited, line, table, cite_org);
	for (p = cited->str; *p != '\0'; p++) {
		if (p[0] == '*' && p[1] == '*') {
			g_string_append_c(out, '*');
			p++;
		} else if (p[0] == '`') {
			g_string_append_c(out, '~');
		} else {
			g_string_append_c(out, *p);
		}
	}
}

/* A Markdown horizontal rule: three or more of one of "-", "*", "_". */
static gboolean
is_rule(
	const gchar  *line
){
	g_autofree gchar *copy = g_strdelimit(g_strdup(line), "\t", ' ');
	gchar *bare = g_strstrip(copy);
	gchar set[3];
	gsize n = strlen(bare);

	if (n < 3 || (bare[0] != '-' && bare[0] != '*' && bare[0] != '_'))
		return FALSE;
	set[0] = bare[0];
	set[1] = ' ';
	set[2] = '\0';
	return strspn(bare, set) == n;
}

/* The heading level of a Markdown line, 0 when it is not a heading. */
static gsize
heading_level(
	const gchar  *line
){
	gsize hashes = strspn(line, "#");

	return hashes > 0 && hashes <= 6 && line[hashes] == ' ' ? hashes : 0;
}

/* The answer's Markdown as org body text under a level-1 heading. */
static void
markdown_to_org(
	GString      *out,
	const gchar  *markdown,
	LqlTable     *table
){
	g_auto(GStrv) lines = g_strsplit(markdown, "\n", -1);
	gboolean code = FALSE;
	gsize top = 6;
	guint i;

	/* the answer's shallowest heading becomes "**", the rest follow it,
	 * so no level is skipped and none climbs beside "* Answer" */
	for (i = 0; lines[i] != NULL; i++) {
		if (g_str_has_prefix(lines[i], "```"))
			code = !code;
		else if (!code && heading_level(lines[i]) > 0)
			top = MIN(top, heading_level(lines[i]));
	}
	code = FALSE;

	for (i = 0; lines[i] != NULL; i++) {
		const gchar *line = lines[i];
		gsize hashes = heading_level(line);

		if (g_str_has_prefix(line, "```")) {
			if (!code) {
				const gchar *lang = line + 3;

				g_string_append_printf(out, "#+begin_src%s%s\n", lang[0] != '\0' ? " " : "", lang);
			} else {
				g_string_append(out, "#+end_src\n");
			}
			code = !code;
			continue;
		}
		if (code) {
			g_string_append_printf(out, "%s\n", line);
			continue;
		}
		if (hashes > 0) {
			g_string_append_len(out, "*******", (gssize)MIN(hashes - top + 2, 7));
			g_string_append_c(out, ' ');
			org_inline(out, line + hashes + 1, table);
			g_string_append_c(out, '\n');
			continue;
		}
		if (is_rule(line)) {
			g_string_append(out, "-----\n");
			continue;
		}
		/* a line starting with "* " would be an org heading */
		if (line[0] == '*' && line[1] == ' ') {
			g_string_append(out, "- ");
			org_inline(out, line + 2, table);
		} else {
			org_inline(out, line, table);
		}
		g_string_append_c(out, '\n');
	}
	if (code)
		g_string_append(out, "#+end_src\n");
}

/**
 * lrs_lql_research_plain_answer:
 * @table: a research table
 *
 * Returns: (transfer full): the answer followed by its sources as plain
 *   text lines, for feed descriptions
 */
gchar *
lrs_lql_research_plain_answer(
	LqlTable  *table
){
	GString *out = g_string_new(row_string(lql_table_get_row(table, 0), "text"));
	guint i;

	g_string_append(out, "\n\nSources:\n");
	for (i = 1; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);

		if (g_strcmp0(row_string(row, "kind"), "source") == 0)
			g_string_append_printf(out, "[%" G_GINT64_FORMAT "] %s %s\n", row_int(row, "n"),
			                       row_string(row, "title") != NULL ? row_string(row, "title") : "",
			                       row_string(row, "url") != NULL ? row_string(row, "url") : "");
	}
	return g_string_free(out, FALSE);
}

/* The follow-up rows after the sources, in @format (text, markdown, org). */
static void
append_follow_ups(
	GString            *out,
	LqlTable           *table,
	LrsResearchFormat   format
){
	guint i;

	for (i = 1; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);
		const gchar *question = row_string(row, "title") != NULL ? row_string(row, "title") : "";
		const gchar *answer = row_string(row, "text") != NULL ? row_string(row, "text") : "";

		if (g_strcmp0(row_string(row, "kind"), "followup") != 0)
			continue;
		switch (format) {
		case LRS_RESEARCH_FORMAT_ORG: {
			g_autofree gchar *one_line = g_strdelimit(g_strdup(question), "\r\n", ' ');

			g_string_append_printf(out, "\n* Follow-up: %s\n", one_line);
			markdown_to_org(out, answer, table);
			break;
		}
		case LRS_RESEARCH_FORMAT_MARKDOWN:
			g_string_append_printf(out, "\n## Follow-up: %s\n\n", question);
			copy_citing(out, answer, table, cite_markdown);
			g_string_append_c(out, '\n');
			break;
		case LRS_RESEARCH_FORMAT_TEXT:
		default:
			g_string_append_printf(out, "\nFollow-up: %s\n\n%s\n", question, answer);
			break;
		}
	}
}

/**
 * lrs_lql_research_format:
 * @table: a research table (lrs_lql_table_is_research())
 * @format: the format to write
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the document, %NULL when @table is
 *   not a research answer
 */
gchar *
lrs_lql_research_format(
	LqlTable           *table,
	LrsResearchFormat   format,
	GError            **error
){
	LqlRecord *answer;
	const gchar *question;
	const gchar *text;
	const gchar *model;
	g_autoptr(GPtrArray) queries = NULL;
	GString *out;
	guint i;

	if (!lrs_lql_table_is_research(table)) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		                    "the result is not a research answer (its first row is not kind \"answer\")");
		return NULL;
	}
	answer = lql_table_get_row(table, 0);
	question = row_string(answer, "title") != NULL ? row_string(answer, "title") : "";
	text = row_string(answer, "text");
	model = row_string(answer, "model");
	queries = row_strings(answer, "queries");

	if (format == LRS_RESEARCH_FORMAT_JSON || format == LRS_RESEARCH_FORMAT_YAML) {
		g_autoptr(JsonNode) node = lrs_lql_research_to_json(table);

		return format == LRS_RESEARCH_FORMAT_JSON ? lrs_json_to_string(node, TRUE) : lrs_json_to_yaml(node);
	}

	out = g_string_new(NULL);
	switch (format) {
	case LRS_RESEARCH_FORMAT_MARKDOWN:
		g_string_append_printf(out, "# %s\n\n", question);
		copy_citing(out, text, table, cite_markdown);
		g_string_append(out, "\n\n## Sources\n\n");
		for (i = 1; i < lql_table_get_n_rows(table); i++) {
			LqlRecord *row = lql_table_get_row(table, i);
			g_autofree gchar *title = org_link_text(row_string(row, "title"));

			if (g_strcmp0(row_string(row, "kind"), "source") == 0) {
				g_string_append_printf(out, "%" G_GINT64_FORMAT ". [%s](%s)%s", row_int(row, "n"), title,
				                       row_string(row, "url"), row_bool(row, "cited") ? "" : " (not cited)");
				if (row_string(row, "archive_url") != NULL)
					g_string_append_printf(out, " ([archived copy](%s))", row_string(row, "archive_url"));
				g_string_append_c(out, '\n');
			}
		}
		if (model != NULL)
			g_string_append_printf(out, "\n_Written by %s from the sources above; check them._\n", model);
		break;

	case LRS_RESEARCH_FORMAT_ORG: {
		g_autoptr(GDateTime) now = g_date_time_new_now_local();
		/* ISO 8601 with the offset as +hh:mm, as notes headers want */
		g_autofree gchar *stamp = g_date_time_format(now, "%Y-%m-%dT%H:%M:%S%:z");
		g_autofree gchar *one_line = g_strdelimit(g_strdup(question), "\r\n", ' ');
		g_autofree gchar *authors = model != NULL ? g_strdup_printf("libresearch (%s)", model)
		                                          : g_strdup("libresearch");

		g_string_append_printf(out,
			"#+title: %s\n"
			"#+description: a cited research answer from libresearch\n"
			"#+authors: %s\n"
			"#+categories: research\n"
			"#+created: %s\n"
			"#+updated: %s\n"
			"#+version: 1.0.0\n\n"
			"* Answer\n",
			one_line, authors, stamp, stamp);
		markdown_to_org(out, text, table);
		g_string_append(out, "\n* Sources\n");
		for (i = 1; i < lql_table_get_n_rows(table); i++) {
			LqlRecord *row = lql_table_get_row(table, i);
			g_autofree gchar *title = org_link_text(row_string(row, "title"));

			if (g_strcmp0(row_string(row, "kind"), "source") == 0) {
				g_string_append_printf(out, "%" G_GINT64_FORMAT ". [[%s][%s]]%s", row_int(row, "n"),
				                       row_string(row, "url"), title,
				                       row_bool(row, "cited") ? "" : " (not cited)");
				if (row_string(row, "archive_url") != NULL)
					g_string_append_printf(out, " ([[%s][archived copy]])", row_string(row, "archive_url"));
				g_string_append_c(out, '\n');
			}
		}
		if (queries->len > 1) {
			g_string_append(out, "\n* Searches\n");
			for (i = 0; i < queries->len; i++)
				g_string_append_printf(out, "- %s\n", (const gchar *)g_ptr_array_index(queries, i));
		}
		break;
	}

	case LRS_RESEARCH_FORMAT_TEXT:
	default:
		g_string_append_printf(out, "%s\n\n%s\n\nSources\n", question, text);
		for (i = 1; i < lql_table_get_n_rows(table); i++) {
			LqlRecord *row = lql_table_get_row(table, i);

			if (g_strcmp0(row_string(row, "kind"), "source") == 0) {
				g_string_append_printf(out, "[%" G_GINT64_FORMAT "] %s%s\n    %s\n", row_int(row, "n"),
				                       row_string(row, "title") != NULL ? row_string(row, "title") : "",
				                       row_bool(row, "cited") ? "" : " (not cited)", row_string(row, "url"));
				if (row_string(row, "archive_url") != NULL)
					g_string_append_printf(out, "    read from %s\n", row_string(row, "archive_url"));
			}
		}
		if (model != NULL)
			g_string_append_printf(out, "\nWritten by %s from these sources; check them.\n", model);
		break;
	}
	append_follow_ups(out, table, format);
	return g_string_free(out, FALSE);
}
