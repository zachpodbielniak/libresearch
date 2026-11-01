/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* index-engine.h - the personal index as a search engine */

#ifndef LRS_INDEX_ENGINE_H
#define LRS_INDEX_ENGINE_H

#include <libresearch.h>

#include "index-store.h"

G_BEGIN_DECLS

#define LRS_INDEX_TYPE_ENGINE (lrs_index_engine_get_type())
G_DECLARE_FINAL_TYPE(LrsIndexEngine, lrs_index_engine, LRS_INDEX, ENGINE, LrsEngine)

LrsEngine *
lrs_index_engine_new(
	LrsIndexStore  *store,
	guint           per_page
);

void
lrs_index_engine_set_store(
	LrsIndexEngine  *self,
	LrsIndexStore   *store
);

G_END_DECLS

#endif /* LRS_INDEX_ENGINE_H */
