/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-cli.c - the libresearch command as agents and scripts use it */

#include "support/lrs-test-support.h"
#include "web-app.h"

#include <glib/gstdio.h>
#include <string.h>

/*
 * The built binary runs as a subprocess (it inherits this process's
 * isolated XDG directories). The test keeps iterating its main context
 * while the child runs, so an in-process fixture server or libresearchd
 * can answer the child's requests.
 */

typedef struct
{
	LrsTestServer  *server;
	gchar          *config;
} Fixture;

static void
fixture_setup(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *links = NULL;

	(void)data;
	f->server = lrs_test_server_new();
	lrs_test_server_add(f->server, "/ok", 200, "application/json",
		"{\"results\":[{\"url\":\"https://a.example/\",\"title\":\"Alpha\",\"snippet\":\"first\"},"
		"{\"url\":\"https://b.example/\",\"title\":\"Beta\"}]}");
	lrs_test_server_add(f->server, "/none", 200, "application/json", "{\"results\":[]}");
	lrs_test_server_add(f->server, "/broken", 500, "text/plain", "boom");
	lrs_test_server_add_fixture(f->server, "/article", 200, "text/html", "pages/article.html");
	lrs_test_server_add_fixture(f->server, "/second", 200, "text/html", "pages/article.html");
	/* results that point back at this server, for search --fzf to read */
	links = g_strdup_printf("{\"results\":[{\"url\":\"%s/article\",\"title\":\"Article\\tone\","
	                        "\"snippet\":\"line\\nbreak\"},{\"url\":\"%s/second\",\"title\":\"Second\"}]}",
	                        lrs_test_server_base(f->server), lrs_test_server_base(f->server));
	lrs_test_server_add(f->server, "/links", 200, "application/json", links);
	yaml = g_strdup_printf(
		"cache:\n  enabled: false\nsearch:\n  infoboxes: false\n  autocomplete: none\n"
		"plugins:\n  enabled: false\n"
		"engines:\n"
		"  fake:\n    categories: [web]\n    format: json\n    url: \"%s/ok?q={query}\"\n"
		"    results: results\n    fields: { url: url, title: title, snippet: snippet }\n"
		"  empty:\n    categories: [web]\n    format: json\n    url: \"%s/none?q={query}\"\n"
		"    results: results\n    fields: { url: url, title: title }\n"
		"  broken:\n    categories: [web]\n    format: json\n    url: \"%s/broken?q={query}\"\n"
		"    results: results\n    fields: { url: url, title: title }\n"
		"  links:\n    enabled: false\n    categories: [web]\n    format: json\n    url: \"%s/links?q={query}\"\n"
		"    results: results\n    fields: { url: url, title: title, snippet: snippet }\n",
		lrs_test_server_base(f->server), lrs_test_server_base(f->server), lrs_test_server_base(f->server),
		lrs_test_server_base(f->server));
	f->config = g_build_filename(g_get_user_config_dir(), "cli-test.yaml", NULL);
	g_mkdir_with_parents(g_get_user_config_dir(), 0700);
	g_assert_true(g_file_set_contents(f->config, yaml, -1, NULL));
}

static void
fixture_teardown(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	lrs_test_server_free(f->server);
	g_free(f->config);
}

/* Runs the CLI with @args (NULL terminated); returns the exit status. */
static gint
run(
	gchar               **out_stdout,
	gchar               **out_stderr,
	const gchar          *first,
	...
){
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	GAsyncResult *result = NULL;
	const gchar *arg;
	va_list ap;

	g_ptr_array_add(argv, g_build_filename(LRS_TEST_BUILDDIR, "libresearch", NULL));
	va_start(ap, first);
	for (arg = first; arg != NULL; arg = va_arg(ap, const gchar *))
		g_ptr_array_add(argv, g_strdup(arg));
	va_end(ap);
	g_ptr_array_add(argv, NULL);

	process = g_subprocess_newv((const gchar * const *)argv->pdata,
	                            G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
	g_assert_no_error(error);
	g_subprocess_communicate_utf8_async(process, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	g_subprocess_communicate_utf8_finish(process, result, &out, &err, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	if (out_stdout != NULL)
		*out_stdout = g_steal_pointer(&out);
	if (out_stderr != NULL)
		*out_stderr = g_steal_pointer(&err);
	g_assert_true(g_subprocess_get_if_exited(process));
	return g_subprocess_get_exit_status(process);
}

static JsonObject *
parse(
	JsonParser   *parser,
	const gchar  *text
){
	g_autoptr(GError) error = NULL;

	/* the whole of stdout must be one JSON document: nothing else printed */
	json_parser_load_from_data(parser, text, -1, &error);
	g_assert_no_error(error);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)));
	return json_node_get_object(json_parser_get_root(parser));
}

static void
test_meta(void)
{
	g_autofree gchar *version = NULL;
	g_autofree gchar *help = NULL;
	g_autofree gchar *search_help = NULL;
	g_autofree gchar *license = NULL;
	g_autofree gchar *err = NULL;

	g_assert_cmpint(run(&version, NULL, "--version", NULL), ==, 0);
	g_assert_true(g_str_has_prefix(version, "libresearch " LRS_VERSION));
	g_assert_cmpint(run(&help, NULL, "--help", NULL), ==, 0);
	g_assert_nonnull(strstr(help, "Examples:"));
	g_assert_nonnull(strstr(help, "Exit codes"));
	g_assert_cmpint(run(&search_help, NULL, "search", "--help", NULL), ==, 0);
	g_assert_nonnull(strstr(search_help, "--category"));
	g_assert_nonnull(strstr(search_help, "libresearch search --json"));
	g_assert_cmpint(run(&license, NULL, "--license", NULL), ==, 0);
	g_assert_nonnull(strstr(license, "GNU Affero General Public License"));

	g_assert_cmpint(run(NULL, &err, "frobnicate", NULL), ==, 2);
	g_assert_nonnull(strstr(err, "unknown command"));
	g_assert_cmpint(run(NULL, NULL, NULL), ==, 2);
	g_assert_cmpint(run(NULL, NULL, "--no-such-option", "search", "x", NULL), ==, 2);
	g_assert_cmpint(run(NULL, NULL, "search", "--format", "docx", "x", NULL), ==, 2);
	g_assert_cmpint(run(NULL, NULL, "search", "--fields", "url,password", "x", NULL), ==, 2);
	g_assert_cmpint(run(NULL, NULL, "search", NULL), ==, 2);
}

/* research: its help and options, its formats, and a clear refusal when
 * the module is not loaded (this binary may be built without AI=1). */
static void
test_research(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *help = NULL;
	g_autofree gchar *err = NULL;
	g_autofree gchar *usage = NULL;
	g_autofree gchar *format = NULL;

	(void)data;
	g_assert_cmpint(run(&help, NULL, "research", "--help", NULL), ==, 0);
	g_assert_nonnull(strstr(help, "--deep"));
	g_assert_nonnull(strstr(help, "--pages"));
	g_assert_nonnull(strstr(help, "--progress"));
	g_assert_nonnull(strstr(help, "libresearch research -f org"));
	g_assert_cmpint(run(NULL, &usage, "-c", f->config, "research", NULL), ==, 2);
	g_assert_nonnull(strstr(usage, "needs a question"));
	/* org, markdown and text are research's formats only */
	g_assert_cmpint(run(NULL, &format, "-c", f->config, "search", "-f", "org", "x", NULL), ==, 2);
	g_assert_nonnull(strstr(format, "only for research"));
	g_assert_cmpint(run(NULL, &err, "-c", f->config, "research", "-f", "org", "what is x", NULL), ==, 4);
	g_assert_nonnull(strstr(err, "research module is not"));
}

static void
test_config_commands(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *check = NULL;
	g_autofree gchar *defaults = NULL;
	g_autofree gchar *committed = NULL;
	g_autofree gchar *dump = NULL;
	g_autofree gchar *schema = NULL;
	g_autofree gchar *err = NULL;
	g_autofree gchar *path = g_build_filename(LRS_TEST_SRCDIR, "..", "data", "default-config.yaml", NULL);

	g_assert_cmpint(run(&check, NULL, "-s", "plugins.enabled=false", "config", "check", NULL), ==, 0);
	g_assert_nonnull(strstr(check, "configuration OK"));
	g_assert_cmpint(run(&defaults, NULL, "config", "defaults", NULL), ==, 0);
	g_assert_true(g_file_get_contents(path, &committed, NULL, NULL));
	g_assert_cmpstr(defaults, ==, committed);
	g_assert_cmpint(run(&dump, NULL, "-s", "api.tokens=very-secret", "config", "dump", NULL), ==, 0);
	g_assert_null(strstr(dump, "very-secret"));
	g_assert_cmpint(run(NULL, &err, "-s", "server.prot=1", "config", "check", NULL), ==, 4);
	g_assert_nonnull(strstr(err, "unknown key 'server.prot'"));
	g_assert_cmpint(run(NULL, NULL, "-c", "/nonexistent.yaml", "config", "check", NULL), ==, 4);
	g_assert_cmpint(run(&schema, NULL, "schema", "search", NULL), ==, 0);
	g_assert_cmpstr(json_object_get_string_member(parse(parser, schema), "$id"), ==, "libresearch.search/1");
	g_assert_cmpint(run(NULL, NULL, "schema", "nope", NULL), ==, 2);
}

static void
test_infobox(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *json = NULL;
	g_autofree gchar *plain = NULL;
	JsonObject *box;

	g_assert_cmpint(run(&json, NULL, "-s", "plugins.enabled=false", "infobox", "--json", "6", "*", "7", NULL), ==, 0);
	box = json_array_get_object_element(json_object_get_array_member(parse(parser, json), "infoboxes"), 0);
	g_assert_cmpstr(json_object_get_string_member(box, "title"), ==, "42");
	g_assert_cmpint(run(&plain, NULL, "-s", "plugins.enabled=false", "infobox", "10 km to mi", NULL), ==, 0);
	g_assert_nonnull(strstr(plain, "[units] 10 km = 6.213712 mi"));
	g_assert_cmpint(run(NULL, NULL, "-s", "plugins.enabled=false", "infobox", "nothing to answer", NULL), ==, 1);
}

static void
test_search(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *json = NULL;
	g_autofree gchar *err = NULL;
	g_autofree gchar *jsonl = NULL;
	g_autofree gchar *plain = NULL;
	g_autofree gchar *coloured = NULL;
	g_autofree gchar *coloured_json = NULL;
	g_autofree gchar *bang = NULL;
	g_autofree gchar *nothing = NULL;
	g_autofree gchar *no_engines = NULL;
	g_auto(GStrv) lines = NULL;
	JsonArray *results;

	(void)data;
	g_assert_cmpint(run(&json, &err, "-c", f->config, "search", "-e", "fake", "--json", "alpha", "query", NULL), ==, 0);
	results = json_object_get_array_member(parse(parser, json), "results");
	g_assert_cmpuint(json_array_get_length(results), ==, 2);
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(results, 0), "url"),
	                ==, "https://a.example/");

	g_assert_cmpint(run(&jsonl, NULL, "-c", f->config, "search", "-e", "fake", "--jsonl", "--fields", "url,title",
	                    "q", NULL), ==, 0);
	lines = g_strsplit(jsonl, "\n", -1);
	g_assert_cmpstr(lines[0], ==, "{\"url\":\"https://a.example/\",\"title\":\"Alpha\"}");
	g_assert_cmpstr(lines[1], ==, "{\"url\":\"https://b.example/\",\"title\":\"Beta\"}");

	g_assert_cmpint(run(&plain, NULL, "-c", f->config, "search", "-e", "fake", "q", NULL), ==, 0);
	g_assert_nonnull(strstr(plain, "1. Alpha\n   https://a.example/\n   first\n"));

	/* colour: auto is off when stdout is a pipe; always paints plain only */
	g_assert_null(strchr(plain, '\033'));
	g_assert_cmpint(run(&coloured, NULL, "-c", f->config, "--color=always", "search", "-e", "fake", "q", NULL), ==, 0);
	g_assert_nonnull(strstr(coloured, "\033[2m1.\033[0m \033[1;34mAlpha\033[0m\n   \033[32mhttps://a.example/\033[0m\n"));
	g_assert_cmpint(run(&coloured_json, NULL, "-c", f->config, "--color=always", "search", "-e", "fake", "--json",
	                    "q", NULL), ==, 0);
	g_assert_null(strchr(coloured_json, '\033'));
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "--color=sometimes", "search", "-e", "fake", "q", NULL), ==, 2);

	/* exit codes */
	g_assert_cmpint(run(&nothing, NULL, "-c", f->config, "search", "-e", "empty", "--json", "q", NULL), ==, 1);
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "search", "-e", "broken", "q", NULL), ==, 3);
	g_assert_cmpint(run(&no_engines, NULL, "-c", f->config, "search", "-e", "nope", "--json", "q", NULL), ==, 2);
	g_clear_object(&parser);
	parser = json_parser_new();
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(parse(parser, no_engines), "error"), "code"), ==, "no_engines");

	g_assert_cmpint(run(&bang, NULL, "-c", f->config, "search", "!w", "Tor", NULL), ==, 0);
	g_assert_nonnull(strstr(bang, "redirect: https://en.wikipedia.org/wiki/Special:Search?search=Tor"));
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "search", "-C", "books", "q", NULL), ==, 2);
}

static void
test_fetch(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *url = lrs_test_server_url(f->server, "/article");
	g_autofree gchar *plain = NULL;
	g_autofree gchar *coloured = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();

	(void)data;
	/* loopback is refused by default... */
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "fetch", url, NULL), ==, 5);
	/* ...and allowed when the operator says so */
	g_assert_cmpint(run(&plain, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true", "fetch", url, NULL), ==, 0);
	g_assert_true(g_str_has_prefix(plain, "# Understanding GObject\n"));
	g_assert_nonnull(strstr(plain, "GObject is the object system of GLib."));
	g_assert_cmpint(run(&coloured, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true", "--color=always",
	                    "fetch", url, NULL), ==, 0);
	g_assert_true(g_str_has_prefix(coloured, "\033[1m# Understanding GObject\033[0m\n\033[32mhttp"));
	g_assert_cmpint(run(&json, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true", "fetch", "--json",
	                    "-m", "500", url, NULL), ==, 0);
	g_assert_cmpstr(json_object_get_string_member(parse(parser, json), "schema"), ==, "libresearch.fetch/1");
	g_assert_cmpint(run(NULL, NULL, "fetch", NULL), ==, 2);
}

/* libresearch read: text by default, org with -f org, the record with --json */
static void
test_read(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *url = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *org = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();

	(void)data;
	lrs_test_server_add_fixture(f->server, "/recipe.html", 200, "text/html; charset=utf-8", "reader/recipe.html");
	url = lrs_test_server_url(f->server, "/recipe.html");
	g_assert_cmpint(run(&text, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true", "-s",
	                    "reader.cache_ttl=0", "read", url, NULL), ==, 0);
	g_assert_true(g_str_has_prefix(text, "Butter-Basted Ribeye\n\nA thick ribeye basted in butter.\n\nIngredients\n"));
	g_assert_cmpint(run(&org, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true", "-s",
	                    "reader.cache_ttl=0", "read", "-f", "org", url, NULL), ==, 0);
	g_assert_true(g_str_has_prefix(org, "#+title: Butter-Basted Ribeye\n"));
	g_assert_nonnull(strstr(org, "\n* Ingredients\n- 1 ribeye (2 inches thick)\n"));
	g_assert_cmpint(run(&json, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true", "-s",
	                    "reader.cache_ttl=0", "read", "--json", url, NULL), ==, 0);
	g_assert_cmpstr(json_object_get_string_member(parse(parser, json), "kind"), ==, "recipe");
	/* usage errors */
	g_assert_cmpint(run(NULL, NULL, "read", NULL), ==, 2);
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "read", "-f", "csv", url, NULL), ==, 2);
}

/* Writes an executable fake picker running @body and points
 * LIBRESEARCH_FZF at it; the picker sees the same stdin fzf would. */
static void
set_picker(
	const gchar  *name,
	const gchar  *body
){
	g_autofree gchar *path = g_build_filename(g_get_user_config_dir(), name, NULL);
	g_autofree gchar *script = g_strdup_printf("#!/bin/sh\n%s\n", body);

	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("LIBRESEARCH_FZF", path, TRUE);
}

/* search --fzf: the picked results are fetched and printed. */
static void
test_fzf(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *args_file = g_build_filename(g_get_user_config_dir(), "picker-args", NULL);
	g_autofree gchar *args_body = NULL;
	g_autofree gchar *args = NULL;
	g_autofree gchar *one = NULL;
	g_autofree gchar *both = NULL;
	g_autofree gchar *jsonl = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *err = NULL;
	g_autofree gchar *input_file = g_build_filename(g_get_user_config_dir(), "picker-input", NULL);
	g_autofree gchar *input = NULL;
	g_auto(GStrv) lines = NULL;
	g_auto(GStrv) docs = NULL;
	gchar *second;

	(void)data;
	/* the picker gets one clean line per result and fzf's options */
	args_body = g_strdup_printf("printf '%%s\\n' \"$@\" > '%s'; tee '%s' | grep Article", args_file, input_file);
	set_picker("pick-article", args_body);
	g_assert_cmpint(run(&one, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true",
	                    "search", "-e", "links", "--fzf", "q", NULL), ==, 0);
	g_assert_true(g_str_has_prefix(one, "# Understanding GObject\n"));
	g_assert_null(strstr(one, "1. Article"));
	g_assert_true(g_file_get_contents(args_file, &args, NULL, NULL));
	g_assert_nonnull(strstr(args, "--multi\n"));
	g_assert_nonnull(strstr(args, "--with-nth=2\n"));
	g_assert_true(g_file_get_contents(input_file, &input, NULL, NULL));
	lines = g_strsplit(input, "\n", -1);
	g_assert_cmpuint(g_strv_length(lines), ==, 3);
	/* the title's tab and the snippet's newline do not break the fields */
	/* columns: rank, title padded to the widest title, engines, URL without scheme */
	g_assert_true(g_str_has_prefix(lines[0], "0\t\033[2m  1\033[0m  \033[1mArticle one\033[0m  \033[35mlinks  \033[0m  \033[36m127.0.0.1:"));
	g_assert_true(g_str_has_prefix(lines[1], "1\t\033[2m  2\033[0m  \033[1mSecond     \033[0m  "));
	g_assert_true(g_str_has_suffix(lines[0], "/article\tline break\tArticle one\tlinks"));
	g_assert_nonnull(strstr(lines[0], "\thttp://127.0.0.1:"));

	/* several picks: every page, in the picked order; jsonl gives one per line */
	set_picker("pick-all", "cat");
	g_assert_cmpint(run(&both, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true",
	                    "search", "-e", "links", "-i", "q", NULL), ==, 0);
	second = strstr(both, "\n\n# Understanding GObject\n");
	g_assert_nonnull(second);
	g_assert_nonnull(strstr(second, "/second"));
	g_assert_cmpint(run(&jsonl, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true",
	                    "search", "-e", "links", "-i", "--jsonl", "q", NULL), ==, 0);
	docs = g_strsplit(g_strstrip(jsonl), "\n", -1);
	g_assert_cmpuint(g_strv_length(docs), ==, 2);
	g_assert_cmpstr(json_object_get_string_member(parse(parser, docs[1]), "schema"), ==, "libresearch.fetch/1");

	/* Esc: nothing printed, exit 1; a failed fetch keeps its own exit code */
	/* NO_COLOR keeps the rows plain */
	g_free(input);
	input = NULL;
	g_setenv("NO_COLOR", "1", TRUE);
	set_picker("pick-article-plain", args_body);
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "-s", "safe_fetch.allow_private=true",
	                    "search", "-e", "links", "--fzf", "q", NULL), ==, 0);
	g_unsetenv("NO_COLOR");
	g_assert_true(g_file_get_contents(input_file, &input, NULL, NULL));
	g_assert_null(strchr(input, '\033'));
	g_assert_true(g_str_has_prefix(input, "0\t  1  Article one  links    127.0.0.1:"));

	set_picker("pick-escape", "cat > /dev/null; exit 130");
	g_assert_cmpint(run(&none, NULL, "-c", f->config, "search", "-e", "links", "--fzf", "q", NULL), ==, 1);
	g_assert_cmpstr(none, ==, "");
	set_picker("pick-article-again", "grep Article");
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "search", "-e", "links", "--fzf", "q", NULL), ==, 5);

	/* no picker, or nothing to pick from */
	g_setenv("LIBRESEARCH_FZF", "/nonexistent/fzf", TRUE);
	g_assert_cmpint(run(NULL, &err, "-c", f->config, "search", "-e", "links", "--fzf", "q", NULL), ==, 2);
	g_assert_nonnull(strstr(err, "Fedora package: fzf"));
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "search", "-e", "empty", "--fzf", "q", NULL), ==, 1);
	g_assert_cmpint(run(NULL, NULL, "-s", "plugins.enabled=false", "infobox", "--fzf", "1+1", NULL), ==, 2);
	g_unsetenv("LIBRESEARCH_FZF");
}

static void
test_listing_commands(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *engines = NULL;
	g_autofree gchar *code = NULL;
	g_autofree gchar *bangs = NULL;
	g_autofree gchar *modules = NULL;

	(void)data;
	g_assert_cmpint(run(&engines, NULL, "-c", f->config, "engines", "--json", NULL), ==, 0);
	g_assert_cmpstr(json_object_get_string_member(parse(parser, engines), "schema"), ==, "libresearch.engines/1");
	g_assert_cmpint(run(&code, NULL, "-c", f->config, "engines", "-C", "code", NULL), ==, 0);
	g_assert_nonnull(strstr(code, "github"));
	g_assert_null(strstr(code, "fake "));
	g_assert_cmpint(run(&bangs, NULL, "-c", f->config, "bangs", NULL), ==, 0);
	g_assert_nonnull(strstr(bangs, "!w "));
	g_assert_cmpint(run(&modules, NULL, "-c", f->config, "modules", NULL), ==, 0);
	g_assert_nonnull(strstr(modules, "no modules loaded"));
}

/* --server: the CLI talks to a running libresearchd and prints the same. */
static void
test_server_mode(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) local_parser = json_parser_new();
	g_autoptr(JsonParser) remote_parser = json_parser_new();
	g_autofree gchar *local = NULL;
	g_autofree gchar *remote = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *health = NULL;
	WebApp *app;
	GSList *uris;
	JsonArray *a;
	JsonArray *b;

	(void)data;
	config = lrs_context_load_config(f->config, NULL, &error);
	g_assert_no_error(error);
	app = web_app_new(config, f->config, NULL, LRS_CONTEXT_NO_MODULES | LRS_CONTEXT_NO_USER_ENGINES, &error);
	g_assert_no_error(error);
	g_assert_true(web_app_listen(app, "127.0.0.1", 0, &error));
	uris = htmx_server_get_listen_uris(app->server);
	{
		g_autoptr(GUri) uri = g_uri_parse(uris->data, G_URI_FLAGS_NONE, NULL);

		base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uri));
	}
	g_slist_free_full(uris, g_free);

	g_assert_cmpint(run(&local, NULL, "-c", f->config, "search", "-e", "fake", "--json", "q", NULL), ==, 0);
	{
		g_autofree gchar *err = NULL;
		gint code = run(&remote, &err, "--server", base, "search", "-e", "fake", "--json", "q", NULL);

		if (code != 0)
			g_error("remote search exited %d: %s / %s", code, err, remote);
	}
	a = json_object_get_array_member(parse(local_parser, local), "results");
	b = json_object_get_array_member(parse(remote_parser, remote), "results");
	g_assert_cmpuint(json_array_get_length(a), ==, json_array_get_length(b));
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(a, 1), "title"), ==,
	                json_object_get_string_member(json_array_get_object_element(b, 1), "title"));

	/* server-side errors keep their meaning and exit code */
	g_assert_cmpint(run(NULL, NULL, "--server", base, "search", "-e", "nope", "q", NULL), ==, 2);
	g_assert_cmpint(run(&health, NULL, "--server", base, "health", "--json", NULL), ==, 0);
	g_assert_nonnull(strstr(health, "libresearch.stats/1"));
	g_assert_cmpint(run(NULL, NULL, "--server", "http://127.0.0.1:1", "search", "q", NULL), ==, 5);
	web_app_free(app);
}

/* libresearch query: formats, --explain, --fields, the shorthand in
 * search, errors with a caret, exit codes, and --server mode. */
static void
test_query(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	g_autofree gchar *base = NULL;
	WebApp *app;
	GSList *uris;

	(void)data;
	/* plain: an aligned table */
	{
		gint code = run(&out, &err, "-c", f->config, "query",
		                "search \"q\", engines: [\"fake\"] | fields title, host | sort title DESC", NULL);

		if (code != 0)
			g_error("query exited %d: %s / %s", code, err, out);
		g_clear_pointer(&err, g_free);
	}
	g_assert_true(g_str_has_prefix(out, "title  host"));
	g_assert_nonnull(strstr(out, "Beta   b.example"));
	g_clear_pointer(&out, g_free);

	/* csv with --fields, json, jsonl */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "query", "-f", "csv", "--fields", "host",
	                    "search \"q\", engines: [\"fake\"] | sort host", NULL), ==, 0);
	g_assert_cmpstr(out, ==, "host\r\na.example\r\nb.example\r\n");
	g_clear_pointer(&out, g_free);
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "query", "--json",
	                    "search \"q\", engines: [\"fake\"] | summarize n = count()", NULL), ==, 0);
	g_assert_nonnull(strstr(out, "\"schema\" : \"libresearch.query/1\""));
	g_assert_nonnull(strstr(out, "\"n\" : 2"));
	g_clear_pointer(&out, g_free);

	/* the pipe shorthand in search, and lql: */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "search", "-e", "fake", "--jsonl",
	                    "q | filter site(\"a.example\") | fields url", NULL), ==, 0);
	g_assert_cmpstr(out, ==, "{\"url\":\"https://a.example/\"}\n");
	g_clear_pointer(&out, g_free);
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "search", "-e", "fake", "--jsonl",
	                    "lql: q | limit 1 | fields title", NULL), ==, 0);
	g_assert_cmpstr(out, ==, "{\"title\":\"Alpha\"}\n");
	g_clear_pointer(&out, g_free);

	/* --explain: the plan, per engine */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "query", "--explain",
	                    "search \"q\", engines: [\"fake\"] | filter site(\"a.example\")", NULL), ==, 0);
	g_assert_nonnull(strstr(out, "pushed down (exact):   site(\"a.example\")"));
	g_assert_nonnull(strstr(out, "[checked locally: site:a.example]"));
	g_clear_pointer(&out, g_free);

	/* errors: a caret under the fault, usage exit code; no rows exits 1 */
	g_assert_cmpint(run(NULL, &err, "-c", f->config, "query", "search \"q\" | filter (", NULL), ==, 2);
	g_assert_nonnull(strstr(err, "^"));
	g_clear_pointer(&err, g_free);
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "query",
	                    "search \"q\", engines: [\"empty\"]", NULL), ==, 1);
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "query",
	                    "search \"q\", engines: [\"broken\"]", NULL), ==, 3);
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "query", NULL), ==, 2);
	g_assert_cmpint(run(NULL, NULL, "-c", f->config, "query", "--fields", "nope",
	                    "search \"q\", engines: [\"fake\"]", NULL), ==, 2);

	/* --describe: the environment for lql-language-server */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "query", "--describe", NULL), ==, 0);
	g_assert_true(g_str_has_prefix(out, "{\n  \"schema\": \"lql-environment/1\""));
	g_assert_nonnull(strstr(out, "\"name\": \"search\", \"parameters\""));
	g_clear_pointer(&out, g_free);

	/* --server: /api/v1/query, the same rows */
	config = lrs_context_load_config(f->config, NULL, &error);
	g_assert_no_error(error);
	app = web_app_new(config, f->config, NULL, LRS_CONTEXT_NO_MODULES | LRS_CONTEXT_NO_USER_ENGINES, &error);
	g_assert_no_error(error);
	g_assert_true(web_app_listen(app, "127.0.0.1", 0, &error));
	uris = htmx_server_get_listen_uris(app->server);
	{
		g_autoptr(GUri) uri = g_uri_parse(uris->data, G_URI_FLAGS_NONE, NULL);

		base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uri));
	}
	g_slist_free_full(uris, g_free);
	g_assert_cmpint(run(&out, &err, "--server", base, "query", "-f", "csv",
	                    "search \"q\", engines: [\"fake\"] | sort host | fields host", NULL), ==, 0);
	g_assert_cmpstr(out, ==, "host\r\na.example\r\nb.example\r\n");
	g_clear_pointer(&out, g_free);
	g_clear_pointer(&err, g_free);
	g_assert_cmpint(run(&out, NULL, "--server", base, "query", "--json",
	                    "search \"q\", engines: [\"fake\"] | limit 1", NULL), ==, 0);
	g_assert_nonnull(strstr(out, "\"engines\""));
	g_clear_pointer(&out, g_free);
	g_assert_cmpint(run(NULL, &err, "--server", base, "query", "search \"q\" | filter (", NULL), ==, 2);
	g_assert_nonnull(strstr(err, "expected"));
	g_clear_pointer(&err, g_free);
	g_assert_cmpint(run(&out, NULL, "--server", base, "query", "--describe", NULL), ==, 0);
	g_assert_nonnull(strstr(out, "lql-environment/1"));
	g_assert_nonnull(strstr(out, "\"search\""));
	g_clear_pointer(&out, g_free);
	web_app_free(app);
}

/* libresearch saved: add, list, show, run, feed (with history), remove */
static void
test_saved(
	Fixture        *f,
	gconstpointer   data
){
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	/* the CLI child does not share this process's isolated XDG dirs: name
	 * the file in the test's own data directory */
	g_autofree gchar *path = g_build_filename(g_get_user_data_dir(), "libresearch", "saved.yaml", NULL);
	g_autofree gchar *set = g_strconcat("saved.path=", path, NULL);
	g_autofree gchar *file = NULL;

	(void)data;
	/* nothing yet: exit 1 */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "-s", set, "saved", "list", NULL), ==, 1);
	g_clear_pointer(&out, g_free);

	/* add: planned first (a broken query is a usage error), then stored */
	g_assert_cmpint(run(NULL, &err, "-c", f->config, "-s", set, "saved", "add", "broken", "data [] | filter (", NULL), ==, 2);
	g_assert_nonnull(strstr(err, "^"));
	g_clear_pointer(&err, g_free);
	g_assert_cmpint(run(NULL, &err, "-c", f->config, "-s", set, "saved", "add", "Bad", "data [{a: 1}]", NULL), ==, 2);
	g_clear_pointer(&err, g_free);
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "-s", set, "saved", "add", "-D", "fake results", "fake",
	                    "search \"q\", engines: [\"fake\"] | fields title, url", NULL), ==, 0);
	g_assert_true(g_str_has_prefix(out, "saved fake\nfeed: http://127.0.0.1:8087/feeds/fake?key="));
	g_clear_pointer(&out, g_free);
	g_assert_cmpint(run(NULL, &err, "-c", f->config, "-s", set, "saved", "add", "fake", "data [{a: 1}]", NULL), ==, 2);
	g_assert_nonnull(strstr(err, "already exists"));
	g_clear_pointer(&err, g_free);
	g_assert_true(g_file_get_contents(path, &file, NULL, NULL));
	g_assert_nonnull(strstr(file, "schema: libresearch.saved/1"));

	/* list and show */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "-s", set, "--color", "never", "saved", "list", NULL), ==, 0);
	g_assert_true(g_str_has_prefix(out, "fake  0 rows seen"));
	g_assert_nonnull(strstr(out, "  fake results\n"));
	g_clear_pointer(&out, g_free);
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "-s", set, "saved", "show", "--json", "fake", NULL), ==, 0);
	g_assert_nonnull(strstr(out, "\"feed_url\" : \"http://127.0.0.1:8087/feeds/fake?key="));
	g_clear_pointer(&out, g_free);

	/* run: like query, history untouched */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "-s", set, "saved", "run", "-f", "csv", "fake", NULL), ==, 0);
	g_assert_true(g_str_has_prefix(out, "title,url\r\n"));
	g_clear_pointer(&out, g_free);
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "-s", set, "--color", "never", "saved", "list", NULL), ==, 0);
	g_assert_true(g_str_has_prefix(out, "fake  0 rows seen"));
	g_clear_pointer(&out, g_free);

	/* feed: RSS, and the rows are recorded */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "-s", set, "saved", "feed", "fake", NULL), ==, 0);
	g_assert_nonnull(strstr(out, "<title>libresearch: fake</title>"));
	g_assert_nonnull(strstr(out, "<guid isPermaLink=\"true\">https://a.example/</guid>"));
	g_assert_nonnull(strstr(out, "<link>http://127.0.0.1:8087/saved#saved-fake</link>"));
	g_clear_pointer(&out, g_free);
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "-s", set, "--color", "never", "saved", "list", NULL), ==, 0);
	g_assert_true(g_str_has_prefix(out, "fake  2 rows seen"));
	g_clear_pointer(&out, g_free);

	/* query -f rss works for any query too */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "query", "-f", "rss", "data [{a: 1}]", NULL), ==, 0);
	g_assert_nonnull(strstr(out, "<description>a: 1</description>"));
	g_clear_pointer(&out, g_free);

	/* remove; then it is gone; --server is refused */
	g_assert_cmpint(run(&out, NULL, "-c", f->config, "-s", set, "saved", "remove", "fake", NULL), ==, 0);
	g_clear_pointer(&out, g_free);
	g_assert_cmpint(run(NULL, &err, "-c", f->config, "-s", set, "saved", "show", "fake", NULL), ==, 1);
	g_clear_pointer(&err, g_free);
	g_assert_cmpint(run(NULL, &err, "-c", f->config, "-s", set, "--server", "http://127.0.0.1:1", "saved", "list", NULL), ==, 2);
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/cli/meta", test_meta);
	g_test_add_func("/cli/config", test_config_commands);
	g_test_add_func("/cli/infobox", test_infobox);
	g_test_add("/cli/search", Fixture, NULL, fixture_setup, test_search, fixture_teardown);
	g_test_add("/cli/fetch", Fixture, NULL, fixture_setup, test_fetch, fixture_teardown);
	g_test_add("/cli/read", Fixture, NULL, fixture_setup, test_read, fixture_teardown);
	g_test_add("/cli/fzf", Fixture, NULL, fixture_setup, test_fzf, fixture_teardown);
	g_test_add("/cli/listing", Fixture, NULL, fixture_setup, test_listing_commands, fixture_teardown);
	g_test_add("/cli/server-mode", Fixture, NULL, fixture_setup, test_server_mode, fixture_teardown);
	g_test_add("/cli/query", Fixture, NULL, fixture_setup, test_query, fixture_teardown);
	g_test_add("/cli/saved", Fixture, NULL, fixture_setup, test_saved, fixture_teardown);
	g_test_add("/cli/research", Fixture, NULL, fixture_setup, test_research, fixture_teardown);
	return g_test_run();
}
