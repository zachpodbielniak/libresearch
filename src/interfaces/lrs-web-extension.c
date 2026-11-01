/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-web-extension.c - modules that add pages and panels to the web UI */

#include "lrs-error.h"
#include "interfaces/lrs-web-extension.h"

/* ------------------------------------------------------------------------ */
/* LrsWebRequest                                                            */
/* ------------------------------------------------------------------------ */

G_DEFINE_BOXED_TYPE(LrsWebRequest, lrs_web_request, lrs_web_request_ref, lrs_web_request_unref)

/**
 * lrs_web_request_new:
 * @method: "GET" or "POST"
 * @action: (nullable): the action segment; %NULL for ""
 * @mount_url: the module's mount path, e.g. "/x/ai"
 * @client: (nullable): the client address
 *
 * Returns: (transfer full): a request with empty @query and @form tables
 */
LrsWebRequest *
lrs_web_request_new(
	const gchar  *method,
	const gchar  *action,
	const gchar  *mount_url,
	const gchar  *client
){
	LrsWebRequest *self = g_new0(LrsWebRequest, 1);

	self->method = g_strdup(method != NULL ? method : "GET");
	self->action = g_strdup(action != NULL ? action : "");
	self->mount_url = g_strdup(mount_url != NULL ? mount_url : "");
	self->client = g_strdup(client != NULL ? client : "");
	self->query = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->form = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->ref_count = 1;
	return self;
}

/**
 * lrs_web_request_ref:
 * @self: a request
 *
 * Returns: (transfer full): @self
 */
LrsWebRequest *
lrs_web_request_ref(
	LrsWebRequest  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_web_request_unref:
 * @self: (transfer full): a request
 */
void
lrs_web_request_unref(
	LrsWebRequest  *self
){
	g_return_if_fail(self != NULL);
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->method);
	g_free(self->action);
	g_free(self->mount_url);
	g_free(self->client);
	g_hash_table_unref(self->query);
	g_hash_table_unref(self->form);
	g_free(self);
}

/**
 * lrs_web_request_get_param:
 * @self: a request
 * @name: a parameter name
 *
 * Looks @name up in the form fields first, then in the query string.
 *
 * Returns: (transfer none) (nullable): the value
 */
const gchar *
lrs_web_request_get_param(
	LrsWebRequest  *self,
	const gchar    *name
){
	const gchar *value;

	g_return_val_if_fail(self != NULL, NULL);
	value = g_hash_table_lookup(self->form, name);
	return value != NULL ? value : g_hash_table_lookup(self->query, name);
}

/* ------------------------------------------------------------------------ */
/* LrsWebReply                                                              */
/* ------------------------------------------------------------------------ */

G_DEFINE_BOXED_TYPE(LrsWebReply, lrs_web_reply, lrs_web_reply_ref, lrs_web_reply_unref)

/**
 * lrs_web_reply_new:
 * @status: the HTTP status
 * @content_type: (nullable): the media type; %NULL for HTML
 * @body: (nullable): the body; %NULL for ""
 *
 * Returns: (transfer full): a reply
 */
LrsWebReply *
lrs_web_reply_new(
	guint         status,
	const gchar  *content_type,
	const gchar  *body
){
	LrsWebReply *self = g_new0(LrsWebReply, 1);

	self->status = status;
	self->content_type = g_strdup(content_type != NULL ? content_type : "text/html; charset=utf-8");
	self->body = g_strdup(body != NULL ? body : "");
	self->ref_count = 1;
	return self;
}

/**
 * lrs_web_reply_new_html:
 * @html: an HTML fragment
 *
 * Returns: (transfer full): a 200 HTML reply
 */
LrsWebReply *
lrs_web_reply_new_html(
	const gchar  *html
){
	return lrs_web_reply_new(200, NULL, html);
}

/**
 * lrs_web_reply_ref:
 * @self: a reply
 *
 * Returns: (transfer full): @self
 */
LrsWebReply *
lrs_web_reply_ref(
	LrsWebReply  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_web_reply_unref:
 * @self: (transfer full): a reply
 */
void
lrs_web_reply_unref(
	LrsWebReply  *self
){
	g_return_if_fail(self != NULL);
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->content_type);
	g_free(self->body);
	g_free(self);
}

/* ------------------------------------------------------------------------ */
/* LrsWebExtension                                                          */
/* ------------------------------------------------------------------------ */

G_DEFINE_INTERFACE(LrsWebExtension, lrs_web_extension, G_TYPE_OBJECT)

static void
lrs_web_extension_default_init(LrsWebExtensionInterface *iface)
{
	(void)iface;
}

/**
 * lrs_web_extension_get_mount:
 * @self: a #LrsWebExtension
 *
 * Returns: (transfer none): the mount segment
 */
const gchar *
lrs_web_extension_get_mount(
	LrsWebExtension  *self
){
	LrsWebExtensionInterface *iface;

	g_return_val_if_fail(LRS_IS_WEB_EXTENSION(self), NULL);
	iface = LRS_WEB_EXTENSION_GET_IFACE(self);
	g_return_val_if_fail(iface->get_mount != NULL, NULL);
	return iface->get_mount(self);
}

/**
 * lrs_web_extension_render_panel:
 * @self: a #LrsWebExtension
 * @response: the search being shown
 * @page: the page request (its @mount_url is set)
 *
 * Returns: (transfer full) (nullable): trusted HTML, or %NULL for no panel
 */
gchar *
lrs_web_extension_render_panel(
	LrsWebExtension    *self,
	LrsSearchResponse  *response,
	LrsWebRequest      *page
){
	LrsWebExtensionInterface *iface;

	g_return_val_if_fail(LRS_IS_WEB_EXTENSION(self), NULL);
	iface = LRS_WEB_EXTENSION_GET_IFACE(self);
	if (iface->render_panel == NULL)
		return NULL;
	return iface->render_panel(self, response, page);
}

/**
 * lrs_web_extension_render_result_actions:
 * @self: a #LrsWebExtension
 * @result: one result being shown
 * @page: the request the page answers (its @mount_url is the module's)
 *
 * Returns: (transfer full) (nullable): HTML for the result's facts row
 */
gchar *
lrs_web_extension_render_result_actions(
	LrsWebExtension  *self,
	LrsResult        *result,
	LrsWebRequest    *page
){
	LrsWebExtensionInterface *iface;

	g_return_val_if_fail(LRS_IS_WEB_EXTENSION(self), NULL);
	iface = LRS_WEB_EXTENSION_GET_IFACE(self);
	if (iface->render_result_actions == NULL)
		return NULL;
	return iface->render_result_actions(self, result, page);
}

/**
 * lrs_web_extension_get_css:
 * @self: a #LrsWebExtension
 *
 * Returns: (transfer full) (nullable): CSS for the module's markup
 */
gchar *
lrs_web_extension_get_css(
	LrsWebExtension  *self
){
	LrsWebExtensionInterface *iface;

	g_return_val_if_fail(LRS_IS_WEB_EXTENSION(self), NULL);
	iface = LRS_WEB_EXTENSION_GET_IFACE(self);
	if (iface->get_css == NULL)
		return NULL;
	return iface->get_css(self);
}

/**
 * lrs_web_extension_handle_async:
 * @self: a #LrsWebExtension
 * @request: the request
 * @cancellable: (nullable): cancels the request
 * @callback: (scope async): called with the reply
 * @user_data: data for @callback
 */
void
lrs_web_extension_handle_async(
	LrsWebExtension      *self,
	LrsWebRequest        *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsWebExtensionInterface *iface;

	g_return_if_fail(LRS_IS_WEB_EXTENSION(self));
	g_return_if_fail(request != NULL);
	iface = LRS_WEB_EXTENSION_GET_IFACE(self);
	if (iface->handle_async == NULL) {
		g_task_report_new_error(self, callback, user_data, lrs_web_extension_handle_async,
		                        LRS_ERROR, LRS_ERROR_NOT_FOUND, "%s has no actions",
		                        G_OBJECT_TYPE_NAME(self));
		return;
	}
	iface->handle_async(self, request, cancellable, callback, user_data);
}

/**
 * lrs_web_extension_handle_finish:
 * @self: a #LrsWebExtension
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the reply
 */
LrsWebReply *
lrs_web_extension_handle_finish(
	LrsWebExtension  *self,
	GAsyncResult     *result,
	GError          **error
){
	LrsWebExtensionInterface *iface;

	g_return_val_if_fail(LRS_IS_WEB_EXTENSION(self), NULL);
	if (g_async_result_is_tagged(result, lrs_web_extension_handle_async))
		return g_task_propagate_pointer(G_TASK(result), error);
	iface = LRS_WEB_EXTENSION_GET_IFACE(self);
	return iface->handle_finish(self, result, error);
}
