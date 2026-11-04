/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lql-research.h - the research command's table as a document */

#ifndef LRS_LQL_RESEARCH_H
#define LRS_LQL_RESEARCH_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <lql.h>

G_BEGIN_DECLS

/**
 * LRS_LQL_RESEARCH_COMMAND:
 *
 * The LQL source command the research module adds.
 */
#define LRS_LQL_RESEARCH_COMMAND "research"

/**
 * LrsResearchFormat:
 * @LRS_RESEARCH_FORMAT_TEXT: the answer, then the numbered sources
 * @LRS_RESEARCH_FORMAT_MARKDOWN: a Markdown document, citations linked
 * @LRS_RESEARCH_FORMAT_ORG: an org-mode document, citations as org links
 * @LRS_RESEARCH_FORMAT_JSON: the "libresearch.research/1" document
 * @LRS_RESEARCH_FORMAT_YAML: the same document in YAML
 *
 * How a research answer is written out.
 */
typedef enum
{
	LRS_RESEARCH_FORMAT_TEXT = 0,
	LRS_RESEARCH_FORMAT_MARKDOWN,
	LRS_RESEARCH_FORMAT_ORG,
	LRS_RESEARCH_FORMAT_JSON,
	LRS_RESEARCH_FORMAT_YAML
} LrsResearchFormat;

gboolean
lrs_research_format_from_string(
	const gchar        *text,
	LrsResearchFormat  *out
);

const gchar *
lrs_research_format_content_type(
	LrsResearchFormat  format
);

gboolean
lrs_lql_table_is_research(
	LqlTable  *table
);

gchar *
lrs_lql_research_build_query(
	const gchar  *question,
	gint          pages,
	gboolean      deep
);

JsonNode *
lrs_lql_research_to_json(
	LqlTable  *table
);

LqlTable *
lrs_lql_research_table_from_json(
	JsonNode  *node,
	GError   **error
);

gchar *
lrs_lql_research_format(
	LqlTable           *table,
	LrsResearchFormat   format,
	GError            **error
);

gchar *
lrs_lql_research_plain_answer(
	LqlTable  *table
);

G_END_DECLS

#endif /* LRS_LQL_RESEARCH_H */
