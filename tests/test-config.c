/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-config.c - schema, layering, validation, generation and reload */

#include "support/lrs-test-support.h"

#include <glib/gstdio.h>
#include <string.h>

static void
test_defaults(void)
{
	g_autoptr(LrsConfig) config = lrs_config_new();
	const gchar * const *proxies = lrs_config_get_strv(config, "server.trusted_proxies");
	guint n;
	const LrsConfigKey *schema = lrs_config_get_schema(&n);

	g_assert_cmpuint(n, >, 30);
	g_assert_nonnull(schema);
	g_assert_cmpint(lrs_config_get_int(config, "server.port"), ==, 8087);
	g_assert_cmpstr(lrs_config_get_string(config, "ui.theme"), ==, "catppuccin-mocha");
	g_assert_cmpstr(lrs_config_get_string(config, "ui.accent"), ==, "mauve");
	g_assert_false(lrs_config_get_bool(config, "server.public"));
	g_assert_false(lrs_config_get_bool(config, "privacy.log_queries"));
	g_assert_false(lrs_config_get_bool(config, "safe_fetch.allow_private"));
	g_assert_cmpuint(g_strv_length((gchar **)proxies), ==, 2);
	g_assert_false(lrs_config_is_set(config, "server.port"));
	g_assert_null(lrs_config_get_sources(config)[0]);
}

static void
test_layers(void)
{
	g_autoptr(LrsConfig) config = lrs_config_new();
	g_autoptr(GError) error = NULL;
	const gchar *overrides[] = { "server.port=9100", "api.cors_origins=https://a.example, https://b.example", NULL };

	g_assert_true(lrs_config_load_data(config,
		"server:\n  port: 9000\n  host: 0.0.0.0\n"
		"engines:\n  ddg:\n    weight: 2\n    timeout_ms: 1000\n", -1, "first", &error));
	g_assert_no_error(error);
	g_assert_true(lrs_config_load_data(config,
		"server:\n  port: 9001\n"
		"engines:\n  ddg:\n    weight: 3\n  bing:\n    enabled: false\n", -1, "second", &error));
	g_assert_no_error(error);

	/* later layers win per key; untouched keys survive */
	g_assert_cmpint(lrs_config_get_int(config, "server.port"), ==, 9001);
	g_assert_cmpstr(lrs_config_get_string(config, "server.host"), ==, "0.0.0.0");
	/* free-form sections merge member by member */
	g_assert_cmpstr(yaml_mapping_get_string_member(lrs_config_get_engine_config(config, "ddg"), "weight"), ==, "3");
	g_assert_cmpstr(yaml_mapping_get_string_member(lrs_config_get_engine_config(config, "ddg"), "timeout_ms"), ==, "1000");
	g_assert_nonnull(lrs_config_get_engine_config(config, "bing"));
	g_assert_cmpstr(lrs_config_get_sources(config)[0], ==, "first");
	g_assert_cmpstr(lrs_config_get_sources(config)[1], ==, "second");

	/* command-line overrides are the top layer */
	g_assert_true(lrs_config_apply_overrides(config, overrides, &error));
	g_assert_no_error(error);
	g_assert_cmpint(lrs_config_get_int(config, "server.port"), ==, 9100);
	g_assert_cmpuint(g_strv_length((gchar **)lrs_config_get_strv(config, "api.cors_origins")), ==, 2);
	g_assert_cmpstr(lrs_config_get_strv(config, "api.cors_origins")[1], ==, "https://b.example");

	/* a null value resets to the default */
	g_assert_true(lrs_config_load_data(config, "server:\n  host:\n", -1, "third", &error));
	g_assert_cmpstr(lrs_config_get_string(config, "server.host"), ==, "127.0.0.1");
}

static void
test_validation(void)
{
	static const struct { const gchar *yaml; const gchar *fragment; } bad[] = {
		{ "server:\n  prot: 1\n", "unknown key 'server.prot'" },
		/* a module block whose modules: line was left commented out */
		{ "plugins:\n  enabled: true\n# modules:\n  ai:\n    enabled: true\n",
		  "unknown key 'plugins.ai': this block landed inside 'plugins:'; is the section line above it "
		  "(e.g. 'modules:' for modules.ai) still commented out?" },
		{ "sever:\n  port: 1\n", "unknown section 'sever'" },
		{ "server:\n  port: 70000\n", "server.port must be an integer" },
		{ "server:\n  port: abc\n", "server.port must be an integer" },
		{ "server:\n  public: maybe\n", "true or false" },
		{ "search:\n  default_category: books\n", "must be one of" },
		{ "server:\n  trusted_proxies: 10.0.0.0/8\n", "must be a list" },
		{ "server:\n  trusted_proxies: [ [1] ]\n", "must be a string" },
		{ "server: [1, 2]\n", "must be a mapping" },
		{ "server:\n  host: [a]\n", "must be a scalar" },
		{ "- just\n- a list\n", "top level must be a mapping" },
		{ "bangs:\n  w: x\n", "'bangs' must be a list" },
		{ "engines: [1]\n", "'engines' must be a mapping" },
		{ "server:\n  port: [unclosed\n", "test" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++) {
		g_autoptr(LrsConfig) config = lrs_config_new();
		g_autoptr(GError) error = NULL;

		g_assert_false(lrs_config_load_data(config, bad[i].yaml, -1, "test", &error));
		g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
		if (strstr(error->message, bad[i].fragment) == NULL)
			g_error("case %u: '%s' does not mention '%s'", i, error->message, bad[i].fragment);
		/* a rejected layer changes nothing */
		g_assert_cmpint(lrs_config_get_int(config, "server.port"), ==, 8087);
		g_assert_null(lrs_config_get_sources(config)[0]);
	}
}

static void
test_atomic_layer(void)
{
	g_autoptr(LrsConfig) config = lrs_config_new();
	g_autoptr(GError) error = NULL;
	const gchar *bad_overrides[] = { "server.port=9999", "server.nope=1", NULL };
	const gchar *malformed[] = { "server.port", NULL };

	/* the valid key in a failing layer must not leak through */
	g_assert_false(lrs_config_load_data(config, "server:\n  port: 9000\n  bogus: 1\n", -1, "x", &error));
	g_clear_error(&error);
	g_assert_cmpint(lrs_config_get_int(config, "server.port"), ==, 8087);

	g_assert_false(lrs_config_apply_overrides(config, bad_overrides, &error));
	g_clear_error(&error);
	g_assert_cmpint(lrs_config_get_int(config, "server.port"), ==, 8087);
	g_assert_false(lrs_config_apply_overrides(config, malformed, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
}

static void
test_file_precedence(void)
{
	g_autofree gchar *dir = lrs_config_get_user_dir();
	g_autofree gchar *user_file = g_build_filename(dir, "config.yaml", NULL);
	g_autofree gchar *explicit_file = g_build_filename(g_get_user_cache_dir(), "explicit.yaml", NULL);
	g_autoptr(LrsConfig) discovered = lrs_config_new();
	g_autoptr(LrsConfig) explicit_config = lrs_config_new();
	g_autoptr(LrsConfig) missing = lrs_config_new();
	g_autoptr(GError) error = NULL;

	g_mkdir_with_parents(dir, 0700);
	g_mkdir_with_parents(g_get_user_cache_dir(), 0700);
	g_assert_true(g_file_set_contents(user_file, "ui:\n  title: from-user\n", -1, NULL));
	g_assert_true(g_file_set_contents(explicit_file, "ui:\n  theme: nord\n", -1, NULL));

	g_unsetenv("LIBRESEARCH_CONFIG");
	g_assert_true(lrs_config_load_layers(discovered, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lrs_config_get_string(discovered, "ui.title"), ==, "from-user");

	/* an explicit file replaces discovery entirely */
	g_assert_true(lrs_config_load_layers(explicit_config, explicit_file, &error));
	g_assert_cmpstr(lrs_config_get_string(explicit_config, "ui.title"), ==, "libresearch");
	g_assert_cmpstr(lrs_config_get_string(explicit_config, "ui.theme"), ==, "nord");

	g_assert_false(lrs_config_load_layers(missing, "/nonexistent/libresearch.yaml", &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
}

static void
test_context_config(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsConfig) config = NULL;
	const gchar *overrides[] = { "ui.title=override", NULL };

	/* config.c is skipped when plugins are disabled on the command line */
	{
		g_autofree gchar *dir = lrs_config_get_user_dir();
		g_autofree gchar *script = g_build_filename(dir, "config.c", NULL);
		const gchar *no_plugins[] = { "plugins.enabled=false", NULL };

		g_mkdir_with_parents(dir, 0700);
		g_assert_true(g_file_set_contents(script, "this is not C;\n", -1, NULL));
		config = lrs_context_load_config(NULL, no_plugins, &error);
		g_assert_no_error(error);
		g_clear_object(&config);
		g_unlink(script);
	}
	config = lrs_context_load_config(NULL, overrides, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lrs_config_get_string(config, "ui.title"), ==, "override");
}

static void
test_setters(void)
{
	g_autoptr(LrsConfig) config = lrs_config_new();
	const gchar *list[] = { "a", "b", NULL };

	lrs_config_set_int(config, "server.port", 99999999);
	g_assert_cmpint(lrs_config_get_int(config, "server.port"), ==, 65535);
	lrs_config_set_bool(config, "server.public", TRUE);
	g_assert_true(lrs_config_get_bool(config, "server.public"));
	lrs_config_set_string(config, "ui.accent", "blue");
	g_assert_cmpstr(lrs_config_get_string(config, "ui.accent"), ==, "blue");
	g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*must be one of*");
	lrs_config_set_string(config, "ui.accent", "chartreuse");
	g_test_assert_expected_messages();
	g_assert_cmpstr(lrs_config_get_string(config, "ui.accent"), ==, "blue");
	lrs_config_set_strv(config, "plugins.dirs", list);
	g_assert_cmpstr(lrs_config_get_strv(config, "plugins.dirs")[1], ==, "b");
	/* a later setter invalidates the cached list */
	lrs_config_set_strv(config, "plugins.dirs", NULL);
	g_assert_null(lrs_config_get_strv(config, "plugins.dirs")[0]);
}

static void
test_dump_redacts(void)
{
	g_autoptr(LrsConfig) config = lrs_config_new();
	g_autofree gchar *dump = NULL;
	g_autofree gchar *raw = NULL;

	lrs_config_load_data(config, "api:\n  tokens: [s3cret-token]\nproxy:\n  url: socks5://user:pw@127.0.0.1:9050\n"
	                     "lenses:\n  block: [pinterest.com]\n"
	                     "engines:\n  forgejo:\n    token: fj-inline-secret\n"
	                     "  fj-work:\n    base: forgejo\n    token_env: FJ_WORK_TOKEN\n"
	                     "modules:\n  decide:\n    api_key: decide-secret\n", -1, "secrets", NULL);
	dump = lrs_config_dump(config, TRUE);
	raw = lrs_config_dump(config, FALSE);
	g_assert_null(strstr(dump, "s3cret-token"));
	g_assert_null(strstr(dump, "user:pw"));
	g_assert_nonnull(strstr(dump, "<redacted>"));
	g_assert_nonnull(strstr(dump, "pinterest.com"));
	g_assert_nonnull(strstr(raw, "s3cret-token"));
	/* secrets in free-form sections, by name; where a secret is, is kept */
	g_assert_null(strstr(dump, "fj-inline-secret"));
	g_assert_null(strstr(dump, "decide-secret"));
	g_assert_nonnull(strstr(dump, "FJ_WORK_TOKEN"));
	g_assert_nonnull(strstr(raw, "fj-inline-secret"));
}

/* Writes @contents to a fresh file in the isolated home; returns its path. */
static gchar *
write_home_file(
	const gchar  *name,
	const gchar  *contents
){
	gchar *path = g_build_filename(g_get_home_dir(), name, NULL);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(g_get_home_dir(), 0700), ==, 0);
	g_file_set_contents(path, contents, -1, &error);
	g_assert_no_error(error);
	return path;
}

/*
 * An env file the shell also sources: export lines, quoting, comments,
 * CRLF, non-assignment lines, repeats (last wins). Only the named variable
 * is returned, and errors never contain a value.
 */
static void
test_env_file(void)
{
	g_autofree gchar *path = write_home_file("tokens.env",
		"# secrets for bash and libresearch\n"
		"export GITHUB_TOKEN=gh-secret\n"
		"export  FJ_HOME='single quoted # not a comment'\n"
		"\texport FJ_WORK=\"a \\\"b\\\" \\$c \\\\ d\"   # trailing comment\n"
		"PLAIN=x\\ y\r\n"
		"export ONLY_NAME\n"
		"alias ll='ls -l'\n"
		"if [ -n \"$X\" ]; then FOO=1; fi\n"
		"REPEAT=first\n"
		"REPEAT=second\n"
		"CONCAT='a'\"b\"c\n"
		"EMPTY=\n"
		"BROKEN='never closed\n");
	struct { const gchar *name; const gchar *value; } cases[] = {
		{ "GITHUB_TOKEN", "gh-secret" },
		{ "FJ_HOME", "single quoted # not a comment" },
		{ "FJ_WORK", "a \"b\" $c \\ d" },
		{ "PLAIN", "x y" },
		{ "REPEAT", "second" },
		{ "CONCAT", "abc" },
		{ "EMPTY", "" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *value = NULL;
		g_autoptr(GError) error = NULL;

		g_assert_true(lrs_env_file_lookup(path, cases[i].name, &value, &error));
		g_assert_no_error(error);
		g_assert_cmpstr(value, ==, cases[i].value);
	}

	/* "~/" is the home directory */
	{
		g_autofree gchar *value = NULL;

		g_assert_true(lrs_env_file_lookup("~/tokens.env", "FJ_HOME", &value, NULL));
		g_assert_cmpstr(value, ==, "single quoted # not a comment");
	}

	/* absent, assigned only inside other syntax, malformed, bad name */
	{
		const gchar *missing[] = { "ONLY_NAME", "FOO", "NOPE", "ll" };

		for (i = 0; i < G_N_ELEMENTS(missing); i++) {
			g_autofree gchar *value = NULL;
			g_autoptr(GError) error = NULL;

			g_assert_false(lrs_env_file_lookup(path, missing[i], &value, &error));
			g_assert_nonnull(error);
			g_assert_null(value);
		}
	}
	{
		g_autofree gchar *value = NULL;
		g_autoptr(GError) error = NULL;

		g_assert_false(lrs_env_file_lookup(path, "BROKEN", &value, &error));
		g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
		g_assert_nonnull(strstr(error->message, "line 13"));
		g_assert_null(strstr(error->message, "never closed"));
	}
	{
		g_autoptr(GError) error = NULL;
		gchar *value = NULL;

		g_assert_false(lrs_env_file_lookup(path, "1BAD", &value, &error));
		g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
		g_clear_error(&error);
		g_assert_false(lrs_env_file_lookup("~/no-such.env", "X", &value, &error));
		g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
	}
}

/* Resolves a credential from a YAML snippet's "x" mapping. */
static gboolean
resolve_yaml(
	const gchar  *yaml,
	gchar       **out,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();

	g_assert_true(yaml_parser_load_from_data(parser, yaml, -1, NULL));
	return lrs_secret_resolve(yaml_node_get_mapping(yaml_parser_get_root(parser)), "token",
	                          "engines.x", out, error);
}

/* token, token_file, token_env with and without token_env_file. */
static void
test_secret_resolve(void)
{
	g_autofree gchar *file = write_home_file("fj.token", "  file-secret\n");
	g_autofree gchar *env = write_home_file("fj.env", "export OTHER=1\nexport FJ=env-file-secret\n");
	gchar *value = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(resolve_yaml("token: inline\n", &value, &error));
	g_assert_cmpstr(value, ==, "inline");
	g_clear_pointer(&value, g_free);

	g_assert_true(resolve_yaml("token_file: ~/fj.token\n", &value, &error));
	g_assert_cmpstr(value, ==, "file-secret");
	g_clear_pointer(&value, g_free);

	g_assert_true(resolve_yaml("token_env: FJ\ntoken_env_file: ~/fj.env\n", &value, &error));
	g_assert_cmpstr(value, ==, "env-file-secret");
	g_clear_pointer(&value, g_free);

	g_setenv("LRS_TEST_FJ", "process-secret", TRUE);
	g_assert_true(resolve_yaml("token_env: LRS_TEST_FJ\n", &value, &error));
	g_assert_cmpstr(value, ==, "process-secret");
	g_clear_pointer(&value, g_free);
	g_unsetenv("LRS_TEST_FJ");

	/* nothing (or only empty values) configured is not an error */
	g_assert_true(resolve_yaml("token: \"\"\nother: 1\n", &value, &error));
	g_assert_null(value);
	g_assert_no_error(error);

	/* two sources, env_file alone, unset variable, empty file */
	{
		const gchar *bad[] = {
			"token: a\ntoken_env: FJ\n",
			"token_env_file: ~/fj.env\n",
			"token_env: LRS_TEST_UNSET_VAR\n",
			"token_env: \"bad name\"\n",
			"token_file: ~/missing.token\n",
		};
		guint i;

		for (i = 0; i < G_N_ELEMENTS(bad); i++) {
			g_assert_false(resolve_yaml(bad[i], &value, &error));
			g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
			g_assert_nonnull(strstr(error->message, "engines.x"));
			g_assert_null(value);
			g_clear_error(&error);
		}
	}
	g_free(write_home_file("empty.token", "\n"));
	g_assert_false(resolve_yaml("token_file: ~/empty.token\n", &value, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_CONFIG);
}

static void
test_copy_and_restart_diff(void)
{
	g_autoptr(LrsConfig) a = lrs_config_new();
	g_autoptr(LrsConfig) b = NULL;
	g_auto(GStrv) diff = NULL;

	lrs_config_load_data(a, "engines:\n  ddg:\n    weight: 2\n", -1, "a", NULL);
	b = lrs_config_copy(a);
	lrs_config_set_int(b, "server.port", 1234);
	lrs_config_set_bool(b, "server.public", TRUE);
	diff = lrs_config_diff_restart_keys(a, b);
	g_assert_cmpuint(g_strv_length(diff), ==, 1);
	g_assert_cmpstr(diff[0], ==, "server.port");
	g_assert_nonnull(lrs_config_get_engine_config(b, "ddg"));
	g_assert_cmpint(lrs_config_get_int(a, "server.port"), ==, 8087);
}

/* The committed generated files must match the schema (run `make generate`). */
static void
test_generated_drift(void)
{
	g_autofree gchar *defaults = lrs_config_generate_defaults();
	g_autofree gchar *reference = lrs_config_generate_reference();
	g_autofree gchar *defaults_path = g_build_filename(LRS_TEST_SRCDIR, "..", "data", "default-config.yaml", NULL);
	g_autofree gchar *reference_path = g_build_filename(LRS_TEST_SRCDIR, "..", "docs", "config-reference.org", NULL);
	g_autofree gchar *committed_defaults = NULL;
	g_autofree gchar *committed_reference = NULL;
	g_autoptr(LrsConfig) config = lrs_config_new();
	g_autoptr(GError) error = NULL;

	g_assert_true(g_file_get_contents(defaults_path, &committed_defaults, NULL, NULL));
	g_assert_true(g_file_get_contents(reference_path, &committed_reference, NULL, NULL));
	g_assert_cmpstr(committed_defaults, ==, defaults);
	g_assert_cmpstr(committed_reference, ==, reference);
	/* and the example configuration is itself valid */
	g_assert_true(lrs_config_load_data(config, defaults, -1, "default-config.yaml", &error));
	g_assert_no_error(error);
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/config/defaults", test_defaults);
	g_test_add_func("/config/layers", test_layers);
	g_test_add_func("/config/validation", test_validation);
	g_test_add_func("/config/atomic-layer", test_atomic_layer);
	g_test_add_func("/config/file-precedence", test_file_precedence);
	g_test_add_func("/config/context-load", test_context_config);
	g_test_add_func("/config/setters", test_setters);
	g_test_add_func("/config/dump-redacts", test_dump_redacts);
	g_test_add_func("/config/env-file", test_env_file);
	g_test_add_func("/config/secret-resolve", test_secret_resolve);
	g_test_add_func("/config/copy-restart-diff", test_copy_and_restart_diff);
	g_test_add_func("/config/generated-drift", test_generated_drift);
	return g_test_run();
}
