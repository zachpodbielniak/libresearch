/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-extractor.h - readable text from fetched HTML pages */

#ifndef LRS_EXTRACTOR_H
#define LRS_EXTRACTOR_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <json-glib/json-glib.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/**
 * LrsExtractResult:
 * @url: the final URL (after redirects)
 * @title: (nullable): the document title
 * @description: (nullable): the meta description
 * @text: readable text, paragraphs separated by blank lines
 * @content_type: (nullable): the response media type
 * @truncated: @text was cut at the configured limit
 * @length: number of characters in @text
 * @archive_url: (nullable): the Wayback Machine snapshot the text came
 *   from, when the live page was not used; %NULL for the live page
 * @archived_at: (nullable): when that snapshot was taken (ISO 8601, UTC)
 *
 * The result of fetching and extracting one page.
 */
struct _LrsExtractResult
{
	gchar     *url;
	gchar     *title;
	gchar     *description;
	gchar     *text;
	gchar     *content_type;
	gboolean   truncated;
	glong      length;
	gchar     *archive_url;
	gchar     *archived_at;

	/*< private >*/
	gint       ref_count;
};

GType lrs_extract_result_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_EXTRACT_RESULT (lrs_extract_result_get_type())

LrsExtractResult *
lrs_extract_result_new(
	const gchar  *url
);

LrsExtractResult *
lrs_extract_result_ref(
	LrsExtractResult  *self
);

void
lrs_extract_result_unref(
	LrsExtractResult  *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsExtractResult, lrs_extract_result_unref)

LrsExtractResult *
lrs_extractor_extract(
	const gchar  *url,
	GBytes       *body,
	const gchar  *content_type,
	glong         max_chars,
	GError      **error
);

JsonNode *
lrs_extract_result_to_json(
	const LrsExtractResult  *self
);

G_END_DECLS

#endif /* LRS_EXTRACTOR_H */
