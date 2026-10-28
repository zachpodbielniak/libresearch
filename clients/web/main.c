/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* main.c - libresearchd: the web interface and REST API server */

#include "web-app.h"

#include <glib-unix.h>
#include <locale.h>
#include <stdio.h>

static gchar *opt_config = NULL;
static gchar **opt_sets = NULL;
static gchar *opt_host = NULL;
static gint opt_port = 0;
static gboolean opt_check = FALSE;
static gboolean opt_verbose = FALSE;
static gboolean opt_version = FALSE;
static gboolean opt_license = FALSE;

static GOptionEntry entries[] = {
	{ "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config,
	  "Use FILE instead of the system and user configuration", "FILE" },
	{ "set", 's', 0, G_OPTION_ARG_STRING_ARRAY, &opt_sets,
	  "Override a configuration key (repeatable)", "KEY=VALUE" },
	{ "host", 'H', 0, G_OPTION_ARG_STRING, &opt_host, "Listen address (server.host)", "ADDR" },
	{ "port", 'p', 0, G_OPTION_ARG_INT, &opt_port, "Listen port (server.port)", "PORT" },
	{ "check", 0, 0, G_OPTION_ARG_NONE, &opt_check,
	  "Validate the configuration and exit", NULL },
	{ "verbose", 'v', 0, G_OPTION_ARG_NONE, &opt_verbose, "Log debug messages", NULL },
	{ "version", 'V', 0, G_OPTION_ARG_NONE, &opt_version, "Print the version and exit", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license (AGPLv3) and exit", NULL },
	{ NULL }
};

static GMainLoop *main_loop = NULL;
static WebApp *app = NULL;

static gboolean
on_terminate(
	gpointer  user_data
){
	(void)user_data;
	g_message("shutting down");
	g_main_loop_quit(main_loop);
	return G_SOURCE_CONTINUE;
}

static gboolean
on_reload(
	gpointer  user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!web_app_reload(app, &error))
		g_warning("reload failed, keeping the running configuration: %s", error->message);
	return G_SOURCE_CONTINUE;
}

int
main(
	int     argc,
	char  **argv
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsConfig) config = NULL;
	const gchar *host;
	gint64 port;

	setlocale(LC_ALL, "");
	ctx = g_option_context_new("- libresearch web interface and REST API");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx,
		"Serves the search UI on / and the REST API on /api/v1 (see docs/api.org).\n"
		"SIGHUP reloads the configuration; SIGINT/SIGTERM stop the server.\n\n"
		"Examples:\n"
		"  libresearchd                                  # 127.0.0.1:8087, user config\n"
		"  libresearchd -p 9000 -s ui.theme=catppuccin-latte\n"
		"  libresearchd -c /etc/libresearch/config.yaml -H 0.0.0.0\n"
		"  libresearchd --check                          # validate and exit\n"
		"  curl 'http://127.0.0.1:8087/api/v1/search?q=gobject'\n");
	if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
		g_printerr("libresearchd: %s\n", error->message);
		return 2;
	}
	if (opt_version) {
		g_print("libresearchd %s (%s)\n", LRS_VERSION, LRS_GIT_SHA);
		return 0;
	}
	if (opt_license) {
		g_print("libresearchd - GLib/GObject metasearch engine\n"
		        "Copyright (C) 2026 Zach Podbielniak\n"
		        "License AGPLv3+: GNU AGPL version 3 or later <https://gnu.org/licenses/agpl.html>.\n"
		        "This is free software: you are free to change and redistribute it.\n"
		        "There is NO WARRANTY, to the extent permitted by law.\n");
		return 0;
	}
	if (opt_verbose)
		g_setenv("G_MESSAGES_DEBUG", "all", TRUE);

	config = lrs_context_load_config(opt_config, (const gchar * const *)opt_sets, &error);
	if (config == NULL) {
		g_printerr("libresearchd: %s\n", error->message);
		return 4;
	}
	if (opt_host != NULL)
		lrs_config_set_string(config, "server.host", opt_host);
	if (opt_port > 0)
		lrs_config_set_int(config, "server.port", opt_port);

	app = web_app_new(config, opt_config, opt_sets, LRS_CONTEXT_NONE, &error);
	if (app == NULL) {
		g_printerr("libresearchd: %s\n", error->message);
		return 4;
	}
	{
		const gchar * const *warnings = lrs_context_get_warnings(app->context);
		guint i;

		for (i = 0; warnings[i] != NULL; i++)
			g_printerr("libresearchd: warning: %s\n", warnings[i]);
		if (opt_check) {
			g_print("configuration %s\n", warnings[0] == NULL ? "OK" : "has warnings");
			web_app_free(app);
			return warnings[0] == NULL ? 0 : 4;
		}
	}

	host = lrs_config_get_string(config, "server.host");
	port = lrs_config_get_int(config, "server.port");
	if (!web_app_listen(app, host, (guint16)port, &error)) {
		g_printerr("libresearchd: cannot listen on %s:%" G_GINT64_FORMAT ": %s\n",
		           host, port, error->message);
		web_app_free(app);
		return 5;
	}
	if (lrs_config_get_bool(config, "server.public") &&
	    lrs_config_get_bool(config, "safe_fetch.allow_private"))
		g_warning("safe_fetch.allow_private is ignored for the image proxy on a public instance");
	g_message("libresearchd %s listening on http://%s:%" G_GINT64_FORMAT "/",
	          LRS_VERSION, host, port);

	main_loop = g_main_loop_new(NULL, FALSE);
	g_unix_signal_add(SIGINT, on_terminate, NULL);
	g_unix_signal_add(SIGTERM, on_terminate, NULL);
	g_unix_signal_add(SIGHUP, on_reload, NULL);
	g_main_loop_run(main_loop);

	web_app_free(app);
	g_main_loop_unref(main_loop);
	return 0;
}
