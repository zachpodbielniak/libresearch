/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lql-feed.c - LQL results as RSS 2.0: query feeds and saved-query feeds */

#define G_LOG_DOMAIN "libresearch"

#include "libresearch.h"
#include <string.h>

/*
 * Any LQL result can be a feed, not only rows that are still search
 * results. Each row becomes one <item>, read from its columns:
 *
 *   link         the url column, else the first link() value ("[text](url)")
 *   title        the title column, else that link()'s text, else the first
 *                other non-empty String column, else "Row N"
 *   description  the snippet column, else every non-NULL column as
 *                "name: value" lines (a link() value as its text);
 *                HTML-escaped with lines joined by <br>, since readers
 *                render a description as HTML
 *   guid         the link when there is one (isPermaLink="true"), else
 *                "urn:sha256:" and the hash of the row's non-NULL values,
 *                so an unchanged row keeps its guid from one poll to the
 *                next
 *   pubDate      the published column (a Timestamp), else the time the
 *                guid was first seen (saved-query feeds keep that history,
 *                see lrs-saved.c), else none
 *
 * Feed readers decide what is new by guid, so a monitored query shows the
 * rows that appeared since the last poll.
 *
 * A research answer (lrs_lql_table_is_research()) is one item, not one
 * per row: the question as its title, the answer and its numbered sources
 * as its description, and a guid that is the hash of the answer's text,
 * so a saved research query shows a new item whenever the answer changes.
 */

/* English day and month names for RFC 822 dates: strftime's %a and %b
 * follow the locale, and feed readers expect these. */
static const gchar * const rfc822_days[] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
static const gchar * const rfc822_months[] = {
	"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

/*
 * lrs_lql_rfc822_date:
 * @usec: microseconds since the Unix epoch, UTC
 *
 * Returns: (transfer full): e.g. "Tue, 03 Nov 2026 14:05:09 +0000"
 */
static gchar *
lrs_lql_rfc822_date(
	gint64  usec
){
	g_autoptr(GDateTime) dt = g_date_time_new_from_unix_utc(usec / G_USEC_PER_SEC);

	if (dt == NULL)
		return NULL;
	return g_strdup_printf("%s, %02d %s %04d %02d:%02d:%02d +0000",
	                       rfc822_days[g_date_time_get_day_of_week(dt) - 1],
	                       g_date_time_get_day_of_month(dt),
	                       rfc822_months[g_date_time_get_month(dt) - 1],
	                       g_date_time_get_year(dt),
	                       g_date_time_get_hour(dt),
	                       g_date_time_get_minute(dt),
	                       g_date_time_get_second(dt));
}

/* A String value's text, or NULL (NULL, empty and non-String values). */
static const gchar *
string_of(
	LqlValue  *value
){
	const gchar *text;

	if (value == NULL || lql_value_get_value_type(value) != LQL_VALUE_TYPE_STRING)
		return NULL;
	text = lql_value_get_string(value);
	return text != NULL && text[0] != '\0' ? text : NULL;
}

/* One value as feed text: Timestamps in ISO 8601, NULL empty. */
static gchar *
value_text(
	LqlValue  *value
){
	if (value == NULL || lql_value_is_null(value))
		return g_strdup("");
	if (lql_value_get_value_type(value) == LQL_VALUE_TYPE_TIMESTAMP)
		return lql_timestamp_format_iso8601(lql_value_get_timestamp(value));
	return lql_value_to_string(value);
}

/*
 * The first link() value of @row whose URL is http(s): its text and URL.
 * Returns FALSE when the row has none.
 */
static gboolean
row_link_value(
	LqlTable    *table,
	LqlRecord   *row,
	gchar      **out_text,
	gchar      **out_url
){
	guint i;

	for (i = 0; i < lql_table_get_n_columns(table); i++) {
		const gchar *name = lql_column_get_name(lql_table_get_column(table, i));
		const gchar *raw = string_of(lql_record_get(row, name));
		g_autofree gchar *text = NULL;
		g_autofree gchar *url = NULL;

		if (raw == NULL || !lql_link_parse(raw, &text, &url) || !lrs_url_is_http(url))
			continue;
		*out_text = g_steal_pointer(&text);
		*out_url = g_steal_pointer(&url);
		return TRUE;
	}
	return FALSE;
}

/* The row's link: the url column when it is http(s), else a link() value. */
static gchar *
row_link(
	LqlTable   *table,
	LqlRecord  *row,
	gchar     **out_link_text
){
	const gchar *url = string_of(lql_record_get(row, "url"));
	g_autofree gchar *text = NULL;
	g_autofree gchar *link = NULL;

	*out_link_text = NULL;
	if (url != NULL && lrs_url_is_http(url))
		return g_strdup(url);
	if (row_link_value(table, row, &text, &link)) {
		*out_link_text = g_steal_pointer(&text);
		return g_steal_pointer(&link);
	}
	return NULL;
}

/* The row's non-NULL values as compact JSON, by column name: the input of
 * the hash guid. Sorting the names and leaving NULLs out keeps the guid of
 * a row the same when other rows (or a reordered fields stage) change the
 * table's columns. */
static gchar *
row_json(
	LqlTable   *table,
	LqlRecord  *row
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GPtrArray) names = g_ptr_array_new();
	guint i;

	for (i = 0; i < lql_table_get_n_columns(table); i++) {
		const gchar *name = lql_column_get_name(lql_table_get_column(table, i));
		LqlValue *value = lql_record_get(row, name);

		if (value != NULL && !lql_value_is_null(value))
			g_ptr_array_add(names, (gpointer)name);
	}
	g_ptr_array_sort_values(names, (GCompareFunc)strcmp);

	json_builder_begin_object(b);
	for (i = 0; i < names->len; i++) {
		const gchar *name = g_ptr_array_index(names, i);

		json_builder_set_member_name(b, name);
		json_builder_add_value(b, lrs_lql_value_to_json(lql_record_get(row, name)));
	}
	json_builder_end_object(b);
	root = json_builder_get_root(b);
	return lrs_json_to_string(root, FALSE);
}

/**
 * lrs_lql_row_guid:
 * @table: the table @row belongs to
 * @row: a row of @table
 *
 * The row's stable identity in a feed: its link (the url column, or the
 * first link() value) when it has one, otherwise "urn:sha256:" followed by
 * the SHA-256 of the row's non-NULL values (compact JSON, keys sorted). The
 * same row gives the same guid on every run, whatever columns the other
 * rows have, so feed readers and saved-query history recognise it.
 *
 * Returns: (transfer full): the guid
 */
gchar *
lrs_lql_row_guid(
	LqlTable   *table,
	LqlRecord  *row
){
	g_autofree gchar *link_text = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *digest = NULL;

	g_return_val_if_fail(table != NULL && row != NULL, NULL);
	/* a research answer is the same item while its text is the same: a
	 * changed answer is a new item (its timing and model do not count) */
	if (lrs_lql_table_is_research(table) && row == lql_table_get_row(table, 0)) {
		LqlValue *text = lql_record_get(row, "text");

		digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, lql_value_get_string(text), -1);
		return g_strconcat("urn:sha256:", digest, NULL);
	}
	link = row_link(table, row, &link_text);
	if (link != NULL)
		return g_steal_pointer(&link);
	json = row_json(table, row);
	digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, json, -1);
	return g_strconcat("urn:sha256:", digest, NULL);
}

/* The row's title (see the comment at the top of the file). */
static gchar *
row_title(
	LqlTable     *table,
	LqlRecord    *row,
	const gchar  *link_text,
	guint         index
){
	const gchar *title = string_of(lql_record_get(row, "title"));
	guint i;

	if (title != NULL) {
		g_autofree gchar *text = NULL;
		g_autofree gchar *url = NULL;

		/* a title made with link() reads as its text */
		if (lql_link_parse(title, &text, &url) && text[0] != '\0')
			return g_steal_pointer(&text);
		return g_strdup(title);
	}
	if (link_text != NULL && link_text[0] != '\0')
		return g_strdup(link_text);
	for (i = 0; i < lql_table_get_n_columns(table); i++) {
		const gchar *name = lql_column_get_name(lql_table_get_column(table, i));
		const gchar *text = string_of(lql_record_get(row, name));

		if (text != NULL && strcmp(name, "url") != 0)
			return g_strdup(text);
	}
	return g_strdup_printf("Row %u", index + 1);
}

/* The row's description: the snippet column, or every column as lines. */
static gchar *
row_description(
	LqlTable   *table,
	LqlRecord  *row
){
	const gchar *snippet = string_of(lql_record_get(row, "snippet"));
	GString *out;
	guint i;

	if (snippet != NULL)
		return g_strdup(snippet);
	/* NULL cells are left out: rows of one table can have different columns */
	out = g_string_new(NULL);
	for (i = 0; i < lql_table_get_n_columns(table); i++) {
		const gchar *name = lql_column_get_name(lql_table_get_column(table, i));
		LqlValue *value = lql_record_get(row, name);
		g_autofree gchar *text = NULL;

		if (value == NULL || lql_value_is_null(value))
			continue;
		text = value_text(value);
		/* a link() value reads as its text: the URL is the item's link */
		{
			g_autofree gchar *link_text = NULL;
			g_autofree gchar *link_url = NULL;

			if (lql_link_parse(text, &link_text, &link_url) && link_text[0] != '\0') {
				g_free(text);
				text = g_steal_pointer(&link_text);
			}
		}
		g_string_append_printf(out, "%s%s: %s", out->len > 0 ? "\n" : "", name, text);
	}
	return g_string_free(out, FALSE);
}

static void
xml_element(
	GString      *out,
	const gchar  *indent,
	const gchar  *element,
	const gchar  *value
){
	g_autofree gchar *escaped = g_markup_escape_text(value != NULL ? value : "", -1);

	g_string_append_printf(out, "%s<%s>%s</%s>\n", indent, element, escaped, element);
}

/*
 * An RSS <description> holds HTML, which feed readers decode and render.
 * Row text (snippets from search engines, values from queries) is plain
 * text, so it is HTML-escaped first, with line breaks kept as <br>, and
 * xml_element() then escapes that HTML for the XML document. Escaping
 * only once would hand a reader live markup from a third-party page.
 */
static void
html_element(
	GString      *out,
	const gchar  *indent,
	const gchar  *element,
	const gchar  *text
){
	g_autofree gchar *html = g_markup_escape_text(text != NULL ? text : "", -1);
	g_auto(GStrv) lines = g_strsplit(html, "\n", -1);
	g_autofree gchar *joined = g_strjoinv("<br>\n", lines);

	xml_element(out, indent, element, joined);
}

/**
 * lrs_lql_result_to_rss:
 * @self: a result
 * @title: the channel's title
 * @link: (nullable): the channel's link (the page the feed stands for)
 * @description: (nullable): the channel's description; %NULL uses @title
 * @first_seen: (nullable) (element-type utf8 gint64): guid -> pointer to
 *   the gint64 microseconds (UTC) the row was first seen; the pubDate of
 *   rows without a published Timestamp
 *
 * Renders @self as an RSS 2.0 channel with one item per row (the mapping
 * is described at the top of lrs-lql-feed.c). An explain result, or one
 * without a table, is an empty channel.
 *
 * Returns: (transfer full): the RSS document
 */
gchar *
lrs_lql_result_to_rss(
	const LrsLqlResult  *self,
	const gchar         *title,
	const gchar         *link,
	const gchar         *description,
	GHashTable          *first_seen
){
	GString *out;
	LqlTable *table;
	gboolean research;
	guint i;

	g_return_val_if_fail(self != NULL && title != NULL, NULL);

	/* the channel */
	out = g_string_new("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<rss version=\"2.0\">\n<channel>\n");
	xml_element(out, "  ", "title", title);
	xml_element(out, "  ", "link", link != NULL ? link : "");
	html_element(out, "  ", "description", description != NULL ? description : title);
	xml_element(out, "  ", "generator", "libresearch " LRS_VERSION_STRING);

	/* one item per row; a research answer is one item */
	table = self->table;
	research = table != NULL && lrs_lql_table_is_research(table);
	for (i = 0; table != NULL && self->explain == NULL && i < (research ? 1 : lql_table_get_n_rows(table)); i++) {
		LqlRecord *row = lql_table_get_row(table, i);
		LqlValue *published = lql_record_get(row, "published");
		g_autofree gchar *link_text = NULL;
		g_autofree gchar *item_link = row_link(table, row, &link_text);
		g_autofree gchar *item_title = row_title(table, row, link_text, i);
		g_autofree gchar *item_description = research ? lrs_lql_research_plain_answer(table) :
		                                                row_description(table, row);
		g_autofree gchar *guid = lrs_lql_row_guid(table, row);
		g_autofree gchar *guid_escaped = g_markup_escape_text(guid, -1);
		g_autofree gchar *date = NULL;
		gint64 *seen;

		if (published != NULL && lql_value_get_value_type(published) == LQL_VALUE_TYPE_TIMESTAMP)
			date = lrs_lql_rfc822_date(lql_value_get_timestamp(published));
		else if (first_seen != NULL && (seen = g_hash_table_lookup(first_seen, guid)) != NULL)
			date = lrs_lql_rfc822_date(*seen);

		g_string_append(out, "  <item>\n");
		xml_element(out, "    ", "title", item_title);
		if (item_link != NULL)
			xml_element(out, "    ", "link", item_link);
		g_string_append_printf(out, "    <guid isPermaLink=\"%s\">%s</guid>\n",
		                       item_link != NULL ? "true" : "false", guid_escaped);
		html_element(out, "    ", "description", item_description);
		if (date != NULL)
			xml_element(out, "    ", "pubDate", date);
		g_string_append(out, "  </item>\n");
	}
	g_string_append(out, "</channel>\n</rss>\n");
	return g_string_free(out, FALSE);
}
