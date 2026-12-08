/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-man7.c - Linux manual pages on man7.org */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "config/lrs-config.h"

#include <libxml/xpath.h>
#include <string.h>

/*
 * man7.org/linux/man-pages/manN/NAME.N.html (and "man7=" sites in
 * reader.sites) is the Linux man-pages project rendered to HTML: an h2
 * per section (NAME, SYNOPSIS, DESCRIPTION, ...) followed by <pre> text.
 * The page is fetched and walked; everything before the NAME section
 * (the site's navigation) and from COLOPHON on (the project's boilerplate)
 * is left out. Section text stays preformatted, as a man page reads. The
 * record's kind is "manpage"; the NAME line is its summary.
 */

static const gchar * const skip_classes[] = { "top-link", "nav-bar", "sec-table", "page-top", NULL };

static gboolean
man7_match(
	LrsConfig  *config,
	GUri       *uri
){
	const gchar *host = g_uri_get_host(uri);
	const gchar *path = g_uri_get_path(uri);

	if (g_strcmp0(host, "man7.org") != 0 && g_strcmp0(host, "www.man7.org") != 0 &&
	    !lrs_reader_site_match(config, "man7", host, NULL))
		return FALSE;
	return strstr(path, "/man-pages/man") != NULL && g_str_has_suffix(path, ".html");
}

/* "open.2.html" -> "open(2)" */
static gchar *
page_name(
	GUri  *uri
){
	const gchar *path = g_uri_get_path(uri);
	const gchar *slash = strrchr(path, '/');
	g_autofree gchar *file = g_strdup(slash != NULL ? slash + 1 : path);
	gchar *dot;

	if (g_str_has_suffix(file, ".html"))
		file[strlen(file) - 5] = '\0';
	dot = strrchr(file, '.');
	if (dot == NULL)
		return g_strdup(file);
	*dot = '\0';
	return g_strdup_printf("%s(%s)", file, dot + 1);
}

static void
on_page(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	g_autoptr(JsonArray) all = json_array_new();
	g_autoptr(JsonArray) blocks = json_array_new();
	g_autofree gchar *name = page_name(job->uri);
	JsonObject *page;
	JsonObject *facts;
	xmlDocPtr doc;
	xmlNodePtr root;
	gboolean in_page = FALSE;
	gboolean in_name = FALSE;
	g_autoptr(GString) summary = g_string_new(NULL);
	const gchar *section = strrchr(name, '(');
	guint i;

	if (body == NULL) {
		lrs_reader_job_fail_fetch(job, "the manual page", error);
		return;
	}
	doc = lrs_reader_parse_html(body, final_url != NULL ? final_url : job->url, content_type);
	if (doc == NULL) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "man7: unparseable page");
		return;
	}
	root = xmlDocGetRootElement(doc);
	lrs_reader_blocks_from_node(all, root, job->url, skip_classes);
	xmlFreeDoc(doc);

	/* keep NAME up to COLOPHON; headings lose the "top" link text */
	for (i = 0; i < json_array_get_length(all); i++) {
		JsonObject *block = json_array_get_object_element(all, i);
		const gchar *type = json_object_get_string_member(block, "type");

		if (strcmp(type, "heading") == 0) {
			g_autofree gchar *heading = g_strdup(json_object_get_string_member(block, "text"));
			gchar *top = g_strrstr(heading, " top");

			if (top != NULL && top[4] == '\0')
				*top = '\0';
			g_strstrip(heading);
			if (strcmp(heading, "NAME") == 0)
				in_page = TRUE;
			if (strcmp(heading, "COLOPHON") == 0)
				break;
			in_name = strcmp(heading, "NAME") == 0;
			if (in_page)
				lrs_reader_blocks_add_heading(blocks, 2, heading);
			continue;
		}
		if (!in_page)
			continue;
		if (in_name && json_object_has_member(block, "text"))
			g_string_append_printf(summary, "%s ", json_object_get_string_member(block, "text"));
		json_array_add_element(blocks, json_node_copy(json_array_get_element(all, i)));
	}
	if (json_array_get_length(blocks) == 0) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "man7: no NAME section in the page");
		return;
	}

	page = lrs_reader_page_new("manpage", job->adapter->id, "man7.org", job->url);
	lrs_reader_set_string(page, "title", name);
	lrs_reader_take_string(page, "summary", lrs_reader_clean_text(summary->str));
	lrs_reader_set_string(page, "attribution", "The Linux man-pages project");
	facts = json_object_get_object_member(page, "facts");
	json_object_set_string_member(facts, "page", name);
	if (section != NULL) {
		g_autofree gchar *number = g_strndup(section + 1, strlen(section) - 2);

		json_object_set_string_member(facts, "section", number);
	}
	lrs_reader_page_set_body(page, blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));
	lrs_reader_job_return(job, page);
}

static void
man7_start(
	LrsReaderJob  *job
){
	lrs_reader_job_fetch(job, job->url, "text/html", on_page);
}

const LrsReaderAdapter lrs_reader_adapter_man7 = {
	"man7",
	"Linux manual pages on man7.org, section by section",
	man7_match,
	man7_start,
};
