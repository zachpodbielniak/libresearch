/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-arxiv.c - arXiv papers through the arXiv API */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "config/lrs-config.h"

#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <string.h>

/*
 * arxiv.org/abs/ID, /pdf/ID and /html/ID (new-style 2401.01234v2 and
 * old-style hep-th/9901001 ids) are read from the arXiv API's Atom feed
 * (reader.arxiv_api?id_list=ID) into a "paper" record: title, authors,
 * abstract, categories, comment, journal reference, DOI and the PDF link.
 * The abstract is the record's one section.
 */

/* The paper id in @uri's path, or NULL. */
static gchar *
paper_id(
	GUri  *uri
){
	const gchar *path = g_uri_get_path(uri);
	const gchar *prefixes[] = { "/abs/", "/pdf/", "/html/", NULL };
	guint i;

	for (i = 0; prefixes[i] != NULL; i++) {
		if (g_str_has_prefix(path, prefixes[i]) && path[strlen(prefixes[i])] != '\0') {
			gchar *id = g_strdup(path + strlen(prefixes[i]));

			if (g_str_has_suffix(id, ".pdf"))
				id[strlen(id) - 4] = '\0';
			if (g_str_has_suffix(id, "/"))
				id[strlen(id) - 1] = '\0';
			return id;
		}
	}
	return NULL;
}

static gboolean
arxiv_match(
	LrsConfig  *config,
	GUri       *uri
){
	g_autofree gchar *id = NULL;

	(void)config;
	if (g_strcmp0(g_uri_get_host(uri), "arxiv.org") != 0 && g_strcmp0(g_uri_get_host(uri), "www.arxiv.org") != 0 &&
	    g_strcmp0(g_uri_get_host(uri), "export.arxiv.org") != 0)
		return FALSE;
	id = paper_id(uri);
	return id != NULL;
}

/* The text of the first node @xpath selects under @node, cleaned. */
static gchar *
xpath_text(
	xmlXPathContextPtr  context,
	xmlNodePtr          node,
	const gchar        *xpath
){
	xmlXPathObjectPtr result;
	gchar *text = NULL;

	context->node = node;
	result = xmlXPathEvalExpression((const xmlChar *)xpath, context);
	if (result != NULL && result->nodesetval != NULL && result->nodesetval->nodeNr > 0) {
		xmlChar *content = xmlNodeGetContent(result->nodesetval->nodeTab[0]);

		if (content != NULL) {
			text = lrs_reader_clean_text((const gchar *)content);
			xmlFree(content);
		}
	}
	if (result != NULL)
		xmlXPathFreeObject(result);
	return text;
}

/* Every match of @xpath under @node, cleaned, into a new array. */
static JsonArray *
xpath_all(
	xmlXPathContextPtr  context,
	xmlNodePtr          node,
	const gchar        *xpath
){
	JsonArray *out = json_array_new();
	xmlXPathObjectPtr result;
	gint i;

	context->node = node;
	result = xmlXPathEvalExpression((const xmlChar *)xpath, context);
	for (i = 0; result != NULL && result->nodesetval != NULL && i < result->nodesetval->nodeNr; i++) {
		xmlChar *content = xmlNodeGetContent(result->nodesetval->nodeTab[i]);
		g_autofree gchar *text = content != NULL ? lrs_reader_clean_text((const gchar *)content) : NULL;

		if (text != NULL)
			json_array_add_string_element(out, text);
		if (content != NULL)
			xmlFree(content);
	}
	if (result != NULL)
		xmlXPathFreeObject(result);
	return out;
}

static gchar *
join_array(
	JsonArray  *array
){
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < json_array_get_length(array); i++)
		g_string_append_printf(out, "%s%s", i > 0 ? ", " : "", json_array_get_string_element(array, i));
	return g_string_free(out, FALSE);
}

static void
on_feed(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	xmlDocPtr doc;
	xmlXPathContextPtr context;
	xmlXPathObjectPtr entries;
	xmlNodePtr entry;
	JsonObject *page;
	JsonObject *paper;
	JsonObject *facts;
	JsonArray *authors;
	JsonArray *categories;
	g_autoptr(JsonArray) blocks = json_array_new();
	g_autofree gchar *id = paper_id(job->uri);
	g_autofree gchar *title = NULL;
	g_autofree gchar *abstract = NULL;
	g_autofree gchar *author_text = NULL;
	g_autofree gchar *category_text = NULL;
	g_autofree gchar *pdf = NULL;
	g_autofree gchar *primary = NULL;
	const gchar *data;
	gsize length;
	guint i;
	struct { const gchar *key; const gchar *xpath; } optional[] = {
		{ "comment", "*[local-name()='comment']" },
		{ "journal_ref", "*[local-name()='journal_ref']" },
		{ "doi", "*[local-name()='doi']" },
	};

	(void)content_type;
	(void)final_url;
	if (body == NULL) {
		lrs_reader_job_fail_fetch(job, "the paper", error);
		return;
	}
	data = g_bytes_get_data(body, &length);
	doc = xmlReadMemory(data, (int)MIN(length, (gsize)G_MAXINT), "arxiv.xml", NULL,
	                    XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
	if (doc == NULL) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "arxiv: the API's answer is not XML");
		return;
	}
	context = xmlXPathNewContext(doc);
	entries = xmlXPathEvalExpression((const xmlChar *)"//*[local-name()='entry']", context);
	entry = entries != NULL && entries->nodesetval != NULL && entries->nodesetval->nodeNr > 0
		? entries->nodesetval->nodeTab[0] : NULL;
	title = entry != NULL ? xpath_text(context, entry, "*[local-name()='title']") : NULL;
	if (entry == NULL || title == NULL || g_str_has_prefix(title, "Error")) {
		if (entries != NULL)
			xmlXPathFreeObject(entries);
		xmlXPathFreeContext(context);
		xmlFreeDoc(doc);
		lrs_reader_job_fail(job, LRS_ERROR_NOT_FOUND, "arxiv: no paper %s", id);
		return;
	}

	/* the paper's members */
	abstract = xpath_text(context, entry, "*[local-name()='summary']");
	authors = xpath_all(context, entry, "*[local-name()='author']/*[local-name()='name']");
	categories = xpath_all(context, entry, "*[local-name()='category']/@term");
	pdf = xpath_text(context, entry, "*[local-name()='link'][@title='pdf']/@href");
	primary = xpath_text(context, entry, "*[local-name()='primary_category']/@term");
	author_text = join_array(authors);
	category_text = join_array(categories);

	page = lrs_reader_page_new("paper", job->adapter->id, "arXiv", job->url);
	lrs_reader_set_string(page, "title", title);
	lrs_reader_set_string(page, "author", author_text);
	lrs_reader_take_string(page, "published", xpath_text(context, entry, "*[local-name()='published']"));
	lrs_reader_take_string(page, "updated", xpath_text(context, entry, "*[local-name()='updated']"));
	lrs_reader_set_string(page, "summary", abstract);
	lrs_reader_set_string(page, "attribution", author_text);
	paper = json_object_new();
	lrs_reader_set_string(paper, "id", id);
	json_object_set_array_member(paper, "authors", authors);
	lrs_reader_set_string(paper, "abstract", abstract);
	lrs_reader_set_string(paper, "primary_category", primary);
	json_object_set_array_member(paper, "categories", categories);
	lrs_reader_set_string(paper, "pdf", pdf);
	facts = json_object_get_object_member(page, "facts");
	json_object_set_string_member(facts, "arxiv_id", id);
	if (category_text[0] != '\0')
		json_object_set_string_member(facts, "categories", category_text);
	for (i = 0; i < G_N_ELEMENTS(optional); i++) {
		g_autofree gchar *value = xpath_text(context, entry, optional[i].xpath);

		lrs_reader_set_string(paper, optional[i].key, value);
		if (value != NULL)
			json_object_set_string_member(facts, optional[i].key, value);
	}
	json_object_set_object_member(page, "paper", paper);

	/* the abstract is the body */
	lrs_reader_blocks_add_heading(blocks, 2, "Abstract");
	lrs_reader_blocks_add_paragraph(blocks, abstract);
	lrs_reader_page_set_body(page, blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));

	if (entries != NULL)
		xmlXPathFreeObject(entries);
	xmlXPathFreeContext(context);
	xmlFreeDoc(doc);
	lrs_reader_job_return(job, page);
}

static void
arxiv_start(
	LrsReaderJob  *job
){
	g_autofree gchar *id = paper_id(job->uri);
	g_autofree gchar *encoded = g_uri_escape_string(id, "/", FALSE);
	const gchar *api = lrs_config_get_string(job->config, "reader.arxiv_api");
	g_autofree gchar *url = g_strdup_printf("%s%sid_list=%s", api, strchr(api, '?') != NULL ? "&" : "?", encoded);

	lrs_reader_job_fetch(job, url, "application/atom+xml", on_feed);
}

const LrsReaderAdapter lrs_reader_adapter_arxiv = {
	"arxiv",
	"arXiv papers: abstract, authors, categories and PDF link (arXiv API)",
	arxiv_match,
	arxiv_start,
};
