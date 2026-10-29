/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-interfaces.h - extension points implemented by modules */

#ifndef LRS_INTERFACES_H
#define LRS_INTERFACES_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <gio/gio.h>
#include "lrs-types.h"
#include "model/lrs-model.h"
#include "net/lrs-http-client.h"
#include "cache/lrs-cache.h"

G_BEGIN_DECLS

/* ------------------------------------------------------------------------ */
/* LrsInfoboxProvider: collector, one infobox per matching provider         */
/* ------------------------------------------------------------------------ */

#define LRS_TYPE_INFOBOX_PROVIDER (lrs_infobox_provider_get_type())
G_DECLARE_INTERFACE(LrsInfoboxProvider, lrs_infobox_provider, LRS, INFOBOX_PROVIDER, GObject)

/**
 * LrsInfoboxProviderInterface:
 * @parent_iface: the parent interface
 * @get_id: stable provider id; required
 * @matches: cheap check whether the query is for this provider; required
 * @compute: synchronous local answer; used when @fetch_async is absent
 * @fetch_async: asynchronous answer that may use the network
 * @fetch_finish: completes @fetch_async
 *
 * An instant-answer provider. Providers must not block in @matches or
 * @compute; anything involving I/O belongs in @fetch_async, which gets
 * the shared HTTP client (and cache, when enabled).
 */
struct _LrsInfoboxProviderInterface
{
	GTypeInterface parent_iface;

	const gchar *  (*get_id)       (LrsInfoboxProvider   *self);
	gboolean       (*matches)      (LrsInfoboxProvider   *self,
	                                LrsQuery             *query);
	LrsInfobox *   (*compute)      (LrsInfoboxProvider   *self,
	                                LrsQuery             *query,
	                                GError              **error);
	void           (*fetch_async)  (LrsInfoboxProvider   *self,
	                                LrsHttpClient        *http,
	                                LrsCache             *cache,
	                                LrsQuery             *query,
	                                GCancellable         *cancellable,
	                                GAsyncReadyCallback   callback,
	                                gpointer              user_data);
	LrsInfobox *   (*fetch_finish) (LrsInfoboxProvider   *self,
	                                GAsyncResult         *result,
	                                GError              **error);
};

const gchar *
lrs_infobox_provider_get_id(
	LrsInfoboxProvider  *self
);

gboolean
lrs_infobox_provider_matches(
	LrsInfoboxProvider  *self,
	LrsQuery            *query
);

void
lrs_infobox_provider_fetch_async(
	LrsInfoboxProvider   *self,
	LrsHttpClient        *http,
	LrsCache             *cache,
	LrsQuery             *query,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

LrsInfobox *
lrs_infobox_provider_fetch_finish(
	LrsInfoboxProvider  *self,
	GAsyncResult        *result,
	GError             **error
);

/* ------------------------------------------------------------------------ */
/* LrsEngineProvider: collector, contributes engines                        */
/* ------------------------------------------------------------------------ */

#define LRS_TYPE_ENGINE_PROVIDER (lrs_engine_provider_get_type())
G_DECLARE_INTERFACE(LrsEngineProvider, lrs_engine_provider, LRS, ENGINE_PROVIDER, GObject)

/**
 * LrsEngineProviderInterface:
 * @parent_iface: the parent interface
 * @get_engines: returns new engine instances; required
 *
 * Contributes engines implemented in C (or crispy) code. An engine whose
 * id matches a built-in replaces it.
 */
struct _LrsEngineProviderInterface
{
	GTypeInterface parent_iface;

	GPtrArray *  (*get_engines)  (LrsEngineProvider  *self);
};

GPtrArray *
lrs_engine_provider_get_engines(
	LrsEngineProvider  *self
);

/* ------------------------------------------------------------------------ */
/* LrsQueryRewriter: transform, in priority order                           */
/* ------------------------------------------------------------------------ */

#define LRS_TYPE_QUERY_REWRITER (lrs_query_rewriter_get_type())
G_DECLARE_INTERFACE(LrsQueryRewriter, lrs_query_rewriter, LRS, QUERY_REWRITER, GObject)

/**
 * LrsQueryRewriterInterface:
 * @parent_iface: the parent interface
 * @rewrite: returns replacement text, or %NULL to leave it; required
 *
 * Rewrites the query text before bangs and engine selection. Each
 * rewriter sees the previous one's output.
 */
struct _LrsQueryRewriterInterface
{
	GTypeInterface parent_iface;

	gchar *  (*rewrite)  (LrsQueryRewriter  *self,
	                      LrsQuery          *query);
};

gchar *
lrs_query_rewriter_rewrite(
	LrsQueryRewriter  *self,
	LrsQuery          *query
);

/* ------------------------------------------------------------------------ */
/* LrsResultFilter: transform, in priority order                            */
/* ------------------------------------------------------------------------ */

#define LRS_TYPE_RESULT_FILTER (lrs_result_filter_get_type())
G_DECLARE_INTERFACE(LrsResultFilter, lrs_result_filter, LRS, RESULT_FILTER, GObject)

/**
 * LrsResultFilterInterface:
 * @parent_iface: the parent interface
 * @filter: edits the merged results in place, synchronously
 * @filter_async: edits the merged results in place, asynchronously (for
 *   a filter that asks a network service); preferred over @filter
 * @filter_finish: finishes @filter_async; %FALSE with an error leaves the
 *   search going with whatever the filter did so far
 *
 * Runs after merging and lenses, before the final sort. A filter may
 * remove results, change fields or adjust scores; results it adds must
 * be fully formed (http(s) URL, title, engines). Implement @filter or the
 * @filter_async / @filter_finish pair; an async filter must not touch
 * @results after it completes.
 */
struct _LrsResultFilterInterface
{
	GTypeInterface parent_iface;

	void      (*filter)         (LrsResultFilter      *self,
	                             LrsQuery             *query,
	                             GPtrArray            *results);
	void      (*filter_async)   (LrsResultFilter      *self,
	                             LrsQuery             *query,
	                             GPtrArray            *results,
	                             GCancellable         *cancellable,
	                             GAsyncReadyCallback   callback,
	                             gpointer              user_data);
	gboolean  (*filter_finish)  (LrsResultFilter      *self,
	                             GAsyncResult         *result,
	                             GError              **error);

	/*< private >*/
	gpointer padding[6];
};

void
lrs_result_filter_filter(
	LrsResultFilter  *self,
	LrsQuery         *query,
	GPtrArray        *results
);

void
lrs_result_filter_filter_async(
	LrsResultFilter      *self,
	LrsQuery             *query,
	GPtrArray            *results,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

gboolean
lrs_result_filter_filter_finish(
	LrsResultFilter  *self,
	GAsyncResult     *result,
	GError          **error
);

/* ------------------------------------------------------------------------ */
/* LrsThemeProvider: collector, contributes web UI themes                   */
/* ------------------------------------------------------------------------ */

#define LRS_TYPE_THEME_PROVIDER (lrs_theme_provider_get_type())
G_DECLARE_INTERFACE(LrsThemeProvider, lrs_theme_provider, LRS, THEME_PROVIDER, GObject)

/**
 * LrsThemeProviderInterface:
 * @parent_iface: the parent interface
 * @get_themes: returns theme name -> CSS; required
 *
 * Each CSS value defines the theme's variables inside
 * `:root[data-theme="name"] { ... }`; see docs/themes.org.
 */
struct _LrsThemeProviderInterface
{
	GTypeInterface parent_iface;

	GHashTable *  (*get_themes)  (LrsThemeProvider  *self);
};

GHashTable *
lrs_theme_provider_get_themes(
	LrsThemeProvider  *self
);

G_END_DECLS

#endif /* LRS_INTERFACES_H */
