/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-private.h - the adapter contract and record helpers */

#ifndef LRS_READER_PRIVATE_H
#define LRS_READER_PRIVATE_H

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <libxml/HTMLparser.h>
#include "lrs-types.h"
#include "reader/lrs-reader.h"

G_BEGIN_DECLS

/*
 * An adapter turns one family of pages into a page_content record:
 *
 *   match(config, uri)  cheap, offline: does this adapter read @uri?
 *   start(job)          fetch what it needs with lrs_reader_job_fetch()
 *                       (every request goes through the SSRF guard) and
 *                       finish with lrs_reader_job_return() or _fail().
 *
 * Adapters never keep HTML: page text becomes "blocks" (paragraph,
 * heading, list, code, quote, table, image), which renderers escape;
 * the links in it are listed beside the text.
 */

typedef struct _LrsReaderJob LrsReaderJob;

typedef struct
{
	const gchar   *id;
	const gchar   *description;
	gboolean     (*match)(LrsConfig *config, GUri *uri);
	void         (*start)(LrsReaderJob *job);
} LrsReaderAdapter;

/**
 * LrsReaderFetchFunc:
 * @job: the job
 * @body: (nullable): the body, %NULL when @error is set
 * @content_type: (nullable): its media type
 * @final_url: (nullable): the URL after redirects
 * @error: (nullable): why the fetch failed
 *
 * Called when a fetch started with lrs_reader_job_fetch() completes. The
 * callee must continue the job: fetch again, return or fail.
 */
typedef void (*LrsReaderFetchFunc)(LrsReaderJob  *job,
                                   GBytes        *body,
                                   const gchar   *content_type,
                                   const gchar   *final_url,
                                   const GError  *error);

struct _LrsReaderJob
{
	GTask                   *task;
	LrsContext              *context;    /* borrowed: the task's source object */
	LrsConfig               *config;     /* borrowed: the context's */
	const LrsReaderAdapter  *adapter;
	gchar                   *url;
	GUri                    *uri;
	LrsReaderFlags           flags;
	gpointer                 data;       /* the adapter's state */
	GDestroyNotify           data_free;
};

/* the adapters, in match order (generic last) */
extern const LrsReaderAdapter lrs_reader_adapter_mediawiki;
extern const LrsReaderAdapter lrs_reader_adapter_stackexchange;
extern const LrsReaderAdapter lrs_reader_adapter_forge;
extern const LrsReaderAdapter lrs_reader_adapter_arxiv;
extern const LrsReaderAdapter lrs_reader_adapter_man7;
extern const LrsReaderAdapter lrs_reader_adapter_mdn;
extern const LrsReaderAdapter lrs_reader_adapter_reddit;
extern const LrsReaderAdapter lrs_reader_adapter_recipe;
extern const LrsReaderAdapter lrs_reader_adapter_generic;

/* ------------------------------------------------------------------------ */
/* Jobs                                                                     */
/* ------------------------------------------------------------------------ */

void
lrs_reader_job_fetch(
	LrsReaderJob        *job,
	const gchar         *url,
	const gchar         *accept,
	LrsReaderFetchFunc   callback
);

void
lrs_reader_job_return(
	LrsReaderJob  *job,
	JsonObject    *page
);

void
lrs_reader_job_fail(
	LrsReaderJob  *job,
	gint           code,
	const gchar   *format,
	...
) G_GNUC_PRINTF(3, 4);

void
lrs_reader_job_fail_fetch(
	LrsReaderJob  *job,
	const gchar   *what,
	const GError  *error
);

gboolean
lrs_reader_host_in(
	const gchar          *host,
	const gchar * const  *domains
);

gboolean
lrs_reader_site_match(
	LrsConfig    *config,
	const gchar  *adapter,
	const gchar  *host,
	gchar       **out_path
);

gchar *
lrs_reader_origin(
	GUri  *uri
);

gboolean
lrs_reader_config_host_in(
	LrsConfig    *config,
	const gchar  *key,
	const gchar  *host
);

/* ------------------------------------------------------------------------ */
/* Records                                                                  */
/* ------------------------------------------------------------------------ */

JsonObject *
lrs_reader_page_new(
	const gchar  *kind,
	const gchar  *adapter,
	const gchar  *site,
	const gchar  *url
);

void
lrs_reader_set_string(
	JsonObject   *object,
	const gchar  *name,
	const gchar  *value
);

void
lrs_reader_take_string(
	JsonObject   *object,
	const gchar  *name,
	gchar        *value
);

void
lrs_reader_page_set_body(
	JsonObject  *page,
	JsonArray   *blocks,
	guint        max_blocks
);

JsonNode *
lrs_reader_parse_json(
	GBytes   *body,
	GError  **error
);

const gchar *
lrs_reader_json_string(
	JsonObject   *object,
	const gchar  *name
);

gchar *
lrs_reader_epoch_to_iso(
	gint64  seconds
);

gchar *
lrs_reader_clean_text(
	const gchar  *text
);

/* ------------------------------------------------------------------------ */
/* Blocks                                                                   */
/* ------------------------------------------------------------------------ */

void
lrs_reader_blocks_add_paragraph(
	JsonArray    *blocks,
	const gchar  *text
);

void
lrs_reader_blocks_add_heading(
	JsonArray    *blocks,
	guint         level,
	const gchar  *text
);

void
lrs_reader_blocks_add_code(
	JsonArray    *blocks,
	const gchar  *lang,
	const gchar  *text
);

void
lrs_reader_blocks_add_list(
	JsonArray  *blocks,
	gboolean    ordered,
	GPtrArray  *items
);

void
lrs_reader_blocks_add_image(
	JsonArray    *blocks,
	const gchar  *src,
	const gchar  *alt
);

void
lrs_reader_blocks_from_node(
	JsonArray            *blocks,
	xmlNodePtr            node,
	const gchar          *base_url,
	const gchar * const  *skip_classes
);

void
lrs_reader_blocks_from_html(
	JsonArray            *blocks,
	const gchar          *html,
	gssize                length,
	const gchar          *base_url,
	const gchar * const  *skip_classes
);

void
lrs_reader_blocks_from_markdown(
	JsonArray    *blocks,
	const gchar  *markdown,
	const gchar  *base_url,
	const gchar  *link_base,
	const gchar  *link_root
);

gchar *
lrs_reader_blocks_first_text(
	JsonArray  *blocks,
	glong       max_chars
);

gchar *
lrs_reader_node_text(
	xmlNodePtr  node
);

gboolean
lrs_reader_node_has_class(
	xmlNodePtr   node,
	const gchar  *klass
);

xmlDocPtr
lrs_reader_parse_html(
	GBytes       *body,
	const gchar  *url,
	const gchar  *content_type
);

/* schema.org: the first JSON-LD object of @type (searching @graph and
 * arrays), or NULL; the result is a new reference */
JsonNode *
lrs_reader_find_json_ld(
	xmlDocPtr     doc,
	const gchar  *type
);

gchar *
lrs_reader_json_ld_text(
	JsonNode  *node
);

gchar *
lrs_reader_iso_duration_text(
	const gchar  *duration
);

G_END_DECLS

#endif /* LRS_READER_PRIVATE_H */
