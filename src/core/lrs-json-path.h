/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-json-path.h - a small dotted path language over json-glib nodes */

#ifndef LRS_JSON_PATH_H
#define LRS_JSON_PATH_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <json-glib/json-glib.h>

G_BEGIN_DECLS

JsonNode *
lrs_json_path_lookup(
	JsonNode     *root,
	const gchar  *path
);

GPtrArray *
lrs_json_path_select(
	JsonNode     *root,
	const gchar  *path
);

gchar *
lrs_json_node_to_text(
	JsonNode  *node
);

gchar *
lrs_json_path_get_text(
	JsonNode     *root,
	const gchar  *path
);

G_END_DECLS

#endif /* LRS_JSON_PATH_H */
