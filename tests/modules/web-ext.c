/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-ext.c - an opt-in module implementing LrsWebExtension, for the tests */

#include <libresearch.h>

/*
 * Opt-in: inactive unless modules.web-ext.enabled is true.
 * Mounted at /x/demo:
 *   panel        <section class="demo-panel">N results for Q</section>
 *   css          .demo-panel { ... }
 *   /x/demo/echo answers the method, action and parameters it was given
 *   /x/demo/fail fails with LRS_ERROR_FORBIDDEN and a hostile message
 */

#define TEST_TYPE_WEB_EXT (test_web_ext_get_type())
G_DECLARE_FINAL_TYPE(TestWebExt, test_web_ext, TEST, WEB_EXT, LrsModule)

struct _TestWebExt
{
	LrsModule  parent_instance;
};

static void web_extension_init(LrsWebExtensionInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestWebExt, test_web_ext, LRS_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(LRS_TYPE_WEB_EXTENSION, web_extension_init))

static const gchar *
get_mount(
	LrsWebExtension  *self
){
	(void)self;
	return "demo";
}

static gchar *
render_panel(
	LrsWebExtension    *self,
	LrsSearchResponse  *response,
	LrsWebRequest      *page
){
	g_autofree gchar *query = lrs_text_escape_html(response->query->text);

	(void)self;
	return g_strdup_printf("<section class=\"demo-panel\" data-mount=\"%s\">%u results for %s</section>",
	                       page->mount_url, response->results->len, query);
}

static gchar *
get_css(
	LrsWebExtension  *self
){
	(void)self;
	return g_strdup(".demo-panel { color: var(--accent); }");
}

static void
handle_async(
	LrsWebExtension      *self,
	LrsWebRequest        *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);

	if (g_strcmp0(request->action, "fail") == 0) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN, "<b>no</b> way");
		return;
	}
	{
		g_autofree gchar *q = lrs_text_escape_html(lrs_web_request_get_param(request, "q"));
		g_autofree gchar *x = lrs_text_escape_html(g_hash_table_lookup(request->form, "x"));
		g_autofree gchar *body = g_strdup_printf("%s %s q=%s x=%s client=%s", request->method,
		                                         request->action, q, x, request->client);

		g_task_return_pointer(task, lrs_web_reply_new(201, "text/plain", body),
		                      (GDestroyNotify)lrs_web_reply_unref);
	}
}

static LrsWebReply *
handle_finish(
	LrsWebExtension  *self,
	GAsyncResult     *result,
	GError          **error
){
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
web_extension_init(LrsWebExtensionInterface *iface)
{
	iface->get_mount = get_mount;
	iface->render_panel = render_panel;
	iface->get_css = get_css;
	iface->handle_async = handle_async;
	iface->handle_finish = handle_finish;
}

static void
test_web_ext_class_init(TestWebExtClass *klass)
{
	(void)klass;
}

static void
test_web_ext_init(TestWebExt *self)
{
	lrs_module_set_info(LRS_MODULE(self), "web-ext", "web extension test module", "1.0");
	lrs_module_set_opt_in(LRS_MODULE(self), TRUE);
}

LRS_MODULE_DEFINE_ENTRY(TEST_TYPE_WEB_EXT)
