/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* index-store.h - the personal index: SQLite FTS5 over saved documents */

#ifndef LRS_INDEX_STORE_H
#define LRS_INDEX_STORE_H

#include <libresearch.h>

G_BEGIN_DECLS

#define LRS_INDEX_TYPE_STORE (lrs_index_store_get_type())
G_DECLARE_FINAL_TYPE(LrsIndexStore, lrs_index_store, LRS_INDEX, STORE, GObject)

/**
 * LrsIndexOrigin:
 * @LRS_INDEX_ORIGIN_AUTO: saved because libresearch read the page
 * @LRS_INDEX_ORIGIN_SAVE: saved on purpose (the "save" button,
 *   `libresearch index add`); never pruned by age or count
 *
 * Why a document is in the index.
 */
typedef enum
{
	LRS_INDEX_ORIGIN_AUTO,
	LRS_INDEX_ORIGIN_SAVE
} LrsIndexOrigin;

LrsIndexStore *
lrs_index_store_open(
	const gchar  *path,
	GError      **error
);

const gchar *
lrs_index_store_get_path(
	LrsIndexStore  *self
);

gboolean
lrs_index_store_put(
	LrsIndexStore   *self,
	const gchar     *source,
	const gchar     *uri,
	const gchar     *title,
	const gchar     *description,
	const gchar     *body,
	LrsIndexOrigin   origin,
	GError         **error
);

gboolean
lrs_index_store_has(
	LrsIndexStore  *self,
	const gchar    *uri
);

LrsExtractResult *
lrs_index_store_get(
	LrsIndexStore  *self,
	const gchar    *uri,
	gint64          max_age_seconds
);

GPtrArray *
lrs_index_store_search(
	LrsIndexStore  *self,
	const gchar    *text,
	guint           limit,
	guint           offset,
	GError        **error
);

gint
lrs_index_store_forget(
	LrsIndexStore  *self,
	const gchar    *target,
	GError        **error
);

gint
lrs_index_store_purge(
	LrsIndexStore  *self,
	GError        **error
);

gint
lrs_index_store_prune(
	LrsIndexStore  *self,
	gint64          max_age_seconds,
	gint64          max_documents,
	GError        **error
);

gint64
lrs_index_store_count(
	LrsIndexStore   *self,
	gint64          *out_saved
);

gchar *
lrs_index_store_match_query(
	const gchar  *text
);

G_END_DECLS

#endif /* LRS_INDEX_STORE_H */
