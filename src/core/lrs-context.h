/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-context.h - the composition root shared by every surface */

#ifndef LRS_CONTEXT_H
#define LRS_CONTEXT_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include "lrs-types.h"
#include "config/lrs-config.h"
#include "cache/lrs-cache.h"
#include "net/lrs-http-client.h"
#include "engine/lrs-engine.h"
#include <lql.h>
#include "engine/lrs-engine-health.h"
#include "bang/lrs-bang-table.h"
#include "lens/lrs-lens.h"
#include "module/lrs-module-manager.h"
#include "extract/lrs-extractor.h"

G_BEGIN_DECLS

#define LRS_TYPE_CONTEXT (lrs_context_get_type())
G_DECLARE_FINAL_TYPE(LrsContext, lrs_context, LRS, CONTEXT, GObject)

/**
 * LrsContextFlags:
 * @LRS_CONTEXT_NONE: default behaviour
 * @LRS_CONTEXT_NO_MODULES: do not load modules or script plugins
 * @LRS_CONTEXT_NO_USER_ENGINES: ignore user/extra engine directories
 *   (built-in and configured engines only; used by hermetic tests)
 *
 * Construction flags for lrs_context_new().
 */
typedef enum
{
	LRS_CONTEXT_NONE             = 0,
	LRS_CONTEXT_NO_MODULES       = 1 << 0,
	LRS_CONTEXT_NO_USER_ENGINES  = 1 << 1
} LrsContextFlags;

LrsConfig *
lrs_context_load_config(
	const gchar          *explicit_path,
	const gchar * const  *overrides,
	GError              **error
);

LrsContext *
lrs_context_new(
	LrsConfig        *config,
	LrsContext       *previous,
	LrsContextFlags   flags,
	GError          **error
);

LrsConfig *
lrs_context_get_config(
	LrsContext  *self
);

LrsHttpClient *
lrs_context_get_http_client(
	LrsContext  *self
);

LrsCache *
lrs_context_get_cache(
	LrsContext  *self
);

LrsEngineHealth *
lrs_context_get_health(
	LrsContext  *self
);

LrsBangTable *
lrs_context_get_bangs(
	LrsContext  *self
);

LrsLens *
lrs_context_get_lens(
	LrsContext  *self
);

LrsModuleManager *
lrs_context_get_modules(
	LrsContext  *self
);

LqlEnvironment *
lrs_context_get_lql_environment(
	LrsContext  *self
);

GPtrArray *
lrs_context_list_engines(
	LrsContext  *self
);

LrsEngine *
lrs_context_get_engine(
	LrsContext   *self,
	const gchar  *engine_id
);

gboolean
lrs_context_add_engine(
	LrsContext  *self,
	LrsEngine   *engine,
	GError     **error
);

GPtrArray *
lrs_context_get_infobox_providers(
	LrsContext  *self
);

void
lrs_context_add_infobox_provider(
	LrsContext  *self,
	GObject     *provider
);

const gchar * const *
lrs_context_get_warnings(
	LrsContext  *self
);

void
lrs_context_autocomplete_async(
	LrsContext           *self,
	const gchar          *text,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

GPtrArray *
lrs_context_autocomplete_finish(
	LrsContext    *self,
	GAsyncResult  *result,
	GError       **error
);

void
lrs_context_fetch_async(
	LrsContext           *self,
	const gchar          *url,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

void
lrs_context_fetch_archive_async(
	LrsContext           *self,
	const gchar          *url,
	LrsFetchArchive       mode,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

LrsExtractResult *
lrs_context_fetch_archive_finish(
	LrsContext    *self,
	GAsyncResult  *result,
	GError       **error
);

LrsExtractResult *
lrs_context_fetch_finish(
	LrsContext    *self,
	GAsyncResult  *result,
	GError       **error
);

void
lrs_context_emit_page_read(
	LrsContext        *self,
	LrsExtractResult  *page
);

G_END_DECLS

#endif /* LRS_CONTEXT_H */
