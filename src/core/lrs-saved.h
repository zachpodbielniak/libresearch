/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-saved.h - saved LQL queries and their feed history */

#ifndef LRS_SAVED_H
#define LRS_SAVED_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include "config/lrs-config.h"
#include "lql/lrs-lql.h"

G_BEGIN_DECLS

/* the document schema of the saved-queries file */
#define LRS_SAVED_SCHEMA "libresearch.saved/1"

/* the longest saved-query name */
#define LRS_SAVED_NAME_MAX (64)

typedef struct _LrsSavedQuery LrsSavedQuery;

/**
 * LrsSavedQuery:
 * @name: the query's name: 1 to %LRS_SAVED_NAME_MAX of a-z, 0-9, "-" and
 *   "_", starting with a letter or digit
 * @query: the LQL text, as saved
 * @description: (nullable): a note about the query
 * @created: when it was saved, microseconds since the epoch (UTC)
 * @updated: when it was last changed, microseconds since the epoch (UTC)
 * @key: the feed key: 32 hex characters that /feeds/NAME?key= must carry
 * @seen: (element-type utf8 gint64): feed history, guid -> pointer to the
 *   microseconds (UTC) the row was first seen
 *
 * One saved query. Values are copies of the file's contents; change the
 * file with lrs_saved_add(), lrs_saved_remove() and lrs_saved_record().
 */
struct _LrsSavedQuery
{
	gchar       *name;
	gchar       *query;
	gchar       *description;
	gint64       created;
	gint64       updated;
	gchar       *key;
	GHashTable  *seen;

	/*< private >*/
	gint         ref_count;
};

GType lrs_saved_query_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_SAVED_QUERY (lrs_saved_query_get_type())

LrsSavedQuery *
lrs_saved_query_ref(
	LrsSavedQuery  *self
);

void
lrs_saved_query_unref(
	LrsSavedQuery  *self
);

gboolean
lrs_saved_query_key_matches(
	const LrsSavedQuery  *self,
	const gchar          *key
);

gboolean
lrs_saved_name_is_valid(
	const gchar  *name
);

gchar *
lrs_saved_default_path(
	LrsConfig  *config
);

GPtrArray *
lrs_saved_list(
	const gchar  *path,
	GError      **error
);

LrsSavedQuery *
lrs_saved_lookup(
	const gchar  *path,
	const gchar  *name,
	GError      **error
);

LrsSavedQuery *
lrs_saved_add(
	const gchar  *path,
	const gchar  *name,
	const gchar  *query,
	const gchar  *description,
	gboolean      replace,
	guint         max_queries,
	GError      **error
);

gboolean
lrs_saved_remove(
	const gchar  *path,
	const gchar  *name,
	GError      **error
);

LrsSavedQuery *
lrs_saved_record(
	const gchar         *path,
	const gchar         *name,
	const LrsLqlResult  *result,
	guint                max_seen,
	GError             **error
);

gchar *
lrs_saved_feed(
	const LrsSavedQuery  *self,
	const LrsLqlResult   *result,
	const gchar          *link
);

JsonNode *
lrs_saved_query_to_json(
	const LrsSavedQuery  *self,
	const gchar          *feed_url
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsSavedQuery, lrs_saved_query_unref)

G_END_DECLS

#endif /* LRS_SAVED_H */
