/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-extractor.c - readable text from fetched HTML pages */

#include "lrs-error.h"
#include "extract/lrs-extractor.h"
#include "core/lrs-text.h"

#include <libxml/HTMLparser.h>
#include <libxml/xpath.h>
#include <string.h>

G_DEFINE_BOXED_TYPE(LrsExtractResult, lrs_extract_result, lrs_extract_result_ref,
                    lrs_extract_result_unref)

/*
 * Extraction is deliberately simple and predictable, aimed at giving an
 * agent the prose of a page rather than reproducing its layout:
 *
 * 1. Parse with libxml2's forgiving HTML parser (charset from the
 *    Content-Type header when given, else the document's own meta tag).
 * 2. Drop elements that never carry article text: script, style, noscript,
 *    template, svg, iframe, form, nav, header, footer, aside, button,
 *    select, and anything with role="navigation" or aria-hidden="true".
 * 3. Prefer <article>, then <main>, then role="main", then <body>.
 * 4. Walk the tree emitting text; block elements end a paragraph, list
 *    items become "- " lines and headings get their own paragraph.
 * 5. Normalize whitespace per paragraph and cut at max_chars.
 *
 * Plain-text bodies are passed through unchanged (up to the limit).
 */

static const gchar * const dropped[] = {
	"script", "style", "noscript", "template", "svg", "iframe", "form", "nav",
	"header", "footer", "aside", "button", "select", "object", "embed", "canvas",
	NULL
};

static const gchar * const blocks[] = {
	"p", "div", "section", "article", "main", "br", "li", "ul", "ol", "table",
	"tr", "h1", "h2", "h3", "h4", "h5", "h6", "pre", "blockquote", "dd", "dt",
	"figcaption", "hr", NULL
};

/**
 * lrs_extract_result_new:
 * @url: (nullable): the page's URL
 *
 * An empty page, for hosts and modules that read a page from somewhere
 * other than the network (the personal index). Fill its public fields
 * directly; they are freed with the result.
 *
 * Returns: (transfer full): a new #LrsExtractResult
 */
LrsExtractResult *
lrs_extract_result_new(
	const gchar  *url
){
	LrsExtractResult *result = g_new0(LrsExtractResult, 1);

	result->ref_count = 1;
	result->url = g_strdup(url);
	return result;
}

/**
 * lrs_extract_result_ref:
 * @self: a #LrsExtractResult
 *
 * Returns: (transfer full): @self
 */
LrsExtractResult *
lrs_extract_result_ref(
	LrsExtractResult  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_extract_result_unref:
 * @self: (transfer full): a #LrsExtractResult
 *
 * Drops a reference.
 */
void
lrs_extract_result_unref(
	LrsExtractResult  *self
){
	if (self == NULL || !g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->url);
	g_free(self->title);
	g_free(self->description);
	g_free(self->text);
	g_free(self->content_type);
	g_free(self->archive_url);
	g_free(self->archived_at);
	g_free(self);
}

static gboolean
name_in(
	const xmlChar        *name,
	const gchar * const  *list
){
	guint i;

	if (name == NULL)
		return FALSE;
	for (i = 0; list[i] != NULL; i++) {
		if (g_ascii_strcasecmp((const gchar *)name, list[i]) == 0)
			return TRUE;
	}
	return FALSE;
}

static gboolean
attr_equals(
	xmlNodePtr    node,
	const gchar  *attr,
	const gchar  *value
){
	xmlChar *v = xmlGetProp(node, (const xmlChar *)attr);
	gboolean equal = v != NULL && g_ascii_strcasecmp((const gchar *)v, value) == 0;

	if (v != NULL)
		xmlFree(v);
	return equal;
}

static void
prune(
	xmlNodePtr  node
){
	xmlNodePtr child = node->children;

	while (child != NULL) {
		xmlNodePtr next = child->next;

		if (child->type == XML_COMMENT_NODE ||
		    (child->type == XML_ELEMENT_NODE &&
		     (name_in(child->name, dropped) || attr_equals(child, "role", "navigation") ||
		      attr_equals(child, "aria-hidden", "true") || attr_equals(child, "hidden", "hidden")))) {
			xmlUnlinkNode(child);
			xmlFreeNode(child);
		} else if (child->type == XML_ELEMENT_NODE) {
			prune(child);
		}
		child = next;
	}
}

/* Appends text, breaking paragraphs at block elements. */
static void
walk(
	xmlNodePtr  node,
	GString    *out
){
	xmlNodePtr child;

	for (child = node->children; child != NULL; child = child->next) {
		if (child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) {
			g_string_append(out, (const gchar *)child->content);
		} else if (child->type == XML_ELEMENT_NODE) {
			gboolean block = name_in(child->name, blocks);

			if (block)
				g_string_append(out, "\n\n");
			if (g_ascii_strcasecmp((const gchar *)child->name, "li") == 0)
				g_string_append(out, "- ");
			walk(child, out);
			if (block)
				g_string_append(out, "\n\n");
			else
				g_string_append_c(out, ' ');
		}
	}
}

static xmlNodePtr
find_first(
	xmlDocPtr     doc,
	const gchar  *xpath
){
	xmlXPathContextPtr ctx = xmlXPathNewContext(doc);
	xmlXPathObjectPtr result = xmlXPathEvalExpression((const xmlChar *)xpath, ctx);
	xmlNodePtr node = NULL;

	if (result != NULL && result->nodesetval != NULL && result->nodesetval->nodeNr > 0)
		node = result->nodesetval->nodeTab[0];
	if (result != NULL)
		xmlXPathFreeObject(result);
	xmlXPathFreeContext(ctx);
	return node;
}

static gchar *
first_text(
	xmlDocPtr     doc,
	const gchar  *xpath
){
	xmlXPathContextPtr ctx = xmlXPathNewContext(doc);
	xmlXPathObjectPtr result = xmlXPathEvalExpression((const xmlChar *)xpath, ctx);
	gchar *text = NULL;

	if (result != NULL && result->type == XPATH_STRING && result->stringval != NULL &&
	    result->stringval[0] != '\0')
		text = lrs_text_normalize_space((const gchar *)result->stringval);
	if (result != NULL)
		xmlXPathFreeObject(result);
	xmlXPathFreeContext(ctx);
	if (text != NULL && text[0] == '\0')
		g_clear_pointer(&text, g_free);
	return text;
}

/* Normalizes each paragraph and joins non-empty ones with a blank line. */
static gchar *
tidy_paragraphs(
	const gchar  *raw
){
	g_auto(GStrv) paragraphs = g_strsplit(raw, "\n\n", -1);
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; paragraphs[i] != NULL; i++) {
		g_autofree gchar *para = lrs_text_normalize_space(paragraphs[i]);

		if (para[0] == '\0' || g_strcmp0(para, "-") == 0)
			continue;
		if (out->len > 0)
			g_string_append(out, "\n\n");
		g_string_append(out, para);
	}
	return g_string_free(out, FALSE);
}

/* Charset from "text/html; charset=ISO-8859-1", or NULL. */
static gchar *
charset_from_type(
	const gchar  *content_type
){
	const gchar *p;
	gchar *charset;

	if (content_type == NULL || (p = strstr(content_type, "charset=")) == NULL)
		return NULL;
	p += 8;
	if (*p == '"')
		p++;
	charset = g_strndup(p, strcspn(p, "\"; "));
	if (charset[0] == '\0')
		g_clear_pointer(&charset, g_free);
	return charset;
}

/**
 * lrs_extractor_extract:
 * @url: the page URL (for the result)
 * @body: the response body
 * @content_type: (nullable): the response Content-Type
 * @max_chars: maximum characters of text to return
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the extraction; an error for media
 *   types that are not HTML, XHTML or plain text
 */
LrsExtractResult *
lrs_extractor_extract(
	const gchar  *url,
	GBytes       *body,
	const gchar  *content_type,
	glong         max_chars,
	GError      **error
){
	g_autofree gchar *charset = NULL;
	g_autofree gchar *text = NULL;
	LrsExtractResult *result;
	const gchar *data;
	gsize length;

	g_return_val_if_fail(body != NULL, NULL);

	if (content_type != NULL && !g_str_has_prefix(content_type, "text/html") &&
	    !g_str_has_prefix(content_type, "application/xhtml") &&
	    !g_str_has_prefix(content_type, "text/plain")) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "cannot extract text from %s", content_type);
		return NULL;
	}

	result = lrs_extract_result_new(url);
	result->content_type = g_strdup(content_type);
	data = g_bytes_get_data(body, &length);
	charset = charset_from_type(content_type);

	if (content_type != NULL && g_str_has_prefix(content_type, "text/plain")) {
		text = g_utf8_make_valid(data, (gssize)length);
	} else {
		xmlDocPtr doc;
		xmlNodePtr root;
		g_autoptr(GString) raw = g_string_new(NULL);

		doc = htmlReadMemory(data, (int)length, url, charset,
		                     HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING |
		                     HTML_PARSE_NONET);
		if (doc == NULL) {
			lrs_extract_result_unref(result);
			g_set_error_literal(error, LRS_ERROR, LRS_ERROR_PARSE, "unparseable HTML");
			return NULL;
		}
		result->title = first_text(doc, "string(//title)");
		if (result->title == NULL)
			result->title = first_text(doc, "string(//h1)");
		result->description = first_text(doc, "string(//meta[@name='description']/@content)");
		if (result->description == NULL)
			result->description = first_text(doc, "string(//meta[@property='og:description']/@content)");

		root = find_first(doc, "//article");
		if (root == NULL)
			root = find_first(doc, "//main");
		if (root == NULL)
			root = find_first(doc, "//*[@role='main']");
		if (root == NULL)
			root = find_first(doc, "//body");
		if (root == NULL)
			root = xmlDocGetRootElement(doc);
		if (root != NULL) {
			prune(root);
			walk(root, raw);
		}
		text = tidy_paragraphs(raw->str);
		xmlFreeDoc(doc);
	}

	if (max_chars > 0 && g_utf8_strlen(text, -1) > max_chars) {
		gchar *cut = g_utf8_substring(text, 0, max_chars);

		g_free(text);
		text = cut;
		result->truncated = TRUE;
	}
	result->length = g_utf8_strlen(text, -1);
	result->text = g_steal_pointer(&text);
	return result;
}

/**
 * lrs_extract_result_to_json:
 * @self: a #LrsExtractResult
 *
 * Returns: (transfer full): the "libresearch.fetch/1" JSON document
 */
JsonNode *
lrs_extract_result_to_json(
	const LrsExtractResult  *self
){
	g_autoptr(JsonBuilder) b = json_builder_new();

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "schema");
	json_builder_add_string_value(b, "libresearch.fetch/1");
	json_builder_set_member_name(b, "url");
	json_builder_add_string_value(b, self->url);
	json_builder_set_member_name(b, "title");
	if (self->title != NULL)
		json_builder_add_string_value(b, self->title);
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "description");
	if (self->description != NULL)
		json_builder_add_string_value(b, self->description);
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "content_type");
	if (self->content_type != NULL)
		json_builder_add_string_value(b, self->content_type);
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "length");
	json_builder_add_int_value(b, self->length);
	json_builder_set_member_name(b, "truncated");
	json_builder_add_boolean_value(b, self->truncated);
	json_builder_set_member_name(b, "archive_url");
	if (self->archive_url != NULL)
		json_builder_add_string_value(b, self->archive_url);
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "archived_at");
	if (self->archived_at != NULL)
		json_builder_add_string_value(b, self->archived_at);
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "text");
	json_builder_add_string_value(b, self->text);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}
