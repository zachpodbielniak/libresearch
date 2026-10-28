/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-script-loader.c - compiling crispy C script plugins */

#include "lrs-error.h"
#include "module/lrs-script-loader.h"

#include <crispy.h>
#include <gmodule.h>
#include <string.h>

/*
 * A script plugin is a plain C file in a plugin directory. crispy compiles
 * it to a cached shared object (keyed by the source, flags and compiler
 * version, so editing the file recompiles it) which the module manager then
 * opens exactly like a native module. The script resolves the libresearch
 * API against the running host, which is linked with -rdynamic.
 */

/**
 * lrs_script_loader_get_cflags:
 *
 * The compiler flags a script needs to see the public headers. A
 * development build (source tree present) uses the flags baked in at build
 * time; an installed one asks pkg-config for libresearch-1.0. The
 * LIBRESEARCH_PLUGIN_CFLAGS environment variable overrides both.
 *
 * Returns: (transfer full): the flags
 */
gchar *
lrs_script_loader_get_cflags(void)
{
	const gchar *env = g_getenv("LIBRESEARCH_PLUGIN_CFLAGS");
	g_autofree gchar *out = NULL;
	g_autofree gchar *dev_header = NULL;
	gint status;

	if (env != NULL && env[0] != '\0')
		return g_strdup(env);

	dev_header = g_build_filename(LRS_DEV_SRC_DIR, "libresearch.h", NULL);
	if (g_file_test(dev_header, G_FILE_TEST_IS_REGULAR))
		return g_strdup(LRS_PLUGIN_CFLAGS);

	if (g_spawn_command_line_sync("pkg-config --cflags libresearch-1.0", &out, NULL, &status, NULL) &&
	    g_spawn_check_wait_status(status, NULL) && out != NULL)
		return g_strstrip(g_steal_pointer(&out));
	return g_strdup_printf("-I%s/libresearch-1.0", LRS_INCLUDEDIR);
}

/**
 * lrs_script_loader_compile:
 * @source_path: a .c script plugin
 * @force: recompile even when a cached object is valid
 * @error: return location for a #GError
 *
 * Compiles (or reuses the cached build of) @source_path. Compiler
 * diagnostics are part of the error message.
 *
 * Returns: (transfer full) (nullable): path of the shared object
 */
gchar *
lrs_script_loader_compile(
	const gchar  *source_path,
	gboolean      force,
	GError      **error
){
	g_autoptr(CrispyGccCompiler) compiler = NULL;
	g_autoptr(CrispyFileCache) cache = NULL;
	g_autofree gchar *source = NULL;
	g_autofree gchar *flags = NULL;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *so_path = NULL;
	g_autofree gchar *cache_dir = NULL;
	g_autoptr(GError) local = NULL;

	g_return_val_if_fail(source_path != NULL, NULL);

	if (!g_file_get_contents(source_path, &source, NULL, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE, "%s: %s", source_path, local->message);
		return NULL;
	}
	compiler = crispy_gcc_compiler_new(&local);
	if (compiler == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "%s: no C compiler available for script plugins: %s",
		            source_path, local->message);
		return NULL;
	}
	cache_dir = g_build_filename(g_get_user_cache_dir(), "libresearch", "plugins", NULL);
	cache = crispy_file_cache_new_with_dir(cache_dir);
	flags = lrs_script_loader_get_cflags();

	hash = crispy_cache_provider_compute_hash(CRISPY_CACHE_PROVIDER(cache), source, -1, flags,
	                                          crispy_compiler_get_version(CRISPY_COMPILER(compiler)));
	so_path = crispy_cache_provider_get_path(CRISPY_CACHE_PROVIDER(cache), hash);
	if (!force && crispy_cache_provider_has_valid(CRISPY_CACHE_PROVIDER(cache), hash, source_path))
		return g_steal_pointer(&so_path);

	g_debug("compiling script plugin %s -> %s", source_path, so_path);
	if (!crispy_compiler_compile_shared(CRISPY_COMPILER(compiler), source_path, so_path, flags,
	                                    &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE, "%s: compilation failed: %s",
		            source_path, local->message);
		return NULL;
	}
	return g_steal_pointer(&so_path);
}

typedef void (*ConfigInitFunc)(gpointer config);

/**
 * lrs_script_loader_run_config:
 * @config: (type LrsConfig): the configuration being built
 * @source_path: a config.c script
 * @error: return location for a #GError
 *
 * Compiles @source_path and calls its exported
 * `void libresearch_config_init(LrsConfig *config)`, which may set any
 * key with the lrs_config_set_*() functions. The script runs with the
 * process's authority: only ever point this at trusted local files.
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_script_loader_run_config(
	gpointer      config,
	const gchar  *source_path,
	GError      **error
){
	g_autofree gchar *so_path = NULL;
	GModule *handle;
	gpointer symbol = NULL;

	so_path = lrs_script_loader_compile(source_path, FALSE, error);
	if (so_path == NULL)
		return FALSE;
	handle = g_module_open(so_path, G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL);
	if (handle == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE, "%s: %s", source_path, g_module_error());
		return FALSE;
	}
	if (!g_module_symbol(handle, "libresearch_config_init", &symbol) || symbol == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "%s: missing void libresearch_config_init(LrsConfig *config)", source_path);
		g_module_close(handle);
		return FALSE;
	}
	/* the script may register callbacks or types: keep its code loaded */
	g_module_make_resident(handle);
	((ConfigInitFunc)symbol)(config);
	return TRUE;
}
