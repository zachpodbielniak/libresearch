/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-mdn.c - MDN Web Docs through their index.json */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "config/lrs-config.h"

#include <string.h>

/*
 * Every MDN document (developer.mozilla.org/LOCALE/docs/...) has its
 * content as JSON at the same URL plus /index.json:
 *
 *   {"doc": {"title", "summary", "locale", "modified",
 *            "body": [{"type": "prose", "value": {"title", "content", "isH3"}},
 *                     {"type": "browser_compatibility", ...}, ...]}}
 *
 * Prose sections become blocks (headings from their titles, HTML content
 * through the sanitizer, code languages from "brush: js" classes). The
 * compatibility tables and specification lists are left as a note that
 * points at the page. MDN prose is CC BY-SA 2.5, by Mozilla Contributors.
 */

static gboolean
mdn_match(
	LrsConfig  *config,
	GUri       *uri
){
	const gchar *host = g_uri_get_host(uri);

	if (g_strcmp0(host, "developer.mozilla.org") != 0 && !lrs_reader_site_match(config, "mdn", host, NULL))
		return FALSE;
	return strstr(g_uri_get_path(uri), "/docs/") != NULL;
}

static void
on_index(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	g_autoptr(GError) parse_error = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(JsonArray) blocks = json_array_new();
	JsonObject *doc = NULL;
	JsonArray *sections = NULL;
	JsonObject *page;
	gboolean noted = FALSE;
	guint i;

	(void)content_type;
	(void)final_url;
	if (body == NULL) {
		lrs_reader_job_fail_fetch(job, "the document", error);
		return;
	}
	root = lrs_reader_parse_json(body, &parse_error);
	if (root != NULL && JSON_NODE_HOLDS_OBJECT(root) && json_object_has_member(json_node_get_object(root), "doc"))
		doc = json_object_get_object_member(json_node_get_object(root), "doc");
	if (doc != NULL && json_object_has_member(doc, "body") && JSON_NODE_HOLDS_ARRAY(json_object_get_member(doc, "body")))
		sections = json_object_get_array_member(doc, "body");
	if (sections == NULL) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "mdn: %s",
		                    parse_error != NULL ? parse_error->message : "no document body in index.json");
		return;
	}

	for (i = 0; i < json_array_get_length(sections); i++) {
		JsonObject *section = json_array_get_object_element(sections, i);
		JsonObject *value = section != NULL && json_object_has_member(section, "value") &&
			JSON_NODE_HOLDS_OBJECT(json_object_get_member(section, "value"))
			? json_object_get_object_member(section, "value") : NULL;
		const gchar *type = lrs_reader_json_string(section, "type");
		const gchar *title = lrs_reader_json_string(value, "title");

		if (value == NULL)
			continue;
		if (title != NULL)
			lrs_reader_blocks_add_heading(blocks, json_object_get_boolean_member_with_default(value, "isH3", FALSE)
			                              ? 3 : 2, title);
		if (g_strcmp0(type, "prose") == 0) {
			lrs_reader_blocks_from_html(blocks, lrs_reader_json_string(value, "content"), -1, job->url, NULL);
		} else if (!noted && (g_strcmp0(type, "browser_compatibility") == 0 || g_strcmp0(type, "specifications") == 0)) {
			lrs_reader_blocks_add_paragraph(blocks, "Browser compatibility and specification tables are on the original page.");
			noted = TRUE;
		}
	}

	page = lrs_reader_page_new("article", job->adapter->id, "MDN Web Docs", job->url);
	lrs_reader_set_string(page, "title", lrs_reader_json_string(doc, "title"));
	lrs_reader_set_string(page, "lang", lrs_reader_json_string(doc, "locale"));
	lrs_reader_set_string(page, "updated", lrs_reader_json_string(doc, "modified"));
	lrs_reader_set_string(page, "summary", lrs_reader_json_string(doc, "summary"));
	lrs_reader_set_string(page, "license", "CC BY-SA 2.5");
	lrs_reader_set_string(page, "attribution", "Mozilla Contributors");
	lrs_reader_page_set_body(page, blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));
	lrs_reader_job_return(job, page);
}

static void
mdn_start(
	LrsReaderJob  *job
){
	g_autofree gchar *origin = lrs_reader_origin(job->uri);
	g_autofree gchar *path = g_strdup(g_uri_get_path(job->uri));
	g_autofree gchar *url = NULL;

	if (g_str_has_suffix(path, "/"))
		path[strlen(path) - 1] = '\0';
	url = g_strdup_printf("%s%s/index.json", origin, path);
	lrs_reader_job_fetch(job, url, "application/json", on_index);
}

const LrsReaderAdapter lrs_reader_adapter_mdn = {
	"mdn",
	"MDN Web Docs (developer.mozilla.org) from each document's index.json",
	mdn_match,
	mdn_start,
};
