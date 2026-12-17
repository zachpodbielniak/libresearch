/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-render.c - page_content records as HTML, org and text */

#include "reader/lrs-reader-private.h"
#include "core/lrs-text.h"
#include "core/lrs-url.h"

#include <string.h>

/*
 * Every surface shows a page the same way because they all render the
 * record, never the site's HTML:
 *
 *   lrs_reader_render_html()  the reader view: one <article class="reader">
 *                             fragment, every string escaped, images only
 *                             through the caller's URL function (the web
 *                             UI's /proxy), links only to http(s) URLs,
 *                             which the caller may rewrite (to /read);
 *                             styled by data/web/main.css (.reader-*).
 *   lrs_reader_render_org()   an org document for notes: #+title and
 *                             friends, headings, lists, src blocks, tables.
 *   lrs_reader_render_text()  plain text (the personal index, terminals).
 *
 * The layout follows the kind: a recipe shows its facts (yield, times,
 * rating) above Ingredients and Instructions; a Q&A page shows the
 * question, then each answer with its score (the accepted one marked); a
 * thread or an issue shows the post, then the comments indented by depth;
 * a paper links its PDF.
 */

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

static const gchar *
str(
	JsonObject   *o,
	const gchar  *name
){
	return lrs_reader_json_string(o, name);
}

static JsonObject *
obj(
	JsonObject   *o,
	const gchar  *name
){
	if (o == NULL || !json_object_has_member(o, name) || !JSON_NODE_HOLDS_OBJECT(json_object_get_member(o, name)))
		return NULL;
	return json_object_get_object_member(o, name);
}

static JsonArray *
arr(
	JsonObject   *o,
	const gchar  *name
){
	if (o == NULL || !json_object_has_member(o, name) || !JSON_NODE_HOLDS_ARRAY(json_object_get_member(o, name)))
		return NULL;
	return json_object_get_array_member(o, name);
}

/* A scalar member as text ("12", "yes", "text"); NULL for null/missing. */
static gchar *
value_text(
	JsonNode  *node
){
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return NULL;
	switch (json_node_get_value_type(node)) {
	case G_TYPE_STRING:
		return g_strdup(json_node_get_string(node));
	case G_TYPE_INT64:
		return g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
	case G_TYPE_DOUBLE:
		return g_strdup_printf("%g", json_node_get_double(node));
	case G_TYPE_BOOLEAN:
		return g_strdup(json_node_get_boolean(node) ? "yes" : "no");
	default:
		return NULL;
	}
}

/* "has_accepted_answer" -> "Has accepted answer" */
static gchar *
label_text(
	const gchar  *name
){
	gchar *label = g_strdup(name);

	g_strdelimit(label, "_", ' ');
	if (label[0] != '\0')
		label[0] = g_ascii_toupper(label[0]);
	return label;
}

/* The date part of an ISO 8601 timestamp, for bylines. */
static gchar *
short_date(
	const gchar  *iso
){
	if (iso == NULL)
		return NULL;
	if (strlen(iso) >= 10 && iso[4] == '-' && iso[7] == '-')
		return g_strndup(iso, 10);
	return g_strdup(iso);
}

static void
append_escaped(
	GString      *out,
	const gchar  *text
){
	g_autofree gchar *escaped = lrs_text_escape_html(text != NULL ? text : "");

	g_string_append(out, escaped);
}

/* ------------------------------------------------------------------------ */
/* HTML                                                                     */
/* ------------------------------------------------------------------------ */

typedef struct
{
	GString           *out;
	LrsReaderUrlFunc   image_url;
	LrsReaderUrlFunc   link_url;
	gpointer           user_data;
} Html;

/* The links of a block or section, taken in order as its text is written. */
typedef struct
{
	JsonArray  *links;   /* nullable */
	guint       next;
} Links;

static gint64
int_of(
	JsonObject   *o,
	const gchar  *name
){
	JsonNode *node = json_object_get_member(o, name);

	return node != NULL && JSON_NODE_HOLDS_VALUE(node) ? json_node_get_int(node) : -1;
}

/* Opens <a> to @url: where the caller's function sends it, else the
 * original page, marked as leaving the reader. */
static void
html_open_link(
	Html         *h,
	const gchar  *url
){
	g_autofree gchar *inside = h->link_url != NULL ? h->link_url(url, h->user_data) : NULL;

	if (inside != NULL)
		g_string_append(h->out, "<a href=\"");
	else
		g_string_append_printf(h->out, "<a%s rel=\"noopener noreferrer nofollow\" href=\"",
		                       h->link_url != NULL ? " class=\"reader-out\"" : "");
	append_escaped(h->out, inside != NULL ? inside : url);
	g_string_append(h->out, "\">");
}

/*
 * Writes @text with the links that belong to it: those from @links->next on
 * whose @a (and @b) members are @ai (and @bi). A range that is out of
 * order or outside the text, as in a record a query made up, is left out.
 */
static void
html_text(
	Html         *h,
	const gchar  *text,
	Links        *links,
	const gchar  *a,
	guint         ai,
	const gchar  *b,
	guint         bi
){
	const gchar *at = text;
	gint64 position = 0;
	gint64 length;

	if (text == NULL)
		return;
	length = links->links != NULL ? g_utf8_strlen(text, -1) : 0;
	for (; links->links != NULL && links->next < json_array_get_length(links->links); links->next++) {
		JsonNode *node = json_array_get_element(links->links, links->next);
		JsonObject *link = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		g_autofree gchar *before = NULL;
		g_autofree gchar *inside = NULL;
		const gchar *from;
		const gchar *to;
		gint64 start;
		gint64 end;

		if (link == NULL)
			continue;
		if ((a != NULL && int_of(link, a) != (gint64)ai) || (b != NULL && int_of(link, b) != (gint64)bi))
			break;   /* the next item's */
		start = int_of(link, "start");
		end = int_of(link, "end");
		if (start < position || end <= start || end > length || str(link, "url") == NULL ||
		    !lrs_url_is_http(str(link, "url")))
			continue;
		from = g_utf8_offset_to_pointer(at, (glong)(start - position));
		to = g_utf8_offset_to_pointer(from, (glong)(end - start));
		before = g_strndup(at, (gsize)(from - at));
		inside = g_strndup(from, (gsize)(to - from));
		append_escaped(h->out, before);
		html_open_link(h, str(link, "url"));
		append_escaped(h->out, inside);
		g_string_append(h->out, "</a>");
		at = to;
		position = end;
	}
	append_escaped(h->out, at);
}

static void
html_blocks(
	Html       *h,
	JsonArray  *blocks
){
	guint i;
	guint j;

	for (i = 0; blocks != NULL && i < json_array_get_length(blocks); i++) {
		JsonObject *b = json_array_get_object_element(blocks, i);
		const gchar *type = str(b, "type");
		Links links = { NULL, 0 };

		if (type == NULL)
			continue;
		links.links = arr(b, "links");
		if (strcmp(type, "paragraph") == 0) {
			g_string_append(h->out, "<p>");
			html_text(h, str(b, "text"), &links, NULL, 0, NULL, 0);
			g_string_append(h->out, "</p>\n");
		} else if (strcmp(type, "heading") == 0) {
			gint64 level = CLAMP(json_object_get_int_member_with_default(b, "level", 4), 3, 6);

			g_string_append_printf(h->out, "<h%d>", (gint)level);
			html_text(h, str(b, "text"), &links, NULL, 0, NULL, 0);
			g_string_append_printf(h->out, "</h%d>\n", (gint)level);
		} else if (strcmp(type, "list") == 0) {
			gboolean ordered = json_object_get_boolean_member_with_default(b, "ordered", FALSE);
			JsonArray *items = arr(b, "items");

			g_string_append(h->out, ordered ? "<ol>" : "<ul>");
			for (j = 0; items != NULL && j < json_array_get_length(items); j++) {
				g_string_append(h->out, "<li>");
				html_text(h, json_array_get_string_element(items, j), &links, "item", j, NULL, 0);
				g_string_append(h->out, "</li>");
			}
			g_string_append(h->out, ordered ? "</ol>\n" : "</ul>\n");
		} else if (strcmp(type, "code") == 0) {
			g_string_append(h->out, "<figure class=\"reader-code\">");
			if (str(b, "lang") != NULL) {
				g_string_append(h->out, "<figcaption>");
				append_escaped(h->out, str(b, "lang"));
				g_string_append(h->out, "</figcaption>");
			}
			g_string_append(h->out, "<pre><code>");
			html_text(h, str(b, "text"), &links, NULL, 0, NULL, 0);
			g_string_append(h->out, "</code></pre></figure>\n");
		} else if (strcmp(type, "quote") == 0) {
			g_string_append(h->out, "<blockquote><p>");
			html_text(h, str(b, "text"), &links, NULL, 0, NULL, 0);
			g_string_append(h->out, "</p></blockquote>\n");
		} else if (strcmp(type, "table") == 0) {
			JsonArray *rows = arr(b, "rows");
			gboolean header = json_object_get_boolean_member_with_default(b, "header", FALSE);

			g_string_append(h->out, "<div class=\"reader-table\"><table>");
			for (j = 0; rows != NULL && j < json_array_get_length(rows); j++) {
				JsonArray *cells = json_array_get_array_element(rows, j);
				const gchar *tag = header && j == 0 ? "th" : "td";
				guint k;

				g_string_append(h->out, "<tr>");
				for (k = 0; cells != NULL && k < json_array_get_length(cells); k++) {
					g_string_append_printf(h->out, "<%s>", tag);
					html_text(h, json_array_get_string_element(cells, k), &links, "row", j, "cell", k);
					g_string_append_printf(h->out, "</%s>", tag);
				}
				g_string_append(h->out, "</tr>");
			}
			g_string_append(h->out, "</table></div>\n");
		} else if (strcmp(type, "image") == 0) {
			const gchar *src = str(b, "src");
			g_autofree gchar *shown = src != NULL && lrs_url_is_http(src) && h->image_url != NULL
				? h->image_url(src, h->user_data) : NULL;

			if (shown == NULL)
				continue;
			g_string_append(h->out, "<figure class=\"reader-image\"><img loading=\"lazy\" src=\"");
			append_escaped(h->out, shown);
			g_string_append(h->out, "\" alt=\"");
			append_escaped(h->out, str(b, "alt"));
			g_string_append(h->out, "\">");
			if (str(b, "alt") != NULL) {
				g_string_append(h->out, "<figcaption>");
				append_escaped(h->out, str(b, "alt"));
				g_string_append(h->out, "</figcaption>");
			}
			g_string_append(h->out, "</figure>\n");
		}
	}
}

/* "by AUTHOR · DATE · score N" */
static void
html_byline(
	Html         *h,
	const gchar  *klass,
	JsonObject   *o,
	gboolean      with_score
){
	g_autofree gchar *date = short_date(str(o, "published"));
	gboolean any = FALSE;

	g_string_append_printf(h->out, "<p class=\"%s\">", klass);
	if (with_score && json_object_has_member(o, "score") && !json_object_get_null_member(o, "score")) {
		g_string_append_printf(h->out, "<span class=\"reader-score\">%" G_GINT64_FORMAT "</span>",
		                       json_object_get_int_member(o, "score"));
		any = TRUE;
	}
	if (str(o, "author") != NULL) {
		g_string_append_printf(h->out, "%s<span class=\"reader-author\">", any ? " · " : "");
		append_escaped(h->out, str(o, "author"));
		g_string_append(h->out, "</span>");
		any = TRUE;
	}
	if (date != NULL) {
		g_string_append_printf(h->out, "%s<time datetime=\"", any ? " · " : "");
		append_escaped(h->out, str(o, "published"));
		g_string_append(h->out, "\">");
		append_escaped(h->out, date);
		g_string_append(h->out, "</time>");
	}
	g_string_append(h->out, "</p>\n");
}

static void
html_link(
	Html         *h,
	const gchar  *url,
	const gchar  *text
){
	if (url == NULL || !lrs_url_is_http(url))
		return;
	g_string_append(h->out, "<a rel=\"noopener noreferrer nofollow\" href=\"");
	append_escaped(h->out, url);
	g_string_append(h->out, "\">");
	append_escaped(h->out, text);
	g_string_append(h->out, "</a>");
}

static void
html_sections(
	Html        *h,
	JsonArray   *sections
){
	guint i;

	for (i = 0; sections != NULL && i < json_array_get_length(sections); i++) {
		JsonObject *s = json_array_get_object_element(sections, i);
		gint64 level = json_object_get_int_member_with_default(s, "level", 0);
		const gchar *heading = str(s, "heading");

		g_string_append(h->out, "<section class=\"reader-section\">\n");
		if (heading != NULL) {
			gint tag = level >= 3 ? 3 : 2;
			Links links = { NULL, 0 };

			links.links = arr(s, "links");
			g_string_append_printf(h->out, "<h%d>", tag);
			html_text(h, heading, &links, NULL, 0, NULL, 0);
			g_string_append_printf(h->out, "</h%d>\n", tag);
		}
		html_blocks(h, arr(s, "blocks"));
		g_string_append(h->out, "</section>\n");
	}
}

/**
 * lrs_reader_render_html:
 * @page: a page_content record
 * @image_url: (nullable) (scope call): rewrites image URLs; %NULL leaves
 *   images out
 * @user_data: data for @image_url
 *
 * lrs_reader_render_html_full() with every link leading to the original
 * page.
 *
 * Returns: (transfer full): an <article class="reader"> HTML fragment
 */
gchar *
lrs_reader_render_html(
	JsonNode          *page,
	LrsReaderUrlFunc   image_url,
	gpointer           user_data
){
	return lrs_reader_render_html_full(page, image_url, NULL, user_data);
}

/**
 * lrs_reader_render_html_full:
 * @page: a page_content record
 * @image_url: (nullable) (scope call) (closure user_data): rewrites image
 *   URLs; %NULL leaves images out
 * @link_url: (nullable) (scope call) (closure user_data): rewrites the
 *   links in the text, for example to the reader view of the page they
 *   lead to; a link it returns %NULL for leads to the original page and
 *   has the class "reader-out"
 * @user_data: data for both functions
 *
 * Returns: (transfer full): an <article class="reader"> HTML fragment
 */
gchar *
lrs_reader_render_html_full(
	JsonNode          *page,
	LrsReaderUrlFunc   image_url,
	LrsReaderUrlFunc   link_url,
	gpointer           user_data
){
	Html h;
	JsonObject *p;
	JsonObject *facts;
	const gchar *kind;
	guint i;

	g_return_val_if_fail(page != NULL && JSON_NODE_HOLDS_OBJECT(page), g_strdup(""));
	p = json_node_get_object(page);
	kind = str(p, "kind") != NULL ? str(p, "kind") : "article";
	h.out = g_string_new(NULL);
	h.image_url = image_url;
	h.link_url = link_url;
	h.user_data = user_data;

	/* header: site, title, byline */
	g_string_append(h.out, "<article class=\"reader reader-kind-");
	append_escaped(h.out, kind);
	g_string_append(h.out, "\">\n<header class=\"reader-head\">\n<p class=\"reader-site\">");
	append_escaped(h.out, str(p, "site"));
	g_string_append(h.out, "</p>\n<h1 class=\"reader-title\">");
	append_escaped(h.out, str(p, "title") != NULL ? str(p, "title") : str(p, "url"));
	g_string_append(h.out, "</h1>\n");
	html_byline(&h, "reader-byline", p, FALSE);
	g_string_append(h.out, "</header>\n");

	/* the lead image and summary (where the body does not repeat it) */
	if (str(p, "image") != NULL && image_url != NULL && lrs_url_is_http(str(p, "image"))) {
		g_autofree gchar *shown = image_url(str(p, "image"), user_data);

		if (shown != NULL) {
			g_string_append(h.out, "<figure class=\"reader-hero\"><img src=\"");
			append_escaped(h.out, shown);
			g_string_append(h.out, "\" alt=\"\"></figure>\n");
		}
	}
	if (str(p, "summary") != NULL && (strcmp(kind, "recipe") == 0 || strcmp(kind, "readme") == 0)) {
		g_string_append(h.out, "<p class=\"reader-summary\">");
		append_escaped(h.out, str(p, "summary"));
		g_string_append(h.out, "</p>\n");
	}

	/* facts */
	facts = obj(p, "facts");
	if (facts != NULL && json_object_get_size(facts) > 0) {
		JsonObjectIter iter;
		const gchar *name;
		JsonNode *value;

		g_string_append(h.out, "<dl class=\"reader-facts\">\n");
		json_object_iter_init_ordered(&iter, facts);
		while (json_object_iter_next_ordered(&iter, &name, &value)) {
			g_autofree gchar *text = value_text(value);
			g_autofree gchar *label = label_text(name);

			if (text == NULL)
				continue;
			g_string_append(h.out, "<div><dt>");
			append_escaped(h.out, label);
			g_string_append(h.out, "</dt><dd>");
			append_escaped(h.out, text);
			g_string_append(h.out, "</dd></div>\n");
		}
		g_string_append(h.out, "</dl>\n");
	}
	if (obj(p, "paper") != NULL && str(obj(p, "paper"), "pdf") != NULL) {
		g_string_append(h.out, "<p class=\"reader-links\">");
		html_link(&h, str(obj(p, "paper"), "pdf"), "PDF");
		g_string_append(h.out, "</p>\n");
	}

	/* the body */
	if (strcmp(kind, "qa") == 0 && obj(p, "question") != NULL) {
		JsonArray *answers = arr(p, "answers");

		g_string_append(h.out, "<section class=\"reader-question\">\n");
		html_byline(&h, "reader-post-meta", obj(p, "question"), TRUE);
		html_sections(&h, arr(p, "sections"));
		g_string_append(h.out, "</section>\n");
		if (answers != NULL && json_array_get_length(answers) > 0) {
			g_string_append_printf(h.out, "<section class=\"reader-answers\">\n<h2>%u answer%s</h2>\n",
			                       json_array_get_length(answers), json_array_get_length(answers) == 1 ? "" : "s");
			for (i = 0; i < json_array_get_length(answers); i++) {
				JsonObject *a = json_array_get_object_element(answers, i);
				gboolean accepted = json_object_get_boolean_member_with_default(a, "accepted", FALSE);

				g_string_append_printf(h.out, "<article class=\"reader-answer%s\">\n",
				                       accepted ? " reader-accepted" : "");
				if (accepted)
					g_string_append(h.out, "<p class=\"reader-badge\">Accepted answer</p>\n");
				html_byline(&h, "reader-post-meta", a, TRUE);
				html_blocks(&h, arr(a, "blocks"));
				g_string_append(h.out, "</article>\n");
			}
			g_string_append(h.out, "</section>\n");
		}
	} else if (obj(p, "thread") != NULL) {
		JsonObject *thread = obj(p, "thread");
		JsonArray *comments = arr(thread, "comments");

		g_string_append(h.out, "<section class=\"reader-post\">\n");
		html_byline(&h, "reader-post-meta", obj(thread, "post"), TRUE);
		html_sections(&h, arr(p, "sections"));
		g_string_append(h.out, "</section>\n");
		if (comments != NULL && json_array_get_length(comments) > 0) {
			g_string_append_printf(h.out, "<section class=\"reader-comments\">\n<h2>%u comment%s</h2>\n",
			                       json_array_get_length(comments), json_array_get_length(comments) == 1 ? "" : "s");
			for (i = 0; i < json_array_get_length(comments); i++) {
				JsonObject *c = json_array_get_object_element(comments, i);
				gint64 depth = CLAMP(json_object_get_int_member_with_default(c, "depth", 0), 0, 9);

				g_string_append_printf(h.out, "<article class=\"reader-comment reader-depth-%d\">\n", (gint)depth);
				html_byline(&h, "reader-post-meta", c, TRUE);
				html_blocks(&h, arr(c, "blocks"));
				g_string_append(h.out, "</article>\n");
			}
			g_string_append(h.out, "</section>\n");
		}
	} else {
		html_sections(&h, arr(p, "sections"));
	}

	/* footer: licence, attribution, the original */
	g_string_append(h.out, "<footer class=\"reader-foot\"><p>");
	if (json_object_get_boolean_member_with_default(p, "truncated", FALSE))
		g_string_append(h.out, "This page was shortened (reader.max_blocks). ");
	if (str(p, "attribution") != NULL) {
		g_string_append(h.out, "By ");
		append_escaped(h.out, str(p, "attribution"));
		g_string_append(h.out, ". ");
	}
	if (str(p, "license") != NULL) {
		g_string_append(h.out, "Licence: ");
		append_escaped(h.out, str(p, "license"));
		g_string_append(h.out, ". ");
	}
	html_link(&h, str(p, "url"), "Read the original");
	g_string_append(h.out, "</p></footer>\n</article>\n");
	return g_string_free(h.out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* Org                                                                      */
/* ------------------------------------------------------------------------ */

/* A line of text that org must not read as markup: a leading "*" (a
 * heading) or "#+" (a keyword) gets a zero-width space before it. */
static void
org_line(
	GString      *out,
	const gchar  *text
){
	if (text == NULL)
		return;
	if (text[0] == '*' || (text[0] == '#' && text[1] == '+') || text[0] == '|')
		g_string_append(out, "\xe2\x80\x8b");  /* U+200B ZERO WIDTH SPACE */
	g_string_append(out, text);
}

static void
org_blocks(
	GString    *out,
	JsonArray  *blocks,
	guint       depth
){
	guint i;
	guint j;

	for (i = 0; blocks != NULL && i < json_array_get_length(blocks); i++) {
		JsonObject *b = json_array_get_object_element(blocks, i);
		const gchar *type = str(b, "type");

		if (type == NULL)
			continue;
		if (strcmp(type, "paragraph") == 0) {
			org_line(out, str(b, "text"));
			g_string_append(out, "\n\n");
		} else if (strcmp(type, "heading") == 0) {
			gint64 level = json_object_get_int_member_with_default(b, "level", 4);
			guint stars = depth + (guint)MAX(level - 2, 1);

			for (j = 0; j < stars; j++)
				g_string_append_c(out, '*');
			g_string_append_printf(out, " %s\n", str(b, "text"));
		} else if (strcmp(type, "list") == 0) {
			gboolean ordered = json_object_get_boolean_member_with_default(b, "ordered", FALSE);
			JsonArray *items = arr(b, "items");

			for (j = 0; items != NULL && j < json_array_get_length(items); j++) {
				if (ordered)
					g_string_append_printf(out, "%u. ", j + 1);
				else
					g_string_append(out, "- ");
				g_string_append(out, json_array_get_string_element(items, j));
				g_string_append_c(out, '\n');
			}
			g_string_append_c(out, '\n');
		} else if (strcmp(type, "code") == 0) {
			g_auto(GStrv) lines = g_strsplit(str(b, "text") != NULL ? str(b, "text") : "", "\n", -1);

			g_string_append_printf(out, "#+begin_src %s\n", str(b, "lang") != NULL ? str(b, "lang") : "text");
			for (j = 0; lines[j] != NULL; j++) {
				/* org-escape-code-in-string: a leading "*" or "#+" gets a comma */
				const gchar *l = lines[j];

				while (*l == ' ' || *l == '\t')
					l++;
				if (*l == '*' || (*l == '#' && l[1] == '+') || *l == ',')
					g_string_append_c(out, ',');
				g_string_append_printf(out, "%s\n", lines[j]);
			}
			g_string_append(out, "#+end_src\n\n");
		} else if (strcmp(type, "quote") == 0) {
			g_string_append(out, "#+begin_quote\n");
			org_line(out, str(b, "text"));
			g_string_append(out, "\n#+end_quote\n\n");
		} else if (strcmp(type, "table") == 0) {
			JsonArray *rows = arr(b, "rows");
			gboolean header = json_object_get_boolean_member_with_default(b, "header", FALSE);

			for (j = 0; rows != NULL && j < json_array_get_length(rows); j++) {
				JsonArray *cells = json_array_get_array_element(rows, j);
				guint k;

				g_string_append(out, "|");
				for (k = 0; cells != NULL && k < json_array_get_length(cells); k++) {
					g_autofree gchar *cell = g_strdup(json_array_get_string_element(cells, k));

					g_strdelimit(cell, "|", '/');
					g_string_append_printf(out, " %s |", cell);
				}
				g_string_append_c(out, '\n');
				if (header && j == 0)
					g_string_append(out, "|-\n");
			}
			g_string_append_c(out, '\n');
		} else if (strcmp(type, "image") == 0) {
			if (str(b, "alt") != NULL)
				g_string_append_printf(out, "[[%s][%s]]\n\n", str(b, "src"), str(b, "alt"));
			else
				g_string_append_printf(out, "[[%s]]\n\n", str(b, "src"));
		}
	}
}

static void
org_sections(
	GString    *out,
	JsonArray  *sections,
	guint       depth
){
	guint i;
	guint j;

	for (i = 0; sections != NULL && i < json_array_get_length(sections); i++) {
		JsonObject *s = json_array_get_object_element(sections, i);
		gint64 level = json_object_get_int_member_with_default(s, "level", 0);

		if (str(s, "heading") != NULL) {
			for (j = 0; j < depth + (level >= 3 ? 2u : 1u); j++)
				g_string_append_c(out, '*');
			g_string_append_printf(out, " %s\n", str(s, "heading"));
		}
		org_blocks(out, arr(s, "blocks"), depth + 1);
	}
}

/* "AUTHOR, DATE, score N" for a post heading */
static gchar *
org_post_title(
	JsonObject   *o,
	const gchar  *fallback
){
	GString *out = g_string_new(NULL);
	g_autofree gchar *date = short_date(str(o, "published"));

	g_string_append(out, str(o, "author") != NULL ? str(o, "author") : fallback);
	if (date != NULL)
		g_string_append_printf(out, ", %s", date);
	if (json_object_has_member(o, "score") && !json_object_get_null_member(o, "score"))
		g_string_append_printf(out, ", score %" G_GINT64_FORMAT, json_object_get_int_member(o, "score"));
	return g_string_free(out, FALSE);
}

/**
 * lrs_reader_render_org:
 * @page: a page_content record
 *
 * Returns: (transfer full): an org document, ready for a notes file
 */
gchar *
lrs_reader_render_org(
	JsonNode  *page
){
	GString *out;
	JsonObject *p;
	JsonObject *facts;
	const gchar *kind;
	guint i;
	guint j;

	g_return_val_if_fail(page != NULL && JSON_NODE_HOLDS_OBJECT(page), g_strdup(""));
	p = json_node_get_object(page);
	kind = str(p, "kind") != NULL ? str(p, "kind") : "article";
	out = g_string_new(NULL);
	g_string_append_printf(out, "#+title: %s\n", str(p, "title") != NULL ? str(p, "title") : str(p, "url"));
	if (str(p, "summary") != NULL) {
		g_autofree gchar *line = lrs_text_truncate(str(p, "summary"), 300);

		g_strdelimit(line, "\n", ' ');
		g_string_append_printf(out, "#+description: %s\n", line);
	}
	if (str(p, "author") != NULL)
		g_string_append_printf(out, "#+author: %s\n", str(p, "author"));
	if (str(p, "published") != NULL)
		g_string_append_printf(out, "#+date: %s\n", str(p, "published"));
	g_string_append_printf(out, "#+source: %s\n", str(p, "url"));
	if (str(p, "site") != NULL)
		g_string_append_printf(out, "#+site: %s\n", str(p, "site"));
	if (str(p, "license") != NULL)
		g_string_append_printf(out, "#+license: %s\n", str(p, "license"));
	g_string_append_printf(out, "#+kind: %s\n\n", kind);

	if (str(p, "summary") != NULL && (strcmp(kind, "recipe") == 0 || strcmp(kind, "readme") == 0)) {
		org_line(out, str(p, "summary"));
		g_string_append(out, "\n\n");
	}
	facts = obj(p, "facts");
	if (facts != NULL && json_object_get_size(facts) > 0) {
		JsonObjectIter iter;
		const gchar *name;
		JsonNode *value;

		json_object_iter_init_ordered(&iter, facts);
		while (json_object_iter_next_ordered(&iter, &name, &value)) {
			g_autofree gchar *text = value_text(value);
			g_autofree gchar *label = label_text(name);

			if (text != NULL)
				g_string_append_printf(out, "- %s :: %s\n", label, text);
		}
		g_string_append_c(out, '\n');
	}
	if (obj(p, "paper") != NULL && str(obj(p, "paper"), "pdf") != NULL)
		g_string_append_printf(out, "[[%s][PDF]]\n\n", str(obj(p, "paper"), "pdf"));

	if (strcmp(kind, "qa") == 0 && obj(p, "question") != NULL) {
		JsonArray *answers = arr(p, "answers");
		g_autofree gchar *title = org_post_title(obj(p, "question"), "Question");

		g_string_append_printf(out, "* Question (%s)\n", title);
		org_sections(out, arr(p, "sections"), 1);
		for (i = 0; answers != NULL && i < json_array_get_length(answers); i++) {
			JsonObject *a = json_array_get_object_element(answers, i);
			g_autofree gchar *who = org_post_title(a, "Answer");

			g_string_append_printf(out, "* %sAnswer (%s)\n",
			                       json_object_get_boolean_member_with_default(a, "accepted", FALSE) ? "Accepted " : "",
			                       who);
			org_blocks(out, arr(a, "blocks"), 1);
		}
	} else if (obj(p, "thread") != NULL) {
		JsonObject *thread = obj(p, "thread");
		JsonArray *comments = arr(thread, "comments");
		g_autofree gchar *title = org_post_title(obj(thread, "post"), "Post");

		g_string_append_printf(out, "* Post (%s)\n", title);
		org_sections(out, arr(p, "sections"), 1);
		if (comments != NULL && json_array_get_length(comments) > 0)
			g_string_append(out, "* Comments\n");
		for (i = 0; comments != NULL && i < json_array_get_length(comments); i++) {
			JsonObject *c = json_array_get_object_element(comments, i);
			g_autofree gchar *who = org_post_title(c, "Comment");
			gint64 depth = CLAMP(json_object_get_int_member_with_default(c, "depth", 0), 0, 9);

			for (j = 0; j < (guint)depth + 2; j++)
				g_string_append_c(out, '*');
			g_string_append_printf(out, " %s\n", who);
			org_blocks(out, arr(c, "blocks"), (guint)depth + 2);
		}
	} else {
		org_sections(out, arr(p, "sections"), 0);
	}
	if (str(p, "attribution") != NULL)
		g_string_append_printf(out, "-----\nBy %s. [[%s][Original]]\n", str(p, "attribution"), str(p, "url"));
	else
		g_string_append_printf(out, "-----\n[[%s][Original]]\n", str(p, "url"));
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* Text                                                                     */
/* ------------------------------------------------------------------------ */

static void
text_blocks(
	GString    *out,
	JsonArray  *blocks
){
	guint i;
	guint j;

	for (i = 0; blocks != NULL && i < json_array_get_length(blocks); i++) {
		JsonObject *b = json_array_get_object_element(blocks, i);
		const gchar *type = str(b, "type");

		if (type == NULL)
			continue;
		if (strcmp(type, "list") == 0) {
			JsonArray *items = arr(b, "items");
			gboolean ordered = json_object_get_boolean_member_with_default(b, "ordered", FALSE);

			for (j = 0; items != NULL && j < json_array_get_length(items); j++) {
				if (ordered)
					g_string_append_printf(out, "%u. %s\n", j + 1, json_array_get_string_element(items, j));
				else
					g_string_append_printf(out, "- %s\n", json_array_get_string_element(items, j));
			}
			g_string_append_c(out, '\n');
		} else if (strcmp(type, "code") == 0) {
			g_auto(GStrv) lines = g_strsplit(str(b, "text") != NULL ? str(b, "text") : "", "\n", -1);

			for (j = 0; lines[j] != NULL; j++)
				g_string_append_printf(out, "    %s\n", lines[j]);
			g_string_append_c(out, '\n');
		} else if (strcmp(type, "table") == 0) {
			JsonArray *rows = arr(b, "rows");

			for (j = 0; rows != NULL && j < json_array_get_length(rows); j++) {
				JsonArray *cells = json_array_get_array_element(rows, j);
				guint k;

				for (k = 0; cells != NULL && k < json_array_get_length(cells); k++)
					g_string_append_printf(out, "%s%s", k > 0 ? " | " : "", json_array_get_string_element(cells, k));
				g_string_append_c(out, '\n');
			}
			g_string_append_c(out, '\n');
		} else if (strcmp(type, "image") == 0) {
			continue;
		} else if (str(b, "text") != NULL) {
			g_string_append_printf(out, "%s%s\n\n", strcmp(type, "quote") == 0 ? "> " : "", str(b, "text"));
		}
	}
}

static void
text_sections(
	GString    *out,
	JsonArray  *sections
){
	guint i;

	for (i = 0; sections != NULL && i < json_array_get_length(sections); i++) {
		JsonObject *s = json_array_get_object_element(sections, i);

		if (str(s, "heading") != NULL)
			g_string_append_printf(out, "%s\n\n", str(s, "heading"));
		text_blocks(out, arr(s, "blocks"));
	}
}

/**
 * lrs_reader_render_text:
 * @page: a page_content record
 *
 * Returns: (transfer full): the page as plain text
 */
gchar *
lrs_reader_render_text(
	JsonNode  *page
){
	GString *out;
	JsonObject *p;
	JsonArray *answers;
	JsonObject *thread;
	guint i;

	g_return_val_if_fail(page != NULL && JSON_NODE_HOLDS_OBJECT(page), g_strdup(""));
	p = json_node_get_object(page);
	out = g_string_new(NULL);
	if (str(p, "title") != NULL)
		g_string_append_printf(out, "%s\n\n", str(p, "title"));
	if (str(p, "summary") != NULL && obj(p, "recipe") != NULL)
		g_string_append_printf(out, "%s\n\n", str(p, "summary"));
	text_sections(out, arr(p, "sections"));
	answers = arr(p, "answers");
	for (i = 0; answers != NULL && i < json_array_get_length(answers); i++) {
		JsonObject *a = json_array_get_object_element(answers, i);

		g_string_append_printf(out, "Answer%s by %s (score %" G_GINT64_FORMAT ")\n\n",
		                       json_object_get_boolean_member_with_default(a, "accepted", FALSE) ? " (accepted)" : "",
		                       str(a, "author") != NULL ? str(a, "author") : "someone",
		                       json_object_get_int_member_with_default(a, "score", 0));
		text_blocks(out, arr(a, "blocks"));
	}
	thread = obj(p, "thread");
	for (i = 0; thread != NULL && arr(thread, "comments") != NULL && i < json_array_get_length(arr(thread, "comments")); i++) {
		JsonObject *c = json_array_get_object_element(arr(thread, "comments"), i);

		g_string_append_printf(out, "Comment by %s\n\n", str(c, "author") != NULL ? str(c, "author") : "someone");
		text_blocks(out, arr(c, "blocks"));
	}
	while (out->len > 0 && out->str[out->len - 1] == '\n')
		g_string_truncate(out, out->len - 1);
	return g_string_free(out, FALSE);
}
