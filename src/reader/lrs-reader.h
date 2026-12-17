/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader.h - structured content of well-known pages (page_content) */

#ifndef LRS_READER_H
#define LRS_READER_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/**
 * LRS_READER_SCHEMA:
 *
 * The "schema" member of every page_content record.
 */
#define LRS_READER_SCHEMA "libresearch.page/1"

/**
 * LrsReaderFlags:
 * @LRS_READER_FLAG_NONE: only pages a site adapter knows
 * @LRS_READER_FLAG_ANY_PAGE: read pages no site adapter knows too, from
 *   their schema.org data or their readable text (the reader view and
 *   `read "url"`; never for search rows)
 * @LRS_READER_FLAG_NO_CACHE: ignore a cached record and read the page again
 *
 * How lrs_reader_read_async() treats a URL.
 */
typedef enum
{
	LRS_READER_FLAG_NONE     = 0,
	LRS_READER_FLAG_ANY_PAGE = 1 << 0,
	LRS_READER_FLAG_NO_CACHE = 1 << 1
} LrsReaderFlags;

GType lrs_reader_flags_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_READER_FLAGS (lrs_reader_flags_get_type())

const gchar *
lrs_reader_match(
	LrsConfig    *config,
	const gchar  *url
);

gboolean
lrs_reader_can_read(
	LrsConfig    *config,
	const gchar  *url
);

GPtrArray *
lrs_reader_list_adapters(void);

const gchar *
lrs_reader_adapter_describe(
	const gchar  *id
);

void
lrs_reader_read_async(
	LrsContext           *context,
	const gchar          *url,
	LrsReaderFlags        flags,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

JsonNode *
lrs_reader_read_finish(
	LrsContext    *context,
	GAsyncResult  *result,
	GError       **error
);

/**
 * LrsReaderUrlFunc:
 * @url: an absolute http(s) URL from a page record
 * @user_data: the data given with the function
 *
 * Rewrites a URL a rendered page will load or link to, for example an
 * image through the instance's /proxy, or a link to a page the reader
 * knows into the instance's /read.
 *
 * Returns: (transfer full) (nullable): the URL to use; %NULL leaves an
 *   image out, and a link leading to the original page
 */
typedef gchar *(*LrsReaderUrlFunc)(const gchar *url, gpointer user_data);

gchar *
lrs_reader_render_html(
	JsonNode          *page,
	LrsReaderUrlFunc   image_url,
	gpointer           user_data
);

gchar *
lrs_reader_render_html_full(
	JsonNode          *page,
	LrsReaderUrlFunc   image_url,
	LrsReaderUrlFunc   link_url,
	gpointer           user_data
);

gchar *
lrs_reader_render_org(
	JsonNode  *page
);

gchar *
lrs_reader_render_text(
	JsonNode  *page
);

G_END_DECLS

#endif /* LRS_READER_H */
