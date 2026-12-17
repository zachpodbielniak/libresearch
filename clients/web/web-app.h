/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-app.h - libresearchd: shared web application state and helpers */

#ifndef LRS_WEB_APP_H
#define LRS_WEB_APP_H

#include <libresearch.h>
#include <htmx-glib.h>

G_BEGIN_DECLS

/*
 * The web application wraps one LrsContext (swapped atomically on reload)
 * and registers every route on an HtmxServer. Pages, the REST API and the
 * SearXNG-compatible endpoint all build an LrsQuery from the request with
 * web_query_from_request() and call the same LrsSearchService.
 */

typedef struct _WebApp WebApp;

/**
 * WebPrefs:
 * @theme: theme name
 * @accent: accent name
 * @category: default category
 * @safesearch: safe-search level
 * @language: (nullable): language tag
 * @new_tab: open results in a new tab
 * @infinite: load more results in place
 * @autocomplete: show suggestions
 * @image_proxy: route thumbnails through /proxy
 * @archive_links: show Wayback Machine / archive.today links on results
 * @disabled_engines: (array zero-terminated=1): engine ids to skip
 * @blocked: (array zero-terminated=1): domains to hide
 *
 * A visitor's preferences, from the "lrs_prefs" cookie over the instance
 * defaults. Every value is validated when read.
 */
/**
 * WebFeedCache:
 * @query: the saved query's text when it ran (an edit invalidates)
 * @rss: the feed it gave
 * @at: when, monotonic microseconds
 *
 * A saved research query's last feed, served again for
 * saved.research_min_interval seconds so feed readers polling often do
 * not start a model run each time.
 */
typedef struct
{
	gchar   *query;
	gchar   *rss;
	gint64   at;
} WebFeedCache;

typedef struct
{
	gchar          *theme;
	gchar          *accent;
	LrsCategory     category;
	LrsSafesearch   safesearch;
	gchar          *language;
	gboolean        new_tab;
	gboolean        infinite;
	gboolean        autocomplete;
	gboolean        image_proxy;
	gboolean        archive_links;
	gchar         **disabled_engines;
	gchar         **blocked;
} WebPrefs;

struct _WebApp
{
	HtmxServer         *server;
	LrsContext         *context;      /* current; replaced on reload */
	LrsSearchService   *service;
	gchar              *config_path;
	gchar             **overrides;
	LrsContextFlags     flags;
	GHashTable         *themes;       /* name -> css */
	gchar              *themes_css;   /* every theme concatenated */
	gchar              *asset_version; /* ?v= token of /static URLs; changes with their content */
	HtmxRateLimiter    *limit_search;
	HtmxRateLimiter    *limit_api;
	HtmxRateLimiter    *limit_proxy;
	HtmxRateLimiter    *limit_query;
	GHashTable         *proxy_inflight; /* url -> GPtrArray<SoupServerMessage>: waiting for one fetch */
	GHashTable         *feed_cache;   /* saved name -> WebFeedCache: research feeds' last run */
	guint               sweep_source;
	gint64              started;
};

/* web-app.c */
WebApp *
web_app_new(
	LrsConfig        *config,
	const gchar      *config_path,
	gchar           **overrides,
	LrsContextFlags   flags,
	GError          **error
);

void
web_app_free(
	WebApp  *app
);

gboolean
web_app_listen(
	WebApp       *app,
	const gchar  *host,
	guint16       port,
	GError      **error
);

gboolean
web_app_reload(
	WebApp   *app,
	GError  **error
);

LrsConfig *
web_app_config(
	WebApp  *app
);

/* web-util.c */
void
web_prefs_free(
	WebPrefs  *prefs
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(WebPrefs, web_prefs_free)

WebPrefs *
web_prefs_from_request(
	WebApp       *app,
	HtmxRequest  *request
);

gchar *
web_prefs_to_cookie_value(
	const WebPrefs  *prefs
);

const gchar *
web_cookie(
	HtmxRequest  *request,
	const gchar  *name
);

LrsQuery *
web_query_from_request(
	WebApp        *app,
	HtmxRequest   *request,
	WebPrefs      *prefs,
	gboolean       html,
	GError       **error
);

LrsQuery *
web_query_defaults_from_request(
	WebApp        *app,
	HtmxRequest   *request,
	WebPrefs      *prefs,
	GError       **error
);

LrsLens *
web_lens_for(
	WebApp    *app,
	WebPrefs  *prefs
);

gchar *
web_client_address(
	WebApp       *app,
	HtmxRequest  *request
);

gchar *
web_base_url(
	WebApp       *app,
	HtmxRequest  *request
);

gchar *
web_escape(
	const gchar  *text
);

gchar *
web_safe_url(
	const gchar  *url
);

/* web-ext.c */
void
web_ext_render_panels(
	GString            *out,
	WebApp             *app,
	LrsSearchResponse  *response
);

void
web_ext_render_result_actions(
	GString    *out,
	WebApp     *app,
	LrsResult  *result
);

void
web_ext_append_css(
	GString  *css,
	WebApp   *app
);

void
web_ext_register(
	WebApp      *app,
	HtmxRouter  *router
);

gchar *
web_highlight(
	const gchar  *text,
	const gchar  *query
);

gchar *
web_friendly_date(
	const gchar  *timestamp
);

gchar *
web_proxy_url(
	const gchar  *url
);

HtmxResponse *
web_json_response(
	JsonNode  *node,
	guint      status
);

HtmxResponse *
web_json_error(
	guint         status,
	const gchar  *code,
	const gchar  *message
);

guint
web_status_for_error(
	const GError  *error
);

void
web_finish_message(
	SoupServerMessage  *message,
	guint               status,
	const gchar        *content_type,
	const gchar        *body,
	gsize               length
);

gboolean
web_wants_json(
	HtmxRequest  *request
);

/* web-pages.c */
void
web_pages_register(
	WebApp      *app,
	HtmxRouter  *router
);

gchar *
web_render_error_page(
	WebApp        *app,
	WebPrefs      *prefs,
	const gchar   *title,
	const gchar   *message
);

void
web_page_open(
	GString      *out,
	WebApp       *app,
	WebPrefs     *prefs,
	const gchar  *title
);

void
web_page_close(
	GString  *out
);

void
web_page_topbar(
	GString      *out,
	WebPrefs     *prefs,
	const gchar  *value,
	LrsCategory   category
);

gchar *
web_csrf_token(
	WebApp       *app,
	HtmxRequest  *request,
	gchar       **out_set_cookie
);

gboolean
web_origin_allowed(
	WebApp       *app,
	HtmxRequest  *request
);

gboolean
web_form_trusted(
	WebApp       *app,
	HtmxRequest  *request
);

HtmxResponse *
web_html_response(
	GString  *out,
	guint     status
);

/* web-help.c */
void
web_help_register(
	WebApp      *app,
	HtmxRouter  *router
);

/* web-api.c */
void
web_api_register(
	WebApp      *app,
	HtmxRouter  *router
);

HtmxResponse *
web_api_searxng_search(
	WebApp       *app,
	HtmxRequest  *request
);

/* web-proxy.c */
void
web_proxy_register(
	WebApp      *app,
	HtmxRouter  *router
);

/* web-systemd.c */
gchar *
web_systemd_quote(
	const gchar  *arg
);

gchar *
web_systemd_environment(
	const gchar  *name,
	const gchar  *value
);

gchar *
web_systemd_unit(
	const gchar          *exe,
	const gchar * const  *args,
	const gchar          *path,
	gboolean              system_wide
);

gchar *
web_systemd_exe_path(
	const gchar  *argv0
);

/* web-static.c */
void
web_static_register(
	WebApp      *app,
	HtmxRouter  *router
);

void
web_themes_load(
	WebApp  *app
);

gboolean
web_theme_exists(
	WebApp       *app,
	const gchar  *name
);

GPtrArray *
web_theme_names(
	WebApp  *app
);

/* web-saved.c */
gboolean
web_saved_available(
	WebApp  *app
);

void
web_feed_cache_free(
	gpointer  data
);

void
web_saved_register(
	WebApp      *app,
	HtmxRouter  *router
);

/* web-query.c */
gchar *
web_lql_highlight_html(
	WebApp       *app,
	const gchar  *text
);

HtmxResponse *
web_query_redirect(
	WebApp       *app,
	const gchar  *q
);

/* web-read.c */
gchar *
web_reader_href(
	const gchar  *url
);

gchar *
web_reader_html(
	WebApp          *app,
	const WebPrefs  *prefs,
	JsonNode        *page
);

void
web_read_register(
	WebApp      *app,
	HtmxRouter  *router
);

/* web-wiki.c */
void
web_wiki_register(
	WebApp      *app,
	HtmxRouter  *router
);

/* web-research.c */

void
web_research_register(
	WebApp      *app,
	HtmxRouter  *router
);

gboolean
web_research_render_answer(
	GString   *out,
	LqlTable  *table
);

LrsWebExtension *
web_ext_find(
	WebApp       *app,
	const gchar  *mount
);

void
web_query_register(
	WebApp      *app,
	HtmxRouter  *router
);

G_END_DECLS

#endif /* LRS_WEB_APP_H */
