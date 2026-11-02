/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-serialize.h - the output formats shared by the CLI and the REST API */

#ifndef LRS_SERIALIZE_H
#define LRS_SERIALIZE_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <json-glib/json-glib.h>
#include "lrs-types.h"
#include "model/lrs-model.h"
#include "engine/lrs-engine-health.h"
#include "bang/lrs-bang-table.h"

G_BEGIN_DECLS

/**
 * LRS_SEARCH_SCHEMA:
 *
 * The schema identifier in every search document. A breaking change to
 * the document bumps the number.
 */
#define LRS_SEARCH_SCHEMA "libresearch.search/1"

gboolean
lrs_serialize_validate_fields(
	const gchar * const  *fields,
	GError              **error
);

JsonNode *
lrs_result_to_json(
	const LrsResult      *result,
	const gchar * const  *fields
);

JsonNode *
lrs_infobox_to_json(
	const LrsInfobox  *infobox
);

JsonNode *
lrs_search_response_to_json(
	const LrsSearchResponse  *response,
	const gchar * const      *fields
);

LrsSearchResponse *
lrs_search_response_from_json(
	JsonNode  *node,
	GError   **error
);

JsonNode *
lrs_search_response_to_searxng_json(
	const LrsSearchResponse  *response
);

JsonNode *
lrs_engines_to_json(
	GPtrArray        *engines,
	LrsEngineHealth  *health
);

JsonNode *
lrs_bangs_to_json(
	GPtrArray  *bangs
);

JsonNode *
lrs_engine_status_to_json(
	const LrsEngineStatus  *status
);

JsonNode *
lrs_error_to_json(
	const GError  *error
);

gchar *
lrs_json_to_string(
	JsonNode  *node,
	gboolean   pretty
);

gchar *
lrs_json_to_yaml(
	JsonNode  *node
);

gchar *
lrs_serialize_response(
	const LrsSearchResponse  *response,
	LrsOutputFormat           format,
	const gchar * const      *fields,
	const gchar              *self_url
);

gchar *
lrs_serialize_plain(
	const LrsSearchResponse  *response,
	const gchar * const      *fields,
	gboolean                  color
);

G_END_DECLS

#endif /* LRS_SERIALIZE_H */
