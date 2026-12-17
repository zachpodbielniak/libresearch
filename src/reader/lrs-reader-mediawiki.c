/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-mediawiki.c - Wikipedia and every other MediaWiki site */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "config/lrs-config.h"
#include "core/lrs-url.h"
#include "core/lrs-text.h"

#include <libxml/xpath.h>
#include <string.h>

/*
 * MediaWiki sites (reader.mediawiki_hosts, plus "mediawiki=" entries in
 * reader.sites) are read through the wiki's own parse API:
 *
 *   API_PATH?action=parse&format=json&formatversion=2&redirects=1
 *           &prop=text|displaytitle&disableeditsection=1&page=TITLE
 *
 * The title comes from /wiki/TITLE, /title/TITLE (ArchWiki) or ?title=.
 * The rendered HTML is reduced to blocks with the wiki's furniture
 * (edit links, navboxes, references, maintenance boxes) left out; the
 * infobox becomes the record's "facts", its first image the "image".
 * Wikimedia projects carry CC BY-SA 4.0 and are attributed to their
 * contributors.
 */

static const gchar * const skip_classes[] = {
	"mw-editsection", "navbox", "navbox-styles", "reference", "mw-references-wrap", "reflist",
	"references", "infobox", "hatnote", "metadata", "ambox", "sistersitebox", "noprint",
	"mw-empty-elt", "toc", "shortdescription", "catlinks", "mw-jump-link", "sidebar",
	"vertical-navbox", "mbox-small", "portalbox", "authority-control", "navigation-not-searchable",
	"mw-cite-backlink", "printfooter", "archnavbar", "mw-indicators", "plainlinks-print", NULL
};

/* Wikimedia projects: their display names and the shared licence. */
static const struct
{
	const gchar  *domain;
	const gchar  *name;
} wikimedia[] = {
	{ "wikipedia.org", "Wikipedia" },
	{ "wiktionary.org", "Wiktionary" },
	{ "wikibooks.org", "Wikibooks" },
	{ "wikivoyage.org", "Wikivoyage" },
	{ "wikiquote.org", "Wikiquote" },
	{ "wikisource.org", "Wikisource" },
	{ "wikiversity.org", "Wikiversity" },
	{ "wikinews.org", "Wikinews" },
	{ "mediawiki.org", "MediaWiki" },
	{ "wikidata.org", "Wikidata" },
};

typedef struct
{
	gchar  *api;
	gchar  *title;
} WikiData;

static void
wiki_data_free(
	gpointer  data
){
	WikiData *w = data;

	g_free(w->api);
	g_free(w->title);
	g_free(w);
}

/* The API path for @host, from reader.mediawiki_hosts or reader.sites;
 * NULL when @host is not a configured wiki. */
static gchar *
api_path_for(
	LrsConfig    *config,
	const gchar  *host
){
	const gchar * const *hosts = lrs_config_get_strv(config, "reader.mediawiki_hosts");
	gchar *path = NULL;
	guint i;

	for (i = 0; hosts != NULL && hosts[i] != NULL; i++) {
		g_auto(GStrv) parts = g_strsplit(hosts[i], "=", 2);

		if (lrs_url_host_matches(host, parts[0]))
			return g_strdup(parts[1] != NULL && parts[1][0] == '/' ? parts[1] : "/w/api.php");
	}
	if (lrs_reader_site_match(config, "mediawiki", host, &path))
		return path != NULL ? path : g_strdup("/w/api.php");
	return NULL;
}

/* The page title in @uri, still percent-encoded; NULL for none. */
static gchar *
title_of(
	GUri  *uri
){
	const gchar *path = g_uri_get_path(uri);
	const gchar *prefixes[] = { "/wiki/", "/title/", NULL };
	guint i;

	for (i = 0; prefixes[i] != NULL; i++) {
		if (g_str_has_prefix(path, prefixes[i]) && path[strlen(prefixes[i])] != '\0')
			return g_strdup(path + strlen(prefixes[i]));
	}
	if (g_uri_get_query(uri) != NULL) {
		g_autoptr(GHashTable) params = g_uri_parse_params(g_uri_get_query(uri), -1, "&", G_URI_PARAMS_NONE, NULL);
		const gchar *title = params != NULL ? g_hash_table_lookup(params, "title") : NULL;

		if (title != NULL && title[0] != '\0')
			return g_uri_escape_string(title, NULL, FALSE);
	}
	return NULL;
}

/*
 * Whether @title (percent-encoded) is in another namespace than the
 * articles': "Special:Random", "File:Tallow.jpg", "User_talk:Someone". A
 * colon alone does not say so: "2001:_A_Space_Odyssey" and "Re:Zero" are
 * articles. The part before it must be one of MediaWiki's canonical
 * namespace names, which every wiki understands in any language, with no
 * space after the colon (wikis write such titles without one).
 */
static gboolean
in_other_namespace(
	const gchar  *title
){
	static const gchar * const namespaces[] = {
		"special", "media", "file", "image", "talk", "user", "project", "wikipedia", "mediawiki", "template",
		"help", "category", "portal", "draft", "module", "timedtext", "book", "archwiki", "wt", "wp", NULL
	};
	g_autofree gchar *decoded = g_uri_unescape_string(title, NULL);
	g_autofree gchar *name = NULL;
	const gchar *colon = decoded != NULL ? strchr(decoded, ':') : NULL;

	if (decoded == NULL)
		return TRUE;
	if (colon == NULL || colon[1] == '_' || colon[1] == ' ')
		return FALSE;
	name = g_ascii_strdown(decoded, (gssize)(colon - decoded));
	g_strdelimit(name, "_", ' ');
	g_strstrip(name);
	if (g_str_has_suffix(name, " talk"))
		name[strlen(name) - strlen(" talk")] = '\0';
	return g_strv_contains(namespaces, name);
}

static gboolean
mediawiki_match(
	LrsConfig  *config,
	GUri       *uri
){
	g_autofree gchar *api = api_path_for(config, g_uri_get_host(uri));
	g_autofree gchar *title = NULL;

	if (api == NULL)
		return FALSE;
	/* ?title=X&action=edit is a form, not the article */
	if (g_uri_get_query(uri) != NULL) {
		g_autoptr(GHashTable) params = g_uri_parse_params(g_uri_get_query(uri), -1, "&", G_URI_PARAMS_NONE, NULL);
		const gchar *action = params != NULL ? g_hash_table_lookup(params, "action") : NULL;

		if (action != NULL && strcmp(action, "view") != 0)
			return FALSE;
	}
	title = title_of(uri);
	return title != NULL && !in_other_namespace(title);
}

/* The infobox: label/value rows become facts, its first image the page's. */
static void
read_infobox(
	xmlDocPtr     doc,
	JsonObject   *page,
	const gchar  *base_url
){
	xmlXPathContextPtr context = xmlXPathNewContext(doc);
	xmlXPathObjectPtr rows;
	xmlXPathObjectPtr image;
	JsonObject *facts = json_object_get_object_member(page, "facts");
	gint i;

	rows = xmlXPathEvalExpression((const xmlChar *)
		"(//table[contains(concat(' ', normalize-space(@class), ' '), ' infobox ')])[1]//tr[th and td]", context);
	for (i = 0; rows != NULL && rows->nodesetval != NULL && i < rows->nodesetval->nodeNr && i < 60; i++) {
		xmlNodePtr row = rows->nodesetval->nodeTab[i];
		xmlNodePtr cell;
		g_autofree gchar *label = NULL;
		g_autofree gchar *value = NULL;

		for (cell = row->children; cell != NULL; cell = cell->next) {
			if (cell->type != XML_ELEMENT_NODE)
				continue;
			if (label == NULL && g_ascii_strcasecmp((const gchar *)cell->name, "th") == 0)
				label = lrs_reader_node_text(cell);
			else if (value == NULL && g_ascii_strcasecmp((const gchar *)cell->name, "td") == 0)
				value = lrs_reader_node_text(cell);
		}
		if (label != NULL && value != NULL && !json_object_has_member(facts, label))
			json_object_set_string_member(facts, label, value);
	}
	if (rows != NULL)
		xmlXPathFreeObject(rows);

	image = xmlXPathEvalExpression((const xmlChar *)
		"(//table[contains(concat(' ', normalize-space(@class), ' '), ' infobox ')])[1]//img/@src", context);
	if (image != NULL && image->nodesetval != NULL && image->nodesetval->nodeNr > 0) {
		xmlChar *src = xmlNodeGetContent(image->nodesetval->nodeTab[0]);

		if (src != NULL) {
			lrs_reader_take_string(page, "image", lrs_url_resolve(base_url, (const gchar *)src));
			xmlFree(src);
		}
	}
	if (image != NULL)
		xmlXPathFreeObject(image);
	xmlXPathFreeContext(context);
}

static void
on_parsed(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	g_autoptr(GError) parse_error = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(JsonArray) blocks = json_array_new();
	JsonObject *parse;
	JsonObject *page;
	const gchar *html;
	const gchar *host = g_uri_get_host(job->uri);
	const gchar *site = NULL;
	g_autofree gchar *display = NULL;
	g_autoptr(GBytes) html_bytes = NULL;
	xmlDocPtr doc;
	guint i;

	(void)content_type;
	(void)final_url;
	if (body == NULL) {
		lrs_reader_job_fail_fetch(job, "the article", error);
		return;
	}
	root = lrs_reader_parse_json(body, &parse_error);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "mediawiki: %s",
		                    parse_error != NULL ? parse_error->message : "not an object");
		return;
	}
	if (json_object_has_member(json_node_get_object(root), "error")) {
		JsonObject *e = json_object_get_object_member(json_node_get_object(root), "error");

		lrs_reader_job_fail(job, LRS_ERROR_NOT_FOUND, "mediawiki: %s",
		                    lrs_reader_json_string(e, "info") != NULL ? lrs_reader_json_string(e, "info")
		                                                              : "the wiki refused the page");
		return;
	}
	parse = json_object_has_member(json_node_get_object(root), "parse")
		? json_object_get_object_member(json_node_get_object(root), "parse") : NULL;
	html = lrs_reader_json_string(parse, "text");
	if (html == NULL) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "mediawiki: the answer has no page text");
		return;
	}

	/* site name and licence */
	for (i = 0; i < G_N_ELEMENTS(wikimedia); i++) {
		if (lrs_url_host_matches(host, wikimedia[i].domain)) {
			site = wikimedia[i].name;
			break;
		}
	}
	page = lrs_reader_page_new("article", job->adapter->id, site != NULL ? site : host, job->url);
	display = lrs_reader_json_string(parse, "displaytitle") != NULL
		? lrs_text_strip_html(lrs_reader_json_string(parse, "displaytitle")) : NULL;
	lrs_reader_set_string(page, "title", display != NULL ? display : lrs_reader_json_string(parse, "title"));
	if (site != NULL) {
		g_autofree gchar *attribution = g_strdup_printf("%s contributors", site);

		lrs_reader_set_string(page, "license", "CC BY-SA 4.0");
		lrs_reader_set_string(page, "attribution", attribution);
		if (g_strcmp0(site, "Wikipedia") == 0 || g_strcmp0(site, "Wiktionary") == 0) {
			g_autofree gchar *lang = g_strndup(host, strcspn(host, "."));

			if (strlen(lang) <= 3 || strchr(lang, '-') != NULL)
				lrs_reader_set_string(page, "lang", lang);
		}
	}

	/* the infobox, then the article's blocks */
	html_bytes = g_bytes_new(html, strlen(html));
	doc = lrs_reader_parse_html(html_bytes, job->url, "text/html; charset=utf-8");
	if (doc != NULL) {
		xmlNodePtr top = xmlDocGetRootElement(doc);

		read_infobox(doc, page, job->url);
		lrs_reader_blocks_from_node(blocks, top, job->url, skip_classes);
		xmlFreeDoc(doc);
	}
	lrs_reader_page_set_body(page, blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));
	lrs_reader_job_return(job, page);
}

static void
mediawiki_start(
	LrsReaderJob  *job
){
	WikiData *w = g_new0(WikiData, 1);
	g_autofree gchar *origin = lrs_reader_origin(job->uri);
	g_autofree gchar *path = api_path_for(job->config, g_uri_get_host(job->uri));
	g_autofree gchar *api = NULL;

	job->data = w;
	job->data_free = wiki_data_free;
	w->title = title_of(job->uri);
	api = g_strdup_printf("%s%s?action=parse&format=json&formatversion=2&redirects=1"
	                      "&prop=text%%7Cdisplaytitle&disableeditsection=1&disablelimitreport=1&page=%s",
	                      origin, path, w->title);
	w->api = g_steal_pointer(&api);
	lrs_reader_job_fetch(job, w->api, "application/json", on_parsed);
}

const LrsReaderAdapter lrs_reader_adapter_mediawiki = {
	"mediawiki",
	"Wikipedia, its sister projects, ArchWiki, the Gentoo wiki and other MediaWiki sites (parse API)",
	mediawiki_match,
	mediawiki_start,
};
