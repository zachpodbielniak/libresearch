/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-search-service.h - the one search operation every surface calls */

#ifndef LRS_SEARCH_SERVICE_H
#define LRS_SEARCH_SERVICE_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <gio/gio.h>
#include "lrs-types.h"
#include "core/lrs-context.h"

G_BEGIN_DECLS

#define LRS_TYPE_SEARCH_SERVICE (lrs_search_service_get_type())
G_DECLARE_FINAL_TYPE(LrsSearchService, lrs_search_service, LRS, SEARCH_SERVICE, GObject)

LrsSearchService *
lrs_search_service_new(
	LrsContext  *context
);

LrsContext *
lrs_search_service_get_context(
	LrsSearchService  *self
);

void
lrs_search_service_search_async(
	LrsSearchService     *self,
	LrsQuery             *query,
	LrsLens              *lens,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

LrsSearchResponse *
lrs_search_service_search_finish(
	LrsSearchService  *self,
	GAsyncResult      *result,
	GError           **error
);

LrsSearchResponse *
lrs_search_service_search_sync(
	LrsSearchService  *self,
	LrsQuery          *query,
	LrsLens           *lens,
	GCancellable      *cancellable,
	GError           **error
);

GPtrArray *
lrs_search_service_select_engines(
	LrsSearchService  *self,
	LrsQuery          *query,
	GPtrArray         *out_skipped
);

G_END_DECLS

#endif /* LRS_SEARCH_SERVICE_H */
