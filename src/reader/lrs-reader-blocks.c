/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-blocks.c - page records and the HTML/Markdown block sanitizer */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "core/lrs-text.h"
#include "core/lrs-url.h"

#include <libxml/xpath.h>
#include <string.h>

/*
 * A page_content record never holds markup. Page text becomes a flat list
 * of blocks:
 *
 *   {"type": "paragraph", "text": "..."}
 *   {"type": "heading", "level": 2, "text": "..."}
 *   {"type": "list", "ordered": false, "items": ["...", ...]}
 *   {"type": "code", "lang": "c", "text": "..."}       (whitespace kept)
 *   {"type": "quote", "text": "..."}
 *   {"type": "table", "header": true, "rows": [["a", "b"], ...]}
 *   {"type": "image", "src": "https://...", "alt": "..."}
 *
 * Text stays plain; the links in it are listed beside it, in reading
 * order, as character ranges of the text ("item" names the list item,
 * "row" and "cell" the table cell; there is no "links" without links):
 *
 *   "links": [{"start": 28, "end": 32, "text": "suet", "url": "https://..."}]
 *
 * While text is gathered a link is carried inside it as
 * LINK_OPEN base64(URL) LINK_TEXT text LINK_CLOSE, so whitespace and
 * Markdown clean-up can run over it; take_links() turns the marks into
 * ranges when the block is made.
 *
 * The HTML walker keeps only these shapes: every attribute other than a
 * link's href, an image's src/alt and a code block's language is dropped,
 * scripts and page furniture are skipped, and URLs are resolved against the page and
 * kept only when they are http(s). Renderers escape every string, so a
 * hostile page cannot inject anything into the reader view.
 *
 * lrs_reader_page_set_body() then groups the blocks into sections at
 * headings of level 1 to 3, which is what queries and renderers walk:
 *
 *   "sections": [{"heading": null, "level": 0, "blocks": [...]},
 *                {"heading": "History", "level": 2, "blocks": [...]}]
 *
 * A section whose heading holds links carries them as its own "links".
 */

/* the marks of a link inside gathered text; page text never contains them
 * (append_text() drops them) */
#define LINK_OPEN  '\001'
#define LINK_TEXT  '\002'
#define LINK_CLOSE '\003'

/* longer link targets are dropped: they are trackers, not pages */
#define LINK_MAX_URL (2048)

/* elements that never carry page text */
static const gchar * const dropped_elements[] = {
	"script", "style", "noscript", "template", "svg", "iframe", "form", "nav",
	"header", "footer", "aside", "button", "select", "object", "embed", "canvas",
	"input", "textarea", "link", "meta", "head", "title", "math", "audio", "video",
	NULL
};

/* elements whose text flows inside the current paragraph */
static const gchar * const inline_elements[] = {
	"a", "span", "b", "strong", "em", "i", "code", "small", "sub", "sup", "abbr",
	"cite", "kbd", "mark", "q", "s", "del", "ins", "time", "u", "var", "bdi", "bdo",
	"label", "font", "tt", "samp", "dfn", "wbr", "data", "big", "strike", NULL
};

/* ------------------------------------------------------------------------ */
/* Small helpers                                                            */
/* ------------------------------------------------------------------------ */

static gboolean
name_is(
	xmlNodePtr   node,
	const gchar *name
){
	return node->name != NULL && g_ascii_strcasecmp((const gchar *)node->name, name) == 0;
}

static gboolean
name_in_list(
	xmlNodePtr           node,
	const gchar * const *list
){
	guint i;

	if (node->name == NULL)
		return FALSE;
	for (i = 0; list[i] != NULL; i++) {
		if (g_ascii_strcasecmp((const gchar *)node->name, list[i]) == 0)
			return TRUE;
	}
	return FALSE;
}

static gchar *
get_attr(
	xmlNodePtr   node,
	const gchar *name
){
	xmlChar *value = xmlGetProp(node, (const xmlChar *)name);
	gchar *copy;

	if (value == NULL)
		return NULL;
	copy = g_strdup((const gchar *)value);
	xmlFree(value);
	return copy;
}

/**
 * lrs_reader_node_has_class:
 * @node: an element
 * @klass: a class name
 *
 * Returns: %TRUE when @klass is one of the element's classes
 */
gboolean
lrs_reader_node_has_class(
	xmlNodePtr   node,
	const gchar *klass
){
	g_autofree gchar *classes = NULL;
	g_auto(GStrv) parts = NULL;
	guint i;

	if (node == NULL || node->type != XML_ELEMENT_NODE)
		return FALSE;
	classes = get_attr(node, "class");
	if (classes == NULL)
		return FALSE;
	parts = g_strsplit_set(classes, " \t\n", -1);
	for (i = 0; parts[i] != NULL; i++) {
		if (strcmp(parts[i], klass) == 0)
			return TRUE;
	}
	return FALSE;
}

/* Skipped: page furniture, hidden elements and the caller's classes. */
static gboolean
is_skipped(
	xmlNodePtr           node,
	const gchar * const *skip_classes
){
	g_autofree gchar *hidden = NULL;
	g_autofree gchar *role = NULL;
	g_autofree gchar *style = NULL;
	guint i;

	if (name_in_list(node, dropped_elements))
		return TRUE;
	hidden = get_attr(node, "aria-hidden");
	if (hidden != NULL && g_ascii_strcasecmp(hidden, "true") == 0)
		return TRUE;
	if (xmlHasProp(node, (const xmlChar *)"hidden") != NULL)
		return TRUE;
	role = get_attr(node, "role");
	if (role != NULL && (g_ascii_strcasecmp(role, "navigation") == 0 || g_ascii_strcasecmp(role, "note") == 0))
		return TRUE;
	style = get_attr(node, "style");
	if (style != NULL && strstr(style, "display:none") != NULL)
		return TRUE;
	for (i = 0; skip_classes != NULL && skip_classes[i] != NULL; i++) {
		if (lrs_reader_node_has_class(node, skip_classes[i]))
			return TRUE;
	}
	return FALSE;
}

/**
 * lrs_reader_clean_text:
 * @text: (nullable): text
 *
 * Collapses whitespace runs to single spaces and trims.
 *
 * Returns: (transfer full) (nullable): the text, %NULL when empty
 */
gchar *
lrs_reader_clean_text(
	const gchar *text
){
	gchar *clean;

	if (text == NULL)
		return NULL;
	clean = lrs_text_normalize_space(text);
	if (clean != NULL && clean[0] == '\0')
		g_clear_pointer(&clean, g_free);
	return clean;
}

/* ------------------------------------------------------------------------ */
/* Links in gathered text                                                   */
/* ------------------------------------------------------------------------ */

/* Appends page text without any character that marks a link. */
static void
append_text(
	GString      *out,
	const gchar  *text
){
	const gchar *p;

	for (p = text; p != NULL && *p != '\0'; p++) {
		if (*p != LINK_OPEN && *p != LINK_TEXT && *p != LINK_CLOSE)
			g_string_append_c(out, *p);
	}
}

/* Opens a link to @url; the caller appends its text, then LINK_CLOSE. */
static void
open_link(
	GString      *out,
	const gchar  *url
){
	g_autofree gchar *encoded = g_base64_encode((const guchar *)url, strlen(url));

	g_string_append_c(out, LINK_OPEN);
	g_string_append(out, encoded);
	g_string_append_c(out, LINK_TEXT);
}

/*
 * Where a link leads: @reference resolved against @base. NULL for what is
 * not a page to go to: another scheme, a place in the same page, and a
 * wiki's link to an article nobody wrote yet (redlink=1, an edit form).
 */
static gchar *
link_target(
	const gchar  *base,
	const gchar  *reference
){
	g_autofree gchar *trimmed = reference != NULL ? g_strstrip(g_strdup(reference)) : NULL;
	g_autofree gchar *url = NULL;
	gsize page;

	if (trimmed == NULL || trimmed[0] == '\0' || trimmed[0] == '#' || strstr(trimmed, "redlink=1") != NULL)
		return NULL;
	url = lrs_url_resolve(base, trimmed);
	if (url == NULL || !lrs_url_is_http(url) || strlen(url) > LINK_MAX_URL)
		return NULL;
	page = base != NULL ? strcspn(base, "#") : 0;
	if (page > 0 && strncmp(url, base, page) == 0 && url[page] == '#')
		return NULL;
	return g_steal_pointer(&url);
}

/* Ends the link in @link (an object without its "end") at @out's end. */
static void
finish_link(
	JsonArray   **links,
	JsonObject   *link,
	GString      *out,
	gsize         from
){
	json_object_set_int_member(link, "end", g_utf8_strlen(out->str, (gssize)out->len));
	json_object_set_string_member(link, "text", out->str + from);
	if (*links == NULL)
		*links = json_array_new();
	json_array_add_object_element(*links, json_object_ref(link));
}

/*
 * The clean text of @marked (whitespace collapsed as in
 * lrs_reader_clean_text()), its link marks taken out and added to @links as
 * ranges; @links is created with the first one. @where names up to two
 * members that say which part of the block the text is ("item", or "row"
 * and "cell"), with their values in @index. Unbalanced marks are dropped.
 * Returns NULL for no text. With @verbatim (code) whitespace is kept.
 */
static gchar *
take_links(
	const gchar          *marked,
	gboolean              verbatim,
	JsonArray           **links,
	const gchar * const  *where,
	const guint          *index
){
	g_autofree gchar *clean = verbatim ? g_utf8_make_valid(marked, -1) : lrs_reader_clean_text(marked);
	g_autoptr(GString) out = NULL;
	g_autoptr(JsonObject) link = NULL;   /* open, its text begun */
	g_autofree gchar *url = NULL;        /* open, no text yet */
	gboolean pending_space = FALSE;
	gsize from = 0;
	const gchar *p;
	guint i;

	if (clean == NULL || strpbrk(clean, "\001\002\003") == NULL)
		return g_steal_pointer(&clean);
	out = g_string_sized_new(strlen(clean));
	for (p = clean; *p != '\0'; p = g_utf8_next_char(p)) {
		if (*p == LINK_OPEN || *p == LINK_CLOSE) {
			if (link != NULL)
				finish_link(links, link, out, from);
			g_clear_pointer(&link, json_object_unref);
			g_clear_pointer(&url, g_free);
			if (*p == LINK_OPEN) {
				const gchar *end = strchr(p, LINK_TEXT);
				g_autofree gchar *encoded = end != NULL ? g_strndup(p + 1, (gsize)(end - p - 1)) : NULL;
				g_autofree guchar *bytes = NULL;
				gsize length = 0;

				if (encoded == NULL)
					continue;
				bytes = g_base64_decode(encoded, &length);
				url = g_strndup((const gchar *)bytes, length);
				if (!g_utf8_validate(url, -1, NULL) || !lrs_url_is_http(url))
					g_clear_pointer(&url, g_free);
				p = end;
			}
			continue;
		}
		if (*p == LINK_TEXT)
			continue;
		if (*p == ' ' && !verbatim) {
			pending_space = TRUE;
			continue;
		}
		if (pending_space && out->len > 0)
			g_string_append_c(out, ' ');
		pending_space = FALSE;
		if (url != NULL) {
			/* the link starts at its first visible character */
			link = json_object_new();
			for (i = 0; where != NULL && where[i] != NULL; i++)
				json_object_set_int_member(link, where[i], index[i]);
			from = out->len;
			json_object_set_int_member(link, "start", g_utf8_strlen(out->str, (gssize)out->len));
			json_object_set_int_member(link, "end", 0);
			json_object_set_null_member(link, "text");
			json_object_set_string_member(link, "url", url);
			g_clear_pointer(&url, g_free);
		}
		g_string_append_len(out, p, g_utf8_next_char(p) - p);
	}
	if (link != NULL)
		finish_link(links, link, out, from);
	return out->len > 0 ? g_string_free(g_steal_pointer(&out), FALSE) : NULL;
}

/* Gives @object its "links", when there are any. */
static void
set_links(
	JsonObject  *object,
	JsonArray   *links
){
	if (links != NULL)
		json_object_set_array_member(object, "links", links);
}

typedef struct
{
	JsonArray            *blocks;
	const gchar          *base_url;
	const gchar * const  *skip_classes;
	GString              *inline_text;   /* the paragraph being gathered */
	gchar                *link;          /* the link around the current node, or NULL */
} Walk;

/* Descendant text of @node, skipping what the walker skips, its links
 * marked. Without a walk: all of the text, and no links. */
static void
collect_text(
	const Walk   *w,
	xmlNodePtr    node,
	GString      *out
){
	const gchar * const *skip_classes = w != NULL ? w->skip_classes : NULL;
	xmlNodePtr child;

	for (child = node->children; child != NULL; child = child->next) {
		if (child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) {
			append_text(out, (const gchar *)child->content);
		} else if (child->type == XML_ELEMENT_NODE && !is_skipped(child, skip_classes)) {
			gboolean block = !name_in_list(child, inline_elements);
			g_autofree gchar *href = w != NULL && name_is(child, "a") ? get_attr(child, "href") : NULL;
			g_autofree gchar *url = href != NULL ? link_target(w->base_url, href) : NULL;
			gsize before = out->len;
			gsize opened;

			if (name_is(child, "br") || block)
				g_string_append_c(out, ' ');
			if (url != NULL)
				open_link(out, url);
			opened = out->len;
			collect_text(w, child, out);
			if (url != NULL && out->len == opened)
				g_string_truncate(out, before);   /* around an image only */
			else if (url != NULL)
				g_string_append_c(out, LINK_CLOSE);
			if (block)
				g_string_append_c(out, ' ');
		}
	}
}

/**
 * lrs_reader_node_text:
 * @node: an element
 *
 * Returns: (transfer full) (nullable): its text, whitespace collapsed;
 *   %NULL when it has none
 */
gchar *
lrs_reader_node_text(
	xmlNodePtr  node
){
	g_autoptr(GString) out = g_string_new(NULL);

	if (node == NULL)
		return NULL;
	collect_text(NULL, node, out);
	return lrs_reader_clean_text(out->str);
}

/* ------------------------------------------------------------------------ */
/* Block constructors                                                       */
/* ------------------------------------------------------------------------ */

static JsonObject *
block_new(
	JsonArray    *blocks,
	const gchar  *type
){
	JsonObject *block = json_object_new();

	json_object_set_string_member(block, "type", type);
	json_array_add_object_element(blocks, block);
	return block;
}

/* A block that is one run of text: a paragraph or a quote. */
static void
add_text_block(
	JsonArray    *blocks,
	const gchar  *type,
	const gchar  *text
){
	JsonArray *links = NULL;
	g_autofree gchar *clean = take_links(text, FALSE, &links, NULL, NULL);
	JsonObject *block;

	if (clean == NULL)
		return;
	block = block_new(blocks, type);
	json_object_set_string_member(block, "text", clean);
	set_links(block, links);
}

/**
 * lrs_reader_blocks_add_paragraph:
 * @blocks: the blocks
 * @text: (nullable): the text; whitespace is collapsed, empty text adds nothing
 */
void
lrs_reader_blocks_add_paragraph(
	JsonArray    *blocks,
	const gchar  *text
){
	add_text_block(blocks, "paragraph", text);
}

/**
 * lrs_reader_blocks_add_heading:
 * @blocks: the blocks
 * @level: 1 to 6
 * @text: (nullable): the heading
 */
void
lrs_reader_blocks_add_heading(
	JsonArray    *blocks,
	guint         level,
	const gchar  *text
){
	JsonArray *links = NULL;
	g_autofree gchar *clean = take_links(text, FALSE, &links, NULL, NULL);
	JsonObject *block;

	if (clean == NULL)
		return;
	block = block_new(blocks, "heading");
	json_object_set_int_member(block, "level", CLAMP(level, 1, 6));
	json_object_set_string_member(block, "text", clean);
	set_links(block, links);
}

/**
 * lrs_reader_blocks_add_code:
 * @blocks: the blocks
 * @lang: (nullable): the language, such as "c"
 * @text: (nullable): the code; whitespace is kept, trailing newlines dropped
 */
void
lrs_reader_blocks_add_code(
	JsonArray    *blocks,
	const gchar  *lang,
	const gchar  *text
){
	g_autofree gchar *code = NULL;
	g_autofree gchar *plain = NULL;
	JsonArray *links = NULL;
	JsonObject *block;
	gsize length;

	if (text == NULL)
		return;
	code = g_utf8_make_valid(text, -1);
	length = strlen(code);
	while (length > 0 && (code[length - 1] == '\n' || code[length - 1] == '\r'))
		code[--length] = '\0';
	while (code[0] == '\n')
		memmove(code, code + 1, strlen(code));
	plain = take_links(code, TRUE, &links, NULL, NULL);
	if (plain == NULL || plain[0] == '\0')
		return;
	block = block_new(blocks, "code");
	if (lang != NULL && lang[0] != '\0')
		json_object_set_string_member(block, "lang", lang);
	else
		json_object_set_null_member(block, "lang");
	json_object_set_string_member(block, "text", plain);
	set_links(block, links);
}

/**
 * lrs_reader_blocks_add_list:
 * @blocks: the blocks
 * @ordered: a numbered list
 * @items: (element-type utf8): the items; empty ones are dropped
 */
void
lrs_reader_blocks_add_list(
	JsonArray  *blocks,
	gboolean    ordered,
	GPtrArray  *items
){
	static const gchar * const where[] = { "item", NULL };
	JsonArray *array = json_array_new();
	JsonArray *links = NULL;
	JsonObject *block;
	guint i;

	for (i = 0; i < items->len; i++) {
		guint index = json_array_get_length(array);
		g_autofree gchar *clean = take_links(g_ptr_array_index(items, i), FALSE, &links, where, &index);

		if (clean != NULL)
			json_array_add_string_element(array, clean);
	}
	if (json_array_get_length(array) == 0) {
		json_array_unref(array);
		return;
	}
	block = block_new(blocks, "list");
	json_object_set_boolean_member(block, "ordered", ordered);
	json_object_set_array_member(block, "items", array);
	set_links(block, links);
}

/**
 * lrs_reader_blocks_add_image:
 * @blocks: the blocks
 * @src: (nullable): an absolute URL; anything but http(s) adds nothing
 * @alt: (nullable): its description
 */
void
lrs_reader_blocks_add_image(
	JsonArray    *blocks,
	const gchar  *src,
	const gchar  *alt
){
	JsonArray *links = NULL;
	g_autofree gchar *clean = take_links(alt, FALSE, &links, NULL, NULL);
	JsonObject *block;

	g_clear_pointer(&links, json_array_unref);   /* an image's description has none */
	if (src == NULL || !lrs_url_is_http(src))
		return;
	block = block_new(blocks, "image");
	json_object_set_string_member(block, "src", src);
	if (clean != NULL)
		json_object_set_string_member(block, "alt", clean);
	else
		json_object_set_null_member(block, "alt");
}

static void
add_quote(
	JsonArray    *blocks,
	const gchar  *text
){
	add_text_block(blocks, "quote", text);
}

/* ------------------------------------------------------------------------ */
/* HTML                                                                     */
/* ------------------------------------------------------------------------ */

static void walk_children(Walk *w, xmlNodePtr node);

static void
flush_paragraph(
	Walk  *w
){
	lrs_reader_blocks_add_paragraph(w->blocks, w->inline_text->str);
	g_string_truncate(w->inline_text, 0);
	/* a link around blocks goes on in the next paragraph */
	if (w->link != NULL)
		open_link(w->inline_text, w->link);
}

static gchar *
resolve(
	Walk         *w,
	const gchar  *reference
){
	if (reference == NULL || reference[0] == '\0' || g_str_has_prefix(reference, "data:"))
		return NULL;
	if (w->base_url == NULL)
		return lrs_url_is_http(reference) ? g_strdup(reference) : NULL;
	return lrs_url_resolve(w->base_url, reference);
}

/* An image: src, or the lazy-loading data-src most sites use. Only an
 * image that is kept (an http(s) URL) ends the paragraph around it. */
static void
add_img(
	Walk        *w,
	xmlNodePtr   node
){
	g_autofree gchar *src = get_attr(node, "data-src");
	g_autofree gchar *alt = get_attr(node, "alt");
	g_autofree gchar *url = NULL;

	if (src == NULL)
		src = get_attr(node, "src");
	url = resolve(w, src);
	if (url == NULL || !lrs_url_is_http(url))
		return;
	flush_paragraph(w);
	lrs_reader_blocks_add_image(w->blocks, url, alt);
}

/* The language of a <pre>: class="lang-c", "language-c", "sourceCode c",
 * on the pre, its <code> or a highlighting wrapper ("mw-highlight-lang-c"). */
static gchar *
code_language(
	xmlNodePtr  pre
){
	static const gchar * const prefixes[] = { "language-", "lang-", "mw-highlight-lang-", "highlight-source-", NULL };
	xmlNodePtr candidates[3];
	guint c;

	candidates[0] = pre;
	candidates[1] = pre->children != NULL && pre->children->type == XML_ELEMENT_NODE &&
	                name_is(pre->children, "code") ? pre->children : NULL;
	candidates[2] = pre->parent != NULL && pre->parent->type == XML_ELEMENT_NODE ? pre->parent : NULL;
	for (c = 0; c < G_N_ELEMENTS(candidates); c++) {
		g_autofree gchar *classes = NULL;
		g_auto(GStrv) parts = NULL;
		guint i;
		guint p;

		if (candidates[c] == NULL)
			continue;
		classes = get_attr(candidates[c], "class");
		if (classes == NULL)
			continue;
		parts = g_strsplit_set(classes, " \t", -1);
		for (i = 0; parts[i] != NULL; i++) {
			/* MDN: class="brush: js notranslate" */
			if (strcmp(parts[i], "brush:") == 0 && parts[i + 1] != NULL && parts[i + 1][0] != '\0')
				return g_ascii_strdown(parts[i + 1], -1);
			for (p = 0; prefixes[p] != NULL; p++) {
				if (g_str_has_prefix(parts[i], prefixes[p]) && parts[i][strlen(prefixes[p])] != '\0')
					return g_ascii_strdown(parts[i] + strlen(prefixes[p]), -1);
			}
		}
		if (c < 2 && g_strv_length(parts) == 2 && strcmp(parts[0], "sourceCode") == 0)
			return g_ascii_strdown(parts[1], -1);
	}
	return NULL;
}

/* The raw text of a <pre>, whitespace kept, its links marked (a manual
 * page's SEE ALSO is one). */
static void
pre_text(
	const Walk  *w,
	xmlNodePtr   node,
	GString     *out
){
	xmlNodePtr child;

	for (child = node->children; child != NULL; child = child->next) {
		if (child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) {
			append_text(out, (const gchar *)child->content);
		} else if (child->type == XML_ELEMENT_NODE) {
			g_autofree gchar *href = name_is(child, "a") ? get_attr(child, "href") : NULL;
			g_autofree gchar *url = href != NULL ? link_target(w->base_url, href) : NULL;

			if (url != NULL)
				open_link(out, url);
			if (name_is(child, "br"))
				g_string_append_c(out, '\n');
			else if (!name_in_list(child, dropped_elements))
				pre_text(w, child, out);
			if (url != NULL)
				g_string_append_c(out, LINK_CLOSE);
		}
	}
}

/* An <li>'s text: its own text, then a nested list's items after ": ",
 * joined by "; " ("Saturated: Palmitic 25%; Stearic 19%"). */
static void
item_text(
	const Walk   *w,
	xmlNodePtr    li,
	GString      *out
){
	const gchar * const *skip_classes = w->skip_classes;
	g_autoptr(GString) own = g_string_new(NULL);
	g_autoptr(GString) nested = g_string_new(NULL);
	xmlNodePtr child;

	for (child = li->children; child != NULL; child = child->next) {
		if (child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) {
			append_text(own, (const gchar *)child->content);
		} else if (child->type == XML_ELEMENT_NODE && !is_skipped(child, skip_classes)) {
			if (name_is(child, "ul") || name_is(child, "ol")) {
				xmlNodePtr sub;

				for (sub = child->children; sub != NULL; sub = sub->next) {
					g_autoptr(GString) sub_text = NULL;
					g_autofree gchar *clean = NULL;

					if (sub->type != XML_ELEMENT_NODE || !name_is(sub, "li") || is_skipped(sub, skip_classes))
						continue;
					sub_text = g_string_new(NULL);
					item_text(w, sub, sub_text);
					clean = lrs_reader_clean_text(sub_text->str);
					if (clean != NULL)
						g_string_append_printf(nested, "%s%s", nested->len > 0 ? "; " : "", clean);
				}
			} else {
				gboolean block = !name_in_list(child, inline_elements);
				g_autofree gchar *href = name_is(child, "a") ? get_attr(child, "href") : NULL;
				g_autofree gchar *url = href != NULL ? link_target(w->base_url, href) : NULL;

				if (block)
					g_string_append_c(own, ' ');
				if (url != NULL)
					open_link(own, url);
				collect_text(w, child, own);
				if (url != NULL)
					g_string_append_c(own, LINK_CLOSE);
				if (block)
					g_string_append_c(own, ' ');
			}
		}
	}
	{
		g_autofree gchar *clean = lrs_reader_clean_text(own->str);

		if (clean != NULL)
			g_string_append(out, clean);
		if (nested->len > 0)
			g_string_append_printf(out, "%s%s", clean == NULL ? "" : g_str_has_suffix(clean, ":") ? " " : ": ",
			                       nested->str);
	}
}

/* The items of a list: each <li>'s text, a nested list's items inline. */
static void
add_list(
	Walk        *w,
	xmlNodePtr   node
){
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_free);
	xmlNodePtr child;

	for (child = node->children; child != NULL; child = child->next) {
		g_autoptr(GString) text = NULL;

		if (child->type != XML_ELEMENT_NODE || is_skipped(child, w->skip_classes))
			continue;
		if (!name_is(child, "li"))
			continue;
		text = g_string_new(NULL);
		item_text(w, child, text);
		g_ptr_array_add(items, g_string_free(g_steal_pointer(&text), FALSE));
	}
	lrs_reader_blocks_add_list(w->blocks, name_is(node, "ol"), items);
}

/* The rows of a table (its own rows, not a nested table's), at most 200
 * rows of 20 cells. A one-cell layout table is walked as content. */
static void
gather_rows(
	Walk         *w,
	xmlNodePtr    node,
	JsonArray    *rows,
	JsonArray   **links,
	gboolean     *all_th_first
){
	static const gchar * const where[] = { "row", "cell", NULL };
	xmlNodePtr child;

	for (child = node->children; child != NULL; child = child->next) {
		if (child->type != XML_ELEMENT_NODE || is_skipped(child, w->skip_classes))
			continue;
		if (name_is(child, "thead") || name_is(child, "tbody") || name_is(child, "tfoot")) {
			gather_rows(w, child, rows, links, all_th_first);
		} else if (name_is(child, "tr") && json_array_get_length(rows) < 200) {
			JsonArray *cells = json_array_new();
			gboolean all_th = TRUE;
			xmlNodePtr cell;

			for (cell = child->children; cell != NULL; cell = cell->next) {
				g_autoptr(GString) text = NULL;
				g_autofree gchar *clean = NULL;
				guint index[2];

				if (cell->type != XML_ELEMENT_NODE || !(name_is(cell, "td") || name_is(cell, "th")) ||
				    is_skipped(cell, w->skip_classes) || json_array_get_length(cells) >= 20)
					continue;
				if (!name_is(cell, "th"))
					all_th = FALSE;
				text = g_string_new(NULL);
				collect_text(w, cell, text);
				index[0] = json_array_get_length(rows);
				index[1] = json_array_get_length(cells);
				clean = take_links(text->str, FALSE, links, where, index);
				json_array_add_string_element(cells, clean != NULL ? clean : "");
			}
			if (json_array_get_length(rows) == 0)
				*all_th_first = all_th && json_array_get_length(cells) > 0;
			if (json_array_get_length(cells) > 0)
				json_array_add_array_element(rows, cells);
			else
				json_array_unref(cells);
		}
	}
}

static void
add_table(
	Walk        *w,
	xmlNodePtr   node
){
	g_autoptr(JsonArray) rows = json_array_new();
	g_autoptr(JsonArray) links = NULL;
	gboolean header = FALSE;
	JsonObject *block;

	gather_rows(w, node, rows, &links, &header);
	if (json_array_get_length(rows) == 0)
		return;
	if (json_array_get_length(rows) == 1 &&
	    json_array_get_length(json_array_get_array_element(rows, 0)) == 1) {
		/* layout, not data */
		walk_children(w, node);
		flush_paragraph(w);
		return;
	}
	block = block_new(w->blocks, "table");
	json_object_set_boolean_member(block, "header", header);
	json_object_set_array_member(block, "rows", json_array_ref(rows));
	set_links(block, g_steal_pointer(&links));
}

/* The text of @node as one block's, inside the link around it, if any. */
static GString *
block_text(
	Walk        *w,
	xmlNodePtr   node
){
	GString *text = g_string_new(NULL);

	if (w->link != NULL)
		open_link(text, w->link);
	collect_text(w, node, text);
	return text;
}

/* <a>: its content, in a link when it leads to a page. */
static void
walk_link(
	Walk        *w,
	xmlNodePtr   node
){
	g_autofree gchar *href = get_attr(node, "href");
	gchar *outer = w->link;

	w->link = href != NULL ? link_target(w->base_url, href) : NULL;
	if (w->link != NULL)
		open_link(w->inline_text, w->link);
	walk_children(w, node);
	if (w->link != NULL)
		g_string_append_c(w->inline_text, LINK_CLOSE);
	g_free(w->link);
	w->link = outer;
}

static void
walk_element(
	Walk        *w,
	xmlNodePtr   node
){
	g_autoptr(GString) text = NULL;
	const gchar *name = (const gchar *)node->name;

	if (is_skipped(node, w->skip_classes))
		return;
	if (name_is(node, "br")) {
		g_string_append_c(w->inline_text, ' ');
		return;
	}
	if (name_is(node, "img")) {
		add_img(w, node);
		return;
	}
	if (name_is(node, "a")) {
		walk_link(w, node);
		return;
	}
	if (name_in_list(node, inline_elements)) {
		walk_children(w, node);
		return;
	}

	/* a block element ends the paragraph being gathered */
	flush_paragraph(w);
	if (name != NULL && (name[0] == 'h' || name[0] == 'H') && name[1] >= '1' && name[1] <= '6' && name[2] == '\0') {
		/* the heading's own text, without skipped parts ("[edit]" links) */
		text = block_text(w, node);
		lrs_reader_blocks_add_heading(w->blocks, (guint)(name[1] - '0'), text->str);
	} else if (name_is(node, "ul") || name_is(node, "ol")) {
		add_list(w, node);
	} else if (name_is(node, "pre")) {
		g_autofree gchar *lang = code_language(node);

		text = g_string_new(NULL);
		pre_text(w, node, text);
		lrs_reader_blocks_add_code(w->blocks, lang, text->str);
	} else if (name_is(node, "blockquote")) {
		text = block_text(w, node);
		add_quote(w->blocks, text->str);
	} else if (name_is(node, "table")) {
		add_table(w, node);
	} else if (name_is(node, "hr")) {
		/* nothing */
	} else {
		/* p, div, section, figure, dl, ...: their content, then a break */
		walk_children(w, node);
		flush_paragraph(w);
	}
}

static void
walk_children(
	Walk        *w,
	xmlNodePtr   node
){
	xmlNodePtr child;

	for (child = node->children; child != NULL; child = child->next) {
		if (child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) {
			append_text(w->inline_text, (const gchar *)child->content);
		} else if (child->type == XML_ELEMENT_NODE) {
			walk_element(w, child);
		}
	}
}

/**
 * lrs_reader_blocks_from_node:
 * @blocks: where the blocks go
 * @node: the element whose content is read
 * @base_url: (nullable): the page URL relative links resolve against
 * @skip_classes: (nullable) (array zero-terminated=1): classes of elements
 *   to leave out (edit links, navigation boxes, ...)
 *
 * Appends the blocks of @node's content (see the top of this file).
 */
void
lrs_reader_blocks_from_node(
	JsonArray            *blocks,
	xmlNodePtr            node,
	const gchar          *base_url,
	const gchar * const  *skip_classes
){
	Walk w;

	if (node == NULL)
		return;
	w.blocks = blocks;
	w.base_url = base_url;
	w.skip_classes = skip_classes;
	w.inline_text = g_string_new(NULL);
	w.link = NULL;
	walk_children(&w, node);
	flush_paragraph(&w);
	g_string_free(w.inline_text, TRUE);
}

/**
 * lrs_reader_parse_html:
 * @body: an HTML document or fragment
 * @url: (nullable): its URL
 * @content_type: (nullable): its media type, for the charset
 *
 * Returns: (transfer full) (nullable): the parsed document; free with
 *   xmlFreeDoc()
 */
xmlDocPtr
lrs_reader_parse_html(
	GBytes       *body,
	const gchar  *url,
	const gchar  *content_type
){
	g_autofree gchar *charset = NULL;
	const gchar *data;
	gsize length;

	data = g_bytes_get_data(body, &length);
	if (content_type != NULL) {
		const gchar *at = strstr(content_type, "charset=");

		if (at != NULL) {
			charset = g_strdup(at + strlen("charset="));
			g_strdelimit(charset, ";\" ", '\0');
		}
	}
	return htmlReadMemory(data, (int)MIN(length, (gsize)G_MAXINT), url, charset,
	                      HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING |
	                      HTML_PARSE_NONET);
}

/**
 * lrs_reader_blocks_from_html:
 * @blocks: where the blocks go
 * @html: an HTML fragment (an API's rendered body)
 * @length: its length, or -1 when NUL-terminated
 * @base_url: (nullable): the page URL relative links resolve against
 * @skip_classes: (nullable) (array zero-terminated=1): classes to leave out
 *
 * Parses @html and appends the blocks of its body.
 */
void
lrs_reader_blocks_from_html(
	JsonArray            *blocks,
	const gchar          *html,
	gssize                length,
	const gchar          *base_url,
	const gchar * const  *skip_classes
){
	g_autoptr(GBytes) body = NULL;
	xmlDocPtr doc;
	xmlNodePtr root;
	xmlNodePtr body_node = NULL;

	if (html == NULL)
		return;
	body = g_bytes_new(html, length < 0 ? strlen(html) : (gsize)length);
	doc = lrs_reader_parse_html(body, base_url, "text/html; charset=utf-8");
	if (doc == NULL)
		return;
	root = xmlDocGetRootElement(doc);
	for (body_node = root != NULL ? root->children : NULL; body_node != NULL; body_node = body_node->next) {
		if (body_node->type == XML_ELEMENT_NODE && name_is(body_node, "body"))
			break;
	}
	lrs_reader_blocks_from_node(blocks, body_node != NULL ? body_node : root, base_url, skip_classes);
	xmlFreeDoc(doc);
}

/* ------------------------------------------------------------------------ */
/* Markdown                                                                 */
/* ------------------------------------------------------------------------ */

/*
 * The links of the document being read; set by
 * lrs_reader_blocks_from_markdown() while it runs.
 */
typedef struct
{
	GHashTable   *labels;   /* "[label]: URL" definitions: lowercased label -> URL */
	const gchar  *base;     /* what relative links resolve against */
	const gchar  *root;     /* what links starting with "/" resolve against */
} MarkdownLinks;

static void
markdown_links_free(
	gpointer  data
){
	MarkdownLinks *links = data;

	g_hash_table_unref(links->labels);
	g_free(links);
}

static GPrivate markdown_links = G_PRIVATE_INIT(markdown_links_free);

/* Appends @text, as a link when @reference leads to a page. */
static void
markdown_link(
	GString      *out,
	const gchar  *text,
	const gchar  *reference
){
	MarkdownLinks *links = g_private_get(&markdown_links);
	g_autofree gchar *target = NULL;
	g_autofree gchar *url = NULL;
	const gchar *base = links != NULL ? links->base : NULL;
	const gchar *start = reference;

	/* <URL>, or URL "title" */
	while (*start == ' ' || *start == '<')
		start++;
	target = g_strndup(start, strcspn(start, " \t>"));
	if (links != NULL && links->root != NULL && target[0] == '/' && target[1] != '/')
		url = link_target(links->root, target + 1);
	else
		url = link_target(base, target);
	if (url != NULL)
		open_link(out, url);
	g_string_append(out, text);
	if (url != NULL)
		g_string_append_c(out, LINK_CLOSE);
}

/* [text](URL "title") */
static gboolean
replace_inline_link(
	const GMatchInfo  *match,
	GString           *out,
	gpointer           user_data
){
	g_autofree gchar *text = g_match_info_fetch(match, 1);
	g_autofree gchar *url = g_match_info_fetch(match, 2);

	(void)user_data;
	markdown_link(out, text, url);
	return FALSE;
}

/* [text][label], [label][] and, with user_data, the shortcut [label]: it
 * keeps its brackets unless the document defines the label. */
static gboolean
replace_reference(
	const GMatchInfo  *match,
	GString           *out,
	gpointer           user_data
){
	MarkdownLinks *links = g_private_get(&markdown_links);
	gboolean shortcut = GPOINTER_TO_INT(user_data);
	g_autofree gchar *whole = g_match_info_fetch(match, 0);
	g_autofree gchar *text = g_match_info_fetch(match, 1);
	g_autofree gchar *label = shortcut ? NULL : g_match_info_fetch(match, 2);
	g_autofree gchar *key = g_utf8_strdown(label != NULL && label[0] != '\0' ? label : text, -1);
	const gchar *url = links != NULL ? g_hash_table_lookup(links->labels, key) : NULL;

	if (url != NULL)
		markdown_link(out, text, url);
	else
		g_string_append(out, shortcut ? whole : text);
	return FALSE;
}

/* <https://...> and bare https://... in the text */
static gboolean
replace_url(
	const GMatchInfo  *match,
	GString           *out,
	gpointer           user_data
){
	g_autofree gchar *url = g_match_info_fetch(match, 1);
	gsize length = strlen(url);
	g_autofree gchar *rest = NULL;

	/* a sentence's punctuation is not the URL's; nor is a ")" it never opened */
	while (GPOINTER_TO_INT(user_data) && length > 0 &&
	       (strchr(".,;:!?'*_~", url[length - 1]) != NULL ||
	        (url[length - 1] == ')' && strchr(url, '(') == NULL)))
		length--;
	rest = g_strdup(url + length);
	url[length] = '\0';
	markdown_link(out, url, url);
	g_string_append(out, rest);
	return FALSE;
}

/* Inline Markdown to text with its links marked: images keep their alt,
 * emphasis, code marks and raw HTML go. */
static gchar *
markdown_inline(
	const gchar  *text
){
	static GRegex *image = NULL;
	static GRegex *link = NULL;
	static GRegex *reference = NULL;
	static GRegex *autolink = NULL;
	static GRegex *bare = NULL;
	static GRegex *emphasis = NULL;
	static GRegex *shortcut = NULL;
	static GRegex *tags = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *c = NULL;
	g_autofree gchar *d = NULL;
	g_autofree gchar *e = NULL;
	g_autofree gchar *f = NULL;
	g_autofree gchar *g = NULL;
	g_autofree gchar *h = NULL;

	if (g_once_init_enter_pointer(&tags)) {
		image = g_regex_new("!\\[([^\\]]*)\\]\\([^)]*\\)", G_REGEX_OPTIMIZE, 0, NULL);
		/* one level of parentheses in the URL: .../wiki/Tallow_(fat) */
		link = g_regex_new("\\[([^\\]]*)\\]\\(((?:[^()]|\\([^()]*\\))*)\\)", G_REGEX_OPTIMIZE, 0, NULL);
		reference = g_regex_new("\\[([^\\]]+)\\]\\[([^\\]]*)\\]", G_REGEX_OPTIMIZE, 0, NULL);
		autolink = g_regex_new("<(https?://[^>\\s]+)>", G_REGEX_OPTIMIZE, 0, NULL);
		/* not inside a link's text, an attribute or code */
		bare = g_regex_new("(?<![\\x02\"'=`\\w/])(https?://[^\\s<>\"`\\x01-\\x03]+)", G_REGEX_OPTIMIZE, 0, NULL);
		emphasis = g_regex_new("(\\*\\*|__|~~|`)", G_REGEX_OPTIMIZE, 0, NULL);
		shortcut = g_regex_new("\\[([^\\]]+)\\]", G_REGEX_OPTIMIZE, 0, NULL);
		g_once_init_leave_pointer(&tags, g_regex_new("<[^>]+>", G_REGEX_OPTIMIZE, 0, NULL));
	}
	a = g_regex_replace(image, text, -1, 0, "\\1", 0, NULL);
	b = g_regex_replace_eval(link, a, -1, 0, 0, replace_inline_link, NULL, NULL);
	c = g_regex_replace_eval(reference, b, -1, 0, 0, replace_reference, NULL, NULL);
	d = g_regex_replace_eval(autolink, c, -1, 0, 0, replace_url, GINT_TO_POINTER(FALSE), NULL);
	e = g_regex_replace_eval(bare, d, -1, 0, 0, replace_url, GINT_TO_POINTER(TRUE), NULL);
	f = g_regex_replace_literal(emphasis, e, -1, 0, "", 0, NULL);
	g = g_regex_replace_literal(tags, f, -1, 0, "", 0, NULL);
	h = g_regex_replace_eval(shortcut, g, -1, 0, 0, replace_reference, GINT_TO_POINTER(TRUE), NULL);
	return lrs_text_decode_entities(h);
}

/* "[label]: https://..." reference definitions: lowercased label -> URL. */
static GHashTable *
reference_definitions(
	GStrv  lines
){
	static GRegex *definition = NULL;
	GHashTable *labels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	guint i;

	if (g_once_init_enter_pointer(&definition))
		g_once_init_leave_pointer(&definition, g_regex_new("^\\s{0,3}\\[([^\\]]+)\\]:\\s*(\\S+)",
		                                                   G_REGEX_OPTIMIZE, 0, NULL));
	for (i = 0; lines[i] != NULL; i++) {
		g_autoptr(GMatchInfo) match = NULL;

		if (g_regex_match(definition, lines[i], 0, &match)) {
			g_autofree gchar *label = g_match_info_fetch(match, 1);

			g_hash_table_replace(labels, g_utf8_strdown(label, -1), g_match_info_fetch(match, 2));
		}
	}
	return labels;
}

static gboolean
is_reference_definition(
	const gchar  *line
){
	const gchar *close;

	while (*line == ' ')
		line++;
	return line[0] == '[' && (close = strstr(line, "]:")) != NULL && close > line + 1;
}

/* A setext underline ("===" or "---"): 1 or 2, else 0. */
static guint
setext_level(
	const gchar  *line
){
	const gchar *p = line;
	gchar c;
	guint n = 0;

	while (*p == ' ')
		p++;
	c = *p;
	if (c != '=' && c != '-')
		return 0;
	while (*p == c) {
		p++;
		n++;
	}
	while (*p == ' ' || *p == '\r')
		p++;
	return *p == '\0' && n >= 2 ? (c == '=' ? 1 : 2) : 0;
}

/* Images on a line: ![alt](src) and <img src="..." alt="...">. */
static void
markdown_images(
	JsonArray    *blocks,
	const gchar  *line,
	const gchar  *base_url
){
	static GRegex *md = NULL;
	static GRegex *html = NULL;
	g_autoptr(GMatchInfo) match = NULL;

	if (g_once_init_enter_pointer(&html)) {
		md = g_regex_new("!\\[([^\\]]*)\\]\\(\\s*<?([^)\\s>]+)>?(?:\\s+\"[^\"]*\")?\\s*\\)", G_REGEX_OPTIMIZE, 0, NULL);
		g_once_init_leave_pointer(&html, g_regex_new("<img\\b[^>]*\\bsrc=[\"']([^\"']+)[\"'][^>]*>",
		                                             G_REGEX_OPTIMIZE | G_REGEX_CASELESS, 0, NULL));
	}
	g_regex_match(md, line, 0, &match);
	while (g_match_info_matches(match)) {
		g_autofree gchar *alt = g_match_info_fetch(match, 1);
		g_autofree gchar *src = g_match_info_fetch(match, 2);
		g_autofree gchar *url = base_url != NULL ? lrs_url_resolve(base_url, src) : g_strdup(src);

		lrs_reader_blocks_add_image(blocks, url, alt);
		g_match_info_next(match, NULL);
	}
	g_clear_pointer(&match, g_match_info_free);
	g_regex_match(html, line, 0, &match);
	while (g_match_info_matches(match)) {
		g_autofree gchar *src = g_match_info_fetch(match, 1);
		g_autofree gchar *url = base_url != NULL ? lrs_url_resolve(base_url, src) : g_strdup(src);

		lrs_reader_blocks_add_image(blocks, url, NULL);
		g_match_info_next(match, NULL);
	}
}

/* "- item", "* item", "+ item", "1. item", "1) item": the item text, or NULL */
static const gchar *
list_item(
	const gchar  *line,
	gboolean     *ordered
){
	const gchar *p = line;

	while (*p == ' ' || *p == '\t')
		p++;
	if ((*p == '-' || *p == '*' || *p == '+') && (p[1] == ' ' || p[1] == '\t')) {
		*ordered = FALSE;
		return p + 2;
	}
	if (g_ascii_isdigit(*p)) {
		while (g_ascii_isdigit(*p))
			p++;
		if ((*p == '.' || *p == ')') && (p[1] == ' ' || p[1] == '\t')) {
			*ordered = TRUE;
			return p + 2;
		}
	}
	return NULL;
}

static gboolean
is_table_separator(
	const gchar  *line
){
	const gchar *p;

	if (strchr(line, '-') == NULL)
		return FALSE;
	for (p = line; *p != '\0'; p++) {
		if (*p != '|' && *p != '-' && *p != ':' && *p != ' ' && *p != '\t')
			return FALSE;
	}
	return TRUE;
}

/* A pipe table's row @row as cells; their links go to @links. */
static JsonArray *
table_cells(
	const gchar  *line,
	guint         row,
	JsonArray   **links
){
	static const gchar * const where[] = { "row", "cell", NULL };
	g_autofree gchar *trimmed = g_strstrip(g_strdup(line));
	g_auto(GStrv) parts = NULL;
	JsonArray *cells = json_array_new();
	gchar *start = trimmed;
	guint i;

	if (*start == '|')
		start++;
	if (*start != '\0' && start[strlen(start) - 1] == '|')
		start[strlen(start) - 1] = '\0';
	parts = g_strsplit(start, "|", 20);
	for (i = 0; parts[i] != NULL; i++) {
		g_autofree gchar *text = markdown_inline(parts[i]);
		guint index[2] = { row, i };
		g_autofree gchar *clean = take_links(text, FALSE, links, where, index);

		json_array_add_string_element(cells, clean != NULL ? clean : "");
	}
	return cells;
}

/**
 * lrs_reader_blocks_from_markdown:
 * @blocks: where the blocks go
 * @markdown: Markdown text (a README, an issue, a post)
 * @base_url: (nullable): what relative images resolve against
 * @link_base: (nullable): what relative links resolve against
 * @link_root: (nullable): what links starting with "/" resolve against
 *   (the top of a repository); %NULL for the host of @link_base
 *
 * A small, forgiving reader for the Markdown found in READMEs and posts:
 * ATX headings, fenced code, lists, quotes, pipe tables, images and
 * paragraphs. Links (inline, reference, <URL> and bare URLs) are kept;
 * other inline marks become plain text, and raw HTML is stripped.
 */
void
lrs_reader_blocks_from_markdown(
	JsonArray    *blocks,
	const gchar  *markdown,
	const gchar  *base_url,
	const gchar  *link_base,
	const gchar  *link_root
){
	MarkdownLinks *document_links;
	g_autoptr(GString) source = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GString) paragraph = g_string_new(NULL);
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_free);
	gboolean items_ordered = FALSE;
	guint i;

	if (markdown == NULL)
		return;
	source = g_string_sized_new(strlen(markdown));
	append_text(source, markdown);
	lines = g_strsplit(source->str, "\n", -1);
	document_links = g_new0(MarkdownLinks, 1);
	document_links->labels = reference_definitions(lines);
	document_links->base = link_base;
	document_links->root = link_root;
	g_private_replace(&markdown_links, document_links);
	for (i = 0; lines[i] != NULL; i++) {
		gchar *line = lines[i];
		const gchar *trimmed;
		const gchar *item;
		gboolean ordered = FALSE;
		gsize length = strlen(line);

		if (length > 0 && line[length - 1] == '\r')
			line[--length] = '\0';
		trimmed = line;
		while (*trimmed == ' ' || *trimmed == '\t')
			trimmed++;

		/* a list continues while items (or their indented lines) follow */
		item = list_item(line, &ordered);
		if (items->len > 0 && item == NULL && trimmed[0] != '\0' && (line[0] == ' ' || line[0] == '\t') &&
		    !g_str_has_prefix(trimmed, "```")) {
			gchar *last = g_ptr_array_index(items, items->len - 1);
			g_autofree gchar *more = markdown_inline(trimmed);

			items->pdata[items->len - 1] = g_strconcat(last, " ", more, NULL);
			g_free(last);
			continue;
		}
		if (items->len > 0 && (item == NULL || ordered != items_ordered)) {
			lrs_reader_blocks_add_list(blocks, items_ordered, items);
			g_ptr_array_set_size(items, 0);
		}

		if (g_str_has_prefix(trimmed, "```") || g_str_has_prefix(trimmed, "~~~")) {
			const gchar *fence = g_str_has_prefix(trimmed, "```") ? "```" : "~~~";
			g_autofree gchar *lang = g_strstrip(g_strdup(trimmed + 3));
			g_autoptr(GString) code = g_string_new(NULL);
			gchar *space;

			lrs_reader_blocks_add_paragraph(blocks, paragraph->str);
			g_string_truncate(paragraph, 0);
			if ((space = strpbrk(lang, " \t{,")) != NULL)
				*space = '\0';
			for (i++; lines[i] != NULL; i++) {
				const gchar *l = lines[i];

				while (*l == ' ')
					l++;
				if (g_str_has_prefix(l, fence))
					break;
				g_string_append(code, lines[i]);
				g_string_append_c(code, '\n');
			}
			lrs_reader_blocks_add_code(blocks, lang, code->str);
			if (lines[i] == NULL)
				break;
			continue;
		}
		if (trimmed[0] == '\0') {
			lrs_reader_blocks_add_paragraph(blocks, paragraph->str);
			g_string_truncate(paragraph, 0);
			continue;
		}
		if (is_reference_definition(trimmed))
			continue;
		/* a setext heading: text, then a line of "=" or "-" */
		if (paragraph->len == 0 && lines[i + 1] != NULL && setext_level(lines[i + 1]) > 0 &&
		    item == NULL) {
			g_autofree gchar *text = markdown_inline(trimmed);

			lrs_reader_blocks_add_heading(blocks, setext_level(lines[i + 1]), text);
			i++;
			continue;
		}
		if (trimmed[0] == '#') {
			guint level = 0;

			while (trimmed[level] == '#')
				level++;
			if (level <= 6 && (trimmed[level] == ' ' || trimmed[level] == '\0')) {
				g_autofree gchar *text = markdown_inline(trimmed + level);
				gchar *end;

				lrs_reader_blocks_add_paragraph(blocks, paragraph->str);
				g_string_truncate(paragraph, 0);
				/* "## Title ##" */
				end = text + strlen(text);
				while (end > text && (end[-1] == '#' || end[-1] == ' '))
					*--end = '\0';
				lrs_reader_blocks_add_heading(blocks, level, text);
				continue;
			}
		}
		if (item != NULL) {
			lrs_reader_blocks_add_paragraph(blocks, paragraph->str);
			g_string_truncate(paragraph, 0);
			items_ordered = ordered;
			g_ptr_array_add(items, markdown_inline(item));
			continue;
		}
		if (trimmed[0] == '>') {
			g_autoptr(GString) quote = g_string_new(NULL);

			lrs_reader_blocks_add_paragraph(blocks, paragraph->str);
			g_string_truncate(paragraph, 0);
			for (; lines[i] != NULL; i++) {
				const gchar *l = lines[i];
				g_autofree gchar *text = NULL;

				while (*l == ' ')
					l++;
				if (*l != '>')
					break;
				text = markdown_inline(l + 1);
				g_string_append_printf(quote, "%s ", text);
			}
			add_quote(blocks, quote->str);
			if (lines[i] == NULL)
				break;
			i--;
			continue;
		}
		if (trimmed[0] == '|' && lines[i + 1] != NULL && is_table_separator(lines[i + 1])) {
			JsonArray *rows = json_array_new();
			JsonArray *links = NULL;
			JsonObject *block;

			lrs_reader_blocks_add_paragraph(blocks, paragraph->str);
			g_string_truncate(paragraph, 0);
			json_array_add_array_element(rows, table_cells(line, 0, &links));
			for (i += 2; lines[i] != NULL && strchr(lines[i], '|') != NULL &&
			             json_array_get_length(rows) < 200; i++)
				json_array_add_array_element(rows, table_cells(lines[i], json_array_get_length(rows), &links));
			block = block_new(blocks, "table");
			json_object_set_boolean_member(block, "header", TRUE);
			json_object_set_array_member(block, "rows", rows);
			set_links(block, links);
			if (lines[i] == NULL)
				break;
			i--;
			continue;
		}
		if (strstr(trimmed, "![") != NULL || g_strstr_len(trimmed, -1, "<img") != NULL) {
			g_autofree gchar *rest = markdown_inline(trimmed);

			lrs_reader_blocks_add_paragraph(blocks, paragraph->str);
			g_string_truncate(paragraph, 0);
			markdown_images(blocks, trimmed, base_url);
			if (strstr(trimmed, "](") == NULL || strstr(rest, " ") != NULL)
				g_string_append_printf(paragraph, "%s ", rest);
			continue;
		}
		{
			g_autofree gchar *text = markdown_inline(trimmed);

			g_string_append_printf(paragraph, "%s ", text);
		}
	}
	if (items->len > 0)
		lrs_reader_blocks_add_list(blocks, items_ordered, items);
	lrs_reader_blocks_add_paragraph(blocks, paragraph->str);
	g_private_replace(&markdown_links, NULL);
}

/* ------------------------------------------------------------------------ */
/* Records                                                                  */
/* ------------------------------------------------------------------------ */

/**
 * lrs_reader_set_string:
 * @object: an object
 * @name: a member
 * @value: (nullable): its text; %NULL or empty stores null
 */
void
lrs_reader_set_string(
	JsonObject   *object,
	const gchar  *name,
	const gchar  *value
){
	if (value != NULL && value[0] != '\0')
		json_object_set_string_member(object, name, value);
	else
		json_object_set_null_member(object, name);
}

/**
 * lrs_reader_take_string:
 * @object: an object
 * @name: a member
 * @value: (transfer full) (nullable): its text
 */
void
lrs_reader_take_string(
	JsonObject   *object,
	const gchar  *name,
	gchar        *value
){
	lrs_reader_set_string(object, name, value);
	g_free(value);
}

/**
 * lrs_reader_page_new:
 * @kind: article, qa, recipe, readme, issue, paper, manpage or thread
 * @adapter: the adapter's id
 * @site: (nullable): the site's name ("Wikipedia", "Stack Overflow")
 * @url: the page
 *
 * A record with the members every kind has, in a fixed order; the
 * adapter fills them in.
 *
 * Returns: (transfer full): the record
 */
JsonObject *
lrs_reader_page_new(
	const gchar  *kind,
	const gchar  *adapter,
	const gchar  *site,
	const gchar  *url
){
	JsonObject *page = json_object_new();
	static const gchar * const nullable[] = {
		"title", "lang", "summary", "author", "published", "updated", "license", "attribution", "image", NULL
	};
	guint i;

	json_object_set_string_member(page, "schema", LRS_READER_SCHEMA);
	json_object_set_string_member(page, "kind", kind);
	json_object_set_string_member(page, "adapter", adapter);
	lrs_reader_set_string(page, "site", site);
	json_object_set_string_member(page, "url", url);
	for (i = 0; nullable[i] != NULL; i++)
		json_object_set_null_member(page, nullable[i]);
	json_object_set_object_member(page, "facts", json_object_new());
	json_object_set_array_member(page, "sections", json_array_new());
	json_object_set_boolean_member(page, "truncated", FALSE);
	return page;
}

/**
 * lrs_reader_blocks_first_text:
 * @blocks: blocks
 * @max_chars: most characters
 *
 * Returns: (transfer full) (nullable): the first paragraph, cut to
 *   @max_chars; %NULL when there is none
 */
gchar *
lrs_reader_blocks_first_text(
	JsonArray  *blocks,
	glong       max_chars
){
	guint i;

	for (i = 0; blocks != NULL && i < json_array_get_length(blocks); i++) {
		JsonObject *block = json_array_get_object_element(blocks, i);

		if (g_strcmp0(json_object_get_string_member_with_default(block, "type", ""), "paragraph") == 0) {
			const gchar *text = json_object_get_string_member_with_default(block, "text", NULL);

			if (text != NULL && g_utf8_strlen(text, -1) >= 40)
				return lrs_text_truncate(text, max_chars);
		}
	}
	return NULL;
}

/**
 * lrs_reader_page_set_body:
 * @page: a record from lrs_reader_page_new()
 * @blocks: the page's blocks, in reading order
 * @max_blocks: most blocks kept (the record is marked truncated beyond)
 *
 * Groups @blocks into the record's sections at headings of level 1 to 3,
 * and sets "summary" from the first paragraph when the adapter left it
 * empty.
 */
void
lrs_reader_page_set_body(
	JsonObject  *page,
	JsonArray   *blocks,
	guint        max_blocks
){
	JsonArray *sections = json_array_new();
	JsonObject *section = NULL;
	JsonArray *current = NULL;
	guint n = json_array_get_length(blocks);
	guint i;

	if (max_blocks > 0 && n > max_blocks) {
		n = max_blocks;
		json_object_set_boolean_member(page, "truncated", TRUE);
	}
	for (i = 0; i < n; i++) {
		JsonObject *block = json_array_get_object_element(blocks, i);
		const gchar *type = json_object_get_string_member_with_default(block, "type", "");
		gint64 level = json_object_get_int_member_with_default(block, "level", 6);

		if (strcmp(type, "heading") == 0 && level <= 3) {
			section = json_object_new();
			json_object_set_string_member(section, "heading",
			                              json_object_get_string_member(block, "text"));
			json_object_set_int_member(section, "level", level);
			if (json_object_has_member(block, "links"))
				json_object_set_array_member(section, "links",
				                             json_array_ref(json_object_get_array_member(block, "links")));
			current = json_array_new();
			json_object_set_array_member(section, "blocks", current);
			json_array_add_object_element(sections, section);
			continue;
		}
		if (current == NULL) {
			section = json_object_new();
			json_object_set_null_member(section, "heading");
			json_object_set_int_member(section, "level", 0);
			current = json_array_new();
			json_object_set_array_member(section, "blocks", current);
			json_array_add_object_element(sections, section);
		}
		json_array_add_element(current, json_node_copy(json_array_get_element(blocks, i)));
	}
	json_object_set_array_member(page, "sections", sections);

	if (json_object_get_null_member(page, "summary")) {
		for (i = 0; i < json_array_get_length(sections); i++) {
			JsonObject *s = json_array_get_object_element(sections, i);
			gchar *summary = lrs_reader_blocks_first_text(json_object_get_array_member(s, "blocks"), 400);

			if (summary != NULL) {
				lrs_reader_take_string(page, "summary", summary);
				break;
			}
		}
	}
}

/**
 * lrs_reader_parse_json:
 * @body: a JSON body
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the root node
 */
JsonNode *
lrs_reader_parse_json(
	GBytes   *body,
	GError  **error
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) local = NULL;
	const gchar *data;
	gsize length;

	data = g_bytes_get_data(body, &length);
	if (!json_parser_load_from_data(parser, data, (gssize)length, &local) || json_parser_get_root(parser) == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "not JSON: %s",
		            local != NULL ? local->message : "empty body");
		return NULL;
	}
	return json_node_copy(json_parser_get_root(parser));
}

/**
 * lrs_reader_json_string:
 * @object: (nullable): an object
 * @name: a member
 *
 * Returns: (transfer none) (nullable): the member's string, %NULL when it
 *   is missing or not a string
 */
const gchar *
lrs_reader_json_string(
	JsonObject   *object,
	const gchar  *name
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;
	node = json_object_get_member(object, name);
	if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/**
 * lrs_reader_epoch_to_iso:
 * @seconds: seconds since the epoch; 0 or less for unknown
 *
 * Returns: (transfer full) (nullable): "2024-05-01T12:00:00Z", or %NULL
 */
gchar *
lrs_reader_epoch_to_iso(
	gint64  seconds
){
	g_autoptr(GDateTime) time = NULL;

	if (seconds <= 0)
		return NULL;
	time = g_date_time_new_from_unix_utc(seconds);
	return time != NULL ? g_date_time_format(time, "%Y-%m-%dT%H:%M:%SZ") : NULL;
}

/* ------------------------------------------------------------------------ */
/* schema.org JSON-LD                                                       */
/* ------------------------------------------------------------------------ */

static gboolean
has_type(
	JsonObject   *object,
	const gchar  *type
){
	JsonNode *node;

	if (!json_object_has_member(object, "@type"))
		return FALSE;
	node = json_object_get_member(object, "@type");
	if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
		return g_strcmp0(json_node_get_string(node), type) == 0;
	if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *types = json_node_get_array(node);
		guint i;

		for (i = 0; i < json_array_get_length(types); i++) {
			JsonNode *t = json_array_get_element(types, i);

			if (JSON_NODE_HOLDS_VALUE(t) && json_node_get_value_type(t) == G_TYPE_STRING &&
			    g_strcmp0(json_node_get_string(t), type) == 0)
				return TRUE;
		}
	}
	return FALSE;
}

/* The first object of @type in @node: itself, an array item, or @graph. */
static JsonNode *
find_type(
	JsonNode     *node,
	const gchar  *type,
	guint         depth
){
	guint i;

	if (node == NULL || depth > 4)
		return NULL;
	if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *array = json_node_get_array(node);

		for (i = 0; i < json_array_get_length(array); i++) {
			JsonNode *found = find_type(json_array_get_element(array, i), type, depth + 1);

			if (found != NULL)
				return found;
		}
		return NULL;
	}
	if (!JSON_NODE_HOLDS_OBJECT(node))
		return NULL;
	if (has_type(json_node_get_object(node), type))
		return node;
	if (json_object_has_member(json_node_get_object(node), "@graph"))
		return find_type(json_object_get_member(json_node_get_object(node), "@graph"), type, depth + 1);
	return NULL;
}

/**
 * lrs_reader_find_json_ld:
 * @doc: a parsed page
 * @type: a schema.org type, such as "Recipe"
 *
 * Looks through the page's <script type="application/ld+json"> blocks.
 *
 * Returns: (transfer full) (nullable): a copy of the first object of
 *   @type, or %NULL
 */
JsonNode *
lrs_reader_find_json_ld(
	xmlDocPtr     doc,
	const gchar  *type
){
	xmlXPathContextPtr context;
	xmlXPathObjectPtr scripts;
	JsonNode *found = NULL;
	gint i;

	context = xmlXPathNewContext(doc);
	if (context == NULL)
		return NULL;
	scripts = xmlXPathEvalExpression(
		(const xmlChar *)"//script[translate(@type,'ABCDEFGHIJKLMNOPQRSTUVWXYZ','abcdefghijklmnopqrstuvwxyz')"
		                 "='application/ld+json']", context);
	for (i = 0; scripts != NULL && scripts->nodesetval != NULL && i < scripts->nodesetval->nodeNr &&
	            found == NULL; i++) {
		xmlChar *content = xmlNodeGetContent(scripts->nodesetval->nodeTab[i]);
		g_autoptr(JsonParser) parser = json_parser_new();

		if (content != NULL && json_parser_load_from_data(parser, (const gchar *)content, -1, NULL)) {
			JsonNode *match = find_type(json_parser_get_root(parser), type, 0);

			if (match != NULL)
				found = json_node_copy(match);
		}
		if (content != NULL)
			xmlFree(content);
	}
	if (scripts != NULL)
		xmlXPathFreeObject(scripts);
	xmlXPathFreeContext(context);
	return found;
}

/**
 * lrs_reader_json_ld_text:
 * @node: (nullable): a schema.org value: text, a Thing with a name, or a
 *   list of either
 *
 * Returns: (transfer full) (nullable): its text, items joined by ", "
 */
gchar *
lrs_reader_json_ld_text(
	JsonNode  *node
){
	if (node == NULL || JSON_NODE_HOLDS_NULL(node))
		return NULL;
	if (JSON_NODE_HOLDS_VALUE(node)) {
		if (json_node_get_value_type(node) == G_TYPE_STRING) {
			g_autofree gchar *decoded = lrs_text_strip_html(json_node_get_string(node));

			return lrs_reader_clean_text(decoded);
		}
		if (json_node_get_value_type(node) == G_TYPE_INT64)
			return g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
		if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
			return g_strdup_printf("%g", json_node_get_double(node));
		return NULL;
	}
	if (JSON_NODE_HOLDS_OBJECT(node)) {
		JsonObject *o = json_node_get_object(node);
		const gchar *members[] = { "name", "text", "@value", "url", NULL };
		guint i;

		for (i = 0; members[i] != NULL; i++) {
			if (json_object_has_member(o, members[i]))
				return lrs_reader_json_ld_text(json_object_get_member(o, members[i]));
		}
		return NULL;
	}
	if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *array = json_node_get_array(node);
		g_autoptr(GString) out = g_string_new(NULL);
		guint i;

		for (i = 0; i < json_array_get_length(array); i++) {
			g_autofree gchar *text = lrs_reader_json_ld_text(json_array_get_element(array, i));

			if (text != NULL)
				g_string_append_printf(out, "%s%s", out->len > 0 ? ", " : "", text);
		}
		return out->len > 0 ? g_string_free(g_steal_pointer(&out), FALSE) : NULL;
	}
	return NULL;
}

/**
 * lrs_reader_iso_duration_text:
 * @duration: (nullable): an ISO 8601 duration, such as "PT1H30M"
 *
 * Returns: (transfer full) (nullable): "1 h 30 min", or %NULL when
 *   @duration is not one
 */
gchar *
lrs_reader_iso_duration_text(
	const gchar  *duration
){
	g_autoptr(GString) out = NULL;
	const gchar *p;
	gboolean in_time = FALSE;
	gint64 days = 0;
	gint64 hours = 0;
	gint64 minutes = 0;
	gint64 seconds = 0;

	if (duration == NULL || (duration[0] != 'P' && duration[0] != 'p'))
		return NULL;
	for (p = duration + 1; *p != '\0';) {
		gchar *end = NULL;
		gdouble value;

		if (*p == 'T' || *p == 't') {
			in_time = TRUE;
			p++;
			continue;
		}
		value = g_ascii_strtod(p, &end);
		if (end == p || *end == '\0')
			return NULL;
		switch (g_ascii_toupper(*end)) {
		case 'D':
			days += (gint64)value;
			break;
		case 'H':
			hours += (gint64)value;
			break;
		case 'M':
			if (in_time)
				minutes += (gint64)value;
			break;
		case 'S':
			seconds += (gint64)value;
			break;
		case 'W':
			days += (gint64)value * 7;
			break;
		default:
			break;
		}
		p = end + 1;
	}
	minutes += seconds / 60;
	hours += minutes / 60;
	minutes %= 60;
	days += hours / 24;
	hours %= 24;
	out = g_string_new(NULL);
	if (days > 0)
		g_string_append_printf(out, "%" G_GINT64_FORMAT " d", days);
	if (hours > 0)
		g_string_append_printf(out, "%s%" G_GINT64_FORMAT " h", out->len > 0 ? " " : "", hours);
	if (minutes > 0)
		g_string_append_printf(out, "%s%" G_GINT64_FORMAT " min", out->len > 0 ? " " : "", minutes);
	return out->len > 0 ? g_string_free(g_steal_pointer(&out), FALSE) : NULL;
}
