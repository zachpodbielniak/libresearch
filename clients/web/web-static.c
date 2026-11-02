/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-static.c - embedded assets and the theme registry */

#include "web-app.h"

#include <string.h>

/*
 * Assets are compiled into the binary as a GResource (data/web/...), so a
 * deployed libresearchd is one file. Themes come from three places, later
 * ones replacing earlier ones of the same name:
 *
 *   1. built in: data/web/themes/<name>.css
 *   2. modules implementing LrsThemeProvider
 *   3. the operator's $XDG_CONFIG_HOME/libresearch/themes/<name>.css
 *
 * All of them are concatenated into /static/themes.css; a page selects
 * one with <html data-theme="name">, set server-side from the visitor's
 * cookie so there is no flash of the wrong theme.
 */

#define WEB_RESOURCE "/org/libresearch/web/"

static gboolean
theme_name_is_valid(
	const gchar  *name
){
	const gchar *p;

	if (name == NULL || name[0] == '\0' || strlen(name) > 48)
		return FALSE;
	for (p = name; *p != '\0'; p++) {
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '-')
			return FALSE;
	}
	return TRUE;
}

static void
add_theme(
	WebApp       *app,
	const gchar  *name,
	const gchar  *css
){
	if (!theme_name_is_valid(name)) {
		g_warning("ignoring theme with invalid name '%s' (use [a-z0-9-])", name);
		return;
	}
	g_hash_table_replace(app->themes, g_strdup(name), g_strdup(css));
}

static gint
compare_theme_names(
	gconstpointer  a,
	gconstpointer  b
){
	const gchar *na = *(const gchar * const *)a;
	const gchar *nb = *(const gchar * const *)b;
	gboolean ca = g_str_has_prefix(na, "catppuccin-");
	gboolean cb = g_str_has_prefix(nb, "catppuccin-");

	/* Catppuccin first (Mocha leads), then the rest alphabetically */
	if (g_strcmp0(na, "catppuccin-mocha") == 0)
		return -1;
	if (g_strcmp0(nb, "catppuccin-mocha") == 0)
		return 1;
	if (ca != cb)
		return ca ? -1 : 1;
	return g_strcmp0(na, nb);
}

/**
 * web_theme_names:
 * @app: the application
 *
 * Returns: (transfer container) (element-type utf8): theme names in
 *   display order
 */
GPtrArray *
web_theme_names(
	WebApp  *app
){
	GPtrArray *out = g_ptr_array_new();
	GHashTableIter iter;
	gpointer key;

	g_hash_table_iter_init(&iter, app->themes);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(out, key);
	g_ptr_array_sort(out, compare_theme_names);
	return out;
}

/**
 * web_theme_exists:
 * @app: the application
 * @name: a theme name
 *
 * Returns: %TRUE if @name is a loaded theme
 */
gboolean
web_theme_exists(
	WebApp       *app,
	const gchar  *name
){
	return name != NULL && g_hash_table_contains(app->themes, name);
}

/* the files a page links with ?v= (themes.css is generated) */
static const gchar * const versioned_assets[] = { "main.css", "app.js", "htmx.min.js", NULL };

/*
 * Recomputes app->asset_version: the first 16 hex digits of a SHA-256
 * over the version, the git revision, every linked static file and the
 * generated themes.css. Pages link /static/NAME?v=TOKEN; a new release,
 * a rebuilt stylesheet or a theme reloaded with SIGHUP gives a new token,
 * so browsers fetch the new file instead of a cached old one.
 */
static void
update_asset_version(
	WebApp  *app
){
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
	guint i;

	g_checksum_update(sum, (const guchar *)LRS_VERSION, -1);
	g_checksum_update(sum, (const guchar *)LRS_GIT_SHA, -1);
	for (i = 0; versioned_assets[i] != NULL; i++) {
		g_autofree gchar *path = g_strconcat(WEB_RESOURCE, versioned_assets[i], NULL);
		g_autoptr(GBytes) data = g_resources_lookup_data(path, 0, NULL);
		gsize size = 0;
		gconstpointer bytes;

		if (data == NULL)
			continue;
		bytes = g_bytes_get_data(data, &size);
		g_checksum_update(sum, bytes, (gssize)size);
	}
	g_checksum_update(sum, (const guchar *)app->themes_css, -1);
	g_free(app->asset_version);
	app->asset_version = g_strndup(g_checksum_get_string(sum), 16);
}

/**
 * web_themes_load:
 * @app: the application
 *
 * (Re)builds the theme registry and /static/themes.css.
 */
void
web_themes_load(
	WebApp  *app
){
	g_auto(GStrv) builtin = NULL;
	g_autoptr(GPtrArray) providers = NULL;
	g_autoptr(GPtrArray) names = NULL;
	g_autofree gchar *user_dir = NULL;
	g_autofree gchar *theme_dir = NULL;
	g_autoptr(GDir) dir = NULL;
	GString *css;
	const gchar *entry;
	guint i;

	g_hash_table_remove_all(app->themes);

	builtin = g_resources_enumerate_children(WEB_RESOURCE "themes", 0, NULL);
	for (i = 0; builtin != NULL && builtin[i] != NULL; i++) {
		g_autofree gchar *path = g_strconcat(WEB_RESOURCE "themes/", builtin[i], NULL);
		g_autoptr(GBytes) data = g_resources_lookup_data(path, 0, NULL);
		g_autofree gchar *name = NULL;

		if (data == NULL || !g_str_has_suffix(builtin[i], ".css"))
			continue;
		name = g_strndup(builtin[i], strlen(builtin[i]) - 4);
		{
			g_autofree gchar *text = g_strndup(g_bytes_get_data(data, NULL), g_bytes_get_size(data));

			add_theme(app, name, text);
		}
	}

	providers = lrs_module_manager_get_implementors(lrs_context_get_modules(app->context),
	                                                LRS_TYPE_THEME_PROVIDER);
	for (i = 0; i < providers->len; i++) {
		g_autoptr(GHashTable) themes = lrs_theme_provider_get_themes(g_ptr_array_index(providers, i));
		GHashTableIter iter;
		gpointer key;
		gpointer value;

		g_hash_table_iter_init(&iter, themes);
		while (g_hash_table_iter_next(&iter, &key, &value))
			add_theme(app, key, value);
	}

	user_dir = lrs_config_get_user_dir();
	theme_dir = g_build_filename(user_dir, "themes", NULL);
	dir = g_dir_open(theme_dir, 0, NULL);
	while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *text = NULL;
		g_autofree gchar *name = NULL;

		if (!g_str_has_suffix(entry, ".css"))
			continue;
		path = g_build_filename(theme_dir, entry, NULL);
		if (!g_file_get_contents(path, &text, NULL, NULL))
			continue;
		name = g_strndup(entry, strlen(entry) - 4);
		add_theme(app, name, text);
	}

	css = g_string_new("/* generated by libresearchd from every loaded theme */\n");
	names = web_theme_names(app);
	for (i = 0; i < names->len; i++) {
		g_string_append(css, g_hash_table_lookup(app->themes, g_ptr_array_index(names, i)));
		g_string_append_c(css, '\n');
	}
	/* LQL syntax highlighting: liblql's rules, coloured by --lql-* (main.css
	 * maps those onto the theme palette, so every theme applies) */
	{
		g_autofree gchar *lql_css = lql_highlight_get_css(NULL);

		g_string_append(css, lql_css);
	}
	/* modules' own markup styles (LrsWebExtension) */
	web_ext_append_css(css, app);
	g_free(app->themes_css);
	app->themes_css = g_string_free(css, FALSE);
	update_asset_version(app);
}

static const gchar *
content_type_for(
	const gchar  *name
){
	if (g_str_has_suffix(name, ".css"))
		return "text/css; charset=utf-8";
	if (g_str_has_suffix(name, ".js"))
		return "text/javascript; charset=utf-8";
	if (g_str_has_suffix(name, ".svg"))
		return "image/svg+xml";
	return "application/octet-stream";
}

/*
 * A static response. @cache_control: pages link their assets with the
 * current ?v= token, which may be cached for good ("immutable"); any
 * other URL (no token, or one from an older page) must be revalidated
 * ("no-cache"), so an upgrade is never hidden behind a stale copy.
 */
static HtmxResponse *
static_bytes(
	GBytes       *data,
	const gchar  *content_type,
	const gchar  *cache_control
){
	HtmxResponse *response = htmx_response_new();

	htmx_response_set_bytes(response, data);
	htmx_response_set_content_type(response, content_type);
	htmx_response_add_header(response, "Cache-Control", cache_control);
	return response;
}

#define CACHE_IMMUTABLE    "public, max-age=31536000, immutable"
#define CACHE_REVALIDATE   "no-cache"
#define CACHE_DAY          "public, max-age=86400"


static HtmxResponse *
handle_static(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *name = params != NULL ? g_hash_table_lookup(params, "name") : NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GBytes) data = NULL;
	const gchar *cache = g_strcmp0(htmx_request_get_query_param(request, "v"), app->asset_version) == 0 ?
		CACHE_IMMUTABLE : CACHE_REVALIDATE;

	if (g_strcmp0(name, "themes.css") == 0) {
		g_autoptr(GBytes) css = g_bytes_new(app->themes_css, strlen(app->themes_css));

		return static_bytes(css, "text/css; charset=utf-8", cache);
	}
	/* only flat names: no traversal into other resources */
	if (name == NULL || strchr(name, '/') != NULL || name[0] == '.')
		return htmx_response_not_found();
	path = g_strconcat(WEB_RESOURCE, name, NULL);
	data = g_resources_lookup_data(path, 0, NULL);
	if (data == NULL)
		return htmx_response_not_found();
	return static_bytes(data, content_type_for(name), cache);
}

static HtmxResponse *
handle_favicon(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	g_autoptr(GBytes) data = g_resources_lookup_data(WEB_RESOURCE "logo.svg", 0, NULL);

	(void)request;
	(void)params;
	(void)user_data;
	return data != NULL ? static_bytes(data, "image/svg+xml", CACHE_DAY) : htmx_response_not_found();
}

/**
 * web_static_register:
 * @app: the application
 * @router: the router
 *
 * Registers /static/:name, /favicon.ico and /favicon.svg.
 */
void
web_static_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/static/:name", handle_static, app);
	htmx_router_get(router, "/favicon.ico", handle_favicon, app);
	htmx_router_get(router, "/favicon.svg", handle_favicon, app);
}
