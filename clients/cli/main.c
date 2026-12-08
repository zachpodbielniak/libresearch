/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* main.c - libresearch: the command-line interface (for people and agents) */

#include <libresearch.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * libresearch COMMAND [OPTIONS] [ARGS]
 *
 * Every command runs in-process by default (building an LrsContext from
 * the configuration) or, with --server / LIBRESEARCH_SERVER, against a
 * libresearchd instance's REST API. Both paths produce the same documents:
 * remote search JSON is parsed back into an LrsSearchResponse and rendered
 * by the same serializer.
 *
 * Contract for scripts and LLM agents (docs/cli.org):
 *   - machine formats (json, jsonl, yaml, csv) put only the document on
 *     stdout; diagnostics go to stderr; nothing prompts unless the
 *     caller asks for the fzf picker (search --fzf)
 *   - exit codes: 0 results, 1 no results, 2 usage, 3 every engine
 *     failed, 4 configuration, 5 network/remote/fetch failure
 */

#define EXIT_OK          (0)
#define EXIT_NO_RESULTS  (1)
#define EXIT_USAGE       (2)
#define EXIT_ALL_FAILED  (3)
#define EXIT_CONFIG      (4)
#define EXIT_NETWORK     (5)

static const gchar *license_text =
	"libresearch - a GLib/GObject metasearch engine\n"
	"Copyright (C) 2026 Zach Podbielniak\n\n"
	"This program is free software: you can redistribute it and/or modify\n"
	"it under the terms of the GNU Affero General Public License as published\n"
	"by the Free Software Foundation, either version 3 of the License, or\n"
	"(at your option) any later version.\n\n"
	"This program is distributed in the hope that it will be useful,\n"
	"but WITHOUT ANY WARRANTY; without even the implied warranty of\n"
	"MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the\n"
	"GNU Affero General Public License for more details.\n\n"
	"You should have received a copy of the GNU Affero General Public License\n"
	"along with this program.  If not, see <https://www.gnu.org/licenses/>.\n";

/* ------------------------------------------------------------------------ */
/* Options                                                                  */
/* ------------------------------------------------------------------------ */

typedef struct
{
	/* global */
	gchar      *config_path;
	gchar     **sets;
	gchar      *server;
	gchar      *token;
	gboolean    version;
	gboolean    license;
	gboolean    quiet;
	gboolean    verbose;
	gchar      *color;
	/* output */
	gchar      *format;
	gboolean    as_json;
	gboolean    as_jsonl;
	gboolean    as_yaml;
	gboolean    as_plain;
	gchar      *fields;
	/* search */
	gchar      *category;
	gchar      *engines;
	gint        page;
	gint        limit;
	gchar      *time_range;
	gchar      *language;
	gchar      *safesearch;
	gboolean    no_cache;
	gboolean    no_infobox;
	gboolean    fzf;
	gboolean    explain;
	gboolean    describe;
	/* fetch */
	gint        max_chars;
	gboolean    archive;
	gboolean    archive_only;
	/* read */
	gboolean    fresh;
	/* saved */
	gchar      *description;
	gboolean    replace;
	/* research */
	gboolean    deep;
	gint        pages;
	gboolean    progress;
} Options;

static Options opt = { 0 };

static GOptionEntry global_entries[] = {
	{ "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt.config_path,
	  "Use FILE instead of the system and user configuration", "FILE" },
	{ "set", 's', 0, G_OPTION_ARG_STRING_ARRAY, &opt.sets,
	  "Override a configuration key (repeatable), e.g. -s search.timeout_ms=2000", "KEY=VALUE" },
	{ "server", 0, 0, G_OPTION_ARG_STRING, &opt.server,
	  "Use a remote libresearchd instead of searching in-process (or LIBRESEARCH_SERVER)", "URL" },
	{ "token", 0, 0, G_OPTION_ARG_STRING, &opt.token,
	  "Bearer token for --server (or LIBRESEARCH_TOKEN)", "TOKEN" },
	{ "quiet", 'q', 0, G_OPTION_ARG_NONE, &opt.quiet, "Only print errors on stderr", NULL },
	{ "verbose", 'v', 0, G_OPTION_ARG_NONE, &opt.verbose, "Print debug diagnostics on stderr", NULL },
	{ "color", 0, 0, G_OPTION_ARG_STRING, &opt.color,
	  "Colour plain output: auto (default: when stdout is a terminal and NO_COLOR is unset), always or never", "WHEN" },
	{ "version", 'V', 0, G_OPTION_ARG_NONE, &opt.version, "Print the version and exit", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt.license, "Print the license (AGPLv3) and exit", NULL },
	{ NULL }
};

static GOptionEntry output_entries[] = {
	{ "format", 'f', 0, G_OPTION_ARG_STRING, &opt.format,
	  "Output format: plain, json, jsonl, yaml, csv, rss (default plain); research: text, markdown, org, json, yaml", "FORMAT" },
	{ "json", 'j', 0, G_OPTION_ARG_NONE, &opt.as_json, "Shorthand for --format json", NULL },
	{ "jsonl", 0, 0, G_OPTION_ARG_NONE, &opt.as_jsonl, "Shorthand for --format jsonl", NULL },
	{ "yaml", 'y', 0, G_OPTION_ARG_NONE, &opt.as_yaml, "Shorthand for --format yaml", NULL },
	{ "plain", 0, 0, G_OPTION_ARG_NONE, &opt.as_plain, "Shorthand for --format plain", NULL },
	{ "fields", 0, 0, G_OPTION_ARG_STRING, &opt.fields,
	  "Result fields to include, e.g. url,title,snippet", "LIST" },
	{ NULL }
};

static GOptionEntry search_entries[] = {
	{ "category", 'C', 0, G_OPTION_ARG_STRING, &opt.category,
	  "web, images, videos, news or code", "NAME" },
	{ "engines", 'e', 0, G_OPTION_ARG_STRING, &opt.engines,
	  "Only these engines, comma separated (see `libresearch engines`)", "IDS" },
	{ "page", 'p', 0, G_OPTION_ARG_INT, &opt.page, "Page number (1-50)", "N" },
	{ "limit", 'n', 0, G_OPTION_ARG_INT, &opt.limit, "Maximum results (1-100)", "N" },
	{ "time-range", 't', 0, G_OPTION_ARG_STRING, &opt.time_range,
	  "any, day, week, month or year", "RANGE" },
	{ "lang", 'l', 0, G_OPTION_ARG_STRING, &opt.language, "Language tag, e.g. en-US", "TAG" },
	{ "safesearch", 0, 0, G_OPTION_ARG_STRING, &opt.safesearch, "off, moderate or strict", "LEVEL" },
	{ "no-cache", 0, 0, G_OPTION_ARG_NONE, &opt.no_cache, "Ignore cached engine responses", NULL },
	{ "no-infobox", 0, 0, G_OPTION_ARG_NONE, &opt.no_infobox, "Skip instant answers", NULL },
	{ "fzf", 'i', 0, G_OPTION_ARG_NONE, &opt.fzf,
	  "Pick results in fzf (Tab marks several) and print the picked pages' text", NULL },
	{ "explain", 'x', 0, G_OPTION_ARG_NONE, &opt.explain,
	  "LQL: print the plan (each engine's translated query) instead of running it", NULL },
	{ "describe", 0, 0, G_OPTION_ARG_NONE, &opt.describe,
	  "LQL: print this instance's query environment as JSON (for lql-language-server) and exit", NULL },
	{ NULL }
};

static GOptionEntry fetch_entries[] = {
	{ "max-chars", 'm', 0, G_OPTION_ARG_INT, &opt.max_chars,
	  "Maximum characters of text (default extract.max_chars)", "N" },
	{ "archive", 'a', 0, G_OPTION_ARG_NONE, &opt.archive,
	  "If the page is gone or unreachable, read its newest Wayback Machine copy", NULL },
	{ "archive-only", 0, 0, G_OPTION_ARG_NONE, &opt.archive_only,
	  "Read the newest Wayback Machine copy instead of the live page", NULL },
	{ NULL }
};

static GOptionEntry read_entries[] = {
	{ "fresh", 0, 0, G_OPTION_ARG_NONE, &opt.fresh,
	  "read: read the page again instead of using a cached copy (reader.cache_ttl)", NULL },
	{ NULL }
};

static GOptionEntry research_entries[] = {
	{ "deep", 'd', 0, G_OPTION_ARG_NONE, &opt.deep,
	  "research: let the model write follow-up searches and read their pages too", NULL },
	{ "pages", 'P', 0, G_OPTION_ARG_INT, &opt.pages,
	  "research: pages to read (default modules.research.pages, up to max_pages)", "N" },
	{ "progress", 0, 0, G_OPTION_ARG_NONE, &opt.progress,
	  "research: progress lines on stderr even when it is not a terminal (editors, pipes)", NULL },
	{ NULL }
};

static GOptionEntry saved_entries[] = {
	{ "description", 'D', 0, G_OPTION_ARG_STRING, &opt.description,
	  "saved add: a note about the query (shown on /saved and in its feed)", "TEXT" },
	{ "replace", 0, 0, G_OPTION_ARG_NONE, &opt.replace,
	  "saved add: replace a query of the same name, keeping its feed key", NULL },
	{ NULL }
};

typedef struct
{
	const gchar  *name;
	const gchar  *args;
	const gchar  *summary;
	gboolean      search_opts;
	gboolean      fetch_opts;
	const gchar  *examples;
} Command;

static const Command commands[] = {
	{ "search", "QUERY...", "Search the web, images, videos, news or code", TRUE, TRUE,
	  "  libresearch search glib gobject tutorial\n"
	  "  libresearch search --fzf emacs                 # pick in fzf, read the page\n"
	  "  libresearch search -i -a emacs | less          # same; Wayback copy for dead links\n"
	  "  libresearch search --json -n 5 'rust async runtime comparison'\n"
	  "  libresearch search -C code -e github,crates 'yaml parser'\n"
	  "  libresearch search -C news -t week --jsonl --fields url,title,published fedora\n"
	  "  libresearch search '!w Tor network'            # bang: prints the redirect\n" },
	{ "query", "LQL", "Run an LQL query: search, filter, reshape and summarize results", TRUE, FALSE,
	  "  libresearch query 'search \"gtk4 list view\" | filter site(\"docs.gtk.org\") | fields url, title'\n"
	  "  libresearch query --explain 'search \"rust async\" | filter not site(\"reddit.com\") and filetype(\"pdf\")'\n"
	  "  libresearch query 'search \"yaml parser\", category: CODE | filter extra.stars > 100 | sort extra.stars DESC'\n"
	  "  libresearch query -f csv 'search \"fedora 44\", category: NEWS | filter published >= now() - 7d'\n"
	  "  libresearch query 'search \"glib\" | summarize count(), by: {host} | sort `count()` DESC | limit 10'\n"
	  "  libresearch search 'gobject signals | filter site(\"docs.gtk.org\")'   # pipe shorthand\n"
	  "  libresearch query --describe > ~/.config/lql/libresearch.json  # for lql-language-server\n" },
	{ "research", "QUESTION...", "Answer a question from the web with cited sources (research module)", TRUE, FALSE,
	  "  libresearch research 'how does io_uring compare to epoll for small reads'\n"
	  "  libresearch research --deep -P 10 'state of wayland color management 2026'\n"
	  "  libresearch research -f org 'gobject toggle references' > ~/Documents/notes/00_inbox/toggle_refs.org\n"
	  "  libresearch research -f markdown 'best practices for GTest fixtures'\n"
	  "  libresearch research --json -C code 'yaml parsers in C' | yq '.sources[].url'\n"
	  "  libresearch --server http://127.0.0.1:8087 research 'what is LQL'\n"
	  "  libresearch query 'research \"rust async runtimes\", deep: TRUE | filter kind == \"source\" | fields n, url, cited'\n" },
	{ "fetch", "URL", "Fetch a page and print its readable text (SSRF-guarded)", FALSE, TRUE,
	  "  libresearch fetch https://docs.gtk.org/gobject/concepts.html\n"
	  "  libresearch fetch --json -m 4000 https://example.org/article\n"
	  "  libresearch fetch --archive https://example.org/dead-link   # Wayback copy if gone\n" },
	{ "read", "URL", "Read a page into the reader's structured form (Wikipedia, Stack Overflow, recipes, ...)",
	  FALSE, FALSE,
	  "  libresearch read https://en.wikipedia.org/wiki/Tallow\n"
	  "  libresearch read -f org https://stackoverflow.com/questions/1642028 > ~/Documents/notes/00_inbox/so.org\n"
	  "  libresearch read --json https://www.seriouseats.com/the-food-lab-best-chili-recipe | yq '.recipe.ingredients'\n"
	  "  libresearch read --fresh https://github.com/libsoup/libsoup         # skip the cached copy\n"
	  "  libresearch --server http://127.0.0.1:8087 read https://man7.org/linux/man-pages/man2/open.2.html\n"
	  "  libresearch query 'search \"beef stew recipe\" | filter is_not_null(page_content) | fields title, page_content.recipe.ingredients'\n" },
	{ "infobox", "QUERY...", "Compute only the instant answers for a query", FALSE, FALSE,
	  "  libresearch infobox '2^10 + sqrt(144)'\n"
	  "  libresearch infobox 100 usd to eur\n"
	  "  libresearch infobox --json define serendipity\n" },
	{ "engines", "", "List engines, their categories and state", TRUE, FALSE,
	  "  libresearch engines\n"
	  "  libresearch engines -C code --json\n" },
	{ "bangs", "", "List the !bang shortcuts", FALSE, FALSE,
	  "  libresearch bangs\n"
	  "  libresearch bangs --json\n" },
	{ "modules", "", "List loaded modules and script plugins, and load errors", FALSE, FALSE,
	  "  libresearch modules\n" },
	{ "index", "stats|add URL|forget URL-OR-HOST|purge", "Manage the personal index (index module)", FALSE, FALSE,
	  "  libresearch index stats\n"
	  "  libresearch index add https://docs.gtk.org/gobject/concepts.html\n"
	  "  libresearch index forget https://example.org/private-page\n"
	  "  libresearch index forget example.org          # every page on the site\n"
	  "  libresearch index purge\n"
	  "  libresearch search -e index gobject signals   # search only the index\n" },
	{ "saved", "list|add NAME LQL|show NAME|run NAME|feed NAME|remove NAME",
	  "Save LQL queries, run them, and print them as RSS feeds", TRUE, FALSE,
	  "  libresearch saved add sabaton 'search \"sabaton\", engines: [\"genius\"] | fields song = link(title, url), artist = extra.artist'\n"
	  "  libresearch saved add -D 'new GTK posts' --replace gtk 'gtk4 | filter published >= now() - 7d'\n"
	  "  libresearch saved list\n"
	  "  libresearch saved show sabaton                 # the query and its feed URL\n"
	  "  libresearch saved run sabaton -f csv           # run it (history untouched)\n"
	  "  libresearch saved feed sabaton > sabaton.xml   # RSS; records rows not seen before\n"
	  "  libresearch saved remove sabaton\n" },
	{ "health", "", "Show engine health (meaningful with --server)", FALSE, FALSE,
	  "  libresearch --server http://127.0.0.1:8087 health --json\n" },
	{ "config", "check|dump|defaults|reference|paths", "Validate or print the configuration", FALSE, FALSE,
	  "  libresearch config check\n"
	  "  libresearch -s server.port=9000 config dump\n"
	  "  libresearch config defaults > ~/.config/libresearch/config.yaml\n" },
	{ "schema", "[search|fetch|engines|bangs|page]", "Print the JSON schema of an output document", FALSE, FALSE,
	  "  libresearch schema search\n" },
	{ "help", "[COMMAND]", "Show help for a command", FALSE, FALSE,
	  "  libresearch help search\n" },
	{ NULL, NULL, NULL, FALSE, FALSE, NULL }
};

static const Command *
find_command(
	const gchar  *name
){
	guint i;

	for (i = 0; commands[i].name != NULL; i++) {
		if (g_strcmp0(commands[i].name, name) == 0)
			return &commands[i];
	}
	return NULL;
}

static gchar *
general_help(void)
{
	GString *out = g_string_new("Usage:\n  libresearch [OPTIONS] COMMAND [ARGS]\n\nCommands:\n");
	guint i;

	for (i = 0; commands[i].name != NULL; i++)
		g_string_append_printf(out, "  %-9s %s\n", commands[i].name, commands[i].summary);
	g_string_append(out,
		"\nGlobal options:\n"
		"  -c, --config FILE     use FILE instead of the system and user configuration\n"
		"  -s, --set KEY=VALUE   override a configuration key (repeatable)\n"
		"  --server URL          talk to a libresearchd instead of searching in-process\n"
		"  --token TOKEN         bearer token for --server\n"
		"  -q, --quiet           only print errors\n"
		"  -v, --verbose         print debug diagnostics\n"
		"  --color WHEN          colour plain output: auto (default), always, never\n"
		"  -V, --version         print the version\n"
		"  --license             print the license (AGPLv3)\n"
		"\nExamples:\n"
		"  libresearch search glib gobject tutorial\n"
		"  libresearch search --json -n 5 'best practices for libsoup3 async'\n"
		"  libresearch fetch --plain https://docs.gtk.org/glib/\n"
		"  libresearch search --fzf emacs     # pick results in fzf and read them\n"
		"  libresearch infobox '3 ft to cm'\n"
		"  libresearch --server http://127.0.0.1:8087 search -C news linux\n"
		"\nFor agents: search with --json (or --jsonl --fields url,title,snippet), then\n"
		"`libresearch fetch --plain URL` to read a result (--archive for dead links); cite the URLs.\n"
		"Exit codes: 0 results, 1 no results, 2 usage, 3 all engines failed,\n"
		"4 configuration error, 5 network/remote failure.\n"
		"\nRun `libresearch help COMMAND` for command options.\n");
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

static LrsOutputFormat output_format = LRS_OUTPUT_FORMAT_PLAIN;
/* research's own formats (text, markdown, org); json/yaml follow output_format */
static LrsResearchFormat research_format = LRS_RESEARCH_FORMAT_TEXT;
static gchar **field_list = NULL;
static gboolean use_color = FALSE;

/* SGR sequences for the CLI's own coloured text (fetch header, picker);
 * plain ANSI colours, so the terminal theme picks the shades */
#define SGR_RESET    "\033[0m"
#define SGR_BOLD     "\033[1m"
#define SGR_DIM      "\033[2m"
#define SGR_GREEN    "\033[32m"
#define SGR_YELLOW   "\033[33m"
#define SGR_BLUE     "\033[1;34m"
#define SGR_MAGENTA  "\033[35m"
#define SGR_CYAN     "\033[36m"

/* @sgr when stdout is coloured, "" otherwise */
static const gchar *
paint(
	const gchar  *sgr
){
	return use_color ? sgr : "";
}

/*
 * Resolves --color: "always" and "never" are explicit; "auto" (or no
 * option) colours only when stdout is a terminal, NO_COLOR is unset or
 * empty (https://no-color.org) and TERM is not "dumb". Machine formats
 * are never coloured. Returns FALSE for an unknown WHEN.
 */
static gboolean
resolve_color(
	const gchar  *when
){
	const gchar *no_color = g_getenv("NO_COLOR");

	if (when == NULL || g_strcmp0(when, "auto") == 0)
		use_color = isatty(STDOUT_FILENO) && (no_color == NULL || no_color[0] == '\0') &&
		            g_strcmp0(g_getenv("TERM"), "dumb") != 0;
	else if (g_strcmp0(when, "always") == 0)
		use_color = TRUE;
	else if (g_strcmp0(when, "never") == 0)
		use_color = FALSE;
	else
		return FALSE;
	if (output_format != LRS_OUTPUT_FORMAT_PLAIN)
		use_color = FALSE;
	return TRUE;
}

static gboolean
is_machine_format(void)
{
	return output_format != LRS_OUTPUT_FORMAT_PLAIN && output_format != LRS_OUTPUT_FORMAT_RSS;
}

static void
print_text(
	const gchar  *text
){
	fputs(text, stdout);
	if (text[0] != '\0' && text[strlen(text) - 1] != '\n')
		fputc('\n', stdout);
	fflush(stdout);
}

/* Prints a JSON node in the selected machine format (json or yaml). */
static void
print_document(
	JsonNode  *node
){
	g_autofree gchar *text = NULL;

	if (output_format == LRS_OUTPUT_FORMAT_YAML)
		text = lrs_json_to_yaml(node);
	else
		text = lrs_json_to_string(node, output_format != LRS_OUTPUT_FORMAT_JSONL);
	print_text(text);
}

/* Reports an error: always on stderr; also as a JSON document on stdout in
 * machine formats so an agent reading stdout sees why it got nothing. */
static gint
report_error(
	const GError  *error,
	gint           code
){
	g_printerr("libresearch: %s\n", error->message);
	if (is_machine_format() && output_format != LRS_OUTPUT_FORMAT_CSV) {
		g_autoptr(JsonNode) node = lrs_error_to_json(error);

		print_document(node);
	}
	return code;
}

static gint
exit_code_for(
	const GError  *error
){
	if (error->domain != LRS_ERROR)
		return EXIT_NETWORK;
	switch ((LrsError)error->code) {
	case LRS_ERROR_CONFIG:
	case LRS_ERROR_MODULE:
		return EXIT_CONFIG;
	case LRS_ERROR_INVALID_ARGUMENT:
	case LRS_ERROR_NO_ENGINES:
		return EXIT_USAGE;
	case LRS_ERROR_ALL_ENGINES_FAILED:
		return EXIT_ALL_FAILED;
	default:
		return EXIT_NETWORK;
	}
}

static void
log_handler(
	const gchar     *domain,
	GLogLevelFlags   level,
	const gchar     *message,
	gpointer         user_data
){
	(void)user_data;
	if (opt.quiet && !(level & (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL)))
		return;
	if (!opt.verbose && (level & (G_LOG_LEVEL_DEBUG | G_LOG_LEVEL_INFO | G_LOG_LEVEL_MESSAGE)))
		return;
	g_printerr("libresearch: %s%s%s\n", domain != NULL ? domain : "", domain != NULL ? ": " : "",
	           message);
}

static gchar *
join_args(
	gint     argc,
	gchar  **argv,
	gint     first
){
	GString *out = g_string_new(NULL);
	gint i;

	for (i = first; i < argc; i++) {
		if (out->len > 0)
			g_string_append_c(out, ' ');
		g_string_append(out, argv[i]);
	}
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* Remote mode                                                              */
/* ------------------------------------------------------------------------ */

static const gchar *
remote_server(void)
{
	const gchar *env;

	if (opt.server != NULL && opt.server[0] != '\0')
		return opt.server;
	env = g_getenv("LIBRESEARCH_SERVER");
	return env != NULL && env[0] != '\0' ? env : NULL;
}

/* GETs an API path from the server and parses the JSON body. API errors
 * ({"error": ...}) become GErrors with the server's message. */
static JsonNode *
remote_get(
	const gchar  *path_and_query,
	GError      **error
){
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 60, NULL);
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *url = NULL;
	const gchar *server = remote_server();
	const gchar *token = opt.token != NULL ? opt.token : g_getenv("LIBRESEARCH_TOKEN");
	JsonNode *root;
	const gchar *data;
	gsize len;

	url = g_strconcat(server, g_str_has_suffix(server, "/") ? path_and_query + 1 : path_and_query, NULL);
	message = soup_message_new("GET", url);
	if (message == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "invalid server URL '%s'", server);
		return NULL;
	}
	soup_message_headers_replace(soup_message_get_request_headers(message), "Accept", "application/json");
	if (token != NULL && token[0] != '\0') {
		g_autofree gchar *auth = g_strconcat("Bearer ", token, NULL);

		soup_message_headers_replace(soup_message_get_request_headers(message), "Authorization", auth);
	}
	body = soup_session_send_and_read(session, message, NULL, error);
	if (body == NULL)
		return NULL;
	parser = json_parser_new();
	/* fetch the length first: argument evaluation order is unspecified */
	data = g_bytes_get_data(body, &len);
	if (!json_parser_load_from_data(parser, data, (gssize)len, NULL)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_HTTP, "%s answered HTTP %u without JSON",
		            server, soup_message_get_status(message));
		return NULL;
	}
	root = json_parser_get_root(parser);
	if (JSON_NODE_HOLDS_OBJECT(root) && json_object_has_member(json_node_get_object(root), "error")) {
		JsonObject *err = json_object_get_object_member(json_node_get_object(root), "error");
		const gchar *code = err != NULL ? json_object_get_string_member_with_default(err, "code", "") : "";
		const gchar *msg = err != NULL ? json_object_get_string_member_with_default(err, "message", "") : "";
		gint lrs_code = LRS_ERROR_HTTP;

		/* an LQL error carries a caret excerpt of the query */
		if (err != NULL && json_object_has_member(err, "detail") && !json_object_get_null_member(err, "detail"))
			msg = json_object_get_string_member(err, "detail");
		if (g_strcmp0(code, "invalid_argument") == 0 || g_strcmp0(code, "invalid_query") == 0)
			lrs_code = LRS_ERROR_INVALID_ARGUMENT;
		else if (g_strcmp0(code, "no_engines") == 0)
			lrs_code = LRS_ERROR_NO_ENGINES;
		else if (g_strcmp0(code, "forbidden") == 0)
			lrs_code = LRS_ERROR_FORBIDDEN;
		g_set_error(error, LRS_ERROR, lrs_code, "server: %s", msg);
		return NULL;
	}
	if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(message))) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_HTTP, "%s answered HTTP %u", server,
		            soup_message_get_status(message));
		return NULL;
	}
	return json_node_copy(root);
}

static void
append_param(
	GString      *query,
	const gchar  *name,
	const gchar  *value
){
	g_autofree gchar *escaped = NULL;

	if (value == NULL || value[0] == '\0')
		return;
	escaped = g_uri_escape_string(value, NULL, FALSE);
	g_string_append_printf(query, "%s%s=%s", query->len > 0 ? "&" : "", name, escaped);
}

/* ------------------------------------------------------------------------ */
/* Waiting for one async operation on a private main context               */
/* ------------------------------------------------------------------------ */

typedef struct
{
	GMainLoop     *loop;
	GAsyncResult  *result;
} Waiter;

static void
on_waited(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	Waiter *waiter = user_data;

	(void)source;
	waiter->result = g_object_ref(result);
	g_main_loop_quit(waiter->loop);
}

/* Spins @waiter's loop until the callback stored a result. */
static void
waiter_run(
	Waiter  *waiter
){
	if (waiter->result == NULL)
		g_main_loop_run(waiter->loop);
}

/* ------------------------------------------------------------------------ */
/* In-process context                                                       */
/* ------------------------------------------------------------------------ */

static LrsContext *
build_context(
	gint  *out_code
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsConfig) config = NULL;
	LrsContext *context;

	config = lrs_context_load_config(opt.config_path, (const gchar * const *)opt.sets, &error);
	if (config == NULL) {
		*out_code = report_error(error, EXIT_CONFIG);
		return NULL;
	}
	context = lrs_context_new(config, NULL, LRS_CONTEXT_NONE, &error);
	if (context == NULL) {
		*out_code = report_error(error, EXIT_CONFIG);
		return NULL;
	}
	return context;
}

/* ------------------------------------------------------------------------ */
/* Commands                                                                 */
/* ------------------------------------------------------------------------ */

static gint
cmd_fetch(
	const gchar  *url
);

/* Makes @text safe for one tab-separated fzf field: tabs, newlines and
 * other control characters become spaces. */
static gchar *
picker_field(
	const gchar  *text
){
	gchar *out = g_strdup(text != NULL ? text : "");
	gchar *p;

	for (p = out; *p != '\0'; p++) {
		if ((guchar)*p < 0x20 || *p == 0x7f)
			*p = ' ';
	}
	return out;
}

/* Terminal columns @text occupies: wide (CJK) characters take two,
 * combining marks none. */
static guint
display_width(
	const gchar  *text
){
	const gchar *p;
	guint width = 0;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p)) {
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iszerowidth(c))
			continue;
		width += g_unichar_iswide(c) ? 2 : 1;
	}
	return width;
}

/* Appends @text to @out as a column exactly @width cells wide: cut with
 * "…" when longer, padded with spaces when shorter. */
static void
append_column(
	GString      *out,
	const gchar  *text,
	guint         width
){
	const gchar *p;
	guint used = 0;

	if (display_width(text) <= width) {
		g_string_append(out, text);
		used = display_width(text);
	} else {
		/* keep whole characters while one cell is left for the ellipsis */
		for (p = text; *p != '\0'; p = g_utf8_next_char(p)) {
			gunichar c = g_utf8_get_char(p);
			guint w = g_unichar_iszerowidth(c) ? 0 : g_unichar_iswide(c) ? 2 : 1;

			if (used + w > width - 1)
				break;
			g_string_append_unichar(out, c);
			used += w;
		}
		g_string_append(out, "\xe2\x80\xa6"); /* U+2026 HORIZONTAL ELLIPSIS */
		used++;
	}
	for (; used < width; used++)
		g_string_append_c(out, ' ');
}

/* The URL without its scheme: the column has no room for "https://". */
static const gchar *
url_for_column(
	const gchar  *url
){
	if (g_str_has_prefix(url, "https://"))
		return url + 8;
	if (g_str_has_prefix(url, "http://"))
		return url + 7;
	return url;
}

/* caps on the picker's title and engines columns, in cells */
#define PICKER_TITLE_MAX    (60)
#define PICKER_ENGINES_MAX  (24)

/*
 * search --fzf: hands the results to fzf (or $LIBRESEARCH_FZF), then
 * fetches every picked result with the fetch options and prints it.
 *
 * Each input line is "INDEX \t ROW \t URL \t SNIPPET \t TITLE \t ENGINES".
 * fzf shows only ROW, the result as aligned columns (rank, title,
 * engines, URL without its scheme), previews the title, URL, snippet
 * and engines, and prints the picked lines, whose leading index maps
 * back into @response. fzf draws its interface on the terminal, so
 * stdout stays the pages' text, and the rows are coloured unless
 * --color=never or NO_COLOR says otherwise.
 */
static gint
cmd_pick(
	LrsSearchResponse  *response
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GString) input = g_string_new(NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) picker = NULL;
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *picked = NULL;
	g_autofree gchar *header = NULL;
	g_autofree gchar *query_line = picker_field(response->query->text);
	g_autoptr(GPtrArray) titles = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) engine_lists = g_ptr_array_new_with_free_func(g_free);
	const gchar *program = g_getenv("LIBRESEARCH_FZF");
	const gchar *no_color = g_getenv("NO_COLOR");
	gboolean color = g_strcmp0(opt.color, "never") != 0 && (no_color == NULL || no_color[0] == '\0');
	guint title_width = 5;
	guint engines_width = 7;
	gint status;
	gint code = EXIT_NO_RESULTS;
	guint fetched = 0;
	guint i;

	/* the picker command: LIBRESEARCH_FZF may carry its own arguments */
	if (program == NULL || program[0] == '\0')
		program = "fzf";
	if (!g_shell_parse_argv(program, NULL, &picker, &error)) {
		g_printerr("libresearch: LIBRESEARCH_FZF: %s\n", error->message);
		return EXIT_USAGE;
	}
	for (i = 0; picker[i] != NULL; i++)
		g_ptr_array_add(argv, g_strdup(picker[i]));
	header = g_strdup_printf("%s: %u results. Enter reads, Tab marks several, Esc quits",
	                         query_line, response->results->len);
	g_ptr_array_add(argv, g_strdup("--multi"));
	g_ptr_array_add(argv, g_strdup("--ansi"));
	g_ptr_array_add(argv, g_strdup("--delimiter=\t"));
	g_ptr_array_add(argv, g_strdup("--with-nth=2"));
	g_ptr_array_add(argv, g_strdup("--prompt=libresearch> "));
	g_ptr_array_add(argv, g_strconcat("--header=", header, NULL));
	g_ptr_array_add(argv, g_strdup(color ?
		"--preview=printf '\\033[1;34m%s\\033[0m\\n\\033[32m%s\\033[0m\\n\\n%s\\n\\n\\033[2m%s\\033[0m\\n' {5} {3} {4} {6}" :
		"--preview=printf '%s\\n%s\\n\\n%s\\n\\n%s\\n' {5} {3} {4} {6}"));
	g_ptr_array_add(argv, g_strdup("--preview-window=down,35%,wrap"));
	g_ptr_array_add(argv, NULL);

	/* first pass: clean titles and engine lists, and the column widths */
	for (i = 0; i < response->results->len; i++) {
		LrsResult *result = g_ptr_array_index(response->results, i);
		g_autofree gchar *raw = g_utf8_make_valid(result->title != NULL && result->title[0] != '\0' ?
		                                          result->title : result->url, -1);
		g_autoptr(GString) joined = g_string_new(NULL);
		gchar *title = picker_field(raw);
		gchar *engines;
		guint e;

		for (e = 0; e < result->engines->len; e++)
			g_string_append_printf(joined, "%s%s", e > 0 ? "," : "",
			                       (const gchar *)g_ptr_array_index(result->engines, e));
		engines = picker_field(joined->str);
		title_width = MAX(title_width, MIN(display_width(title), PICKER_TITLE_MAX));
		engines_width = MAX(engines_width, MIN(display_width(engines), PICKER_ENGINES_MAX));
		g_ptr_array_add(titles, title);
		g_ptr_array_add(engine_lists, engines);
	}

	/* second pass: one line per result, in rank order */
	for (i = 0; i < response->results->len; i++) {
		LrsResult *result = g_ptr_array_index(response->results, i);
		g_autofree gchar *url = picker_field(result->url);
		g_autofree gchar *snippet = picker_field(result->snippet);
		const gchar *title = g_ptr_array_index(titles, i);
		const gchar *engines = g_ptr_array_index(engine_lists, i);

		g_string_append_printf(input, "%u\t%s%3u%s  ", i, color ? SGR_DIM : "", i + 1, color ? SGR_RESET : "");
		if (color)
			g_string_append(input, SGR_BOLD);
		append_column(input, title, title_width);
		g_string_append_printf(input, "%s  %s", color ? SGR_RESET : "", color ? SGR_MAGENTA : "");
		append_column(input, engines, engines_width);
		g_string_append_printf(input, "%s  %s%s%s\t%s\t%s\t%s\t%s\n",
		                       color ? SGR_RESET : "", color ? SGR_CYAN : "", url_for_column(url),
		                       color ? SGR_RESET : "", url, snippet, title, engines);
	}

	/* run the picker: our pipe on its stdin, the picked lines on its stdout */
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE);
	process = g_subprocess_launcher_spawnv(launcher, (const gchar * const *)argv->pdata, &error);
	if (process == NULL) {
		g_printerr("libresearch: cannot run %s: %s\n"
		           "  --fzf needs fzf on PATH (Fedora package: fzf), or LIBRESEARCH_FZF set to a picker\n",
		           picker[0], error->message);
		return EXIT_USAGE;
	}
	if (!g_subprocess_communicate_utf8(process, input->str, NULL, &picked, NULL, &error)) {
		g_printerr("libresearch: %s: %s\n", picker[0], error->message);
		return EXIT_USAGE;
	}
	status = g_subprocess_get_if_exited(process) ? g_subprocess_get_exit_status(process) : 130;
	/* fzf: 1 = no match, 130 = Esc / Ctrl-C; nothing picked is not an error */
	if (status == 1 || status == 130 || picked == NULL || picked[0] == '\0') {
		if (!opt.quiet)
			g_printerr("libresearch: nothing picked\n");
		return EXIT_NO_RESULTS;
	}
	if (status != 0) {
		g_printerr("libresearch: %s exited with status %d\n", picker[0], status);
		return EXIT_USAGE;
	}

	/* fetch every picked result; the first failure decides the exit code */
	lines = g_strsplit(picked, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		gchar *end = NULL;
		guint64 index;
		LrsResult *result;
		gint one;

		if (lines[i][0] == '\0')
			continue;
		index = g_ascii_strtoull(lines[i], &end, 10);
		if (end == lines[i] || *end != '\t' || index >= response->results->len) {
			g_printerr("libresearch: %s returned a line that is not a result: %s\n", picker[0], lines[i]);
			continue;
		}
		result = g_ptr_array_index(response->results, (guint)index);
		/* separate several pages in the human format */
		if (fetched > 0 && !is_machine_format())
			g_print("\n");
		one = cmd_fetch(result->url);
		fetched++;
		if (code == EXIT_NO_RESULTS || (code == EXIT_OK && one != EXIT_OK))
			code = one;
	}
	return code;
}

/* Applies the search options (category, engines, page, limit, time range,
 * safesearch, language, cache, infoboxes) to @query. */
static gint
fill_query(
	LrsQuery    *query,
	LrsContext  *context
){
	LrsConfig *config = lrs_context_get_config(context);

	if (!lrs_category_from_string(opt.category != NULL ? opt.category :
	                              lrs_config_get_string(config, "search.default_category"),
	                              &query->category)) {
		g_printerr("libresearch: unknown category '%s'\n", opt.category);
		return EXIT_USAGE;
	}
	if (opt.engines != NULL) {
		g_auto(GStrv) ids = g_strsplit(opt.engines, ",", -1);

		lrs_query_set_engines(query, (const gchar * const *)ids);
	}
	query->page = opt.page > 0 ? (guint)opt.page : 1;
	query->limit = opt.limit > 0 ? (guint)opt.limit : 0;
	if (opt.page < 0 || opt.limit < 0) {
		g_printerr("libresearch: --page and --limit must be positive\n");
		return EXIT_USAGE;
	}
	if (opt.time_range != NULL && !lrs_time_range_from_string(opt.time_range, &query->time_range)) {
		g_printerr("libresearch: unknown time range '%s'\n", opt.time_range);
		return EXIT_USAGE;
	}
	if (!lrs_safesearch_from_string(opt.safesearch != NULL ? opt.safesearch :
	                                lrs_config_get_string(config, "search.safesearch"),
	                                &query->safesearch)) {
		g_printerr("libresearch: unknown safesearch level '%s'\n", opt.safesearch);
		return EXIT_USAGE;
	}
	lrs_query_set_language(query, opt.language);
	query->no_cache = opt.no_cache;
	query->infoboxes = !opt.no_infobox;
	return EXIT_OK;
}

/* The exit code of an LQL failure: the query's fault is a usage error, a
 * failed search a network one. */
static gint
query_exit_code(
	const GError  *error
){
	if (error->domain == LQL_ERROR)
		return error->code == LQL_ERROR_SOURCE ? EXIT_NETWORK : EXIT_USAGE;
	return exit_code_for(error);
}

/* Prints an LQL error with a caret under the offending text. */
static gint
report_query_error(
	const gchar   *text,
	const GError  *error
){
	if (error->domain == LQL_ERROR) {
		g_autofree gchar *formatted = lql_error_format(text, error);
		g_autoptr(GError) wrapped = g_error_new_literal(LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, formatted);

		report_error(wrapped, EXIT_USAGE);
		return query_exit_code(error);
	}
	return report_error(error, query_exit_code(error));
}

/* Prints a query result in the selected format; the exit code says whether
 * it has rows. Engines that failed are reported on stderr. */
static gint
print_query_result(
	LrsLqlResult  *result,
	const gchar   *text
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) statuses = lrs_lql_result_collect_statuses(result);
	g_autofree gchar *rendered = NULL;
	guint failed = 0;
	guint i;

	rendered = lrs_serialize_table(result, text, output_format, (const gchar * const *)field_list, &error);
	if (rendered == NULL)
		return report_error(error, EXIT_USAGE);
	print_text(rendered);
	/* what failed without stopping the run (pages page_content could not read) */
	for (i = 0; !opt.quiet && result->warnings != NULL && i < result->warnings->len; i++)
		g_printerr("libresearch: ! warning: %s\n", (const gchar *)g_ptr_array_index(result->warnings, i));
	for (i = 0; i < statuses->len; i++) {
		LrsEngineStatus *status = g_ptr_array_index(statuses, i);

		if (status->state != LRS_ENGINE_STATE_OK && status->state != LRS_ENGINE_STATE_EMPTY) {
			failed++;
			if (!opt.quiet)
				g_printerr("libresearch: %s: %s%s%s\n", status->engine_id,
				           lrs_engine_state_to_string(status->state),
				           status->message != NULL ? ": " : "", status->message != NULL ? status->message : "");
		}
	}
	if (result->explain != NULL)
		return EXIT_OK;
	if (statuses->len > 0 && failed == statuses->len)
		return EXIT_ALL_FAILED;
	return result->table != NULL && lql_table_get_n_rows(result->table) > 0 ? EXIT_OK : EXIT_NO_RESULTS;
}

/* libresearch query --describe: the environment as lql-environment/1 JSON,
 * locally or from the --server's /api/v1/query/environment. */
static gint
describe_environment(
	LrsContext  *context
){
	g_autoptr(GError) error = NULL;

	if (context == NULL && remote_server() != NULL) {
		g_autoptr(JsonNode) doc = remote_get("/api/v1/query/environment", &error);
		g_autofree gchar *text = NULL;

		if (doc == NULL)
			return report_error(error, exit_code_for(error));
		text = lrs_json_to_string(doc, TRUE);
		print_text(text);
		return EXIT_OK;
	} else {
		g_autoptr(LrsContext) owned = NULL;
		g_autofree gchar *json = NULL;
		gint code = 0;

		if (context == NULL) {
			owned = build_context(&code);
			if (owned == NULL)
				return code;
			context = owned;
		}
		json = lql_environment_describe(lrs_context_get_lql_environment(context));
		print_text(json);
		return EXIT_OK;
	}
}

/* libresearch query 'LQL': in-process in @context (or a new one), or on
 * the --server through /api/v1/query. The search options are the defaults
 * of every search the query runs. */
static gint
cmd_query(
	const gchar  *text,
	LrsContext   *context
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsLqlResult) result = NULL;

	if (opt.describe)
		return describe_environment(context);
	if (text == NULL || text[0] == '\0') {
		g_printerr("libresearch: query needs an LQL query (try `libresearch help query`)\n");
		return EXIT_USAGE;
	}
	if (opt.fzf) {
		g_printerr("libresearch: --fzf picks search results; use `libresearch search --fzf`\n");
		return EXIT_USAGE;
	}

	if (context == NULL && remote_server() != NULL) {
		g_autoptr(GString) params = g_string_new(NULL);
		g_autoptr(JsonNode) doc = NULL;
		g_autofree gchar *path = NULL;

		g_autofree gchar *page = opt.page > 0 ? g_strdup_printf("%d", opt.page) : NULL;
		g_autofree gchar *limit = opt.limit > 0 ? g_strdup_printf("%d", opt.limit) : NULL;

		append_param(params, "q", text);
		append_param(params, "explain", opt.explain ? "1" : NULL);
		append_param(params, "page", page);
		append_param(params, "limit", limit);
		append_param(params, "category", opt.category);
		append_param(params, "engines", opt.engines);
		append_param(params, "time_range", opt.time_range);
		append_param(params, "safesearch", opt.safesearch);
		append_param(params, "lang", opt.language);
		append_param(params, "nocache", opt.no_cache ? "1" : NULL);
		path = g_strdup_printf("/api/v1/query?%s", params->str);
		doc = remote_get(path, &error);
		if (doc == NULL)
			return report_error(error, exit_code_for(error));
		result = lrs_lql_result_from_json(doc, &error);
		if (result == NULL)
			return report_error(error, EXIT_NETWORK);
		/* the document as the server sent it keeps the engine statuses */
		if ((output_format == LRS_OUTPUT_FORMAT_JSON || output_format == LRS_OUTPUT_FORMAT_YAML) &&
		    (field_list == NULL || field_list[0] == NULL)) {
			print_document(doc);
			return result->explain != NULL || lql_table_get_n_rows(result->table) > 0 ? EXIT_OK : EXIT_NO_RESULTS;
		}
		return print_query_result(result, text);
	} else {
		g_autoptr(LrsContext) owned = NULL;
		g_autoptr(LrsQuery) base = NULL;
		g_autofree gchar *rewritten = NULL;
		gint code = 0;

		if (context == NULL) {
			owned = build_context(&code);
			if (owned == NULL)
				return code;
			context = owned;
		}
		/* "lql:" and the shorthand work here too */
		rewritten = lrs_lql_normalize(lrs_context_get_lql_environment(context), text);
		text = rewritten;
		base = lrs_query_new("");
		code = fill_query(base, context);
		if (code != EXIT_OK)
			return code;
		result = lrs_lql_run_sync(context, text, base, NULL, opt.explain, NULL, &error);
		if (result == NULL)
			return report_query_error(text, error);
		return print_query_result(result, text);
	}
}

static gint
cmd_search(
	const gchar  *text,
	gboolean      infobox_only
){
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *rendered = NULL;

	if (text == NULL || text[0] == '\0') {
		g_printerr("libresearch: %s needs a query (try `libresearch help %s`)\n",
		           infobox_only ? "infobox" : "search", infobox_only ? "infobox" : "search");
		return EXIT_USAGE;
	}
	if (infobox_only && opt.fzf) {
		g_printerr("libresearch: --fzf picks search results; infobox has none\n");
		return EXIT_USAGE;
	}
	/* a server recognises the "lql:" prefix; the shorthand needs its commands */
	if (!infobox_only && remote_server() != NULL &&
	    g_ascii_strncasecmp(text, LRS_LQL_PREFIX, strlen(LRS_LQL_PREFIX)) == 0)
		return cmd_query(text, NULL);
	if (remote_server() != NULL && !lrs_serialize_validate_fields((const gchar * const *)field_list, &error))
		return report_error(error, EXIT_USAGE);

	if (remote_server() != NULL) {
		g_autoptr(GString) params = g_string_new(NULL);
		g_autoptr(JsonNode) doc = NULL;
		g_autofree gchar *path = NULL;
		g_autofree gchar *page = opt.page > 0 ? g_strdup_printf("%d", opt.page) : NULL;
		g_autofree gchar *limit = opt.limit > 0 ? g_strdup_printf("%d", opt.limit) : NULL;

		append_param(params, "q", text);
		if (!infobox_only) {
			append_param(params, "category", opt.category);
			append_param(params, "engines", opt.engines);
			append_param(params, "page", page);
			append_param(params, "limit", limit);
			append_param(params, "time_range", opt.time_range);
			append_param(params, "safesearch", opt.safesearch);
			append_param(params, "infobox", opt.no_infobox ? "0" : NULL);
			append_param(params, "nocache", opt.no_cache ? "1" : NULL);
		}
		append_param(params, "lang", opt.language);
		path = g_strdup_printf("/api/v1/%s?%s", infobox_only ? "infobox" : "search", params->str);
		doc = remote_get(path, &error);
		if (doc == NULL)
			return report_error(error, exit_code_for(error));
		response = lrs_search_response_from_json(doc, &error);
		if (response == NULL)
			return report_error(error, EXIT_NETWORK);
	} else {
		g_autoptr(LrsContext) context = NULL;
		g_autoptr(LrsSearchService) service = NULL;
		g_autoptr(LrsQuery) query = NULL;
		LrsConfig *config;
		gint code = 0;

		context = build_context(&code);
		if (context == NULL)
			return code;
		config = lrs_context_get_config(context);
		(void)config;

		/* LQL typed as a search: "TEXT | COMMAND ..." or "lql: ..." */
		if (!infobox_only) {
			g_autofree gchar *lql = NULL;

			if (lrs_lql_detect(lrs_context_get_lql_environment(context), text, &lql))
				return cmd_query(lql, context);
		}
		if (!lrs_serialize_validate_fields((const gchar * const *)field_list, &error))
			return report_error(error, EXIT_USAGE);
		query = lrs_query_new(text);
		code = fill_query(query, context);
		if (code != EXIT_OK)
			return code;

		if (infobox_only) {
			/* infoboxes need no engine: answer from the providers directly */
			GPtrArray *providers = lrs_context_get_infobox_providers(context);
			g_autoptr(GMainContext) main_context = g_main_context_new();
			guint i;

			g_main_context_push_thread_default(main_context);
			response = lrs_search_response_new(query);
			for (i = 0; i < providers->len; i++) {
				LrsInfoboxProvider *provider = g_ptr_array_index(providers, i);
				g_autoptr(GError) box_error = NULL;
				Waiter waiter;
				LrsInfobox *box;

				if (!lrs_infobox_provider_matches(provider, query))
					continue;
				waiter.loop = g_main_loop_new(main_context, FALSE);
				waiter.result = NULL;
				lrs_infobox_provider_fetch_async(provider, lrs_context_get_http_client(context),
				                                 lrs_context_get_cache(context), query, NULL,
				                                 on_waited, &waiter);
				waiter_run(&waiter);
				box = lrs_infobox_provider_fetch_finish(provider, waiter.result, &box_error);
				if (box != NULL)
					g_ptr_array_add(response->infoboxes, box);
				else if (box_error != NULL)
					g_printerr("libresearch: %s: %s\n", lrs_infobox_provider_get_id(provider),
					           box_error->message);
				g_object_unref(waiter.result);
				g_main_loop_unref(waiter.loop);
			}
			/* finish fire-and-forget work (HTTP stream closes) queued on it */
			while (g_main_context_iteration(main_context, FALSE))
				;
			g_main_context_pop_thread_default(main_context);
		} else {
			service = lrs_search_service_new(context);
			response = lrs_search_service_search_sync(service, query, NULL, NULL, &error);
			if (response == NULL)
				return report_error(error, exit_code_for(error));
		}
	}

	if (infobox_only) {
		/* only the infoboxes matter; render them through the same paths */
		g_ptr_array_set_size(response->results, 0);
	}
	/* --fzf: the picker replaces the listing whenever there is something to pick */
	if (opt.fzf && response->redirect == NULL && response->results->len > 0)
		return cmd_pick(response);
	if (output_format == LRS_OUTPUT_FORMAT_PLAIN)
		rendered = lrs_serialize_plain(response, (const gchar * const *)field_list, use_color);
	else
		rendered = lrs_serialize_response(response, output_format, (const gchar * const *)field_list, NULL);
	print_text(rendered);

	if (infobox_only)
		return response->infoboxes->len > 0 ? EXIT_OK : EXIT_NO_RESULTS;
	if (response->redirect != NULL)
		return EXIT_OK;
	if (lrs_search_response_all_failed(response))
		return EXIT_ALL_FAILED;
	return response->results->len > 0 || response->infoboxes->len > 0 ? EXIT_OK : EXIT_NO_RESULTS;
}

/*
 * libresearch read URL: the page through the reader (any page: site
 * adapters first, the generic one otherwise), printed as text, org
 * (-f org) or the page_content record (--json, -f json/yaml).
 */
static gint
cmd_read(
	const gchar  *url
){
	g_autoptr(JsonNode) page = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	const gchar *format = opt.format;

	if (url == NULL) {
		g_printerr("libresearch: read needs a URL (try `libresearch help read`)\n");
		return EXIT_USAGE;
	}
	if (opt.as_json)
		format = "json";
	else if (opt.as_yaml)
		format = "yaml";
	if (format != NULL && strcmp(format, "json") != 0 && strcmp(format, "yaml") != 0 &&
	    strcmp(format, "org") != 0 && strcmp(format, "text") != 0 && strcmp(format, "plain") != 0) {
		g_printerr("libresearch: read prints text, org, json or yaml, not '%s'\n", format);
		return EXIT_USAGE;
	}

	/* the record: from the server, or read here */
	if (remote_server() != NULL) {
		g_autoptr(GString) params = g_string_new(NULL);
		g_autofree gchar *path = NULL;

		append_param(params, "url", url);
		append_param(params, "fresh", opt.fresh ? "1" : NULL);
		path = g_strdup_printf("/api/v1/read?%s", params->str);
		page = remote_get(path, &error);
		if (page == NULL)
			return report_error(error, exit_code_for(error));
	} else {
		g_autoptr(LrsContext) context = NULL;
		g_autoptr(GMainContext) main_context = g_main_context_new();
		gint code = 0;
		Waiter waiter;

		context = build_context(&code);
		if (context == NULL)
			return code;
		g_main_context_push_thread_default(main_context);
		waiter.loop = g_main_loop_new(main_context, FALSE);
		waiter.result = NULL;
		lrs_reader_read_async(context, url,
		                      LRS_READER_FLAG_ANY_PAGE | (opt.fresh ? LRS_READER_FLAG_NO_CACHE : 0),
		                      NULL, on_waited, &waiter);
		waiter_run(&waiter);
		page = lrs_reader_read_finish(context, waiter.result, &error);
		g_object_unref(waiter.result);
		g_main_loop_unref(waiter.loop);
		/* finish fire-and-forget work (HTTP stream closes) queued on it */
		while (g_main_context_iteration(main_context, FALSE))
			;
		g_main_context_pop_thread_default(main_context);
		if (page == NULL)
			return report_error(error, exit_code_for(error));
	}

	/* the rendering */
	if (format != NULL && (strcmp(format, "json") == 0 || strcmp(format, "yaml") == 0)) {
		print_document(page);
		return EXIT_OK;
	}
	if (format != NULL && strcmp(format, "org") == 0)
		out = lrs_reader_render_org(page);
	else
		out = lrs_reader_render_text(page);
	print_text(out);
	if (out[0] != '\0' && out[strlen(out) - 1] != '\n')
		g_print("\n");
	return EXIT_OK;
}

static gint
cmd_fetch(
	const gchar  *url
){
	g_autoptr(LrsExtractResult) page = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) doc = NULL;

	if (url == NULL) {
		g_printerr("libresearch: fetch needs a URL\n");
		return EXIT_USAGE;
	}

	if (remote_server() != NULL) {
		g_autoptr(GString) params = g_string_new(NULL);
		g_autofree gchar *path = NULL;
		g_autofree gchar *max = opt.max_chars > 0 ? g_strdup_printf("%d", opt.max_chars) : NULL;

		append_param(params, "url", url);
		append_param(params, "max_chars", max);
		if (opt.archive || opt.archive_only)
			append_param(params, "archive", opt.archive_only ? "only" : "fallback");
		path = g_strdup_printf("/api/v1/fetch?%s", params->str);
		doc = remote_get(path, &error);
		if (doc == NULL)
			return report_error(error, exit_code_for(error));
	} else {
		g_autoptr(LrsContext) context = NULL;
		g_autoptr(GMainContext) main_context = g_main_context_new();
		gint code = 0;

		if (opt.max_chars > 0) {
			g_autofree gchar *assignment = g_strdup_printf("extract.max_chars=%d", opt.max_chars);
			guint n = opt.sets != NULL ? g_strv_length(opt.sets) : 0;

			opt.sets = g_renew(gchar *, opt.sets, n + 2);
			opt.sets[n] = g_steal_pointer(&assignment);
			opt.sets[n + 1] = NULL;
		}
		context = build_context(&code);
		if (context == NULL)
			return code;
		g_main_context_push_thread_default(main_context);
		{
			Waiter waiter;

			waiter.loop = g_main_loop_new(main_context, FALSE);
			waiter.result = NULL;
			lrs_context_fetch_archive_async(context, url,
			                                opt.archive_only ? LRS_FETCH_ARCHIVE_ONLY :
			                                opt.archive ? LRS_FETCH_ARCHIVE_FALLBACK : LRS_FETCH_ARCHIVE_NEVER,
			                                NULL, on_waited, &waiter);
			waiter_run(&waiter);
			page = lrs_context_fetch_finish(context, waiter.result, &error);
			g_object_unref(waiter.result);
			g_main_loop_unref(waiter.loop);
		}
		/* finish fire-and-forget work (HTTP stream closes) queued on it */
		while (g_main_context_iteration(main_context, FALSE))
			;
		g_main_context_pop_thread_default(main_context);
		if (page == NULL)
			return report_error(error, exit_code_for(error));
		doc = lrs_extract_result_to_json(page);
	}
	if (is_machine_format()) {
		print_document(doc);
		return EXIT_OK;
	}
	{
		JsonObject *o = json_node_get_object(doc);
		const gchar *title = json_object_get_null_member(o, "title") ? NULL :
			json_object_get_string_member(o, "title");

		g_print("%s# %s%s\n%s%s%s%s%s%s\n\n", paint(SGR_BOLD), title != NULL ? title : "(untitled)",
		        paint(SGR_RESET), paint(SGR_GREEN), json_object_get_string_member(o, "url"), paint(SGR_RESET),
		        paint(SGR_DIM), json_object_get_boolean_member(o, "truncated") ? " (truncated)" : "",
		        paint(SGR_RESET));
		/* say plainly when the text is an archived copy, and which one */
		if (json_object_has_member(o, "archive_url") && !json_object_get_null_member(o, "archive_url"))
			g_print("%s(archived copy from %s: %s)%s\n\n", paint(SGR_YELLOW),
			        json_object_get_null_member(o, "archived_at") ? "an unknown date" :
			        json_object_get_string_member(o, "archived_at"),
			        json_object_get_string_member(o, "archive_url"), paint(SGR_RESET));
		print_text(json_object_get_string_member(o, "text"));
	}
	return EXIT_OK;
}

static gint
cmd_engines(void)
{
	g_autoptr(JsonNode) doc = NULL;
	g_autoptr(GError) error = NULL;
	LrsCategory filter = LRS_CATEGORY_WEB;
	gboolean filtered = opt.category != NULL;
	JsonArray *engines;
	guint i;

	if (filtered && !lrs_category_from_string(opt.category, &filter)) {
		g_printerr("libresearch: unknown category '%s'\n", opt.category);
		return EXIT_USAGE;
	}
	if (remote_server() != NULL) {
		doc = remote_get("/api/v1/engines", &error);
		if (doc == NULL)
			return report_error(error, exit_code_for(error));
	} else {
		g_autoptr(LrsContext) context = NULL;
		g_autoptr(GPtrArray) list = NULL;
		gint code = 0;

		context = build_context(&code);
		if (context == NULL)
			return code;
		list = lrs_context_list_engines(context);
		doc = lrs_engines_to_json(list, lrs_context_get_health(context));
	}

	/* filter by category in the document so local and remote agree */
	engines = json_object_get_array_member(json_node_get_object(doc), "engines");
	for (i = 0; filtered && i < json_array_get_length(engines); ) {
		JsonArray *cats = json_object_get_array_member(json_array_get_object_element(engines, i),
		                                               "categories");
		gboolean keep = FALSE;
		guint c;

		for (c = 0; c < json_array_get_length(cats); c++)
			keep = keep || g_strcmp0(json_array_get_string_element(cats, c),
			                         lrs_category_to_string(filter)) == 0;
		if (keep)
			i++;
		else
			json_array_remove_element(engines, i);
	}

	if (is_machine_format()) {
		print_document(doc);
		return EXIT_OK;
	}
	for (i = 0; i < json_array_get_length(engines); i++) {
		JsonObject *e = json_array_get_object_element(engines, i);
		JsonArray *cats = json_object_get_array_member(e, "categories");
		g_autoptr(GString) cat_text = g_string_new(NULL);
		const gchar *reason = json_object_get_null_member(e, "disabled_reason") ? NULL :
			json_object_get_string_member(e, "disabled_reason");
		guint c;

		for (c = 0; c < json_array_get_length(cats); c++) {
			if (c > 0)
				g_string_append_c(cat_text, ',');
			g_string_append(cat_text, json_array_get_string_element(cats, c));
		}
		g_print("%-18s %-8s %-14s %s%s%s\n", json_object_get_string_member(e, "id"),
		        json_object_get_boolean_member(e, "enabled") ? "enabled" : "disabled",
		        cat_text->str, json_object_get_string_member(e, "name"),
		        reason != NULL ? " - " : "", reason != NULL ? reason : "");
	}
	return EXIT_OK;
}

static gint
cmd_bangs(void)
{
	g_autoptr(JsonNode) doc = NULL;
	g_autoptr(GError) error = NULL;
	JsonArray *bangs;
	guint i;

	if (remote_server() != NULL) {
		doc = remote_get("/api/v1/bangs", &error);
		if (doc == NULL)
			return report_error(error, exit_code_for(error));
	} else {
		g_autoptr(LrsContext) context = NULL;
		g_autoptr(GPtrArray) list = NULL;
		gint code = 0;

		context = build_context(&code);
		if (context == NULL)
			return code;
		list = lrs_bang_table_list(lrs_context_get_bangs(context));
		doc = lrs_bangs_to_json(list);
	}
	if (is_machine_format()) {
		print_document(doc);
		return EXIT_OK;
	}
	bangs = json_object_get_array_member(json_node_get_object(doc), "bangs");
	for (i = 0; i < json_array_get_length(bangs); i++) {
		JsonObject *b = json_array_get_object_element(bangs, i);
		const gchar *url = json_object_get_null_member(b, "url") ? NULL : json_object_get_string_member(b, "url");
		const gchar *cat = json_object_get_null_member(b, "category") ? NULL :
			json_object_get_string_member(b, "category");

		g_print("!%-10s %-24s %s%s\n", json_object_get_string_member(b, "trigger"),
		        json_object_get_string_member(b, "name"),
		        url != NULL ? url : "category: ", url != NULL ? "" : (cat != NULL ? cat : "(engines)"));
	}
	return EXIT_OK;
}

static gint
cmd_modules(void)
{
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(GPtrArray) modules = NULL;
	const gchar * const *errors;
	gint code = 0;
	guint i;

	context = build_context(&code);
	if (context == NULL)
		return code;
	modules = lrs_module_manager_list(lrs_context_get_modules(context));
	errors = lrs_module_manager_get_errors(lrs_context_get_modules(context));
	if (is_machine_format()) {
		g_autoptr(JsonBuilder) b = json_builder_new();
		g_autoptr(JsonNode) doc = NULL;

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "modules");
		json_builder_begin_array(b);
		for (i = 0; i < modules->len; i++) {
			LrsModule *m = g_ptr_array_index(modules, i);

			json_builder_begin_object(b);
			json_builder_set_member_name(b, "name");
			json_builder_add_string_value(b, lrs_module_get_name(m));
			json_builder_set_member_name(b, "description");
			json_builder_add_string_value(b, lrs_module_get_description(m) != NULL ?
			                              lrs_module_get_description(m) : "");
			json_builder_set_member_name(b, "version");
			json_builder_add_string_value(b, lrs_module_get_version(m) != NULL ?
			                              lrs_module_get_version(m) : "");
			json_builder_set_member_name(b, "path");
			json_builder_add_string_value(b, lrs_module_get_path(m) != NULL ? lrs_module_get_path(m) : "");
			json_builder_set_member_name(b, "priority");
			json_builder_add_int_value(b, lrs_module_get_priority(m));
			json_builder_set_member_name(b, "active");
			json_builder_add_boolean_value(b, lrs_module_is_active(m));
			json_builder_end_object(b);
		}
		json_builder_end_array(b);
		json_builder_set_member_name(b, "errors");
		json_builder_begin_array(b);
		for (i = 0; errors[i] != NULL; i++)
			json_builder_add_string_value(b, errors[i]);
		json_builder_end_array(b);
		json_builder_end_object(b);
		doc = json_builder_get_root(b);
		print_document(doc);
		return errors[0] != NULL ? EXIT_CONFIG : EXIT_OK;
	}
	if (modules->len == 0)
		g_print("no modules loaded\n");
	for (i = 0; i < modules->len; i++) {
		LrsModule *m = g_ptr_array_index(modules, i);

		g_print("%-20s %-8s %s (%s)\n", lrs_module_get_name(m),
		        lrs_module_is_active(m) ? "active" : "inactive",
		        lrs_module_get_description(m) != NULL ? lrs_module_get_description(m) : "",
		        lrs_module_get_path(m) != NULL ? lrs_module_get_path(m) : "built in");
	}
	for (i = 0; errors[i] != NULL; i++)
		g_printerr("error: %s\n", errors[i]);
	return errors[0] != NULL ? EXIT_CONFIG : EXIT_OK;
}

/*
 * `libresearch index`: talks to the index module of an in-process context
 * through its action signals (stats, save-page, forget, purge), so the CLI
 * links nothing of it. The module must be built (INDEX=1) and enabled.
 */
static gint
cmd_index(
	const gchar  *action,
	const gchar  *arg
){
	g_autoptr(LrsContext) context = NULL;
	LrsModule *module;
	gint code = 0;

	if (remote_server() != NULL) {
		g_printerr("libresearch: index works on this machine's index; drop --server\n");
		return EXIT_USAGE;
	}
	context = build_context(&code);
	if (context == NULL)
		return code;
	module = lrs_module_manager_find(lrs_context_get_modules(context), "index");
	if (module == NULL || !lrs_module_is_active(module)) {
		g_printerr("libresearch: the index module is not %s (build with `make INDEX=1`, then set "
		           "modules.index.enabled: true; see `libresearch modules`)\n",
		           module == NULL ? "loaded" : "active");
		return EXIT_CONFIG;
	}

	if (g_strcmp0(action, "stats") == 0) {
		g_autofree gchar *stats = NULL;

		g_signal_emit_by_name(module, "stats", &stats);
		g_print("%s\n", stats != NULL ? stats : "unavailable");
		return EXIT_OK;
	}
	if (g_strcmp0(action, "forget") == 0 || g_strcmp0(action, "purge") == 0) {
		gint removed = -1;

		if (g_strcmp0(action, "forget") == 0) {
			if (arg == NULL) {
				g_printerr("libresearch: index forget needs a URL or a host name\n");
				return EXIT_USAGE;
			}
			g_signal_emit_by_name(module, "forget", arg, &removed);
		} else {
			g_signal_emit_by_name(module, "purge", &removed);
		}
		if (removed < 0)
			return EXIT_CONFIG;
		g_print("removed %d page%s\n", removed, removed == 1 ? "" : "s");
		return EXIT_OK;
	}
	if (g_strcmp0(action, "add") == 0) {
		g_autoptr(GMainContext) main_context = g_main_context_new();
		g_autoptr(LrsExtractResult) page = NULL;
		g_autoptr(GError) error = NULL;
		gboolean saved = FALSE;
		Waiter waiter;

		if (arg == NULL) {
			g_printerr("libresearch: index add needs a URL\n");
			return EXIT_USAGE;
		}
		g_main_context_push_thread_default(main_context);
		waiter.loop = g_main_loop_new(main_context, FALSE);
		waiter.result = NULL;
		lrs_context_fetch_async(context, arg, NULL, on_waited, &waiter);
		waiter_run(&waiter);
		page = lrs_context_fetch_finish(context, waiter.result, &error);
		g_object_unref(waiter.result);
		g_main_loop_unref(waiter.loop);
		while (g_main_context_iteration(main_context, FALSE))
			;
		g_main_context_pop_thread_default(main_context);
		if (page == NULL)
			return report_error(error, exit_code_for(error));
		g_signal_emit_by_name(module, "save-page", page, &saved);
		if (!saved)
			return EXIT_CONFIG;
		g_print("saved %s%s%s\n", page->url, page->title != NULL ? " - " : "",
		        page->title != NULL ? page->title : "");
		return EXIT_OK;
	}
	g_printerr("libresearch: unknown index action '%s' (stats, add, forget, purge)\n", action);
	return EXIT_USAGE;
}

/* The feed URL of @query as libresearchd serves it: server.base_url, or
 * the address the daemon listens on (a wildcard as 127.0.0.1). */
static gchar *
saved_feed_url(
	LrsConfig            *config,
	const LrsSavedQuery  *query
){
	const gchar *base = lrs_config_get_string(config, "server.base_url");
	const gchar *host = lrs_config_get_string(config, "server.host");
	g_autofree gchar *root = NULL;

	if (base != NULL && base[0] != '\0') {
		gsize len = strlen(base);

		root = g_strndup(base, base[len - 1] == '/' ? len - 1 : len);
	} else {
		if (g_strcmp0(host, "0.0.0.0") == 0 || host == NULL || host[0] == '\0')
			host = "127.0.0.1";
		else if (g_strcmp0(host, "::") == 0)
			host = "[::1]";
		root = g_strdup_printf(strchr(host, ':') != NULL && host[0] != '[' ? "http://[%s]:%" G_GINT64_FORMAT
		                                                                    : "http://%s:%" G_GINT64_FORMAT,
		                       host, lrs_config_get_int(config, "server.port"));
	}
	return g_strdup_printf("%s/feeds/%s?key=%s", root, query->name, query->key);
}

/* Prints saved queries: the document for json/yaml, else a list. */
static gint
print_saved(
	LrsConfig  *config,
	GPtrArray  *queries
){
	guint i;

	if (output_format == LRS_OUTPUT_FORMAT_JSON || output_format == LRS_OUTPUT_FORMAT_YAML ||
	    output_format == LRS_OUTPUT_FORMAT_JSONL) {
		g_autoptr(JsonBuilder) b = json_builder_new();
		g_autoptr(JsonNode) root = NULL;

		if (output_format == LRS_OUTPUT_FORMAT_JSONL) {
			for (i = 0; i < queries->len; i++) {
				LrsSavedQuery *query = g_ptr_array_index(queries, i);
				g_autofree gchar *url = saved_feed_url(config, query);
				g_autoptr(JsonNode) node = lrs_saved_query_to_json(query, url);
				g_autofree gchar *line = lrs_json_to_string(node, FALSE);

				g_print("%s\n", line);
			}
			return queries->len > 0 ? EXIT_OK : EXIT_NO_RESULTS;
		}
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "schema");
		json_builder_add_string_value(b, "libresearch.saved-list/1");
		json_builder_set_member_name(b, "queries");
		json_builder_begin_array(b);
		for (i = 0; i < queries->len; i++) {
			LrsSavedQuery *query = g_ptr_array_index(queries, i);
			g_autofree gchar *url = saved_feed_url(config, query);

			json_builder_add_value(b, lrs_saved_query_to_json(query, url));
		}
		json_builder_end_array(b);
		json_builder_end_object(b);
		root = json_builder_get_root(b);
		print_document(root);
		return queries->len > 0 ? EXIT_OK : EXIT_NO_RESULTS;
	}
	if (queries->len == 0) {
		if (!opt.quiet)
			g_print("(no saved queries)\n");
		return EXIT_NO_RESULTS;
	}
	for (i = 0; i < queries->len; i++) {
		LrsSavedQuery *query = g_ptr_array_index(queries, i);
		g_autofree gchar *updated = lql_timestamp_format_iso8601(query->updated);
		guint seen = g_hash_table_size(query->seen);

		g_print("%s%s%s  %s%u row%s seen, updated %s%s\n", paint(SGR_BOLD), query->name, paint(SGR_RESET),
		        paint(SGR_DIM), seen, seen == 1 ? "" : "s", updated, paint(SGR_RESET));
		if (query->description != NULL)
			g_print("  %s\n", query->description);
		g_print("  %s\n", query->query);
	}
	return EXIT_OK;
}

/* libresearch saved ACTION [NAME] [LQL]: the saved-queries file of this
 * machine (saved.path), as libresearchd uses it. */
static gint
cmd_saved(
	const gchar  *action,
	const gchar  *name,
	const gchar  *text
){
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	LrsConfig *config;
	gint code = 0;

	if (remote_server() != NULL) {
		g_printerr("libresearch: saved works on this machine's saved queries; drop --server "
		           "(or use the server's /api/v1/saved)\n");
		return EXIT_USAGE;
	}
	context = build_context(&code);
	if (context == NULL)
		return code;
	config = lrs_context_get_config(context);
	if (!lrs_config_get_bool(config, "saved.enabled") || !lrs_config_get_bool(config, "lql.enabled")) {
		g_printerr("libresearch: saved queries are off (saved.enabled, lql.enabled)\n");
		return EXIT_CONFIG;
	}
	path = lrs_saved_default_path(config);

	/* list */
	if (g_strcmp0(action, "list") == 0) {
		g_autoptr(GPtrArray) queries = lrs_saved_list(path, &error);

		if (queries == NULL)
			return report_error(error, EXIT_CONFIG);
		return print_saved(config, queries);
	}

	if (name == NULL) {
		g_printerr("libresearch: saved %s needs a NAME (try `libresearch help saved`)\n", action);
		return EXIT_USAGE;
	}

	/* add: the query must plan before it is stored */
	if (g_strcmp0(action, "add") == 0) {
		g_autoptr(LrsSavedQuery) saved = NULL;
		g_autoptr(LrsQuery) base = NULL;
		g_autofree gchar *normalized = NULL;
		g_autofree gchar *plan = NULL;
		g_autofree gchar *url = NULL;

		if (text == NULL || text[0] == '\0') {
			g_printerr("libresearch: saved add needs a NAME and an LQL query\n");
			return EXIT_USAGE;
		}
		if (!lrs_saved_name_is_valid(name)) {
			g_printerr("libresearch: '%s' is not a valid name: 1 to %d of a-z, 0-9, '-' and '_', "
			           "starting with a letter or digit\n", name, LRS_SAVED_NAME_MAX);
			return EXIT_USAGE;
		}
		normalized = lrs_lql_normalize(lrs_context_get_lql_environment(context), text);
		base = lrs_query_new("");
		code = fill_query(base, context);
		if (code != EXIT_OK)
			return code;
		plan = lrs_lql_explain(context, normalized, base, &error);
		if (plan == NULL)
			return report_query_error(normalized, error);
		saved = lrs_saved_add(path, name, normalized, opt.description, opt.replace,
		                      (guint)lrs_config_get_int(config, "saved.max_queries"), &error);
		if (saved == NULL)
			return report_error(error, EXIT_USAGE);
		url = saved_feed_url(config, saved);
		if (!opt.quiet)
			g_print("saved %s\nfeed: %s\n", saved->name, url);
		return EXIT_OK;
	}

	/* remove */
	if (g_strcmp0(action, "remove") == 0 || g_strcmp0(action, "rm") == 0) {
		if (!lrs_saved_remove(path, name, &error))
			return report_error(error, error->domain == LRS_ERROR && error->code == LRS_ERROR_NOT_FOUND
			                           ? EXIT_NO_RESULTS : EXIT_CONFIG);
		if (!opt.quiet)
			g_print("removed %s\n", name);
		return EXIT_OK;
	}

	/* show, run and feed need the query */
	{
		g_autoptr(LrsSavedQuery) saved = lrs_saved_lookup(path, name, &error);

		if (saved == NULL)
			return report_error(error, error->domain == LRS_ERROR && error->code == LRS_ERROR_NOT_FOUND
			                           ? EXIT_NO_RESULTS : EXIT_CONFIG);
		if (g_strcmp0(action, "show") == 0) {
			g_autoptr(GPtrArray) one = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_saved_query_unref);
			g_autofree gchar *url = saved_feed_url(config, saved);

			g_ptr_array_add(one, lrs_saved_query_ref(saved));
			if (output_format != LRS_OUTPUT_FORMAT_PLAIN)
				return print_saved(config, one);
			print_saved(config, one);
			g_print("  feed: %s\n", url);
			return EXIT_OK;
		}
		if (g_strcmp0(action, "run") == 0)
			return cmd_query(saved->query, context);
		if (g_strcmp0(action, "feed") == 0) {
			g_autoptr(LrsLqlResult) result = NULL;
			g_autoptr(LrsSavedQuery) recorded = NULL;
			g_autoptr(LrsQuery) base = lrs_query_new("");
			g_autofree gchar *rss = NULL;
			g_autofree gchar *url = saved_feed_url(config, saved);
			g_autofree gchar *link = g_strndup(url, strstr(url, "/feeds/") - url);
			g_autofree gchar *page = g_strdup_printf("%s/saved#saved-%s", link, saved->name);

			code = fill_query(base, context);
			if (code != EXIT_OK)
				return code;
			result = lrs_lql_run_sync(context, saved->query, base, NULL, FALSE, NULL, &error);
			if (result == NULL)
				return report_query_error(saved->query, error);
			recorded = lrs_saved_record(path, saved->name, result,
			                            (guint)lrs_config_get_int(config, "saved.max_seen"), &error);
			if (recorded == NULL)
				return report_error(error, EXIT_CONFIG);
			rss = lrs_saved_feed(recorded, result, page);
			print_text(rss);
			return EXIT_OK;
		}
	}
	g_printerr("libresearch: unknown saved action '%s' (list, add, show, run, feed, remove)\n", action);
	return EXIT_USAGE;
}

static gint
cmd_health(void)
{
	g_autoptr(JsonNode) doc = NULL;
	g_autoptr(GError) error = NULL;
	JsonArray *engines;
	guint i;

	if (remote_server() != NULL) {
		doc = remote_get("/api/v1/stats", &error);
		if (doc == NULL)
			return report_error(error, exit_code_for(error));
	} else {
		g_autoptr(LrsContext) context = NULL;
		g_autoptr(GPtrArray) list = NULL;
		gint code = 0;

		g_printerr("libresearch: health is per process; use --server to see a running instance\n");
		context = build_context(&code);
		if (context == NULL)
			return code;
		list = lrs_context_list_engines(context);
		doc = lrs_engines_to_json(list, lrs_context_get_health(context));
	}
	if (is_machine_format()) {
		print_document(doc);
		return EXIT_OK;
	}
	engines = json_object_get_array_member(json_node_get_object(doc), "engines");
	g_print("%-18s %8s %8s %8s %10s  %s\n", "ENGINE", "ATTEMPTS", "SUCCESS", "LATENCY", "SUSPENDED", "LAST");
	for (i = 0; i < json_array_get_length(engines); i++) {
		JsonObject *e = json_array_get_object_element(engines, i);
		JsonObject *h = json_object_has_member(e, "health") ? json_object_get_object_member(e, "health") : NULL;

		if (h == NULL)
			continue;
		g_print("%-18s %8" G_GINT64_FORMAT " %7.0f%% %6" G_GINT64_FORMAT "ms %10s  %s\n",
		        json_object_get_string_member(e, "id"),
		        json_object_get_int_member(h, "attempts"),
		        json_object_get_double_member(h, "success_rate") * 100.0,
		        json_object_get_int_member(h, "avg_latency_ms"),
		        json_object_get_boolean_member(h, "suspended") ? "yes" : "no",
		        json_object_get_null_member(h, "last_state") ? "-" :
		        json_object_get_string_member(h, "last_state"));
	}
	return EXIT_OK;
}

static gint
cmd_config(
	const gchar  *action
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsConfig) config = NULL;

	if (g_strcmp0(action, "defaults") == 0) {
		g_autofree gchar *text = lrs_config_generate_defaults();

		print_text(text);
		return EXIT_OK;
	}
	if (g_strcmp0(action, "reference") == 0) {
		g_autofree gchar *text = lrs_config_generate_reference();

		print_text(text);
		return EXIT_OK;
	}
	if (g_strcmp0(action, "paths") == 0) {
		g_autofree gchar *user = lrs_config_get_user_dir();
		g_autofree gchar *cache_dir = NULL;

		config = lrs_config_new();
		cache_dir = lrs_config_get_cache_dir(config);
		g_print("system config: %s/libresearch/config.yaml\n", LRS_SYSCONFDIR);
		g_print("user config:   %s/config.yaml\n", user);
		g_print("config script: %s/config.c\n", user);
		g_print("user engines:  %s/engines/\n", user);
		g_print("plugins:       %s/plugins/\n", user);
		g_print("themes:        %s/themes/\n", user);
		g_print("modules:       %s\n", LRS_MODULEDIR);
		g_print("cache:         %s\n", cache_dir);
		return EXIT_OK;
	}
	if (g_strcmp0(action, "check") != 0 && g_strcmp0(action, "dump") != 0) {
		g_printerr("libresearch: config needs one of check, dump, defaults, reference, paths\n");
		return EXIT_USAGE;
	}

	config = lrs_context_load_config(opt.config_path, (const gchar * const *)opt.sets, &error);
	if (config == NULL)
		return report_error(error, EXIT_CONFIG);

	if (g_strcmp0(action, "dump") == 0) {
		g_autofree gchar *text = lrs_config_dump(config, TRUE);

		print_text(text);
		return EXIT_OK;
	}

	/* check: build everything once and report every warning */
	{
		g_autoptr(LrsContext) context = lrs_context_new(config, NULL, LRS_CONTEXT_NONE, &error);
		const gchar * const *sources = lrs_config_get_sources(config);
		const gchar * const *warnings;
		g_autoptr(GPtrArray) engines = NULL;
		guint enabled = 0;
		guint i;

		if (context == NULL)
			return report_error(error, EXIT_CONFIG);
		warnings = lrs_context_get_warnings(context);
		engines = lrs_context_list_engines(context);
		for (i = 0; i < engines->len; i++)
			enabled += lrs_engine_get_enabled(g_ptr_array_index(engines, i)) ? 1 : 0;
		g_print("sources:");
		if (sources[0] == NULL)
			g_print(" (built-in defaults)");
		for (i = 0; sources[i] != NULL; i++)
			g_print(" %s", sources[i]);
		g_print("\nengines: %u (%u enabled)\n", engines->len, enabled);
		for (i = 0; warnings[i] != NULL; i++)
			g_print("warning: %s\n", warnings[i]);
		if (warnings[0] != NULL)
			return EXIT_CONFIG;
		g_print("configuration OK\n");
		return EXIT_OK;
	}
}

static gint
cmd_schema(
	const gchar  *which
){
	g_autofree gchar *path = g_strdup_printf("/org/libresearch/schema/%s.schema.json",
	                                         which != NULL ? which : "search");
	g_autoptr(GBytes) data = g_resources_lookup_data(path, 0, NULL);

	if (data == NULL) {
		g_printerr("libresearch: no schema '%s' (search, fetch, engines, bangs, page)\n", which);
		return EXIT_USAGE;
	}
	fwrite(g_bytes_get_data(data, NULL), 1, g_bytes_get_size(data), stdout);
	return EXIT_OK;
}

/* ------------------------------------------------------------------------ */
/* research                                                                 */
/* ------------------------------------------------------------------------ */

/* The format research writes: --json / --yaml, or -f text|markdown|org. */
static LrsResearchFormat
research_output_format(void)
{
	if (output_format == LRS_OUTPUT_FORMAT_JSON || output_format == LRS_OUTPUT_FORMAT_JSONL)
		return LRS_RESEARCH_FORMAT_JSON;
	if (output_format == LRS_OUTPUT_FORMAT_YAML)
		return LRS_RESEARCH_FORMAT_YAML;
	return research_format;
}

/* LrsResearchRun::changed: one stderr line each time the phase or its
 * progress moves, unless --quiet or stderr is not a terminal. */
static void
on_research_changed(
	GObject   *run,
	gpointer   user_data
){
	gint *last = user_data;
	guint done = 0;
	guint total = 0;
	gint phase = 0;
	gint key;
	static const gchar * const names[] = {
		"starting", "searching", "planning follow-up searches", "reading pages", "writing the answer",
		"done", "failed"
	};

	/* the run's state through its properties, so the CLI does not link
	 * the module */
	g_object_get(run, "phase", &phase, "done", &done, "total", &total, NULL);
	key = phase * 1000 + (gint)done;
	if (key == *last || phase < 0 || phase >= (gint)G_N_ELEMENTS(names))
		return;
	*last = key;
	if (total > 0)
		g_printerr("research: %s %u/%u\n", names[phase], done, total);
	else
		g_printerr("research: %s\n", names[phase]);
}

static void
on_research_started(
	GObject   *module,
	GObject   *run,
	gpointer   user_data
){
	(void)module;
	g_signal_connect(run, "changed", G_CALLBACK(on_research_changed), user_data);
}

static gint
cmd_research(
	const gchar  *text
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LqlTable) remote_table = NULL;
	g_autoptr(LrsLqlResult) result = NULL;
	g_autofree gchar *out = NULL;
	LqlTable *table;

	if (text == NULL || text[strspn(text, " \t\r\n")] == '\0') {
		g_printerr("libresearch: research needs a question (try `libresearch help research`)\n");
		return EXIT_USAGE;
	}
	if (opt.pages < 0) {
		g_printerr("libresearch: --pages must be positive\n");
		return EXIT_USAGE;
	}

	if (remote_server() != NULL) {
		/* the server researches; the answer is written out here */
		g_autoptr(GString) params = g_string_new(NULL);
		g_autoptr(JsonNode) doc = NULL;
		g_autofree gchar *path = NULL;
		g_autofree gchar *pages = opt.pages > 0 ? g_strdup_printf("%d", opt.pages) : NULL;

		append_param(params, "q", text);
		append_param(params, "pages", pages);
		append_param(params, "deep", opt.deep ? "1" : NULL);
		append_param(params, "category", opt.category);
		append_param(params, "engines", opt.engines);
		append_param(params, "time_range", opt.time_range);
		append_param(params, "lang", opt.language);
		append_param(params, "format", "json");
		path = g_strdup_printf("/api/v1/research?%s", params->str);
		if (!opt.quiet && (opt.progress || isatty(STDERR_FILENO)))
			g_printerr("research: asking %s (this takes a while)\n", remote_server());
		doc = remote_get(path, &error);
		if (doc == NULL)
			return report_error(error, exit_code_for(error));
		remote_table = lrs_lql_research_table_from_json(doc, &error);
		if (remote_table == NULL)
			return report_error(error, EXIT_NETWORK);
		table = remote_table;
	} else {
		g_autoptr(LrsContext) context = NULL;
		g_autoptr(LrsQuery) base = NULL;
		g_autofree gchar *query = NULL;
		LrsModule *module;
		gint code = 0;
		gint last = -1;

		context = build_context(&code);
		if (context == NULL)
			return code;
		module = lrs_module_manager_find(lrs_context_get_modules(context), "research");
		if (module == NULL || !lrs_module_is_active(module)) {
			g_printerr("libresearch: the research module is not %s (build with `make AI=1`, then set "
			           "modules.research.enabled: true; see `libresearch modules`)\n",
			           module == NULL ? "loaded" : "active");
			return EXIT_CONFIG;
		}
		if (!opt.quiet && (opt.progress || isatty(STDERR_FILENO)))
			g_signal_connect(module, "run-started", G_CALLBACK(on_research_started), &last);
		base = lrs_query_new("");
		code = fill_query(base, context);
		if (code != EXIT_OK)
			return code;
		query = lrs_lql_research_build_query(text, opt.pages, opt.deep);
		result = lrs_lql_run_sync(context, query, base, NULL, FALSE, NULL, &error);
		g_signal_handlers_disconnect_by_func(module, on_research_started, &last);
		if (result == NULL)
			return report_query_error(query, error);
		table = result->table;
	}

	out = lrs_lql_research_format(table, research_output_format(), &error);
	if (out == NULL)
		return report_error(error, EXIT_NETWORK);
	print_text(out);
	return EXIT_OK;
}

/* ------------------------------------------------------------------------ */
/* main                                                                     */
/* ------------------------------------------------------------------------ */

static gchar *
command_help(
	const Command  *command
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autofree gchar *summary = g_strdup_printf("%s", command->summary);
	g_autofree gchar *usage = g_strdup_printf("%s %s", command->name, command->args);
	g_autofree gchar *examples = g_strdup_printf("Examples:\n%s", command->examples);
	GOptionGroup *group;

	ctx = g_option_context_new(usage);
	g_option_context_set_summary(ctx, summary);
	g_option_context_set_description(ctx, examples);
	g_option_context_add_main_entries(ctx, global_entries, NULL);
	group = g_option_group_new("output", "Output options:", "Show output options", NULL, NULL);
	g_option_group_add_entries(group, output_entries);
	g_option_context_add_group(ctx, group);
	if (command->search_opts) {
		group = g_option_group_new("search", "Search options:", "Show search options", NULL, NULL);
		g_option_group_add_entries(group, search_entries);
		g_option_context_add_group(ctx, group);
	}
	if (command->fetch_opts) {
		group = g_option_group_new("fetch", "Fetch options:", "Show fetch options", NULL, NULL);
		g_option_group_add_entries(group, fetch_entries);
		g_option_context_add_group(ctx, group);
	}
	if (g_strcmp0(command->name, "saved") == 0) {
		group = g_option_group_new("saved", "Saved query options:", "Show saved query options", NULL, NULL);
		g_option_group_add_entries(group, saved_entries);
		g_option_context_add_group(ctx, group);
	}
	if (g_strcmp0(command->name, "research") == 0) {
		group = g_option_group_new("research", "Research options:", "Show research options", NULL, NULL);
		g_option_group_add_entries(group, research_entries);
		g_option_context_add_group(ctx, group);
	}
	if (g_strcmp0(command->name, "read") == 0) {
		group = g_option_group_new("read", "Read options:", "Show read options", NULL, NULL);
		g_option_group_add_entries(group, read_entries);
		g_option_context_add_group(ctx, group);
	}
	return g_option_context_get_help(ctx, FALSE, NULL);
}

int
main(
	int     argc,
	char  **argv
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	const Command *command = NULL;
	GOptionGroup *group;
	gint i;

	setlocale(LC_ALL, "");
	g_log_set_default_handler(log_handler, NULL);

	/* the first argument naming a command selects the option set */
	for (i = 1; i < argc; i++) {
		if (argv[i][0] != '-' && (command = find_command(argv[i])) != NULL)
			break;
		if (g_strcmp0(argv[i], "--") == 0)
			break;
	}

	ctx = g_option_context_new("COMMAND [ARGS]");
	g_option_context_set_help_enabled(ctx, FALSE);
	g_option_context_add_main_entries(ctx, global_entries, NULL);
	group = g_option_group_new("output", "Output options:", "Show output options", NULL, NULL);
	g_option_group_add_entries(group, output_entries);
	g_option_context_add_group(ctx, group);
	group = g_option_group_new("search", "Search options:", "Show search options", NULL, NULL);
	g_option_group_add_entries(group, search_entries);
	g_option_context_add_group(ctx, group);
	group = g_option_group_new("fetch", "Fetch options:", "Show fetch options", NULL, NULL);
	g_option_group_add_entries(group, fetch_entries);
	g_option_context_add_group(ctx, group);
	group = g_option_group_new("saved", "Saved query options:", "Show saved query options", NULL, NULL);
	g_option_group_add_entries(group, saved_entries);
	g_option_context_add_group(ctx, group);
	group = g_option_group_new("research", "Research options:", "Show research options", NULL, NULL);
	g_option_group_add_entries(group, research_entries);
	g_option_context_add_group(ctx, group);
	group = g_option_group_new("read", "Read options:", "Show read options", NULL, NULL);
	g_option_group_add_entries(group, read_entries);
	g_option_context_add_group(ctx, group);

	/* --help / -h are handled by us so every command gets examples */
	for (i = 1; i < argc; i++) {
		if (g_strcmp0(argv[i], "--help") == 0 || g_strcmp0(argv[i], "-h") == 0) {
			g_autofree gchar *help = command != NULL ? command_help(command) : general_help();

			print_text(help);
			return EXIT_OK;
		}
		if (g_strcmp0(argv[i], "--") == 0)
			break;
	}

	if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
		g_printerr("libresearch: %s (try --help)\n", error->message);
		return EXIT_USAGE;
	}
	if (opt.verbose)
		g_setenv("G_MESSAGES_DEBUG", "all", TRUE);
	if (opt.version) {
		g_print("libresearch %s (%s)\n", LRS_VERSION, LRS_GIT_SHA);
		return EXIT_OK;
	}
	if (opt.license) {
		fputs(license_text, stdout);
		return EXIT_OK;
	}

	/* output format */
	if (opt.as_json)
		output_format = LRS_OUTPUT_FORMAT_JSON;
	else if (opt.as_jsonl)
		output_format = LRS_OUTPUT_FORMAT_JSONL;
	else if (opt.as_yaml)
		output_format = LRS_OUTPUT_FORMAT_YAML;
	else if (opt.as_plain)
		output_format = LRS_OUTPUT_FORMAT_PLAIN;
	else if (opt.format != NULL && !lrs_output_format_from_string(opt.format, &output_format) &&
	         !lrs_research_format_from_string(opt.format, &research_format)) {
		g_printerr("libresearch: unknown format '%s' (plain, json, jsonl, yaml, csv, rss; research also "
		           "text, markdown, org)\n", opt.format);
		return EXIT_USAGE;
	}
	if (!resolve_color(opt.color)) {
		g_printerr("libresearch: unknown --color '%s' (auto, always, never)\n", opt.color);
		return EXIT_USAGE;
	}
	if (opt.fields != NULL) {
		field_list = g_strsplit(opt.fields, ",", -1);
		for (i = 0; field_list[i] != NULL; i++)
			g_strstrip(field_list[i]);
		if ((command == NULL || (g_strcmp0(command->name, "query") != 0 && g_strcmp0(command->name, "search") != 0)) &&
		    !lrs_serialize_validate_fields((const gchar * const *)field_list, &error)) {
			g_printerr("libresearch: %s\n", error->message);
			return EXIT_USAGE;
		}
	}

	/* after parsing argv[1] is the command, argv[2..] its arguments */
	if (argc < 2) {
		g_autofree gchar *help = general_help();

		g_printerr("%s", help);
		return EXIT_USAGE;
	}
	command = find_command(argv[1]);
	if (command == NULL) {
		g_printerr("libresearch: unknown command '%s' (try --help)\n", argv[1]);
		return EXIT_USAGE;
	}

	if (opt.format != NULL && g_strcmp0(command->name, "research") != 0 && g_strcmp0(command->name, "read") != 0 &&
	    !lrs_output_format_from_string(opt.format, &output_format)) {
		g_printerr("libresearch: format '%s' is only for research and read\n", opt.format);
		return EXIT_USAGE;
	}
	if (g_strcmp0(command->name, "search") == 0 || g_strcmp0(command->name, "infobox") == 0) {
		g_autofree gchar *text = join_args(argc, argv, 2);

		return cmd_search(text, g_strcmp0(command->name, "infobox") == 0);
	}
	if (g_strcmp0(command->name, "query") == 0) {
		g_autofree gchar *text = join_args(argc, argv, 2);

		return cmd_query(text, NULL);
	}
	if (g_strcmp0(command->name, "research") == 0) {
		g_autofree gchar *text = join_args(argc, argv, 2);

		return cmd_research(text);
	}
	if (g_strcmp0(command->name, "fetch") == 0)
		return cmd_fetch(argc > 2 ? argv[2] : NULL);
	if (g_strcmp0(command->name, "read") == 0)
		return cmd_read(argc > 2 ? argv[2] : NULL);
	if (g_strcmp0(command->name, "engines") == 0)
		return cmd_engines();
	if (g_strcmp0(command->name, "bangs") == 0)
		return cmd_bangs();
	if (g_strcmp0(command->name, "modules") == 0)
		return cmd_modules();
	if (g_strcmp0(command->name, "health") == 0)
		return cmd_health();
	if (g_strcmp0(command->name, "index") == 0)
		return cmd_index(argc > 2 ? argv[2] : "stats", argc > 3 ? argv[3] : NULL);
	if (g_strcmp0(command->name, "saved") == 0) {
		g_autofree gchar *text = join_args(argc, argv, 4);

		return cmd_saved(argc > 2 ? argv[2] : "list", argc > 3 ? argv[3] : NULL, text);
	}
	if (g_strcmp0(command->name, "config") == 0)
		return cmd_config(argc > 2 ? argv[2] : "check");
	if (g_strcmp0(command->name, "schema") == 0)
		return cmd_schema(argc > 2 ? argv[2] : NULL);
	if (g_strcmp0(command->name, "help") == 0) {
		const Command *topic = argc > 2 ? find_command(argv[2]) : NULL;
		g_autofree gchar *help = topic != NULL ? command_help(topic) : general_help();

		print_text(help);
		return EXIT_OK;
	}
	return EXIT_USAGE;
}
