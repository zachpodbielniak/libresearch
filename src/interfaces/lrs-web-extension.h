/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-web-extension.h - modules that add pages and panels to the web UI */

#ifndef LRS_WEB_EXTENSION_H
#define LRS_WEB_EXTENSION_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/*
 * The web UI is not part of the library (libresearchd links htmx-glib,
 * the library does not), so this contract is transport neutral: the
 * daemon turns an HTTP request under /x/<mount>/<action> into an
 * #LrsWebRequest, asks the module for an #LrsWebReply, and sends it with
 * its own security headers. See docs/plugins.org.
 */

/* ------------------------------------------------------------------------ */
/* LrsWebRequest                                                            */
/* ------------------------------------------------------------------------ */

typedef struct _LrsWebRequest LrsWebRequest;

/**
 * LrsWebRequest:
 * @method: "GET" or "POST"
 * @action: the path segment after /x/<mount>/, e.g. "poll"
 * @mount_url: the absolute path of the module's mount, e.g. "/x/ai";
 *   build links to the module's own actions from it
 * @query: (element-type utf8 utf8): query string parameters
 * @form: (element-type utf8 utf8): form fields of a POST (empty for GET)
 * @client: the client address after trusted-proxy resolution
 *
 * A request the daemon hands to an #LrsWebExtension, or describes the
 * page a panel is rendered into (then @action is "" and @form empty).
 * Reference counted; all members are read-only for the extension.
 */
struct _LrsWebRequest
{
	gchar       *method;
	gchar       *action;
	gchar       *mount_url;
	GHashTable  *query;
	GHashTable  *form;
	gchar       *client;

	/*< private >*/
	gint         ref_count;
};

GType lrs_web_request_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_WEB_REQUEST (lrs_web_request_get_type())

LrsWebRequest *
lrs_web_request_new(
	const gchar  *method,
	const gchar  *action,
	const gchar  *mount_url,
	const gchar  *client
);

LrsWebRequest *
lrs_web_request_ref(
	LrsWebRequest  *self
);

void
lrs_web_request_unref(
	LrsWebRequest  *self
);

const gchar *
lrs_web_request_get_param(
	LrsWebRequest  *self,
	const gchar    *name
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsWebRequest, lrs_web_request_unref)

/* ------------------------------------------------------------------------ */
/* LrsWebReply                                                              */
/* ------------------------------------------------------------------------ */

typedef struct _LrsWebReply LrsWebReply;

/**
 * LrsWebReply:
 * @status: the HTTP status
 * @content_type: the media type, e.g. "text/html; charset=utf-8"
 * @body: the body text
 *
 * What an #LrsWebExtension answers. The daemon adds its security headers
 * and `Cache-Control: no-store`. Reference counted.
 */
struct _LrsWebReply
{
	guint   status;
	gchar  *content_type;
	gchar  *body;

	/*< private >*/
	gint    ref_count;
};

GType lrs_web_reply_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_WEB_REPLY (lrs_web_reply_get_type())

LrsWebReply *
lrs_web_reply_new(
	guint         status,
	const gchar  *content_type,
	const gchar  *body
);

LrsWebReply *
lrs_web_reply_new_html(
	const gchar  *html
);

LrsWebReply *
lrs_web_reply_ref(
	LrsWebReply  *self
);

void
lrs_web_reply_unref(
	LrsWebReply  *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsWebReply, lrs_web_reply_unref)

/* ------------------------------------------------------------------------ */
/* LrsWebExtension: collector, adds actions and result panels to the web UI */
/* ------------------------------------------------------------------------ */

#define LRS_TYPE_WEB_EXTENSION (lrs_web_extension_get_type())
G_DECLARE_INTERFACE(LrsWebExtension, lrs_web_extension, LRS, WEB_EXTENSION, GObject)

/**
 * LrsWebExtensionInterface:
 * @parent_iface: the parent interface
 * @get_mount: the URL segment the module's actions live under
 *   (/x/<mount>/<action>); `[a-z0-9-]`, unique; required
 * @render_panel: HTML placed at the top of the results page sidebar for
 *   @response, or %NULL for none. The module escapes everything it
 *   inserts; the page's Content-Security-Policy forbids inline scripts
 *   and styles, so panels use htmx attributes and classes only
 * @get_css: extra CSS for the module's markup, or %NULL; appended to
 *   /static/themes.css
 * @handle_async: answers a request under the mount; required
 * @handle_finish: finishes @handle_async
 * @render_result_actions: HTML appended to one result's facts row (the
 *   index module's "save" button), or %NULL for none; escaped and
 *   script-free like @render_panel
 *
 * Requests reach the module after the daemon's rate limit; cross-site
 * POSTs (`Sec-Fetch-Site: cross-site`) are refused before they do. There
 * is no session or CSRF token: a module that keeps per-visitor state
 * must address it by an unguessable id (see lrs_random_token()).
 */
struct _LrsWebExtensionInterface
{
	GTypeInterface parent_iface;

	const gchar *   (*get_mount)      (LrsWebExtension      *self);
	gchar *         (*render_panel)   (LrsWebExtension      *self,
	                                   LrsSearchResponse    *response,
	                                   LrsWebRequest        *page);
	gchar *         (*get_css)        (LrsWebExtension      *self);
	void            (*handle_async)   (LrsWebExtension      *self,
	                                   LrsWebRequest        *request,
	                                   GCancellable         *cancellable,
	                                   GAsyncReadyCallback   callback,
	                                   gpointer              user_data);
	LrsWebReply *   (*handle_finish)  (LrsWebExtension      *self,
	                                   GAsyncResult         *result,
	                                   GError              **error);
	gchar *         (*render_result_actions) (LrsWebExtension  *self,
	                                          LrsResult        *result,
	                                          LrsWebRequest    *page);

	/*< private >*/
	gpointer padding[7];
};

const gchar *
lrs_web_extension_get_mount(
	LrsWebExtension  *self
);

gchar *
lrs_web_extension_render_panel(
	LrsWebExtension    *self,
	LrsSearchResponse  *response,
	LrsWebRequest      *page
);

gchar *
lrs_web_extension_render_result_actions(
	LrsWebExtension  *self,
	LrsResult        *result,
	LrsWebRequest    *page
);

gchar *
lrs_web_extension_get_css(
	LrsWebExtension  *self
);

void
lrs_web_extension_handle_async(
	LrsWebExtension      *self,
	LrsWebRequest        *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

LrsWebReply *
lrs_web_extension_handle_finish(
	LrsWebExtension  *self,
	GAsyncResult     *result,
	GError          **error
);

G_END_DECLS

#endif /* LRS_WEB_EXTENSION_H */
