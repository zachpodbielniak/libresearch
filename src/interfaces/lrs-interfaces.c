/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-interfaces.c - extension points implemented by modules */

#include "lrs-error.h"
#include "interfaces/lrs-interfaces.h"

G_DEFINE_INTERFACE(LrsInfoboxProvider, lrs_infobox_provider, G_TYPE_OBJECT)
G_DEFINE_INTERFACE(LrsEngineProvider, lrs_engine_provider, G_TYPE_OBJECT)
G_DEFINE_INTERFACE(LrsQueryRewriter, lrs_query_rewriter, G_TYPE_OBJECT)
G_DEFINE_INTERFACE(LrsResultFilter, lrs_result_filter, G_TYPE_OBJECT)
G_DEFINE_INTERFACE(LrsThemeProvider, lrs_theme_provider, G_TYPE_OBJECT)

static void
lrs_infobox_provider_default_init(LrsInfoboxProviderInterface *iface)
{
	(void)iface;
}

static void
lrs_engine_provider_default_init(LrsEngineProviderInterface *iface)
{
	(void)iface;
}

static void
lrs_query_rewriter_default_init(LrsQueryRewriterInterface *iface)
{
	(void)iface;
}

static void
lrs_result_filter_default_init(LrsResultFilterInterface *iface)
{
	(void)iface;
}

static void
lrs_theme_provider_default_init(LrsThemeProviderInterface *iface)
{
	(void)iface;
}

/**
 * lrs_infobox_provider_get_id:
 * @self: a #LrsInfoboxProvider
 *
 * Returns: (transfer none): the provider id; the type name if the
 *   implementation does not provide one
 */
const gchar *
lrs_infobox_provider_get_id(
	LrsInfoboxProvider  *self
){
	LrsInfoboxProviderInterface *iface;

	g_return_val_if_fail(LRS_IS_INFOBOX_PROVIDER(self), NULL);
	iface = LRS_INFOBOX_PROVIDER_GET_IFACE(self);
	if (iface->get_id == NULL)
		return G_OBJECT_TYPE_NAME(self);
	return iface->get_id(self);
}

/**
 * lrs_infobox_provider_matches:
 * @self: a #LrsInfoboxProvider
 * @query: the query
 *
 * Returns: %TRUE if the provider wants to answer; %FALSE when @matches
 *   is not implemented
 */
gboolean
lrs_infobox_provider_matches(
	LrsInfoboxProvider  *self,
	LrsQuery            *query
){
	LrsInfoboxProviderInterface *iface;

	g_return_val_if_fail(LRS_IS_INFOBOX_PROVIDER(self), FALSE);
	iface = LRS_INFOBOX_PROVIDER_GET_IFACE(self);
	if (iface->matches == NULL)
		return FALSE;
	return iface->matches(self, query);
}

/**
 * lrs_infobox_provider_fetch_async:
 * @self: a #LrsInfoboxProvider
 * @http: the shared HTTP client
 * @cache: (nullable): the shared cache
 * @query: the query
 * @cancellable: (nullable): a #GCancellable
 * @callback: completion callback
 * @user_data: data for @callback
 *
 * Produces the infobox, through @fetch_async when implemented and through
 * @compute otherwise. A provider implementing neither reports
 * %LRS_ERROR_MODULE.
 */
void
lrs_infobox_provider_fetch_async(
	LrsInfoboxProvider   *self,
	LrsHttpClient        *http,
	LrsCache             *cache,
	LrsQuery             *query,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsInfoboxProviderInterface *iface;
	g_autoptr(GTask) task = NULL;
	GError *error = NULL;
	LrsInfobox *box;

	g_return_if_fail(LRS_IS_INFOBOX_PROVIDER(self));
	iface = LRS_INFOBOX_PROVIDER_GET_IFACE(self);

	if (iface->fetch_async != NULL && iface->fetch_finish != NULL) {
		iface->fetch_async(self, http, cache, query, cancellable, callback, user_data);
		return;
	}

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_infobox_provider_fetch_async);
	if (iface->compute == NULL) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_MODULE,
		                        "infobox provider %s implements neither compute nor fetch_async",
		                        lrs_infobox_provider_get_id(self));
		return;
	}
	box = iface->compute(self, query, &error);
	if (error != NULL) {
		lrs_infobox_unref(box);
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, box, (GDestroyNotify)lrs_infobox_unref);
}

/**
 * lrs_infobox_provider_fetch_finish:
 * @self: a #LrsInfoboxProvider
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the infobox; %NULL without an error
 *   means the provider had no answer
 */
LrsInfobox *
lrs_infobox_provider_fetch_finish(
	LrsInfoboxProvider  *self,
	GAsyncResult        *result,
	GError             **error
){
	LrsInfoboxProviderInterface *iface;

	g_return_val_if_fail(LRS_IS_INFOBOX_PROVIDER(self), NULL);
	if (g_task_is_valid(result, self) &&
	    g_task_get_source_tag(G_TASK(result)) == lrs_infobox_provider_fetch_async)
		return g_task_propagate_pointer(G_TASK(result), error);
	iface = LRS_INFOBOX_PROVIDER_GET_IFACE(self);
	return iface->fetch_finish(self, result, error);
}

/**
 * lrs_engine_provider_get_engines:
 * @self: a #LrsEngineProvider
 *
 * Returns: (transfer full) (element-type LrsEngine): the contributed
 *   engines; empty when not implemented
 */
GPtrArray *
lrs_engine_provider_get_engines(
	LrsEngineProvider  *self
){
	LrsEngineProviderInterface *iface;

	g_return_val_if_fail(LRS_IS_ENGINE_PROVIDER(self), NULL);
	iface = LRS_ENGINE_PROVIDER_GET_IFACE(self);
	if (iface->get_engines == NULL)
		return g_ptr_array_new_with_free_func(g_object_unref);
	return iface->get_engines(self);
}

/**
 * lrs_query_rewriter_rewrite:
 * @self: a #LrsQueryRewriter
 * @query: the query
 *
 * Returns: (transfer full) (nullable): replacement text, %NULL to keep it
 */
gchar *
lrs_query_rewriter_rewrite(
	LrsQueryRewriter  *self,
	LrsQuery          *query
){
	LrsQueryRewriterInterface *iface;

	g_return_val_if_fail(LRS_IS_QUERY_REWRITER(self), NULL);
	iface = LRS_QUERY_REWRITER_GET_IFACE(self);
	if (iface->rewrite == NULL)
		return NULL;
	return iface->rewrite(self, query);
}

/**
 * lrs_result_filter_filter:
 * @self: a #LrsResultFilter
 * @query: the query
 * @results: (element-type LrsResult): results to edit in place
 *
 * Runs the synchronous filter; a no-op when the filter only implements
 * the async pair (use lrs_result_filter_filter_async() for those).
 */
void
lrs_result_filter_filter(
	LrsResultFilter  *self,
	LrsQuery         *query,
	GPtrArray        *results
){
	LrsResultFilterInterface *iface;

	g_return_if_fail(LRS_IS_RESULT_FILTER(self));
	iface = LRS_RESULT_FILTER_GET_IFACE(self);
	if (iface->filter != NULL)
		iface->filter(self, query, results);
}

/**
 * lrs_result_filter_filter_async:
 * @self: a #LrsResultFilter
 * @query: the query
 * @results: (element-type LrsResult): results to edit in place; keep a
 *   reference until the callback
 * @cancellable: (nullable): cancels the filter
 * @callback: (scope async): called when the filter is done
 * @user_data: data for @callback
 *
 * Runs the filter's @filter_async, or its synchronous @filter (completing
 * at once) when it has no async variant.
 */
void
lrs_result_filter_filter_async(
	LrsResultFilter      *self,
	LrsQuery             *query,
	GPtrArray            *results,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsResultFilterInterface *iface;
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(LRS_IS_RESULT_FILTER(self));
	iface = LRS_RESULT_FILTER_GET_IFACE(self);
	if (iface->filter_async != NULL) {
		iface->filter_async(self, query, results, cancellable, callback, user_data);
		return;
	}
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_result_filter_filter_async);
	if (iface->filter != NULL)
		iface->filter(self, query, results);
	g_task_return_boolean(task, TRUE);
}

/**
 * lrs_result_filter_filter_finish:
 * @self: a #LrsResultFilter
 * @result: the result
 * @error: return location for an error
 *
 * Returns: %TRUE when the filter completed
 */
gboolean
lrs_result_filter_filter_finish(
	LrsResultFilter  *self,
	GAsyncResult     *result,
	GError          **error
){
	LrsResultFilterInterface *iface;

	g_return_val_if_fail(LRS_IS_RESULT_FILTER(self), FALSE);
	if (g_async_result_is_tagged(result, lrs_result_filter_filter_async))
		return g_task_propagate_boolean(G_TASK(result), error);
	iface = LRS_RESULT_FILTER_GET_IFACE(self);
	g_return_val_if_fail(iface->filter_finish != NULL, FALSE);
	return iface->filter_finish(self, result, error);
}

/**
 * lrs_theme_provider_get_themes:
 * @self: a #LrsThemeProvider
 *
 * Returns: (transfer full) (element-type utf8 utf8): theme name -> CSS
 */
GHashTable *
lrs_theme_provider_get_themes(
	LrsThemeProvider  *self
){
	LrsThemeProviderInterface *iface;

	g_return_val_if_fail(LRS_IS_THEME_PROVIDER(self), NULL);
	iface = LRS_THEME_PROVIDER_GET_IFACE(self);
	if (iface->get_themes == NULL)
		return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	return iface->get_themes(self);
}
