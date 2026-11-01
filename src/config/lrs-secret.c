/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-secret.c - credentials from config, files, the environment or env files */

#include "lrs-error.h"
#include "config/lrs-secret.h"

#include <string.h>

/*
 * A credential (an API token, say) for <where>.<key> can come from one of
 * three places, so it never has to sit in the config file itself:
 *
 *   token: "abc123"                       # inline
 *   token_file: ~/.config/x/token         # the file's whole content
 *   token_env: FORGEJO_TOKEN              # the process environment
 *   token_env: FORGEJO_TOKEN              # ...or one variable of an env
 *   token_env_file: ~/.config/x/tokens.env  # file holding many
 *
 * An env file is read, never executed: lines are "NAME=value" or
 * "export NAME=value" with the shell's quoting ('...', "...", \x), so the
 * file a shell sources works unchanged. Anything else (comments, blank
 * lines, functions, aliases, "export NAME" alone) is skipped. There is no
 * $VAR expansion or command substitution: a value is taken literally.
 * Only the named variable is returned; the rest are never stored.
 *
 * Error messages name the file, the variable and the line, never a value.
 */

/**
 * lrs_expand_home:
 * @path: a path
 *
 * Returns: (transfer full): @path with a leading "~/" replaced by the home
 *   directory
 */
gchar *
lrs_expand_home(
	const gchar  *path
){
	g_return_val_if_fail(path != NULL, NULL);
	if (g_str_has_prefix(path, "~/"))
		return g_build_filename(g_get_home_dir(), path + 2, NULL);
	if (strcmp(path, "~") == 0)
		return g_strdup(g_get_home_dir());
	return g_strdup(path);
}

/* A shell variable name: [A-Za-z_][A-Za-z0-9_]*. */
static gboolean
is_var_name(
	const gchar  *name,
	gsize         length
){
	gsize i;

	if (length == 0 || g_ascii_isdigit(name[0]))
		return FALSE;
	for (i = 0; i < length; i++) {
		if (!g_ascii_isalnum(name[i]) && name[i] != '_')
			return FALSE;
	}
	return TRUE;
}

/*
 * Reads one shell word starting at @p into @out: unquoted text, '...'
 * (literal), "..." (\" \\ \$ \` escaped) and \x, concatenated, up to the
 * first unquoted blank. Returns FALSE on an unterminated quote.
 */
static gboolean
parse_shell_word(
	const gchar  *p,
	GString      *out
){
	while (*p != '\0' && *p != ' ' && *p != '\t') {
		if (*p == '\'') {
			const gchar *end = strchr(p + 1, '\'');

			if (end == NULL)
				return FALSE;
			g_string_append_len(out, p + 1, end - p - 1);
			p = end + 1;
		} else if (*p == '"') {
			p++;
			while (*p != '"') {
				if (*p == '\0')
					return FALSE;
				if (*p == '\\' && p[1] != '\0' && strchr("\"\\$`", p[1]) != NULL) {
					g_string_append_c(out, p[1]);
					p += 2;
				} else {
					g_string_append_c(out, *p);
					p++;
				}
			}
			p++;
		} else if (*p == '\\' && p[1] != '\0') {
			g_string_append_c(out, p[1]);
			p += 2;
		} else {
			g_string_append_c(out, *p);
			p++;
		}
	}
	return TRUE;
}

/**
 * lrs_env_file_lookup:
 * @path: an env file; a leading "~/" is the home directory
 * @name: the variable to read
 * @out_value: (out) (transfer full): the value
 * @error: return location for a #GError
 *
 * Reads one variable out of a shell-style env file ("NAME=value" or
 * "export NAME=value" lines with shell quoting). The file is parsed,
 * never executed; other lines and other variables are ignored. When the
 * variable is assigned more than once the last assignment wins, as when
 * the shell sources it.
 *
 * Returns: %TRUE if the variable was found
 */
gboolean
lrs_env_file_lookup(
	const gchar  *path,
	const gchar  *name,
	gchar       **out_value,
	GError      **error
){
	g_autofree gchar *expanded = NULL;
	g_autofree gchar *contents = NULL;
	g_autofree gchar *found = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GError) local = NULL;
	gsize name_length;
	guint i;

	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(name != NULL, FALSE);
	g_return_val_if_fail(out_value != NULL, FALSE);

	*out_value = NULL;
	name_length = strlen(name);
	if (!is_var_name(name, name_length)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "'%s' is not a valid environment variable name", name);
		return FALSE;
	}
	expanded = lrs_expand_home(path);
	if (!g_file_get_contents(expanded, &contents, NULL, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "env file %s: %s", path, local->message);
		return FALSE;
	}

	lines = g_strsplit(contents, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		gchar *line = lines[i];
		gsize length = strlen(line);
		g_autoptr(GString) value = NULL;

		/* CRLF files, then leading blanks */
		if (length > 0 && line[length - 1] == '\r')
			line[length - 1] = '\0';
		while (*line == ' ' || *line == '\t')
			line++;
		if (*line == '\0' || *line == '#')
			continue;
		if (g_str_has_prefix(line, "export") && (line[6] == ' ' || line[6] == '\t')) {
			line += 6;
			while (*line == ' ' || *line == '\t')
				line++;
		}

		/* only "NAME=" for the wanted NAME; everything else is skipped */
		if (strncmp(line, name, name_length) != 0 || line[name_length] != '=')
			continue;
		value = g_string_new(NULL);
		if (!parse_shell_word(line + name_length + 1, value)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "env file %s line %u: unterminated quote in %s (multi-line values are not supported)",
			            path, i + 1, name);
			return FALSE;
		}
		g_free(found);
		found = g_string_free(g_steal_pointer(&value), FALSE);
	}
	if (found == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_NOT_FOUND, "env file %s does not set %s", path, name);
		return FALSE;
	}
	*out_value = g_steal_pointer(&found);
	return TRUE;
}

/* A string member, with "" treated as unset. */
static const gchar *
member(
	YamlMapping  *config,
	const gchar  *key,
	const gchar  *suffix
){
	g_autofree gchar *name = g_strconcat(key, suffix, NULL);
	const gchar *value;

	if (config == NULL || !yaml_mapping_has_member(config, name))
		return NULL;
	value = yaml_mapping_get_string_member(config, name);
	return value != NULL && value[0] != '\0' ? value : NULL;
}

/**
 * lrs_secret_is_configured: (skip)
 * @config: (nullable): a config mapping
 * @key: the credential key, e.g. "token"
 *
 * Returns: %TRUE if any of @key, @key_file, @key_env or @key_env_file is
 *   set to a non-empty value
 */
gboolean
lrs_secret_is_configured(
	YamlMapping  *config,
	const gchar  *key
){
	g_return_val_if_fail(key != NULL, FALSE);
	return member(config, key, "") != NULL || member(config, key, "_file") != NULL ||
	       member(config, key, "_env") != NULL || member(config, key, "_env_file") != NULL;
}

/**
 * lrs_secret_resolve: (skip)
 * @config: (nullable): the mapping holding the credential keys
 * @key: the credential key, e.g. "token"
 * @where: the mapping's config path for messages, e.g. "engines.forgejo"
 * @out_secret: (out) (transfer full) (nullable): the credential, %NULL
 *   when none is configured
 * @error: return location for a #GError
 *
 * Resolves a credential from exactly one of:
 *   - @key: the value itself;
 *   - @key_file: a file holding it (surrounding whitespace is trimmed);
 *   - @key_env: an environment variable, read from @key_env_file when
 *     that is set (see lrs_env_file_lookup()) and from the process
 *     environment otherwise.
 * Empty values count as unset. Setting more than one source, an
 * @key_env_file without @key_env, or a source that yields nothing is an
 * error; none at all is not (@out_secret is then %NULL).
 *
 * Returns: %TRUE unless the configuration is wrong
 */
gboolean
lrs_secret_resolve(
	YamlMapping  *config,
	const gchar  *key,
	const gchar  *where,
	gchar       **out_secret,
	GError      **error
){
	const gchar *inline_value;
	const gchar *file;
	const gchar *env;
	const gchar *env_file;
	g_autofree gchar *value = NULL;
	guint sources;

	g_return_val_if_fail(key != NULL, FALSE);
	g_return_val_if_fail(out_secret != NULL, FALSE);

	*out_secret = NULL;
	inline_value = member(config, key, "");
	file = member(config, key, "_file");
	env = member(config, key, "_env");
	env_file = member(config, key, "_env_file");
	sources = (inline_value != NULL) + (file != NULL) + (env != NULL);
	if (sources > 1) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "%s: set only one of %s, %s_file or %s_env", where, key, key, key);
		return FALSE;
	}
	if (env_file != NULL && env == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "%s.%s_env_file needs %s.%s_env (the variable to read from it)",
		            where, key, where, key);
		return FALSE;
	}
	if (sources == 0)
		return TRUE;

	if (inline_value != NULL) {
		value = g_strdup(inline_value);
	} else if (file != NULL) {
		g_autofree gchar *expanded = lrs_expand_home(file);
		g_autoptr(GError) local = NULL;

		if (!g_file_get_contents(expanded, &value, NULL, &local)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s.%s_file: %s", where, key, local->message);
			return FALSE;
		}
		g_strstrip(value);
	} else if (env_file != NULL) {
		g_autoptr(GError) local = NULL;

		if (!lrs_env_file_lookup(env_file, env, &value, &local)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s.%s_env: %s", where, key, local->message);
			return FALSE;
		}
	} else {
		if (!is_var_name(env, strlen(env))) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s.%s_env: '%s' is not a valid environment variable name", where, key, env);
			return FALSE;
		}
		value = g_strdup(g_getenv(env));
		if (value == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s.%s_env: the environment variable %s is not set", where, key, env);
			return FALSE;
		}
	}
	if (value[0] == '\0') {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: the configured %s is empty", where, key);
		return FALSE;
	}
	*out_secret = g_steal_pointer(&value);
	return TRUE;
}
